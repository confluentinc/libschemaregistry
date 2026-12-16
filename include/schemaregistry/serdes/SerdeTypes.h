#pragma once

#include <any>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>

#include "absl/container/flat_hash_map.h"
#include <variant>
#include <vector>

// Include actual schema model types
#include "schemaregistry/rest/model/RegisteredSchema.h"
#include "schemaregistry/rest/model/Rule.h"
#include "schemaregistry/rest/model/RuleSet.h"
#include "schemaregistry/rest/model/Schema.h"
#include "schemaregistry/serdes/SerdeError.h"

namespace schemaregistry::rest {
class ClientConfiguration;
}

namespace schemaregistry::serdes {

/**
 * Serialization format types
 */
enum class SerdeFormat { Avro, Json, Protobuf };

/**
 * Key identifying a schema in a parsed-schema cache.
 *
 * <p>The whole schema, not just its text. Parsing resolves the schema's
 * references and inlines what they contain, so two schemas whose text is
 * identical but whose references point at different subjects or versions parse
 * to different things — and inline validation rules can come entirely from a
 * referenced schema. Keying on the text alone would hand the second schema the
 * first one's resolution.
 */
inline std::string schemaCacheKey(
    const schemaregistry::rest::model::Schema &schema) {
    nlohmann::json key_json;
    to_json(key_json, schema);
    return key_json.dump();
}

/**
 * Base interface for serialization values of different formats
 */
class SerdeValue {
  public:
    virtual ~SerdeValue() = default;

    // Pure virtual method to get type-erased access to the raw value
    // Returns const void* to the underlying value
    virtual const void *getRawValue() const = 0;

    // Pure virtual method to get mutable access to the raw value
    virtual void *getMutableRawValue() = 0;

    // Get the format type
    virtual SerdeFormat getFormat() const = 0;

    // Get the type info for the contained value
    virtual const std::type_info &getType() const = 0;

    // Pure virtual methods for moving values in and out
    virtual void moveFrom(SerdeValue &&other) = 0;

    // Template method to safely cast and access the value
    template <typename T>
    const T &getValue() const {
        if (typeid(T) != getType()) {
            throw std::bad_cast();
        }
        return *static_cast<const T *>(getRawValue());
    }

    // Template method to safely cast and get mutable access
    template <typename T>
    T &getMutableValue() {
        if (typeid(T) != getType()) {
            throw std::bad_cast();
        }
        return *static_cast<T *>(getMutableRawValue());
    }

    // Template method to move a value into this SerdeValue
    template <typename T>
    void setValue(T &&value) {
        if (typeid(std::decay_t<T>) != getType()) {
            throw std::bad_cast();
        }
        *static_cast<T *>(getMutableRawValue()) = std::forward<T>(value);
    }

    // Template method to move a value out of this SerdeValue
    template <typename T>
    T moveValue() {
        if (typeid(T) != getType()) {
            throw std::bad_cast();
        }
        return std::move(*static_cast<T *>(getMutableRawValue()));
    }

    virtual std::unique_ptr<SerdeValue> clone() const = 0;

    // Static factory methods for creating SerdeValue instances
    static std::unique_ptr<SerdeValue> newString(SerdeFormat format,
                                                 const std::string &value);
    static std::unique_ptr<SerdeValue> newBytes(
        SerdeFormat format, const std::vector<uint8_t> &value);
    static std::unique_ptr<SerdeValue> newJson(SerdeFormat format,
                                               const nlohmann::json &value);

    // Value extraction methods
    virtual bool asBool() const = 0;
    virtual std::string asString() const = 0;
    virtual std::vector<uint8_t> asBytes() const = 0;
    virtual nlohmann::json asJson() const = 0;
};

// Magic bytes for schema ID encoding (from serde.rs)
constexpr uint8_t MAGIC_BYTE_V0 = 0;
constexpr uint8_t MAGIC_BYTE_V1 = 1;

// Header keys for schema IDs (from serde.rs)
constexpr const char *KEY_SCHEMA_ID_HEADER = "__key_schema_id";
constexpr const char *VALUE_SCHEMA_ID_HEADER = "__value_schema_id";

/**
 * Type of serialization operation (from serde.rs)
 */
enum class SerdeType { Key, Value };

/**
 * Field types for rule processing (from serde.rs)
 */
enum class FieldType {
    Record,
    Enum,
    Array,
    Map,
    Combined,
    Fixed,
    String,
    Bytes,
    Int,
    Long,
    Float,
    Double,
    Boolean,
    Null,
    // A JSON Schema field that accepts any value, such as {}
    Any
};

/**
 * Convert FieldType to string representation
 */
std::string fieldTypeToString(FieldType type);

// Forward declarations for serdes classes
class SerdeHeaders;
class SchemaId;
class RuleContext;
class FieldContext;
class RuleRegistry;

// Forward declarations for rule interfaces
class RuleBase;
class RuleExecutor;
class FieldRuleExecutor;
class RuleAction;

// Type aliases for existing schema model types
using Schema = schemaregistry::rest::model::Schema;
using RegisteredSchema = schemaregistry::rest::model::RegisteredSchema;
using Rule = schemaregistry::rest::model::Rule;
using RuleSet = schemaregistry::rest::model::RuleSet;
using Mode = schemaregistry::rest::model::Mode;
using Phase = schemaregistry::rest::model::Phase;
using Kind = schemaregistry::rest::model::Kind;
using ClientConfiguration = schemaregistry::rest::ClientConfiguration;

/**
 * Schema selector options for serialization/deserialization (from config.rs)
 */
enum class SchemaSelectorType { SchemaId, LatestVersion, LatestWithMetadata };

/**
 * Schema selector with associated data (from config.rs)
 */
struct SchemaSelector {
    SchemaSelectorType type;
    std::optional<int32_t> schema_id;
    std::unordered_map<std::string, std::string> metadata;

    // Static factory methods
    static SchemaSelector useSchemaId(int32_t id);
    static SchemaSelector useLatestVersion();
    static SchemaSelector useLatestWithMetadata(
        const std::unordered_map<std::string, std::string> &metadata);
};

/**
 * Rule override configuration (from rule_registry.rs)
 */
struct RuleOverride {
    std::string type;
    std::optional<std::string> on_success;
    std::optional<std::string> on_failure;
    std::optional<bool> disabled;

    RuleOverride() = default;
    RuleOverride(const std::string &t,
                 std::optional<std::string> success = std::nullopt,
                 std::optional<std::string> failure = std::nullopt,
                 std::optional<bool> dis = std::nullopt)
        : type(t), on_success(success), on_failure(failure), disabled(dis) {}
};

/**
 * Migration information for schema evolution (from serde.rs)
 */
struct Migration {
    Mode rule_mode;
    std::optional<RegisteredSchema> source;
    std::optional<RegisteredSchema> target;

    Migration(Mode mode, std::optional<RegisteredSchema> src = std::nullopt,
              std::optional<RegisteredSchema> tgt = std::nullopt);
};

/**
 * Subject name strategy type enumeration
 * Based on SubjectNameStrategyType from serde.rs
 */
enum class SubjectNameStrategyType {
    None,         // No explicit subject name strategy
    Topic,        // Creates a subject name by appending -[key|value] to the topic
    Record,       // Creates a subject name from the record name
    TopicRecord,  // Creates a subject name from the topic and record name
    Associated    // Retrieves the associated subject name from schema registry
};

/**
 * Configuration keys for subject name strategies (from serde.rs)
 */
constexpr const char *KAFKA_CLUSTER_ID_CONFIG = "subject.name.strategy.kafka.cluster.id";
constexpr const char *NAMESPACE_WILDCARD = "-";
constexpr const char *FALLBACK_TYPE_CONFIG = "subject.name.strategy.fallback.type";
constexpr uint64_t DEFAULT_STRATEGY_CACHE_CAPACITY = 1000;

/**
 * Parse a string to SubjectNameStrategyType
 */
SubjectNameStrategyType parseSubjectNameStrategyType(const std::string &s);

/**
 * SubjectNameStrategyFunc is a function that determines the subject for the
 * given parameters. This is used for strategies that need to capture state
 * (like RecordNameStrategy). Based on SubjectNameStrategyFunc from serde.rs
 */
using SubjectNameStrategyFunc = std::function<std::optional<std::string>(
    const std::string &topic, SerdeType serde_type,
    const std::optional<Schema> &schema)>;

/**
 * RecordNameFunc extracts the record name from a schema.
 * Based on RecordNameFunc from serde.rs
 */
using RecordNameFunc =
    std::function<std::string(const std::optional<Schema> &schema)>;

using SchemaIdSerializer = std::function<std::vector<uint8_t>(
    const std::vector<uint8_t> &payload,
    const struct SerializationContext &ser_ctx, const SchemaId &schema_id)>;

using SchemaIdDeserializer = std::function<size_t(
    const std::vector<uint8_t> &payload,
    const struct SerializationContext &ser_ctx, SchemaId &schema_id)>;

// Function signature for field transformation
using FieldTransformer = std::function<std::unique_ptr<SerdeValue>(
    RuleContext &ctx, const std::string &rule_type, const SerdeValue &msg)>;

/**
 * Cache for parsed schemas (from serde.rs)
 */
template <typename T>
class ParsedSchemaCache {
  private:
    absl::flat_hash_map<std::string, T> cache_;
    mutable std::mutex mutex_;

  public:
    void set(const Schema &schema, const T &parsed_schema);
    std::optional<T> get(const Schema &schema) const;
    void clear();

  private:
    std::string getSchemaKey(const Schema &schema) const;
};

/**
 * Utility functions for type conversion
 */
namespace type_utils {
/**
 * Convert SerdeFormat to string
 */
std::string formatToString(SerdeFormat format);

/**
 * Convert string to SerdeFormat
 */
SerdeFormat stringToFormat(const std::string &format);

/**
 * Convert SerdeType to string
 */
std::string typeToString(SerdeType type);

/**
 * Convert Mode to string
 */
std::string modeToString(Mode mode);

/**
 * Convert Phase to string
 */
std::string phaseToString(Phase phase);

/**
 * Convert Kind to string
 */
std::string kindToString(Kind kind);
}  // namespace type_utils

}  // namespace schemaregistry::serdes