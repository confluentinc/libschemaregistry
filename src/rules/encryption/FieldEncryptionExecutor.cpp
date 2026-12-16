#include "schemaregistry/rules/encryption/FieldEncryptionExecutor.h"

#include "schemaregistry/serdes/RuleRegistry.h"

#ifdef SCHEMAREGISTRY_USE_AVRO
#include "schemaregistry/serdes/avro/AvroTypes.h"
#endif
#ifdef SCHEMAREGISTRY_USE_PROTOBUF
#include "schemaregistry/serdes/protobuf/ProtobufTypes.h"
#endif

namespace schemaregistry::rules::encryption {

using namespace schemaregistry::serdes;

namespace {

constexpr const char *kVariantTypeName = "confluent.type.Variant";

std::vector<uint8_t> transformVariantBytes(RuleContext &ctx,
                                           EncryptionExecutorTransform &transform,
                                           SerdeFormat format,
                                           const std::vector<uint8_t> &bytes) {
    auto value = SerdeValue::newBytes(format, bytes);
    return transform.transform(ctx, FieldType::Bytes, *value)->asBytes();
}

#ifdef SCHEMAREGISTRY_USE_AVRO
std::unique_ptr<SerdeValue> transformAvroVariant(RuleContext &ctx,
                                                 EncryptionExecutorTransform &transform,
                                                 const SerdeValue &field_value) {
    ::avro::GenericDatum datum = avro::asAvro(field_value);
    if (datum.type() != ::avro::AVRO_RECORD) {
        return nullptr;
    }
    // Recognized by name, as the CEL marshalling does: avro-cpp keeps no logical type on a
    // record.
    const auto &record = datum.value<::avro::GenericRecord>();
    if (record.schema()->name().fullname() != kVariantTypeName ||
        !record.hasField("metadata") || !record.hasField("value") ||
        record.field("metadata").type() != ::avro::AVRO_BYTES ||
        record.field("value").type() != ::avro::AVRO_BYTES) {
        return nullptr;
    }
    ::avro::GenericDatum result(record.schema());
    auto &result_record = result.value<::avro::GenericRecord>();
    result_record = record;
    for (const char *name : {"metadata", "value"}) {
        auto &field = result_record.field(name);
        field.value<std::vector<uint8_t>>() = transformVariantBytes(
            ctx, transform, SerdeFormat::Avro, field.value<std::vector<uint8_t>>());
    }
    return avro::makeAvroValue(std::move(result));
}
#endif

#ifdef SCHEMAREGISTRY_USE_PROTOBUF
std::unique_ptr<SerdeValue> transformProtobufVariant(RuleContext &ctx,
                                                     EncryptionExecutorTransform &transform,
                                                     const SerdeValue &field_value) {
    const auto &variant = protobuf::asProtobuf(field_value);
    if (variant.type != protobuf::ProtobufVariant::ValueType::Message) {
        return nullptr;
    }
    const auto &message =
        std::get<std::unique_ptr<google::protobuf::Message>>(variant.value);
    if (!message || message->GetDescriptor()->full_name() != kVariantTypeName) {
        return nullptr;
    }
    // Read by reflection: the message may come from a pool other than the generated one.
    const auto *descriptor = message->GetDescriptor();
    const auto *metadata_fd = descriptor->FindFieldByName("metadata");
    const auto *value_fd = descriptor->FindFieldByName("value");
    for (const auto *fd : {metadata_fd, value_fd}) {
        if (fd == nullptr || fd->is_repeated() ||
            fd->type() != google::protobuf::FieldDescriptor::TYPE_BYTES) {
            return nullptr;
        }
    }
    std::unique_ptr<google::protobuf::Message> result(message->New());
    result->CopyFrom(*message);
    const auto *reflection = result->GetReflection();
    for (const auto *fd : {metadata_fd, value_fd}) {
        std::string bytes = reflection->GetString(*result, fd);
        auto transformed = transformVariantBytes(
            ctx, transform, SerdeFormat::Protobuf,
            std::vector<uint8_t>(bytes.begin(), bytes.end()));
        reflection->SetString(result.get(), fd,
                              std::string(transformed.begin(), transformed.end()));
    }
    return protobuf::makeProtobufValue(protobuf::ProtobufVariant(std::move(result)));
}
#endif

// A variant reaches the transform as one record; its metadata and value are encrypted
// separately, each as a bytes field. Null for any value that is not a variant.
std::unique_ptr<SerdeValue> transformVariant(RuleContext &ctx,
                                             EncryptionExecutorTransform &transform,
                                             const SerdeValue &field_value) {
    switch (field_value.getFormat()) {
#ifdef SCHEMAREGISTRY_USE_AVRO
        case SerdeFormat::Avro:
            return transformAvroVariant(ctx, transform, field_value);
#endif
#ifdef SCHEMAREGISTRY_USE_PROTOBUF
        case SerdeFormat::Protobuf:
            return transformProtobufVariant(ctx, transform, field_value);
#endif
        default:
            return nullptr;
    }
}

}  // namespace

// Field encryption executor implementation
FieldEncryptionExecutor::FieldEncryptionExecutor(std::shared_ptr<Clock> clock)
    : executor_(clock) {}

void FieldEncryptionExecutor::configure(
    std::shared_ptr<const ClientConfiguration> client_config,
    const std::unordered_map<std::string, std::string> &rule_config) {
    executor_.configure(client_config, rule_config);
}

std::string FieldEncryptionExecutor::getType() const { return "ENCRYPT"; }

void FieldEncryptionExecutor::close() { executor_.close(); }

std::unique_ptr<SerdeValue> FieldEncryptionExecutor::transformField(
    RuleContext &ctx, const SerdeValue &field_value) {
    auto transform = executor_.newTransform(ctx);
    auto field_ctx = ctx.currentField();
    if (!field_ctx) {
        throw SerdeError("no field context");
    }

    if (field_ctx->getFieldType() == FieldType::Record) {
        if (auto result = transformVariant(ctx, *transform, field_value)) {
            return result;
        }
    }
    return transform->transform(ctx, field_ctx->getFieldType(), field_value);
}

IDekRegistryClient *FieldEncryptionExecutor::getClient() const {
    return executor_.getClient();
}

void FieldEncryptionExecutor::registerExecutor() {
    global_registry::registerRuleExecutor(
        std::make_shared<FieldEncryptionExecutor>(nullptr));
}

}  // namespace schemaregistry::rules::encryption
