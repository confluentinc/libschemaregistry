#include "schemaregistry/serdes/avro/AvroUtils.h"

#include <algorithm>
#include <avro/Exception.hh>
#include <avro/Stream.hh>
#include <iostream>
#include <sstream>

#include "schemaregistry/serdes/RuleRegistry.h"
#include "schemaregistry/serdes/Serde.h"
#include "schemaregistry/serdes/avro/AvroTypes.h"

namespace schemaregistry::serdes::avro {

namespace utils {

/// A named type used a second time parses as a symbolic link rather than the node itself, and a
/// `ValidSchema` cannot be built from one - it throws "Symbolic name X is unknown", so every rule
/// over a schema that reuses a named type failed. `GenericDatum` follows the link when it is
/// constructed, which is the only route to the node it points at that does not pull in
/// `NodeImpl.hh` (whose `Exception` template leaves the build with an undefined `fmt::vformat`).
/// Only a named type can be symbolic, and all three named kinds keep their schema.
::avro::NodePtr resolveNode(const ::avro::NodePtr &node) {
    if (node->type() != ::avro::AVRO_SYMBOLIC) {
        return node;
    }
    ::avro::GenericDatum probe(node);
    switch (probe.type()) {
        case ::avro::AVRO_RECORD:
            return probe.value<::avro::GenericRecord>().schema();
        case ::avro::AVRO_ENUM:
            return probe.value<::avro::GenericEnum>().schema();
        case ::avro::AVRO_FIXED:
            return probe.value<::avro::GenericFixed>().schema();
        default:
            return node;
    }
}

/// The walk carries nodes, not `ValidSchema`s.
///
/// Building one for a sub-node validates that subtree on its own, and a symbolic link to a name
/// declared *elsewhere* in the schema is unknown there - so `["null", "Inner"]`, an array or a
/// map of a reused named type threw "Symbolic name Inner is unknown" before any rule ran, and an
/// identity transform failed with it. Resolving the node does not help: the link is a descendant
/// of the node being validated, not the node itself. Nothing in the walk needs a `ValidSchema`.
::avro::GenericDatum transformNode(RuleContext &ctx, const ::avro::NodePtr &node,
                                   const ::avro::GenericDatum &datum);

::avro::GenericDatum transformFieldWithNode(RuleContext &ctx,
                                            const ::avro::NodePtr &record_node,
                                            const ::avro::GenericDatum &record_datum,
                                            const std::string &field_name,
                                            const ::avro::GenericDatum &field_datum,
                                            const ::avro::NodePtr &field_node);

/// resolveUnion against a node, so the branch comes back as one too.
std::pair<size_t, ::avro::NodePtr> resolveUnionNode(const ::avro::NodePtr &root,
                                                    const ::avro::GenericDatum &datum);

FieldType nodeToFieldType(const ::avro::NodePtr &node);

// Hands one value to the field transform, when the rule's tags overlap the field's.
::avro::GenericDatum transformLeaf(RuleContext &ctx, const ::avro::NodePtr &schema_root,
                                   const ::avro::GenericDatum &datum) {
    // Field-level transformation logic
    auto field_ctx = ctx.currentField();
    if (field_ctx.has_value()) {
        // The field was entered with the type its schema declares,
        // which for a union field is only Combined. Narrow it to the
        // type of the branch the value holds, so that a rule on, say, a
        // ["null","string"] field sees a string.
        ctx.setCurrentFieldType(nodeToFieldType(schema_root));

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
            const auto &field_tags = field_ctx->getTags();
            for (const auto &field_tag : field_tags) {
                if (rule_tags_set.find(field_tag) !=
                    rule_tags_set.end()) {
                    should_apply = true;
                    break;
                }
            }
        }

        if (should_apply) {
            auto message_value = makeAvroValue(datum);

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
                    throw AvroError("executor " + field_executor_type +
                                    " is not a field rule executor");
                }

                auto new_value =
                    field_executor->transformField(ctx, *message_value);
                if (new_value &&
                    new_value->getFormat() == SerdeFormat::Avro) {
                    return asAvro(*new_value);
                }
            }
        }
    }

    return datum;
}

// Whether the node is a confluent.type.Variant record in a field the rule names by tag. A
// rule with no tags still walks into it, as before.
bool isTaggedVariant(RuleContext &ctx, const ::avro::NodePtr &node) {
    if (node->type() != ::avro::AVRO_RECORD ||
        node->name().fullname() != "confluent.type.Variant") {
        return false;
    }
    auto field_ctx = ctx.currentField();
    auto rule_tags = ctx.getRule().getTags();
    if (!field_ctx.has_value() || !rule_tags.has_value()) {
        return false;
    }
    const auto &field_tags = field_ctx->getTags();
    return std::any_of(rule_tags->begin(), rule_tags->end(), [&](const std::string &tag) {
        return field_tags.find(tag) != field_tags.end();
    });
}

::avro::GenericDatum transformFields(RuleContext &ctx,
                                     const ::avro::ValidSchema &schema,
                                     const ::avro::GenericDatum &datum) {
    return transformNode(ctx, schema.root(), datum);
}

::avro::GenericDatum transformNode(RuleContext &ctx, const ::avro::NodePtr &node,
                                   const ::avro::GenericDatum &datum) {
    const ::avro::NodePtr schema_root = resolveNode(node);
    switch (schema_root->type()) {
        case ::avro::AVRO_RECORD: {
            // A tagged variant is one value to the field transform, metadata and value
            // together; CEL_FIELD skips it as a record.
            if (isTaggedVariant(ctx, schema_root)) {
                return transformLeaf(ctx, schema_root, datum);
            }
            auto record = datum.value<::avro::GenericRecord>();
            ::avro::GenericRecord result(schema_root);

            for (size_t i = 0; i < record.fieldCount(); ++i) {
                auto field_datum = record.fieldAt(i);
                auto field_schema_node = resolveNode(schema_root->leafAt(i));
                const std::string &field_name = schema_root->nameAt(i);

                auto transformed_field = transformFieldWithNode(
                    ctx, schema_root, datum, field_name, field_datum, field_schema_node);
                result.setFieldAt(i, transformed_field);
            }

            // Create a new GenericDatum with the schema and set the record
            // value
            ::avro::GenericDatum result_datum(schema_root);
            result_datum.value<::avro::GenericRecord>() = result;
            return result_datum;
        }

        case ::avro::AVRO_ARRAY: {
            auto array = datum.value<::avro::GenericArray>();
            ::avro::GenericDatum result_datum(schema_root);
            auto &result = result_datum.value<::avro::GenericArray>();
            auto item_schema_node = resolveNode(schema_root->leafAt(0));
            // An element's slot is its own schema, not the array's.
            ctx.setCurrentFieldDescriptor(item_schema_node);

            for (size_t i = 0; i < array.value().size(); ++i) {
                auto transformed =
                    transformNode(ctx, item_schema_node, array.value()[i]);
                result.value().push_back(transformed);
            }

            return result_datum;
        }

        case ::avro::AVRO_MAP: {
            auto map = datum.value<::avro::GenericMap>();
            ::avro::GenericDatum result_datum(schema_root);
            auto &result = result_datum.value<::avro::GenericMap>();
            // avro-cpp keeps a map's implicit string key at leaf 0 and the value type at
            // leaf 1, unlike an array, whose single leaf is the element. Reading leaf 0 here
            // handed every map value the *key's* string schema, so the walk stopped at a value
            // that was a record, array or map and never reached what was tagged inside it.
            auto value_schema_node = resolveNode(schema_root->leafAt(1));
            // A value's slot is its own schema, not the map's.
            ctx.setCurrentFieldDescriptor(value_schema_node);
            for (const auto &[key, value] : map.value()) {
                auto transformed = transformNode(ctx, value_schema_node, value);
                result.value().emplace_back(key, transformed);
            }
            return result_datum;
        }

        case ::avro::AVRO_UNION: {
            auto [branch_idx, branch_node] = resolveUnionNode(schema_root, datum);
            (void)branch_idx;

            // GenericDatum resolves a union on the way in: type() reports the
            // branch's type and value<T>() reaches the branch's value, so the
            // branch datum to walk is the datum itself. Asking a union datum for
            // its GenericUnion instead casts the *branch's* value to
            // GenericUnion, which any_cast rejects, leaving a null to
            // dereference.
            auto transformed = transformNode(ctx, branch_node, datum);

            if (transformed.isUnion()) {
                // The leaf resolved the branch itself, against the field's schema.
                return transformed;
            }

            // Which branch the result belongs to follows from the value, not from the one it
            // arrived on: a rule that fills or clears a null branch moves it. The reference
            // resolves every branch from the datum the same way.
            auto [result_branch, result_node] = resolveUnionNode(schema_root, transformed);
            (void)result_node;

            // The union has to be rebuilt through GenericUnion rather than
            // through the datum, for the same reason: a GenericDatum holding a
            // union will not hand its GenericUnion back. This constructor
            // assigns into the value directly, without that resolution step.
            ::avro::GenericUnion result(schema_root);
            result.selectBranch(result_branch);
            result.datum() = transformed;
            return ::avro::GenericDatum(schema_root, result);
        }

        default:
            return transformLeaf(ctx, schema_root, datum);
    }
}

// Transform individual field with context handling
::avro::GenericDatum transformFieldWithContext(
    RuleContext &ctx, const ::avro::ValidSchema &record_schema,
    const ::avro::GenericDatum &record_datum, const std::string &field_name,
    const ::avro::GenericDatum &field_datum,
    const ::avro::ValidSchema &field_schema) {
    return transformFieldWithNode(ctx, record_schema.root(), record_datum, field_name,
                                  field_datum, field_schema.root());
}

::avro::GenericDatum transformFieldWithNode(RuleContext &ctx,
                                            const ::avro::NodePtr &record_node,
                                            const ::avro::GenericDatum &record_datum,
                                            const std::string &field_name,
                                            const ::avro::GenericDatum &field_datum,
                                            const ::avro::NodePtr &field_node) {
    // Get field type from schema
    FieldType field_type = nodeToFieldType(field_node);

    // Create full field name
    std::string schema_name = record_node->type() == ::avro::AVRO_RECORD
                                  ? record_node->name().fullname()
                                  : "unknown";
    std::string full_name = schema_name + "." + field_name;

    // `message` is the *containing record*, as the reference binds it - the field itself is
    // already bound as `value`. Passing the field datum here made `message` a second name for
    // `value`, so `message.<other>` could not be reached at all.
    auto message_value = makeAvroValue(record_datum);

    // Enter field context
    // The field's declared schema, which the CEL_FIELD write-back resolves a union branch
    // against. A null branch's datum carries no type, so the datum alone cannot say what the
    // field can hold.
    ctx.enterField(*message_value, full_name, field_name, field_type, {}, field_node);

    try {
        // Transform the field value (synchronous call)
        ::avro::GenericDatum new_value = transformNode(ctx, field_node, field_datum);

        // Check for condition rules
        auto rule_kind = ctx.getRule().getKind();
        if (rule_kind.has_value() && rule_kind.value() == Kind::Condition) {
            if (new_value.type() == ::avro::AVRO_BOOL) {
                bool condition_result = new_value.value<bool>();
                if (!condition_result) {
                    throw AvroError("Rule condition failed for field: " +
                                    field_name);
                }
            }
        }

        ctx.exitField();
        return new_value;

    } catch (const std::exception &e) {
        ctx.exitField();
        throw;
    }
}

FieldType avroSchemaToFieldType(const ::avro::ValidSchema &schema) {
    return nodeToFieldType(schema.root());
}

FieldType nodeToFieldType(const ::avro::NodePtr &node) {
    switch (resolveNode(node)->type()) {
        case ::avro::AVRO_NULL:
            return FieldType::Null;
        case ::avro::AVRO_BOOL:
            return FieldType::Boolean;
        case ::avro::AVRO_INT:
            return FieldType::Int;
        case ::avro::AVRO_LONG:
            return FieldType::Long;
        case ::avro::AVRO_FLOAT:
            return FieldType::Float;
        case ::avro::AVRO_DOUBLE:
            return FieldType::Double;
        case ::avro::AVRO_BYTES:
            return FieldType::Bytes;
        case ::avro::AVRO_STRING:
            return FieldType::String;
        case ::avro::AVRO_RECORD:
            return FieldType::Record;
        case ::avro::AVRO_ENUM:
            return FieldType::Enum;
        case ::avro::AVRO_ARRAY:
            return FieldType::Array;
        case ::avro::AVRO_MAP:
            return FieldType::Map;
        case ::avro::AVRO_UNION:
            return FieldType::Combined;
        case ::avro::AVRO_FIXED:
            return FieldType::Fixed;
        case ::avro::AVRO_SYMBOLIC:
            return FieldType::Record;  // Assume symbolic references are records
        default:
            return FieldType::String;  // Default fallback
    }
}

nlohmann::json avroToJson(const ::avro::GenericDatum &datum) {
    switch (datum.type()) {
        case ::avro::AVRO_NULL:
            return nlohmann::json(nullptr);

        case ::avro::AVRO_BOOL:
            return nlohmann::json(datum.value<bool>());

        case ::avro::AVRO_INT:
            return nlohmann::json(datum.value<int32_t>());

        case ::avro::AVRO_LONG:
            return nlohmann::json(datum.value<int64_t>());

        case ::avro::AVRO_FLOAT:
            return nlohmann::json(datum.value<float>());

        case ::avro::AVRO_DOUBLE:
            return nlohmann::json(datum.value<double>());

        case ::avro::AVRO_STRING:
            return nlohmann::json(datum.value<std::string>());

        case ::avro::AVRO_BYTES: {
            const auto &bytes = datum.value<std::vector<uint8_t>>();
            nlohmann::json array = nlohmann::json::array();
            for (uint8_t byte : bytes) {
                array.push_back(static_cast<unsigned int>(byte));
            }
            return array;
        }

        case ::avro::AVRO_FIXED: {
            const auto &fixed = datum.value<::avro::GenericFixed>();
            nlohmann::json array = nlohmann::json::array();
            for (size_t i = 0; i < fixed.value().size(); ++i) {
                array.push_back(static_cast<unsigned int>(fixed.value()[i]));
            }
            return array;
        }

        case ::avro::AVRO_ENUM: {
            const auto &enum_val = datum.value<::avro::GenericEnum>();
            return nlohmann::json(enum_val.symbol());
        }

        case ::avro::AVRO_ARRAY: {
            const auto &array = datum.value<::avro::GenericArray>();
            nlohmann::json json_array = nlohmann::json::array();
            for (size_t i = 0; i < array.value().size(); ++i) {
                json_array.push_back(avroToJson(array.value()[i]));
            }
            return json_array;
        }

        case ::avro::AVRO_MAP: {
            const auto &map = datum.value<::avro::GenericMap>();
            nlohmann::json json_obj = nlohmann::json::object();
            for (const auto &pair : map.value()) {
                json_obj[pair.first] = avroToJson(pair.second);
            }
            return json_obj;
        }

        case ::avro::AVRO_RECORD: {
            const auto &record = datum.value<::avro::GenericRecord>();
            nlohmann::json json_obj = nlohmann::json::object();
            for (size_t i = 0; i < record.fieldCount(); ++i) {
                json_obj[record.schema()->nameAt(i)] =
                    avroToJson(record.fieldAt(i));
            }
            return json_obj;
        }

        // No AVRO_UNION arm: type() reports the type of the branch a union
        // holds, never AVRO_UNION, so a union datum is already handled by the
        // arm for the branch it holds.

        default:
            throw AvroError("Unsupported Avro type for JSON conversion");
    }
}

::avro::GenericDatum jsonToAvro(const nlohmann::json &json_value,
                                const ::avro::ValidSchema &schema) {
    switch (schema.root()->type()) {
        case ::avro::AVRO_NULL:
            return ::avro::GenericDatum();

        case ::avro::AVRO_BOOL:
            if (!json_value.is_boolean()) {
                throw AvroError("Expected boolean value");
            }
            return ::avro::GenericDatum(json_value.get<bool>());

        case ::avro::AVRO_INT:
            if (!json_value.is_number_integer()) {
                throw AvroError("Expected integer value");
            }
            return ::avro::GenericDatum(json_value.get<int32_t>());

        case ::avro::AVRO_LONG:
            if (!json_value.is_number()) {
                throw AvroError("Expected number value for long");
            }
            return ::avro::GenericDatum(json_value.get<int64_t>());

        case ::avro::AVRO_FLOAT:
            if (!json_value.is_number()) {
                throw AvroError("Expected number value for float");
            }
            return ::avro::GenericDatum(json_value.get<float>());

        case ::avro::AVRO_DOUBLE:
            if (!json_value.is_number()) {
                throw AvroError("Expected number value for double");
            }
            return ::avro::GenericDatum(json_value.get<double>());

        case ::avro::AVRO_STRING:
            if (!json_value.is_string()) {
                throw AvroError("Expected string value");
            }
            return ::avro::GenericDatum(json_value.get<std::string>());

        case ::avro::AVRO_BYTES: {
            if (!json_value.is_array()) {
                throw AvroError("Expected array for bytes");
            }
            std::vector<uint8_t> bytes;
            for (const auto &elem : json_value) {
                if (!elem.is_number_unsigned()) {
                    throw AvroError(
                        "Expected unsigned integers in bytes array");
                }
                bytes.push_back(elem.get<uint8_t>());
            }
            return ::avro::GenericDatum(bytes);
        }

        case ::avro::AVRO_ENUM: {
            if (!json_value.is_string()) {
                throw AvroError("Expected string value for enum");
            }
            ::avro::GenericDatum datum(schema);
            auto &enum_val = datum.value<::avro::GenericEnum>();
            enum_val.set(json_value.get<std::string>());
            return datum;
        }

        case ::avro::AVRO_ARRAY: {
            if (!json_value.is_array()) {
                throw AvroError("Expected array value");
            }
            ::avro::GenericDatum datum(schema);
            auto &array = datum.value<::avro::GenericArray>();
            auto item_schema = schema.root()->leafAt(0);
            ::avro::ValidSchema item_valid_schema(item_schema);

            for (const auto &item : json_value) {
                array.value().push_back(jsonToAvro(item, item_valid_schema));
            }
            return datum;
        }

        case ::avro::AVRO_MAP: {
            if (!json_value.is_object()) {
                throw AvroError("Expected object value for map");
            }
            ::avro::GenericDatum datum(schema);
            auto &map = datum.value<::avro::GenericMap>();
            // Leaf 1, not 0: leaf 0 is the map's implicit string key. See the walk above.
            auto value_schema = schema.root()->leafAt(1);
            ::avro::ValidSchema value_valid_schema(value_schema);

            for (const auto &[key, value] : json_value.items()) {
                map.value().push_back(
                    {key, jsonToAvro(value, value_valid_schema)});
            }
            return datum;
        }

        case ::avro::AVRO_RECORD: {
            if (!json_value.is_object()) {
                throw AvroError("Expected object value for record");
            }
            ::avro::GenericDatum datum(schema);
            auto &record = datum.value<::avro::GenericRecord>();

            for (size_t i = 0; i < schema.root()->leaves(); ++i) {
                const std::string &field_name = schema.root()->nameAt(i);
                auto field_it = json_value.find(field_name);
                if (field_it != json_value.end()) {
                    auto field_schema = schema.root()->leafAt(i);
                    ::avro::ValidSchema field_valid_schema(field_schema);
                    record.setFieldAt(
                        i, jsonToAvro(*field_it, field_valid_schema));
                }
            }
            return datum;
        }

        default:
            throw AvroError(
                "Unsupported schema type for JSON to Avro conversion");
    }
}

namespace {

// The fullname of a record, enum or fixed datum. This is what tells such a
// datum apart from another union branch of the same Avro type; the remaining
// types are unnamed, and their type alone identifies the branch.
std::optional<std::string> datumTypeName(const ::avro::GenericDatum &datum) {
    switch (datum.type()) {
        case ::avro::AVRO_RECORD:
            return datum.value<::avro::GenericRecord>()
                .schema()
                ->name()
                .fullname();
        case ::avro::AVRO_ENUM:
            return datum.value<::avro::GenericEnum>()
                .schema()
                ->name()
                .fullname();
        case ::avro::AVRO_FIXED:
            return datum.value<::avro::GenericFixed>()
                .schema()
                ->name()
                .fullname();
        default:
            return std::nullopt;
    }
}

}  // namespace

std::pair<size_t, ::avro::ValidSchema> resolveUnion(
    const ::avro::ValidSchema &union_schema,
    const ::avro::GenericDatum &datum) {
    auto [branch, node] = resolveUnionNode(union_schema.root(), datum);
    return {branch, ::avro::ValidSchema(node)};
}

std::pair<size_t, ::avro::NodePtr> resolveUnionNode(
    const ::avro::NodePtr &root, const ::avro::GenericDatum &datum) {
    if (root->type() != ::avro::AVRO_UNION) {
        throw AvroError("Schema is not a union type");
    }

    // A datum that carries a union records the branch it holds, and that is the
    // only reliable answer. GenericDatum::type() reports the type of the branch
    // rather than AVRO_UNION, and a type does not identify a branch: a union of
    // two records is told apart by name alone, so matching on type would return
    // the first record in the union whichever one the datum holds.
    if (datum.isUnion() && datum.unionBranch() < root->leaves()) {
        size_t branch = datum.unionBranch();
        return {branch, resolveNode(root->leafAt(branch))};
    }

    // A datum handed in without its union wrapper has to be matched on what it
    // does carry: its type, and its name where it has one.
    auto datum_name = datumTypeName(datum);
    for (size_t i = 0; i < root->leaves(); ++i) {
        const ::avro::NodePtr branch_schema = resolveNode(root->leafAt(i));
        if (branch_schema->type() != datum.type()) {
            continue;
        }
        if (datum_name.has_value() && branch_schema->hasName() &&
            branch_schema->name().fullname() != *datum_name) {
            continue;
        }
        return {i, branch_schema};
    }

    throw AvroError("No matching union branch found for datum type");
}

std::optional<std::string> getSchemaName(const ::avro::ValidSchema &schema) {
    if (schema.root()->type() == ::avro::AVRO_RECORD) {
        return schema.root()->name().fullname();
    }
    return std::nullopt;
}

std::vector<uint8_t> serializeAvroData(
    const ::avro::GenericDatum &datum, const ::avro::ValidSchema &writer_schema,
    const std::vector<::avro::ValidSchema> &named_schemas) {
    try {
        // If the writer schema is AVRO_BYTES, just return the raw bytes
        // directly
        if (writer_schema.root()->type() == ::avro::AVRO_BYTES) {
            return datum.value<std::vector<uint8_t>>();
        }

        auto output_stream = ::avro::memoryOutputStream();
        auto encoder = ::avro::binaryEncoder();
        encoder->init(*output_stream);

        ::avro::encode(*encoder, datum);
        encoder->flush();

        // Get the data from the output stream
        auto input_stream = ::avro::memoryInputStream(*output_stream);
        const uint8_t *data = nullptr;
        size_t size = 0;
        if (input_stream->next(&data, &size)) {
            return std::vector<uint8_t>(data, data + size);
        }
        return {};
    } catch (const ::avro::Exception &e) {
        throw AvroError(e);
    }
}

::avro::GenericDatum deserializeAvroData(
    const std::vector<uint8_t> &data, const ::avro::ValidSchema &writer_schema,
    const ::avro::ValidSchema *reader_schema,
    const std::vector<::avro::ValidSchema> &named_schemas) {
    try {
        // If the writer schema is AVRO_BYTES, just return the raw bytes
        // directly
        if (writer_schema.root()->type() == ::avro::AVRO_BYTES) {
            ::avro::GenericDatum datum(writer_schema);
            datum.value<std::vector<uint8_t>>() = data;
            return datum;
        }

        auto input_stream = ::avro::memoryInputStream(data.data(), data.size());
        auto decoder = ::avro::binaryDecoder();
        decoder->init(*input_stream);

        ::avro::GenericDatum datum(reader_schema ? *reader_schema
                                                 : writer_schema);
        ::avro::decode(*decoder, datum);

        return datum;
    } catch (const ::avro::Exception &e) {
        throw AvroError(e);
    }
}

std::pair<::avro::ValidSchema, std::vector<::avro::ValidSchema>>
parseSchemaWithNamed(const std::string &schema_str,
                     const std::vector<std::string> &named_schemas) {
    // Currently Avro does not support references to named schema
    // The code below is a placeholder for future implementation
    try {
        // Parse named schemas first
        std::vector<::avro::ValidSchema> parsed_named;
        for (const auto &named_schema_str : named_schemas) {
            ::avro::ValidSchema named_schema =
                compileJsonSchema(named_schema_str);
            parsed_named.push_back(named_schema);
        }

        // Parse main schema
        ::avro::ValidSchema main_schema = compileJsonSchema(schema_str);

        return {main_schema, parsed_named};
    } catch (const ::avro::Exception &e) {
        throw AvroError(e);
    }
}

std::string impliedNamespace(const std::string &name) {
    size_t last_dot = name.find_last_of('.');
    if (last_dot != std::string::npos && last_dot > 0) {
        return name.substr(0, last_dot);
    }
    return "";
}

std::unordered_map<std::string, std::unordered_set<std::string>> getInlineTags(
    const nlohmann::json &schema) {
    std::unordered_map<std::string, std::unordered_set<std::string>>
        inline_tags;
    getInlineTagsRecursively("", "", schema, inline_tags);
    return inline_tags;
}

void getInlineTagsRecursively(
    const std::string &ns, const std::string &name,
    const nlohmann::json &schema,
    std::unordered_map<std::string, std::unordered_set<std::string>> &tags) {
    if (schema.is_null()) {
        return;
    }

    if (schema.is_array()) {
        for (const auto &subschema : schema) {
            getInlineTagsRecursively(ns, name, subschema, tags);
        }
    } else if (!schema.is_object()) {
        // string schemas; this could be either a named schema or a primitive
        // type
        return;
    } else {
        auto schema_type_it = schema.find("type");
        if (schema_type_it == schema.end()) {
            return;
        }

        std::string schema_type = schema_type_it->is_string()
                                      ? schema_type_it->get<std::string>()
                                      : "";

        if (schema_type == "array") {
            auto items_it = schema.find("items");
            if (items_it != schema.end()) {
                getInlineTagsRecursively(ns, name, *items_it, tags);
            }
        } else if (schema_type == "map") {
            auto values_it = schema.find("values");
            if (values_it != schema.end()) {
                getInlineTagsRecursively(ns, name, *values_it, tags);
            }
        } else if (schema_type == "record") {
            std::string record_ns;
            std::string record_name;

            auto name_it = schema.find("name");
            if (name_it != schema.end() && name_it->is_string()) {
                record_name = name_it->get<std::string>();
            }

            if (record_name.find('.') != std::string::npos) {
                // A name containing a dot is already a fullname; Avro ignores
                // any namespace attribute for it.
                record_ns = impliedNamespace(record_name);
            } else {
                auto ns_it = schema.find("namespace");
                if (ns_it != schema.end() && ns_it->is_string()) {
                    record_ns = ns_it->get<std::string>();
                } else {
                    record_ns = impliedNamespace(name);
                    if (record_ns.empty()) {
                        record_ns = ns;
                    }
                }
                // The namespace is a prefix to prepend, not a prefix to test
                // for: a record named "foobar" in namespace "foo" is
                // "foo.foobar", not "foobar".
                if (!record_ns.empty() && !record_name.empty()) {
                    record_name = record_ns + "." + record_name;
                }
            }

            auto fields_it = schema.find("fields");
            if (fields_it != schema.end() && fields_it->is_array()) {
                for (const auto &field : *fields_it) {
                    if (!field.is_object()) continue;

                    auto field_tags_it = field.find("confluent:tags");
                    auto field_name_it = field.find("name");
                    auto field_type_it = field.find("type");

                    if (field_tags_it != field.end() &&
                        field_name_it != field.end() &&
                        field_tags_it->is_array() &&
                        field_name_it->is_string()) {
                        std::string field_name =
                            field_name_it->get<std::string>();
                        std::string full_field_name =
                            record_name + "." + field_name;

                        for (const auto &tag : *field_tags_it) {
                            if (tag.is_string()) {
                                tags[full_field_name].insert(
                                    tag.get<std::string>());
                            }
                        }
                    }

                    if (field_type_it != field.end()) {
                        getInlineTagsRecursively(record_ns, record_name,
                                                 *field_type_it, tags);
                    }
                }
            }
        }
    }
}

/**
 * Recursively remove "confluent:tags" properties from a JSON schema
 * @param schema JSON schema object to clean
 */
void removeConfluentTags(nlohmann::json &schema) {
    if (schema.is_object()) {
        // Remove the confluent-specific attributes if they exist; the Avro
        // parser rejects schemas carrying them.
        auto tags_it = schema.find("confluent:tags");
        if (tags_it != schema.end()) {
            schema.erase(tags_it);
        }
        auto rules_it = schema.find(VALIDATION_RULES_PROP);
        if (rules_it != schema.end()) {
            schema.erase(rules_it);
        }

        // Recursively process all values in the object
        for (auto &[key, value] : schema.items()) {
            removeConfluentTags(value);
        }
    } else if (schema.is_array()) {
        // Recursively process all elements in the array
        for (auto &element : schema) {
            removeConfluentTags(element);
        }
    }
}

::avro::ValidSchema compileJsonSchema(const std::string &schema_str) {
    try {
        // Parse the schema string as JSON
        nlohmann::json schema_json = nlohmann::json::parse(schema_str);

        // Remove confluent:tags properties recursively
        removeConfluentTags(schema_json);

        // Convert back to string
        std::string cleaned_schema_str = schema_json.dump();

        // Create istringstream and compile the schema
        std::istringstream schema_stream(cleaned_schema_str);
        ::avro::ValidSchema avro_schema;
        ::avro::compileJsonSchema(schema_stream, avro_schema);

        return avro_schema;
    } catch (const nlohmann::json::parse_error &e) {
        throw AvroError("Failed to parse schema JSON: " +
                        std::string(e.what()));
    } catch (const ::avro::Exception &e) {
        throw AvroError("Failed to compile Avro schema: " +
                        std::string(e.what()));
    }
}

}  // namespace utils

}  // namespace schemaregistry::serdes::avro