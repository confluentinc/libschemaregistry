#include "schemaregistry/serdes/protobuf/ProtobufUtils.h"

#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <memory>  // For std::dynamic_pointer_cast

#include "absl/strings/escaping.h"
#include "confluent/meta.pb.h"
#include "schemaregistry/serdes/RuleRegistry.h"  // For global_registry functions

// Fix for Windows GetMessage macro conflict
// On Windows, GetMessage is defined as a macro in winuser.h which conflicts
// with the GetMessage method in google::protobuf::Reflection
#ifdef _WIN32
#ifdef GetMessage
#undef GetMessage
#endif
#endif

namespace schemaregistry::serdes::protobuf::utils {

// Base64 encoding/decoding utilities using absl
namespace {
std::string base64_encode(const std::vector<uint8_t>& bytes) {
    std::string input(reinterpret_cast<const char*>(bytes.data()),
                      bytes.size());
    return absl::Base64Escape(input);
}

std::vector<uint8_t> base64_decode(const std::string& encoded_string) {
    std::string decoded;
    if (!absl::Base64Unescape(encoded_string, &decoded)) {
        // Return empty vector on decode failure
        return std::vector<uint8_t>();
    }
    return std::vector<uint8_t>(decoded.begin(), decoded.end());
}
}  // namespace

std::unique_ptr<SerdeValue> transformFields(
    RuleContext& ctx, const google::protobuf::Descriptor* descriptor,
    const SerdeValue& value) {
    // Check if we have a protobuf schema and value
    if (value.getFormat() == SerdeFormat::Protobuf) {
        auto& proto_variant = asProtobuf(value);
        if (proto_variant.type != schemaregistry::serdes::protobuf::
                                      ProtobufVariant::ValueType::Message) {
            throw ProtobufError(
                "Expected message variant but got different type");
        }
        auto& message =
            *proto_variant
                 .template get<std::unique_ptr<google::protobuf::Message>>();
        auto message_ptr = const_cast<google::protobuf::Message*>(&message);
        if (message_ptr) {
            if (!descriptor) {
                throw ProtobufError("Message descriptor not found for " +
                                    std::string(message_ptr->GetTypeName()));
            }

            // Transform the message using the synchronous method
            auto message_ptr_copy =
                std::unique_ptr<google::protobuf::Message>(message_ptr->New());
            message_ptr_copy->CopyFrom(*message_ptr);
            ProtobufVariant message_variant(std::move(message_ptr_copy));
            auto transformed_message =
                transformRecursive(ctx, descriptor, message_variant);

            // Extract the transformed message and create SerdeValue
            if (transformed_message.type ==
                    ProtobufVariant::ValueType::Message &&
                transformed_message
                    .is<std::unique_ptr<google::protobuf::Message>>()) {
                return protobuf::makeProtobufValue(transformed_message);
            }

            // Fallback: return original message
            auto fallback_msg =
                std::unique_ptr<google::protobuf::Message>(message_ptr->New());
            fallback_msg->CopyFrom(*message_ptr);
            return protobuf::makeProtobufValue(
                ProtobufVariant(std::move(fallback_msg)));
        }
    }
    return value.clone();
}

// Message types a CEL rule works with as a single value rather than as a record.
//
// Avro carries the same concepts as logical types on a primitive, so the field is a leaf there
// and a CEL_FIELD rule reaches it. Variant is deliberately absent: it is a record in Avro too,
// so skipping it is the behaviour that matches, and a variant is reached with a message-level
// CEL rule instead.
namespace {
constexpr const char* kCelDecimalTypeName = "confluent.type.Decimal";
constexpr const char* kCelTimestampTypeName = "google.protobuf.Timestamp";
}  // namespace

bool isCelLeafMessage(const google::protobuf::Descriptor* desc) {
    if (desc == nullptr) {
        return false;
    }
    const auto name = desc->full_name();
    return name == kCelDecimalTypeName || name == kCelTimestampTypeName;
}

namespace {

// Whether the message is a confluent.type.Variant in a field the rule names by tag. A rule
// with no tags still walks into it, as before.
bool isTaggedVariant(RuleContext& ctx, const google::protobuf::Descriptor* desc) {
    if (desc == nullptr || desc->full_name() != "confluent.type.Variant") {
        return false;
    }
    auto field_ctx = ctx.currentField();
    auto rule_tags = ctx.getRule().getTags();
    if (!field_ctx.has_value() || !rule_tags.has_value()) {
        return false;
    }
    const auto& field_tags = field_ctx->getTags();
    return std::any_of(rule_tags->begin(), rule_tags->end(), [&](const std::string& tag) {
        return field_tags.find(tag) != field_tags.end();
    });
}

}  // namespace

// transformLeafValue hands one value to the field transform, when the rule's tags overlap the
// field's. Shared by the primitive case and by a value-type message, which a rule sees as a
// single value rather than as a record.
ProtobufVariant transformLeafValue(RuleContext& ctx, const ProtobufVariant& message) {
    auto field_ctx = ctx.currentField();
    if (field_ctx.has_value()) {
        auto rule_tags = ctx.getRule().getTags();
        std::unordered_set<std::string> rule_tags_set;
        if (rule_tags.has_value()) {
            rule_tags_set = std::unordered_set<std::string>(
                rule_tags->begin(), rule_tags->end());
        }

        // Check if rule tags overlap with field context tags (empty
        // rule_tags means apply to all)
        bool should_apply =
            !rule_tags.has_value() || rule_tags_set.empty();
        if (!should_apply) {
            const auto& field_tags = field_ctx->getTags();
            for (const auto& field_tag : field_tags) {
                if (rule_tags_set.find(field_tag) !=
                    rule_tags_set.end()) {
                    should_apply = true;
                    break;
                }
            }
        }

        if (should_apply) {
            // Create a SerdeValue from the current ProtobufVariant
            auto message_value = makeProtobufValue(message);

            // Get field executor type from the rule
            auto field_executor_type =
                ctx.getRule().getType().value_or("");

            // Try to get executor from context's rule registry first,
            // then global
            std::shared_ptr<RuleExecutor> executor;
            if (ctx.getRuleRegistry()) {
                executor = ctx.getRuleRegistry()->getExecutor(
                    field_executor_type);
            }
            if (!executor) {
                executor = global_registry::getRuleExecutor(
                    field_executor_type);
            }

            if (executor) {
                auto field_executor =
                    std::dynamic_pointer_cast<FieldRuleExecutor>(
                        executor);
                if (!field_executor) {
                    throw ProtobufError(
                        "executor " + field_executor_type +
                        " is not a field rule executor");
                }

                auto new_value =
                    field_executor->transformField(ctx, *message_value);
                if (new_value &&
                    new_value->getFormat() == SerdeFormat::Protobuf) {
                    return asProtobuf(*new_value);
                }
            }
        }
    }
    return message;
}

ProtobufVariant transformRecursive(
    RuleContext& ctx, const google::protobuf::Descriptor* descriptor,
    const ProtobufVariant& message) {
    switch (message.type) {
        case ProtobufVariant::ValueType::List: {
            // Handle List
            const auto& list =
                std::get<std::vector<ProtobufVariant>>(message.value);
            std::vector<ProtobufVariant> result;
            result.reserve(list.size());
            for (const auto& item : list) {
                result.push_back(transformRecursive(ctx, descriptor, item));
            }
            return ProtobufVariant(result);
        }
        case ProtobufVariant::ValueType::Map: {
            // Handle Map
            const auto& map =
                std::get<std::map<MapKey, ProtobufVariant>>(message.value);
            std::map<MapKey, ProtobufVariant> result;
            for (const auto& [key, value] : map) {
                result.emplace(key, transformRecursive(ctx, descriptor, value));
            }
            return ProtobufVariant(result);
        }
        case ProtobufVariant::ValueType::Message: {
            // Handle Message
            const auto& msg_ptr =
                std::get<std::unique_ptr<google::protobuf::Message>>(
                    message.value);
            if (!msg_ptr) {
                return message;  // Return original if null
            }

            // A decimal or a timestamp is a single value to a rule, not a record to
            // descend into. Without this the walk reached value/scale and seconds/nanos
            // one at a time, so a rule tagged for the field never fired and the message
            // came back unchanged with no error. Ported from the JVM client's #4538.
            if (isCelLeafMessage(msg_ptr->GetDescriptor())) {
                return transformLeafValue(ctx, message);
            }
            // A tagged variant is one value to the field transform, metadata and value
            // together; its field type stays Record, so CEL_FIELD skips it.
            if (isTaggedVariant(ctx, msg_ptr->GetDescriptor())) {
                return transformLeafValue(ctx, message);
            }
            // A map arrives as entry messages, whose value field has no tags of its own, so
            // a variant value of a tagged map is handed over here, typed Record, instead.
            const auto* entry_desc = msg_ptr->GetDescriptor();
            if (entry_desc->options().map_entry() &&
                isTaggedVariant(ctx, entry_desc->map_value()->message_type())) {
                auto entry =
                    std::unique_ptr<google::protobuf::Message>(msg_ptr->New());
                entry->CopyFrom(*msg_ptr);
                const auto* value_fd = entry_desc->map_value();
                if (entry->GetReflection()->HasField(*entry, value_fd)) {
                    ctx.setCurrentFieldType(FieldType::Record);
                    setMessageField(
                        entry.get(), value_fd,
                        transformLeafValue(ctx, getMessageFieldValue(entry.get(), value_fd)));
                }
                return ProtobufVariant(std::move(entry));
            }

            auto result =
                std::unique_ptr<google::protobuf::Message>(msg_ptr->New());
            result->CopyFrom(*msg_ptr);

            for (int i = 0; i < descriptor->field_count(); ++i) {
                const google::protobuf::FieldDescriptor* fd =
                    descriptor->field(i);
                if (fd == descriptor->map_key()) {
                    // A map field arrives as a list of entry messages, so the walk
                    // reaches the entry's key as well as its value. A key is part of
                    // the map's identity rather than a value to transform - rewriting
                    // it would move the entry - and the validation walk never
                    // evaluates anything on it either.
                    continue;
                }
                auto field = transformFieldWithContext(ctx, fd, descriptor,
                                                       result.get());
                if (field.has_value()) {
                    // Set the field in the message based on the transformed
                    // value
                    setMessageField(result.get(), fd, field.value());
                }
            }
            return ProtobufVariant(std::move(result));
        }
        default: {
            // Handle primitive types (Bool, I32, I64, U32, U64, F32, F64,
            // String, Bytes, EnumNumber).
            return transformLeafValue(ctx, message);
        }
    }
}

std::optional<ProtobufVariant> transformFieldWithContext(
    RuleContext& ctx, const google::protobuf::FieldDescriptor* fd,
    const google::protobuf::Descriptor* desc,
    const google::protobuf::Message* message) {
    auto temp_message =
        std::unique_ptr<google::protobuf::Message>(message->New());
    temp_message->CopyFrom(*message);
    auto temp_serde_value =
        protobuf::makeProtobufValue(ProtobufVariant(std::move(temp_message)));

    ctx.enterField(*temp_serde_value, std::string(fd->full_name()),
                   std::string(fd->name()),
                   getFieldType(fd), getInlineTags(fd));

    // Skip-on-null, as in the validation walk: a field with explicit presence that is
    // unset has no value to transform, and writing one back would materialize it -
    // turning an absent message or unset optional scalar into a present one carrying a
    // transformed default. has_presence covers oneof members too.
    if (fd->has_presence() &&
        !message->GetReflection()->HasField(*message, fd)) {
        ctx.exitField();
        return std::nullopt;
    }

    try {
        ProtobufVariant value = getMessageFieldValue(message, fd);
        // Descend with the field's own message type. Walking a nested message
        // against the containing descriptor applies the parent's fields to the
        // child, which the reflection API rejects outright. A map field arrives as
        // a list of entry messages, so its message type - the entry type - is the
        // right descriptor for those too.
        const google::protobuf::Descriptor* child_desc = desc;
        if (fd->type() == google::protobuf::FieldDescriptor::TYPE_MESSAGE ||
            fd->type() == google::protobuf::FieldDescriptor::TYPE_GROUP) {
            child_desc = fd->message_type();
        }
        ProtobufVariant new_value = transformRecursive(ctx, child_desc, value);

        // Check for condition rules
        auto rule_kind = ctx.getRule().getKind();
        if (rule_kind.has_value() && rule_kind.value() == Kind::Condition) {
            if (new_value.type == ProtobufVariant::ValueType::Bool) {
                bool condition_result = new_value.get<bool>();
                if (!condition_result) {
                    throw ProtobufError("Rule condition failed for field: " +
                                        std::string(fd->name()));
                }
            }
            ctx.exitField();
            // A condition's result is a verdict on the value, not a replacement for it.
            // Returning it would have the caller write the bool onto the field, which
            // aborts for any field that is not a bool. This never showed before because a
            // protobuf CEL_FIELD condition never actually fired: every value type was a
            // message the walk descended past.
            return std::nullopt;
        }

        ctx.exitField();
        return new_value;
    } catch (const std::exception& e) {
        ctx.exitField();
        throw;
    }
}

// Helper function to extract field value from protobuf message
ProtobufVariant getMessageFieldValue(
    const google::protobuf::Message* message,
    const google::protobuf::FieldDescriptor* fd) {
    const google::protobuf::Reflection* reflection = message->GetReflection();

    if (fd->is_repeated()) {
        std::vector<ProtobufVariant> list_values;
        int field_size = reflection->FieldSize(*message, fd);

        for (int i = 0; i < field_size; ++i) {
            switch (fd->type()) {
                case google::protobuf::FieldDescriptor::TYPE_BOOL:
                    list_values.emplace_back(
                        reflection->GetRepeatedBool(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_INT32:
                case google::protobuf::FieldDescriptor::TYPE_SINT32:
                case google::protobuf::FieldDescriptor::TYPE_SFIXED32:
                    list_values.emplace_back(
                        reflection->GetRepeatedInt32(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_INT64:
                case google::protobuf::FieldDescriptor::TYPE_SINT64:
                case google::protobuf::FieldDescriptor::TYPE_SFIXED64:
                    list_values.emplace_back(
                        reflection->GetRepeatedInt64(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_UINT32:
                case google::protobuf::FieldDescriptor::TYPE_FIXED32:
                    list_values.emplace_back(
                        reflection->GetRepeatedUInt32(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_UINT64:
                case google::protobuf::FieldDescriptor::TYPE_FIXED64:
                    list_values.emplace_back(
                        reflection->GetRepeatedUInt64(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_FLOAT:
                    list_values.emplace_back(
                        reflection->GetRepeatedFloat(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_DOUBLE:
                    list_values.emplace_back(
                        reflection->GetRepeatedDouble(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_STRING:
                    list_values.emplace_back(
                        reflection->GetRepeatedString(*message, fd, i));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_BYTES: {
                    std::string bytes_str =
                        reflection->GetRepeatedString(*message, fd, i);
                    std::vector<uint8_t> bytes(bytes_str.begin(),
                                               bytes_str.end());
                    list_values.emplace_back(bytes);
                    break;
                }
                case google::protobuf::FieldDescriptor::TYPE_ENUM:
                    list_values.emplace_back(ProtobufVariant::createEnum(
                        reflection->GetRepeatedEnumValue(*message, fd, i)));
                    break;
                case google::protobuf::FieldDescriptor::TYPE_MESSAGE: {
                    const google::protobuf::Message& sub_message =
                        reflection->GetRepeatedMessage(*message, fd, i);
                    auto msg_copy = std::unique_ptr<google::protobuf::Message>(
                        sub_message.New());
                    msg_copy->CopyFrom(sub_message);
                    list_values.emplace_back(std::move(msg_copy));
                    break;
                }
                case google::protobuf::FieldDescriptor::TYPE_GROUP: {
                    // Handle deprecated GROUP type as message
                    const google::protobuf::Message& sub_message =
                        reflection->GetRepeatedMessage(*message, fd, i);
                    auto msg_copy = std::unique_ptr<google::protobuf::Message>(
                        sub_message.New());
                    msg_copy->CopyFrom(sub_message);
                    list_values.emplace_back(std::move(msg_copy));
                    break;
                }
            }
        }
        return ProtobufVariant(list_values);
    } else {
        // Handle singular fields
        switch (fd->type()) {
            case google::protobuf::FieldDescriptor::TYPE_BOOL:
                return ProtobufVariant(reflection->GetBool(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_INT32:
            case google::protobuf::FieldDescriptor::TYPE_SINT32:
            case google::protobuf::FieldDescriptor::TYPE_SFIXED32:
                return ProtobufVariant(reflection->GetInt32(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_INT64:
            case google::protobuf::FieldDescriptor::TYPE_SINT64:
            case google::protobuf::FieldDescriptor::TYPE_SFIXED64:
                return ProtobufVariant(reflection->GetInt64(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_UINT32:
            case google::protobuf::FieldDescriptor::TYPE_FIXED32:
                return ProtobufVariant(reflection->GetUInt32(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_UINT64:
            case google::protobuf::FieldDescriptor::TYPE_FIXED64:
                return ProtobufVariant(reflection->GetUInt64(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_FLOAT:
                return ProtobufVariant(reflection->GetFloat(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_DOUBLE:
                return ProtobufVariant(reflection->GetDouble(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_STRING:
                return ProtobufVariant(reflection->GetString(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_BYTES: {
                std::string bytes_str = reflection->GetString(*message, fd);
                std::vector<uint8_t> bytes(bytes_str.begin(), bytes_str.end());
                return ProtobufVariant(bytes);
            }
            case google::protobuf::FieldDescriptor::TYPE_ENUM:
                return ProtobufVariant::createEnum(
                    reflection->GetEnumValue(*message, fd));
            case google::protobuf::FieldDescriptor::TYPE_MESSAGE: {
                const google::protobuf::Message& sub_message =
                    reflection->GetMessage(*message, fd);
                auto msg_copy = std::unique_ptr<google::protobuf::Message>(
                    sub_message.New());
                msg_copy->CopyFrom(sub_message);
                return ProtobufVariant(std::move(msg_copy));
            }
            case google::protobuf::FieldDescriptor::TYPE_GROUP:
                // Handle deprecated GROUP type as message
                {
                    const google::protobuf::Message& sub_message =
                        reflection->GetMessage(*message, fd);
                    auto msg_copy = std::unique_ptr<google::protobuf::Message>(
                        sub_message.New());
                    msg_copy->CopyFrom(sub_message);
                    return ProtobufVariant(std::move(msg_copy));
                }
            default:
                return ProtobufVariant(std::string(""));  // Default fallback
        }
    }
}

// Helper function to set field value in protobuf message
/// Whether `value` can be written into `fd` through reflection.
///
/// protobuf's reflection setters CHECK the field's type and *abort the process* on a
/// mismatch, so this has to be settled before the call. The JVM gets a reported failure for
/// free - setField raises ClassCastException - and its setTransformedField turns the
/// value-type case into a named rule error rather than that bare cast failure, deliberately
/// for "a broad untagged masking or redaction rule reaching one of these fields". So the
/// shortcut above stays ungated, as it is on the JVM, and the mismatch it can produce is
/// reported here instead.
///
/// A confluent.type.Decimal field is what made this visible: the walk hands such a field to
/// the rule whole rather than descending into value/scale, so any field executor that answers
/// with a scalar - a mask, a redaction, ENCRYPT - hands back bytes for a message-typed field.
///
/// `string` and `bytes` share CPPTYPE_STRING and both go through SetString, so either variant
/// is accepted for either: that is what the existing walk does, and narrowing it would break
/// an encryption rule on a string field.
/// Copies a message across descriptor pools.
///
/// A registry schema is parsed into its own `DescriptorPool`, so a field's message type and the
/// generated one a CEL rule produces share a full name and differ in address - and `CopyFrom`
/// CHECK-fails on that, **aborting the process**: "Tried to copy from a message with a different
/// type. to: confluent.type.Decimal, from: confluent.type.Decimal". The wire format is the only
/// thing the two agree on, which is the same round trip `decimalToAvro` already does.
void copyMessageAcrossPools(google::protobuf::Message& dest,
                            const google::protobuf::Message& src) {
    const auto* dest_desc = dest.GetDescriptor();
    const auto* src_desc = src.GetDescriptor();
    if (dest_desc == src_desc) {
        dest.CopyFrom(src);
        return;
    }
    if (dest_desc->full_name() != src_desc->full_name()) {
        throw std::runtime_error("cannot write " + std::string(src_desc->full_name()) +
                                 " to a field of type " +
                                 std::string(dest_desc->full_name()));
    }
    if (!dest.ParseFromString(src.SerializeAsString())) {
        throw std::runtime_error("cannot read " + std::string(src_desc->full_name()) +
                                 " returned by a CEL rule");
    }
}

bool acceptsVariant(const google::protobuf::FieldDescriptor* fd,
                    const ProtobufVariant& value) {
    using VT = ProtobufVariant::ValueType;
    if (value.type == VT::Map) {
        return fd->is_map();
    }
    if (value.type == VT::List) {
        // A map field answers is_repeated() too, and that is deliberate: this walk hands a
        // map field back as a *list of its synthetic entry messages*, which the list path
        // then adds one at a time. Excluding maps here breaks the ordinary map write-back
        // (ValidationRuleTest.ProtobufFieldTransformLeavesMapKeysAlone catches it). What the
        // list path needed was not a narrower guard but a per-element descriptor check,
        // which it now has - an item that is not the entry message is reported rather than
        // reaching CopyFrom's CHECK.
        return fd->is_repeated();
    }
    if (fd->is_repeated()) {
        return false;
    }
    switch (fd->cpp_type()) {
        case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
            return value.type == VT::Bool;
        case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
            return value.type == VT::I32;
        case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
            return value.type == VT::I64;
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
            return value.type == VT::U32;
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
            return value.type == VT::U64;
        case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
            return value.type == VT::F32;
        case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
            return value.type == VT::F64;
        case google::protobuf::FieldDescriptor::CPPTYPE_ENUM:
            return value.type == VT::EnumNumber;
        case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
            return value.type == VT::String || value.type == VT::Bytes;
        case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE: {
            // The *descriptor*, not just the kind. CopyFrom ABSL_CHECKs on a mismatch and
            // aborts, which is the failure this whole function exists to prevent - and it is
            // reachable, because the two CEL leaf messages are the message-typed fields a
            // field executor does fire on: a Decimal handed to a google.protobuf.Timestamp
            // field aborted the process, and so did a Timestamp handed to a Decimal field.
            if (value.type != VT::Message) {
                return false;
            }
            const auto& nested =
                std::get<std::unique_ptr<google::protobuf::Message>>(value.value);
            // By name, not by address: see copyMessageAcrossPools.
            return nested == nullptr ||
                   nested->GetDescriptor()->full_name() ==
                       fd->message_type()->full_name();
        }
        default:
            return false;
    }
}

void setMessageField(google::protobuf::Message* message,
                     const google::protobuf::FieldDescriptor* fd,
                     const ProtobufVariant& value) {
    const google::protobuf::Reflection* reflection = message->GetReflection();

    if (!acceptsVariant(fd, value)) {
        throw std::runtime_error(
            "a rule returned a value that field " + std::string(fd->full_name()) +
            " cannot hold; it is a " +
            (fd->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE
                 ? std::string(fd->message_type()->full_name())
                 : std::string(fd->type_name())));
    }

    switch (value.type) {
        case ProtobufVariant::ValueType::Bool: {
            const auto& v = std::get<bool>(value.value);
            reflection->SetBool(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::I32: {
            const auto& v = std::get<int32_t>(value.value);
            reflection->SetInt32(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::EnumNumber: {
            const auto& v = std::get<int32_t>(value.value);
            reflection->SetEnumValue(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::I64: {
            const auto& v = std::get<int64_t>(value.value);
            reflection->SetInt64(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::U32: {
            const auto& v = std::get<uint32_t>(value.value);
            reflection->SetUInt32(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::U64: {
            const auto& v = std::get<uint64_t>(value.value);
            reflection->SetUInt64(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::F32: {
            const auto& v = std::get<float>(value.value);
            reflection->SetFloat(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::F64: {
            const auto& v = std::get<double>(value.value);
            reflection->SetDouble(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::String: {
            const auto& v = std::get<std::string>(value.value);
            reflection->SetString(message, fd, v);
            break;
        }
        case ProtobufVariant::ValueType::Bytes: {
            const auto& v = std::get<std::vector<uint8_t>>(value.value);
            std::string bytes_str(v.begin(), v.end());
            reflection->SetString(message, fd, bytes_str);
            break;
        }
        case ProtobufVariant::ValueType::Message: {
            const auto& v =
                std::get<std::unique_ptr<google::protobuf::Message>>(
                    value.value);
            if (v) {
                google::protobuf::Message* mutable_msg =
                    reflection->MutableMessage(message, fd);
                copyMessageAcrossPools(*mutable_msg, *v);
            }
            break;
        }
        case ProtobufVariant::ValueType::List: {
            const auto& list =
                std::get<std::vector<ProtobufVariant>>(value.value);

            // Clear the repeated field first
            reflection->ClearField(message, fd);

            // Add each element to the repeated field
            for (const auto& item : list) {
                switch (fd->type()) {
                    case google::protobuf::FieldDescriptor::TYPE_BOOL:
                        if (item.type == ProtobufVariant::ValueType::Bool) {
                            reflection->AddBool(message, fd,
                                                std::get<bool>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_INT32:
                    case google::protobuf::FieldDescriptor::TYPE_SINT32:
                    case google::protobuf::FieldDescriptor::TYPE_SFIXED32:
                        if (item.type == ProtobufVariant::ValueType::I32) {
                            reflection->AddInt32(message, fd,
                                                 std::get<int32_t>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_INT64:
                    case google::protobuf::FieldDescriptor::TYPE_SINT64:
                    case google::protobuf::FieldDescriptor::TYPE_SFIXED64:
                        if (item.type == ProtobufVariant::ValueType::I64) {
                            reflection->AddInt64(message, fd,
                                                 std::get<int64_t>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_UINT32:
                    case google::protobuf::FieldDescriptor::TYPE_FIXED32:
                        if (item.type == ProtobufVariant::ValueType::U32) {
                            reflection->AddUInt32(
                                message, fd, std::get<uint32_t>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_UINT64:
                    case google::protobuf::FieldDescriptor::TYPE_FIXED64:
                        if (item.type == ProtobufVariant::ValueType::U64) {
                            reflection->AddUInt64(
                                message, fd, std::get<uint64_t>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_FLOAT:
                        if (item.type == ProtobufVariant::ValueType::F32) {
                            reflection->AddFloat(message, fd,
                                                 std::get<float>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_DOUBLE:
                        if (item.type == ProtobufVariant::ValueType::F64) {
                            reflection->AddDouble(message, fd,
                                                  std::get<double>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_STRING:
                        if (item.type == ProtobufVariant::ValueType::String) {
                            reflection->AddString(
                                message, fd, std::get<std::string>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_BYTES:
                        if (item.type == ProtobufVariant::ValueType::Bytes) {
                            const auto& bytes =
                                std::get<std::vector<uint8_t>>(item.value);
                            std::string bytes_str(bytes.begin(), bytes.end());
                            reflection->AddString(message, fd, bytes_str);
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_ENUM:
                        if (item.type ==
                            ProtobufVariant::ValueType::EnumNumber) {
                            reflection->AddEnumValue(
                                message, fd, std::get<int32_t>(item.value));
                        }
                        break;
                    case google::protobuf::FieldDescriptor::TYPE_MESSAGE:
                    case google::protobuf::FieldDescriptor::TYPE_GROUP:
                        if (item.type == ProtobufVariant::ValueType::Message) {
                            const auto& msg_ptr = std::get<
                                std::unique_ptr<google::protobuf::Message>>(
                                item.value);
                            if (msg_ptr) {
                                // Per element, for the reason given in acceptsVariant: the
                                // top-level guard sees the list, not its items.
                                if (msg_ptr->GetDescriptor()->full_name() !=
                                    fd->message_type()->full_name()) {
                                    throw std::runtime_error(
                                        "a rule returned " +
                                        std::string(msg_ptr->GetDescriptor()->full_name()) +
                                        " for an element of repeated field " +
                                        std::string(fd->full_name()) + ", which holds " +
                                        std::string(fd->message_type()->full_name()));
                                }
                                google::protobuf::Message* added_msg =
                                    reflection->AddMessage(message, fd);
                                copyMessageAcrossPools(*added_msg, *msg_ptr);
                            }
                        }
                        break;
                }
            }
            break;
        }
        case ProtobufVariant::ValueType::Map: {
            const auto& map =
                std::get<std::map<MapKey, ProtobufVariant>>(value.value);

            // Clear the map field first
            reflection->ClearField(message, fd);

            // Map fields in protobuf are implemented as repeated fields with a
            // synthetic message type that has 'key' and 'value' fields
            const google::protobuf::Descriptor* map_entry_descriptor =
                fd->message_type();
            const google::protobuf::FieldDescriptor* key_field =
                map_entry_descriptor->FindFieldByName("key");
            const google::protobuf::FieldDescriptor* value_field =
                map_entry_descriptor->FindFieldByName("value");

            if (!key_field || !value_field) {
                throw ProtobufError(
                    "Map field does not have proper key/value structure");
            }

            for (const auto& [map_key, map_value] : map) {
                // Add a new map entry message
                google::protobuf::Message* entry_msg =
                    reflection->AddMessage(message, fd);
                const google::protobuf::Reflection* entry_reflection =
                    entry_msg->GetReflection();

                // Set the key field
                std::visit(
                    [&](const auto& key_val) {
                        using KeyType = std::decay_t<decltype(key_val)>;
                        if constexpr (std::is_same_v<KeyType, std::string>) {
                            entry_reflection->SetString(entry_msg, key_field,
                                                        key_val);
                        } else if constexpr (std::is_same_v<KeyType, int32_t>) {
                            entry_reflection->SetInt32(entry_msg, key_field,
                                                       key_val);
                        } else if constexpr (std::is_same_v<KeyType, int64_t>) {
                            entry_reflection->SetInt64(entry_msg, key_field,
                                                       key_val);
                        } else if constexpr (std::is_same_v<KeyType,
                                                            uint32_t>) {
                            entry_reflection->SetUInt32(entry_msg, key_field,
                                                        key_val);
                        } else if constexpr (std::is_same_v<KeyType,
                                                            uint64_t>) {
                            entry_reflection->SetUInt64(entry_msg, key_field,
                                                        key_val);
                        } else if constexpr (std::is_same_v<KeyType, bool>) {
                            entry_reflection->SetBool(entry_msg, key_field,
                                                      key_val);
                        }
                    },
                    map_key);

                // Set the value field based on the ProtobufVariant type
                switch (map_value.type) {
                    case ProtobufVariant::ValueType::Bool:
                        entry_reflection->SetBool(
                            entry_msg, value_field,
                            std::get<bool>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::I32:
                        entry_reflection->SetInt32(
                            entry_msg, value_field,
                            std::get<int32_t>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::EnumNumber:
                        entry_reflection->SetEnumValue(
                            entry_msg, value_field,
                            std::get<int32_t>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::I64:
                        entry_reflection->SetInt64(
                            entry_msg, value_field,
                            std::get<int64_t>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::U32:
                        entry_reflection->SetUInt32(
                            entry_msg, value_field,
                            std::get<uint32_t>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::U64:
                        entry_reflection->SetUInt64(
                            entry_msg, value_field,
                            std::get<uint64_t>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::F32:
                        entry_reflection->SetFloat(
                            entry_msg, value_field,
                            std::get<float>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::F64:
                        entry_reflection->SetDouble(
                            entry_msg, value_field,
                            std::get<double>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::String:
                        entry_reflection->SetString(
                            entry_msg, value_field,
                            std::get<std::string>(map_value.value));
                        break;
                    case ProtobufVariant::ValueType::Bytes: {
                        const auto& bytes =
                            std::get<std::vector<uint8_t>>(map_value.value);
                        std::string bytes_str(bytes.begin(), bytes.end());
                        entry_reflection->SetString(entry_msg, value_field,
                                                    bytes_str);
                        break;
                    }
                    case ProtobufVariant::ValueType::Message: {
                        const auto& msg_ptr = std::get<
                            std::unique_ptr<google::protobuf::Message>>(
                            map_value.value);
                        if (msg_ptr) {
                            // Per value, for the reason given in acceptsVariant.
                            if (msg_ptr->GetDescriptor()->full_name() !=
                                value_field->message_type()->full_name()) {
                                throw std::runtime_error(
                                    "a rule returned " +
                                    std::string(
                                        msg_ptr->GetDescriptor()->full_name()) +
                                    " for a value of map field " +
                                    std::string(fd->full_name()) +
                                    ", which holds " +
                                    std::string(value_field->message_type()
                                                    ->full_name()));
                            }
                            google::protobuf::Message* mutable_value_msg =
                                entry_reflection->MutableMessage(entry_msg,
                                                                 value_field);
                            copyMessageAcrossPools(*mutable_value_msg, *msg_ptr);
                        }
                        break;
                    }
                    case ProtobufVariant::ValueType::List:
                    case ProtobufVariant::ValueType::Map:
                        // Nested lists and maps in map values would require
                        // recursive handling For now, this is not supported
                        throw ProtobufError(
                            "Nested lists and maps in map values are not "
                            "supported");
                        break;
                }
            }
            break;
        }
    }
}

namespace {

// confluent.Meta is installed on every options message as extension field 1088.
constexpr int kMetaExtensionNumber = 1088;

// Recovers a Meta that the descriptor's pool left unresolved, by parsing it out of the
// options' unknown fields.
std::optional<confluent::Meta> parseMetaFromUnknownFields(
    const google::protobuf::UnknownFieldSet& unknown) {
    for (int i = 0; i < unknown.field_count(); ++i) {
        const auto& field = unknown.field(i);
        if (field.number() != kMetaExtensionNumber ||
            field.type() !=
                google::protobuf::UnknownField::TYPE_LENGTH_DELIMITED) {
            continue;
        }
        confluent::Meta meta;
        if (meta.ParseFromString(field.length_delimited())) {
            return meta;
        }
    }
    return std::nullopt;
}

}  // namespace

std::optional<confluent::Meta> getMessageMeta(
    const google::protobuf::Descriptor* message_desc) {
    if (!message_desc) {
        return std::nullopt;
    }
    const google::protobuf::MessageOptions& options = message_desc->options();
    if (options.HasExtension(confluent::message_meta)) {
        return options.GetExtension(confluent::message_meta);
    }
    return parseMetaFromUnknownFields(options.unknown_fields());
}

std::optional<confluent::Meta> getFieldMeta(
    const google::protobuf::FieldDescriptor* field_desc) {
    if (!field_desc) {
        return std::nullopt;
    }
    const google::protobuf::FieldOptions& options = field_desc->options();
    if (options.HasExtension(confluent::field_meta)) {
        return options.GetExtension(confluent::field_meta);
    }
    return parseMetaFromUnknownFields(options.unknown_fields());
}

std::unordered_set<std::string> getInlineTags(
    const google::protobuf::FieldDescriptor* field_desc) {
    std::unordered_set<std::string> tag_set;

    auto meta = getFieldMeta(field_desc);
    if (meta.has_value()) {
        for (const auto& tag : meta->tags()) {
            tag_set.insert(tag);
        }
    }

    return tag_set;
}

std::string schemaToString(const google::protobuf::FileDescriptor* file_desc) {
    std::string serialized;
    google::protobuf::FileDescriptorProto proto;
    file_desc->CopyTo(&proto);
    if (!proto.SerializeToString(&serialized)) {
        throw ProtobufError("Failed to serialize FileDescriptor to string");
    }

    // Base64 encode the serialized data
    std::vector<uint8_t> bytes(serialized.begin(), serialized.end());
    return base64_encode(bytes);
}

const google::protobuf::FileDescriptor* stringToSchema(
    google::protobuf::DescriptorPool* pool, const std::string& name,
    const std::string& schema_string) {
    // Base64 decode
    std::vector<uint8_t> bytes = base64_decode(schema_string);

    decodeFileDescriptorProtoWithName(pool, name, bytes);

    const google::protobuf::FileDescriptor* file_desc =
        pool->FindFileByName(name);
    if (!file_desc) {
        throw ProtobufError("File descriptor not found after decoding: " +
                            name);
    }

    return file_desc;
}

void decodeFileDescriptorProtoWithName(google::protobuf::DescriptorPool* pool,
                                       const std::string& name,
                                       const std::vector<uint8_t>& data) {
    google::protobuf::FileDescriptorProto proto;
    if (!proto.ParseFromArray(data.data(), data.size())) {
        throw ProtobufError("Failed to parse FileDescriptorProto from data");
    }

    proto.set_name(name);

    const google::protobuf::FileDescriptor* file_desc = pool->BuildFile(proto);
    if (!file_desc) {
        throw ProtobufError("Failed to build FileDescriptor from proto");
    }
}

bool isBuiltin(const std::string& name) {
    return name.find("confluent/") == 0 || name.find("google/protobuf/") == 0 ||
           name.find("google/type/") == 0;
}

nlohmann::json messageToJson(const google::protobuf::Message& message) {
    std::string json_string;
    auto status =
        google::protobuf::util::MessageToJsonString(message, &json_string);
    if (!status.ok()) {
        throw ProtobufError("Failed to convert message to JSON: " +
                            status.ToString());
    }
    return nlohmann::json::parse(json_string);
}

void jsonToMessage(const nlohmann::json& json_value,
                   google::protobuf::Message* message) {
    std::string json_string = json_value.dump();
    google::protobuf::util::JsonParseOptions options;
    auto status = google::protobuf::util::JsonStringToMessage(json_string,
                                                              message, options);
    if (!status.ok()) {
        throw ProtobufError("Failed to parse JSON to message: " +
                            status.ToString());
    }
}

FieldType getFieldType(const google::protobuf::FieldDescriptor* field_desc) {
    // Check for map fields first (like the Rust version did)
    if (field_desc->is_map()) {
        return FieldType::Map;
    }

    switch (field_desc->type()) {
        case google::protobuf::FieldDescriptor::TYPE_STRING:
            return FieldType::String;
        case google::protobuf::FieldDescriptor::TYPE_BYTES:
            return FieldType::Bytes;
        case google::protobuf::FieldDescriptor::TYPE_INT32:
        case google::protobuf::FieldDescriptor::TYPE_SINT32:
        case google::protobuf::FieldDescriptor::TYPE_UINT32:
        case google::protobuf::FieldDescriptor::TYPE_FIXED32:
        case google::protobuf::FieldDescriptor::TYPE_SFIXED32:
            return FieldType::Int;
        case google::protobuf::FieldDescriptor::TYPE_INT64:
        case google::protobuf::FieldDescriptor::TYPE_SINT64:
        case google::protobuf::FieldDescriptor::TYPE_UINT64:
        case google::protobuf::FieldDescriptor::TYPE_FIXED64:
        case google::protobuf::FieldDescriptor::TYPE_SFIXED64:
            return FieldType::Long;
        case google::protobuf::FieldDescriptor::TYPE_FLOAT:
            return FieldType::Float;
        case google::protobuf::FieldDescriptor::TYPE_DOUBLE:
            return FieldType::Double;
        case google::protobuf::FieldDescriptor::TYPE_BOOL:
            return FieldType::Boolean;
        case google::protobuf::FieldDescriptor::TYPE_ENUM:
            return FieldType::Enum;
        case google::protobuf::FieldDescriptor::TYPE_MESSAGE:
            // Report the same primitive type the Avro counterpart does, so that CEL_FIELD
            // applies to the field and a rule written against one format ports to the other.
            if (isCelLeafMessage(field_desc->message_type())) {
                return field_desc->message_type()->full_name() == kCelDecimalTypeName
                           ? FieldType::Bytes
                           : FieldType::Long;
            }
            return FieldType::Record;
        default:
            return FieldType::String;  // Default fallback
    }
}

const google::protobuf::Descriptor* getMessageDescriptorByIndex(
    const google::protobuf::DescriptorPool* pool,
    const google::protobuf::FileDescriptor* file_desc,
    const std::vector<int32_t>& msg_index) {
    if (msg_index.empty() || msg_index[0] < 0 ||
        msg_index[0] >= file_desc->message_type_count()) {
        return nullptr;
    }

    const google::protobuf::Descriptor* descriptor =
        file_desc->message_type(msg_index[0]);

    // Navigate nested types if there are more indexes
    for (size_t i = 1; i < msg_index.size() && descriptor; ++i) {
        if (msg_index[i] >= 0 && msg_index[i] < descriptor->nested_type_count()) {
            descriptor = descriptor->nested_type(msg_index[i]);
        } else {
            return nullptr;
        }
    }

    return descriptor;
}

std::vector<int32_t> createMessageIndexArray(
    const google::protobuf::Descriptor* descriptor) {
    // The message's position among its siblings, then each containing message's, reversed:
    // the path from the file's top-level messages down to it.
    std::vector<int32_t> indexes;
    for (const auto *d = descriptor; d != nullptr; d = d->containing_type()) {
        indexes.push_back(d->index());
    }
    std::reverse(indexes.begin(), indexes.end());
    return indexes;
}

// extractFieldValue implementation moved to value_transform namespace above

}  // namespace schemaregistry::serdes::protobuf::utils
