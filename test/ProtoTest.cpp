/**
 * AvroTest
 * Tests for the Avro serialization functionality
 */

#include <gtest/gtest.h>
#include <memory>
#include <vector>
#include <string>
#include <unordered_map>
#include <avro/Compiler.hh>
#include <avro/ValidSchema.hh>
#include <avro/Generic.hh>

// Project includes
#include "schemaregistry/rest/MockSchemaRegistryClient.h"
#include "schemaregistry/rest/ClientConfiguration.h"
#include "schemaregistry/serdes/SerdeConfig.h"
#include "schemaregistry/serdes/SerdeTypes.h"
#include "schemaregistry/serdes/RuleRegistry.h"
#include "schemaregistry/serdes/protobuf/ProtobufSerializer.h"
#include "schemaregistry/serdes/protobuf/ProtobufDeserializer.h"
#include "schemaregistry/serdes/protobuf/ProtobufUtils.h"
#include "schemaregistry/rest/model/Schema.h"
#include "schemaregistry/rest/model/Rule.h"
#include "schemaregistry/rest/model/RuleSet.h"
#include "schemaregistry/serdes/SerdeError.h"
#include "schemaregistry/serdes/Serde.h"

#ifdef SCHEMAREGISTRY_USE_RULES
#include "schemaregistry/rules/cel/CelFieldExecutor.h"
#include "schemaregistry/rules/encryption/FieldEncryptionExecutor.h"
#include "schemaregistry/rules/encryption/EncryptionExecutor.h"
#include "schemaregistry/rules/encryption/localkms/LocalKmsDriver.h"
#include "schemaregistry/rest/MockDekRegistryClient.h"
#endif

#include "test/dep.pb.h"
#include "test/example.pb.h"
#include "test/nested.pb.h"
#include "test/parity.pb.h"
#include "test/test.pb.h"

using namespace schemaregistry::serdes;
using namespace schemaregistry::serdes::protobuf;
using namespace schemaregistry::rest;
using namespace schemaregistry::rest::model;

#ifdef SCHEMAREGISTRY_USE_RULES
using namespace schemaregistry::rules::cel;
using namespace schemaregistry::rules::encryption;
using namespace schemaregistry::rules::encryption::localkms;
#endif

TEST(ProtobufTest, BasicSerialization) {
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    
    // Create serializer configuration
    auto ser_conf = SerializerConfig::createDefault();
    
    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string({1, 2, 3})); // bytes field
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");
    
    // Create rule registry
    auto rule_registry = std::make_shared<RuleRegistry>();
    
    // Create protobuf serializer with default reference subject name strategy
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf,
        defaultReferenceSubjectNameStrategy
    );
    
    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the Author object
    auto bytes = ser.serialize(ser_ctx, obj);
    
    // Create protobuf deserializer
    ProtobufDeserializer<test::Author> deser(
        client,
        rule_registry,
        DeserializerConfig::createDefault()
    );
    
    // Deserialize the bytes back to Author object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    
    // Cast to the specific message type
    auto obj2 = dynamic_cast<const test::Author*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    
    // Assert objects are equal
    EXPECT_EQ(obj2->name(), obj.name());
    EXPECT_EQ(obj2->id(), obj.id());
    EXPECT_EQ(obj2->picture(), obj.picture());
    EXPECT_EQ(obj2->works_size(), obj.works_size());
    for (int i = 0; i < obj.works_size(); ++i) {
        EXPECT_EQ(obj2->works(i), obj.works(i));
    }
    EXPECT_EQ(obj2->oneof_string(), obj.oneof_string());
}

TEST(ProtobufTest, MessageIndexesAreZigzagVarints) {
    // The bytes every other client writes and reads: [1] is 02 02, [1, 0] is 04 02 00.
    auto encoded = [](const std::vector<int32_t> &indexes) {
        auto bytes = SchemaId(SerdeFormat::Protobuf, 1, std::nullopt, indexes).idToBytes();
        return std::vector<uint8_t>(bytes.begin() + 5, bytes.end());
    };
    EXPECT_EQ(encoded({0}), (std::vector<uint8_t>{0x00}));
    EXPECT_EQ(encoded({1}), (std::vector<uint8_t>{0x02, 0x02}));
    EXPECT_EQ(encoded({1, 0}), (std::vector<uint8_t>{0x04, 0x02, 0x00}));

    SchemaId read(SerdeFormat::Protobuf);
    read.readFromBytes({0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x02, 0x00});
    EXPECT_EQ(read.getMessageIndexes().value_or(std::vector<int32_t>{}),
              (std::vector<int32_t>{1, 0}));
}

TEST(ProtobufTest, NegativeMessageIndexesAreRejected) {
    // Zigzag makes odd bytes negative: 02 01 is [-1], 04 02 01 is [1, -1], 01 a count of -1.
    for (const auto &indexes : std::vector<std::vector<uint8_t>>{
             {0x02, 0x01}, {0x04, 0x02, 0x01}, {0x01}}) {
        std::vector<uint8_t> bytes{0x00, 0x00, 0x00, 0x00, 0x01};
        bytes.insert(bytes.end(), indexes.begin(), indexes.end());
        SchemaId read(SerdeFormat::Protobuf);
        EXPECT_THROW(read.readFromBytes(bytes), SerdeError);
    }

    const auto *file = test::Outer::descriptor()->file();
    const auto *pool = google::protobuf::DescriptorPool::generated_pool();
    EXPECT_EQ(utils::getMessageDescriptorByIndex(pool, file, {-1}), nullptr);
    EXPECT_EQ(utils::getMessageDescriptorByIndex(pool, file, {1, -1}), nullptr);
    EXPECT_EQ(utils::getMessageDescriptorByIndex(pool, file, {1, 0}),
              test::Outer::Inner::descriptor());
}

TEST(ProtobufTest, MalformedMessageIndexesAreRejected) {
    // An unterminated five-byte varint, a truncated one, a fifth byte beyond 32 bits, and a
    // count of two with one index.
    for (const auto &indexes : std::vector<std::vector<uint8_t>>{
             {0x02, 0x80, 0x80, 0x80, 0x80, 0x80, 0x08, 0x01},
             {0x02, 0x80},
             {0x02, 0x80, 0x80, 0x80, 0x80, 0x10},
             {0x04, 0x02}}) {
        std::vector<uint8_t> bytes{0x00, 0x00, 0x00, 0x00, 0x01};
        bytes.insert(bytes.end(), indexes.begin(), indexes.end());
        SchemaId read(SerdeFormat::Protobuf);
        EXPECT_THROW(read.readFromBytes(bytes), SerdeError);
    }

    // The largest index still reads: zigzag 0xFFFFFFFE in five bytes.
    SchemaId read(SerdeFormat::Protobuf);
    read.readFromBytes({0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0xFE, 0xFF, 0xFF, 0xFF, 0x0F});
    EXPECT_EQ(read.getMessageIndexes().value_or(std::vector<int32_t>{}),
              (std::vector<int32_t>{2147483647}));
}

struct IndexedRoundTrip {
    std::vector<uint8_t> indexes;
    std::string full_name;
    std::string data;
};

// Serializes the message and reads it back with a dynamic deserializer, which finds its type by
// the record's message indexes. The message read lives in the deserializer's pool, so only its
// type's name and bytes are returned.
template <typename T>
static IndexedRoundTrip roundTripByIndexes(const T &obj) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<T> ser(client, std::nullopt, rule_registry,
                              SerializerConfig::createDefault(),
                              defaultReferenceSubjectNameStrategy);
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;
    auto bytes = ser.serialize(ser_ctx, obj);
    ProtobufDeserializer<> deser(client, rule_registry, DeserializerConfig::createDefault());
    auto read = deser.deserialize(ser_ctx, bytes);
    std::vector<uint8_t> indexes(bytes.begin() + 5,
                                 bytes.end() - static_cast<long>(obj.ByteSizeLong()));
    if (!read) {
        return {indexes, "", ""};
    }
    return {indexes, std::string(read->GetDescriptor()->full_name()), read->SerializeAsString()};
}

TEST(ProtobufTest, SecondAndNestedMessagesKeepTheirIndexes) {
    // The file's second message, [1]
    test::Pizza pizza;
    pizza.set_size("large");
    auto pizza_read = roundTripByIndexes(pizza);
    EXPECT_EQ(pizza_read.indexes, (std::vector<uint8_t>{0x02, 0x02}));
    EXPECT_EQ(pizza_read.full_name, "test.Pizza");
    EXPECT_EQ(pizza_read.data, pizza.SerializeAsString());

    // A message nested in the file's second message, [1, 0]
    test::Outer::Inner inner;
    inner.set_name("nested");
    auto inner_read = roundTripByIndexes(inner);
    EXPECT_EQ(inner_read.indexes, (std::vector<uint8_t>{0x04, 0x02, 0x00}));
    EXPECT_EQ(inner_read.full_name, "test.Outer.Inner");
    EXPECT_EQ(inner_read.data, inner.SerializeAsString());
}

TEST(ProtobufTest, DynamicDeserialization) {
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);

    // Create serializer configuration
    auto ser_conf = SerializerConfig::createDefault();

    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);

    // Create rule registry
    auto rule_registry = std::make_shared<RuleRegistry>();

    // Create protobuf serializer with default reference subject name strategy
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf,
        defaultReferenceSubjectNameStrategy
    );

    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the Author object
    auto bytes = ser.serialize(ser_ctx, obj);

    // Create a generic/dynamic protobuf deserializer: no concrete message
    // type is specified, exercising the default `T = google::protobuf::Message`
    // template parameter.
    ProtobufDeserializer<> deser(
        client,
        rule_registry,
        DeserializerConfig::createDefault()
    );

    // Deserialize the bytes back into a dynamically-resolved message.
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    ASSERT_NE(obj2_ptr, nullptr);

    // The dynamic message should describe the same type and carry the same
    // data as the original, even though there's no concrete generated class
    // to cast to.
    EXPECT_EQ(obj2_ptr->GetDescriptor()->full_name(),
              test::Author::descriptor()->full_name());
    EXPECT_EQ(obj2_ptr->SerializeAsString(), obj.SerializeAsString());
}

// A schema importing confluent/type/variant.proto resolves it from the pool, like decimal.proto.
TEST(ProtobufTest, VariantImportSerialization) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    auto rule_registry = std::make_shared<RuleRegistry>();

    parity::ParityPlain obj;
    obj.mutable_data()->set_metadata(std::string("\x01\x00\x00", 3));
    obj.mutable_data()->set_value(std::string("\x00", 1));

    ProtobufSerializer<parity::ParityPlain> ser(client, std::nullopt, rule_registry,
                                                SerializerConfig::createDefault());
    ProtobufDeserializer<parity::ParityPlain> deser(client, rule_registry,
                                                    DeserializerConfig::createDefault());

    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    auto obj2_ptr = deser.deserialize(ser_ctx, ser.serialize(ser_ctx, obj));
    auto obj2 = dynamic_cast<const parity::ParityPlain *>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    EXPECT_EQ(obj2->data().metadata(), obj.data().metadata());
    EXPECT_EQ(obj2->data().value(), obj.data().value());
}

TEST(ProtobufTest, GuidInHeader) {
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    
    // Create serializer configuration with header schema ID serializer
    auto ser_conf = SerializerConfig::createDefault();
    ser_conf.schema_id_serializer = headerSchemaIdSerializer;
    
    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string({1, 2, 3})); // bytes field
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");
    
    // Create rule registry
    auto rule_registry = std::make_shared<RuleRegistry>();
    
    // Create protobuf serializer with default reference subject name strategy
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf,
        defaultReferenceSubjectNameStrategy
    );
    
    // Create serialization context with headers (schema ID should be stored in header)
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::make_optional<SerdeHeaders>(SerdeHeaders());

    // Serialize the Author object
    auto bytes = ser.serialize(ser_ctx, obj);
    
    // Create protobuf deserializer
    ProtobufDeserializer<test::Author> deser(
        client,
        rule_registry,
        DeserializerConfig::createDefault()
    );
    
    // Deserialize the bytes back to Author object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    
    // Cast to the specific message type
    auto obj2 = dynamic_cast<const test::Author*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    
    // Assert objects are equal
    EXPECT_EQ(obj2->name(), obj.name());
    EXPECT_EQ(obj2->id(), obj.id());
    EXPECT_EQ(obj2->picture(), obj.picture());
    EXPECT_EQ(obj2->works_size(), obj.works_size());
    for (int i = 0; i < obj.works_size(); ++i) {
        EXPECT_EQ(obj2->works(i), obj.works(i));
    }
    EXPECT_EQ(obj2->oneof_string(), obj.oneof_string());
}


TEST(ProtobufTest, SerializeReference) {
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    
    // Create serializer configuration
    auto ser_conf = SerializerConfig::createDefault();
    
    // Create TestMessage object with test data
    test::TestMessage msg;
    msg.set_test_string("hi");
    msg.set_test_bool(true);
    msg.set_test_bytes(std::string({1, 2, 3})); // bytes field
    msg.set_test_double(1.23);
    msg.set_test_float(3.45f);
    msg.set_test_fixed32(67);
    msg.set_test_fixed64(89);
    msg.set_test_int32(100);
    msg.set_test_int64(200);
    msg.set_test_sfixed32(300);
    msg.set_test_sfixed64(400);
    msg.set_test_sint32(500);
    msg.set_test_sint64(600);
    msg.set_test_uint32(700);
    msg.set_test_uint64(800);
    
    // Create DependencyMessage object with TestMessage
    test::DependencyMessage obj;
    obj.set_is_active(true);
    obj.mutable_test_message()->CopyFrom(msg);
    
    // Create rule registry
    auto rule_registry = std::make_shared<RuleRegistry>();
    
    // Create protobuf serializer with reference subject name strategy
    ProtobufSerializer<test::DependencyMessage> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf,
        defaultReferenceSubjectNameStrategy
    );
    
    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the DependencyMessage object
    auto bytes = ser.serialize(ser_ctx, obj);
    
    // Create protobuf deserializer
    ProtobufDeserializer<test::DependencyMessage> deser(
        client,
        rule_registry,
        DeserializerConfig::createDefault()
    );
    
    // Deserialize the bytes back to DependencyMessage object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    
    // Cast to the specific message type
    auto obj2 = dynamic_cast<const test::DependencyMessage*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    
    // Assert objects are equal
    EXPECT_EQ(obj2->is_active(), obj.is_active());
    ASSERT_TRUE(obj2->has_test_message());
    ASSERT_TRUE(obj.has_test_message());
    
    const auto& test_msg2 = obj2->test_message();
    const auto& test_msg1 = obj.test_message();
    
    EXPECT_EQ(test_msg2.test_string(), test_msg1.test_string());
    EXPECT_EQ(test_msg2.test_bool(), test_msg1.test_bool());
    EXPECT_EQ(test_msg2.test_bytes(), test_msg1.test_bytes());
    EXPECT_DOUBLE_EQ(test_msg2.test_double(), test_msg1.test_double());
    EXPECT_FLOAT_EQ(test_msg2.test_float(), test_msg1.test_float());
    EXPECT_EQ(test_msg2.test_fixed32(), test_msg1.test_fixed32());
    EXPECT_EQ(test_msg2.test_fixed64(), test_msg1.test_fixed64());
    EXPECT_EQ(test_msg2.test_int32(), test_msg1.test_int32());
    EXPECT_EQ(test_msg2.test_int64(), test_msg1.test_int64());
    EXPECT_EQ(test_msg2.test_sfixed32(), test_msg1.test_sfixed32());
    EXPECT_EQ(test_msg2.test_sfixed64(), test_msg1.test_sfixed64());
    EXPECT_EQ(test_msg2.test_sint32(), test_msg1.test_sint32());
    EXPECT_EQ(test_msg2.test_sint64(), test_msg1.test_sint64());
    EXPECT_EQ(test_msg2.test_uint32(), test_msg1.test_uint32());
    EXPECT_EQ(test_msg2.test_uint64(), test_msg1.test_uint64());
}

#ifdef SCHEMAREGISTRY_USE_RULES

TEST(ProtobufTest, CelFieldTransformation) {
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    
    // Create serializer configuration
    std::unordered_map<std::string, std::string> rule_config;
    auto ser_conf = SerializerConfig(
        false,  // auto_register_schemas
        std::make_optional(SchemaSelector::useLatestVersion()),  // use_schema
        false,  // normalize_schemas
        false,  // validate
        rule_config  // rule_config
    );
    
    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string({1, 2, 3})); // bytes field
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");
    
    // Create CEL field transformation rule
    Rule rule;
    rule.setName("test-cel");
    rule.setKind(Kind::Transform);
    rule.setMode(Mode::Write);
    rule.setType("CEL_FIELD");
    rule.setExpr("typeName == 'STRING' ; value + '-suffix'");
    
    // Create rule set with the domain rule
    RuleSet rule_set;
    std::vector<Rule> domain_rules = {rule};
    rule_set.setDomainRules(domain_rules);
    
    // Create schema with rule set
    Schema schema;
    schema.setSchemaType("PROTOBUF");
    schema.setRuleSet(rule_set);
    
    // Get the protobuf schema string from the test::Author descriptor
    std::string schema_str = protobuf::utils::schemaToString(obj.GetDescriptor()->file());
    schema.setSchema(schema_str);
    
    // Register the schema
    client->registerSchema("test-value", schema, false);
    
    // Create rule registry and register CEL field executor
    auto rule_registry = std::make_shared<RuleRegistry>();
    rule_registry->registerExecutor(std::make_shared<CelFieldExecutor>());
    
    // Create protobuf serializer with rule registry
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf
    );
    
    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the Author object (CEL transformation will be applied)
    auto bytes = ser.serialize(ser_ctx, obj);
    
    // Create protobuf deserializer with rule registry
    ProtobufDeserializer<test::Author> deser(
        client,
        rule_registry,
        DeserializerConfig::createDefault()
    );
    
    // Deserialize the bytes back to Author object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    auto obj2 = dynamic_cast<const test::Author*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    
    // Create expected object with transformed string fields (should have "-suffix" appended)
    test::Author expected_obj;
    expected_obj.set_name("Kafka-suffix");
    expected_obj.set_id(123);
    expected_obj.set_picture(std::string({1, 2, 3}));
    expected_obj.add_works("Metamorphosis-suffix");
    expected_obj.add_works("The Trial-suffix");
    expected_obj.set_oneof_string("oneof-suffix");
    
    // Assert the transformed object matches expected values
    EXPECT_EQ(obj2->name(), expected_obj.name());
    EXPECT_EQ(obj2->id(), expected_obj.id());
    EXPECT_EQ(obj2->picture(), expected_obj.picture());
    EXPECT_EQ(obj2->works_size(), expected_obj.works_size());
    for (int i = 0; i < expected_obj.works_size(); ++i) {
        EXPECT_EQ(obj2->works(i), expected_obj.works(i));
    }
    EXPECT_EQ(obj2->oneof_string(), expected_obj.oneof_string());
}

TEST(ProtobufTest, PayloadEncryption) {
    // Register LocalKmsDriver
    LocalKmsDriver::registerDriver();

    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    auto dek_client = std::make_shared<MockDekRegistryClient>(client_config);

    // Create rule configuration with secret
    std::unordered_map<std::string, std::string> rule_config;
    rule_config["secret"] = "mysecret";

    // Create serializer and deserializer configurations
    auto ser_conf = SerializerConfig(
        false,  // auto_register_schemas
        std::make_optional(SchemaSelector::useLatestVersion()),  // use_schema
        true,   // normalize_schemas
        false,  // validate
        rule_config  // rule_config
    );

    auto deser_conf = DeserializerConfig(
        std::nullopt,  // use_schema
        false,  // validate
        rule_config  // rule_config
    );

    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string({1, 2, 3})); // bytes field
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");

    // Create encryption rule
    Rule rule;
    rule.setName("test-encrypt");
    rule.setKind(Kind::Transform);
    rule.setMode(Mode::WriteRead);
    rule.setType("ENCRYPT_PAYLOAD");

    // Set rule tags for PII
    std::vector<std::string> tags = {"PII"};
    rule.setTags(tags);

    // Set rule parameters
    std::map<std::string, std::string> params;
    params["encrypt.kek.name"] = "kek1";
    params["encrypt.kms.type"] = "local-kms";
    params["encrypt.kms.key.id"] = "mykey";
    rule.setParams(params);

    // Set on_failure parameter
    rule.setOnFailure("ERROR,NONE");

    // Create rule set with the domain rule
    RuleSet rule_set;
    std::vector<Rule> encoding_rules = {rule};
    rule_set.setEncodingRules(encoding_rules);

    // Create schema with rule set
    Schema schema;
    schema.setSchemaType("PROTOBUF");
    schema.setRuleSet(rule_set);

    // Get the protobuf schema string from the test::Author descriptor
    std::string schema_str = protobuf::utils::schemaToString(obj.GetDescriptor()->file());
    schema.setSchema(schema_str);

    // Register the schema
    client->registerSchema("test-value", schema, false);

    // Create rule registry and register field encryption executor
    auto rule_registry = std::make_shared<RuleRegistry>();
    rule_registry->registerExecutor(std::make_shared<EncryptionExecutor>());

    // Create protobuf serializer with rule registry
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf
    );

    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the Author object (encryption will be applied)
    auto bytes = ser.serialize(ser_ctx, obj);

    // Create protobuf deserializer with rule registry
    ProtobufDeserializer<test::Author> deser(
        client,
        rule_registry,
        deser_conf
    );

    // Deserialize the bytes back to Author object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    auto obj2 = dynamic_cast<const test::Author*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);

    // Create expected object (should be the same as original after decryption)
    test::Author expected_obj;
    expected_obj.set_name("Kafka");
    expected_obj.set_id(123);
    expected_obj.set_picture(std::string({1, 2, 3}));
    expected_obj.add_works("Metamorphosis");
    expected_obj.add_works("The Trial");
    expected_obj.set_oneof_string("oneof");

    // Assert the decrypted object matches expected values
    EXPECT_EQ(obj2->name(), expected_obj.name());
    EXPECT_EQ(obj2->id(), expected_obj.id());
    EXPECT_EQ(obj2->picture(), expected_obj.picture());
    EXPECT_EQ(obj2->works_size(), expected_obj.works_size());
    for (int i = 0; i < expected_obj.works_size(); ++i) {
        EXPECT_EQ(obj2->works(i), expected_obj.works(i));
    }
    EXPECT_EQ(obj2->oneof_string(), expected_obj.oneof_string());
}
TEST(ProtobufTest, FieldEncryption) {
    // Register LocalKmsDriver
    LocalKmsDriver::registerDriver();
    
    // Create client configuration with mock URL
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);
    auto dek_client = std::make_shared<MockDekRegistryClient>(client_config);
    
    // Create rule configuration with secret
    std::unordered_map<std::string, std::string> rule_config;
    rule_config["secret"] = "mysecret";
    
    // Create serializer and deserializer configurations
    auto ser_conf = SerializerConfig(
        false,  // auto_register_schemas
        std::make_optional(SchemaSelector::useLatestVersion()),  // use_schema
        true,   // normalize_schemas
        false,  // validate
        rule_config  // rule_config
    );
    
    auto deser_conf = DeserializerConfig(
        std::nullopt,  // use_schema
        false,  // validate
        rule_config  // rule_config
    );
    
    // Create Author object with test data
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string({1, 2, 3})); // bytes field
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");
    
    // Create encryption rule
    Rule rule;
    rule.setName("test-encrypt");
    rule.setKind(Kind::Transform);
    rule.setMode(Mode::WriteRead);
    rule.setType("ENCRYPT");
    
    // Set rule tags for PII
    std::vector<std::string> tags = {"PII"};
    rule.setTags(tags);
    
    // Set rule parameters
    std::map<std::string, std::string> params;
    params["encrypt.kek.name"] = "kek1";
    params["encrypt.kms.type"] = "local-kms";
    params["encrypt.kms.key.id"] = "mykey";
    rule.setParams(params);
    
    // Set on_failure parameter
    rule.setOnFailure("ERROR,NONE");
    
    // Create rule set with the domain rule
    RuleSet rule_set;
    std::vector<Rule> domain_rules = {rule};
    rule_set.setDomainRules(domain_rules);
    
    // Create schema with rule set
    Schema schema;
    schema.setSchemaType("PROTOBUF");
    schema.setRuleSet(rule_set);
    
    // Get the protobuf schema string from the test::Author descriptor
    std::string schema_str = protobuf::utils::schemaToString(obj.GetDescriptor()->file());
    schema.setSchema(schema_str);
    
    // Register the schema
    client->registerSchema("test-value", schema, false);
    
    // Create rule registry and register field encryption executor
    auto rule_registry = std::make_shared<RuleRegistry>();
    rule_registry->registerExecutor(std::make_shared<FieldEncryptionExecutor>());
    
    // Create protobuf serializer with rule registry
    ProtobufSerializer<test::Author> ser(
        client,
        std::nullopt, // schema
        rule_registry,
        ser_conf
    );
    
    // Create serialization context
    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    // Serialize the Author object (encryption will be applied)
    auto bytes = ser.serialize(ser_ctx, obj);
    
    // Create protobuf deserializer with rule registry
    ProtobufDeserializer<test::Author> deser(
        client,
        rule_registry,
        deser_conf
    );
    
    // Deserialize the bytes back to Author object
    auto obj2_ptr = deser.deserialize(ser_ctx, bytes);
    auto obj2 = dynamic_cast<const test::Author*>(obj2_ptr.get());
    ASSERT_NE(obj2, nullptr);
    
    // Create expected object (should be the same as original after decryption)
    test::Author expected_obj;
    expected_obj.set_name("Kafka");
    expected_obj.set_id(123);
    expected_obj.set_picture(std::string({1, 2, 3}));
    expected_obj.add_works("Metamorphosis");
    expected_obj.add_works("The Trial");
    expected_obj.set_oneof_string("oneof");
    
    // Assert the decrypted object matches expected values
    EXPECT_EQ(obj2->name(), expected_obj.name());
    EXPECT_EQ(obj2->id(), expected_obj.id());
    EXPECT_EQ(obj2->picture(), expected_obj.picture());
    EXPECT_EQ(obj2->works_size(), expected_obj.works_size());
    for (int i = 0; i < expected_obj.works_size(); ++i) {
        EXPECT_EQ(obj2->works(i), expected_obj.works(i));
    }
    EXPECT_EQ(obj2->oneof_string(), expected_obj.oneof_string());
}

namespace {

const std::string kVariantMetadata("\x01\x00\x00", 3);
const std::string kVariantValue("\x00", 1);

void fillVariant(confluent::type::Variant *variant) {
    variant->set_metadata(kVariantMetadata);
    variant->set_value(kVariantValue);
}

void expectVariantEncrypted(const confluent::type::Variant &variant) {
    EXPECT_NE(variant.metadata(), kVariantMetadata);
    EXPECT_NE(variant.value(), kVariantValue);
}

void expectVariantPlain(const confluent::type::Variant &variant) {
    EXPECT_EQ(variant.metadata(), kVariantMetadata);
    EXPECT_EQ(variant.value(), kVariantValue);
}

// Serializes `obj` under an ENCRYPT rule on `tag`, and reads it back without the executor (as
// written) and with it (decrypted).
template <typename T>
std::pair<T, T> serializeWithProtobufEncryption(const T &obj, const std::string &tag) {
    LocalKmsDriver::registerDriver();

    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = std::make_shared<MockSchemaRegistryClient>(client_config);

    std::unordered_map<std::string, std::string> rule_config;
    rule_config["secret"] = "mysecret";
    auto ser_conf = SerializerConfig(
        false, std::make_optional(SchemaSelector::useLatestVersion()), true, false,
        rule_config);
    auto deser_conf = DeserializerConfig(std::nullopt, false, rule_config);

    Rule rule;
    rule.setName("test-encrypt");
    rule.setKind(Kind::Transform);
    rule.setMode(Mode::WriteRead);
    rule.setType("ENCRYPT");
    rule.setTags(std::vector<std::string>{tag});
    rule.setParams(std::map<std::string, std::string>{{"encrypt.kek.name", "kek1"},
                                                      {"encrypt.kms.type", "local-kms"},
                                                      {"encrypt.kms.key.id", "mykey"}});
    rule.setOnFailure("ERROR,NONE");

    RuleSet rule_set;
    rule_set.setDomainRules(std::vector<Rule>{rule});

    Schema schema;
    schema.setSchemaType("PROTOBUF");
    schema.setRuleSet(rule_set);
    schema.setSchema(protobuf::utils::schemaToString(obj.GetDescriptor()->file()));
    client->registerSchema("test-value", schema, false);

    auto rule_registry = std::make_shared<RuleRegistry>();
    rule_registry->registerExecutor(std::make_shared<FieldEncryptionExecutor>());
    ProtobufSerializer<T> ser(client, std::nullopt, rule_registry, ser_conf);
    ProtobufDeserializer<T> deser(client, rule_registry, deser_conf);
    // Without the executor the read rule fails to NONE, which leaves the ciphertext.
    ProtobufDeserializer<T> raw_deser(client, std::make_shared<RuleRegistry>(), deser_conf);

    SerializationContext ser_ctx;
    ser_ctx.topic = "test";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    ser_ctx.headers = std::nullopt;

    auto bytes = ser.serialize(ser_ctx, obj);
    T written;
    written.CopyFrom(*raw_deser.deserialize(ser_ctx, bytes));
    T decrypted;
    decrypted.CopyFrom(*deser.deserialize(ser_ctx, bytes));
    return {written, decrypted};
}

}  // namespace

TEST(ProtobufTest, FieldEncryptionVariant) {
    // Only the confluent.type.Variant field "data" carries the DATA tag.
    parity::ParityPlain obj;
    fillVariant(obj.mutable_data());
    auto [written, decrypted] = serializeWithProtobufEncryption(obj, "DATA");
    expectVariantEncrypted(written.data());
    expectVariantPlain(decrypted.data());
}

TEST(ProtobufTest, FieldEncryptionRepeatedVariant) {
    parity::VariantContainers obj;
    fillVariant(obj.add_items());
    auto [written, decrypted] = serializeWithProtobufEncryption(obj, "ITEMS");
    ASSERT_EQ(written.items_size(), 1);
    expectVariantEncrypted(written.items(0));
    ASSERT_EQ(decrypted.items_size(), 1);
    expectVariantPlain(decrypted.items(0));
}

TEST(ProtobufTest, FieldEncryptionVariantMapValue) {
    parity::VariantContainers obj;
    fillVariant(&(*obj.mutable_by_key())["k"]);
    auto [written, decrypted] = serializeWithProtobufEncryption(obj, "BYKEY");
    ASSERT_EQ(written.by_key().count("k"), 1);
    expectVariantEncrypted(written.by_key().at("k"));
    ASSERT_EQ(decrypted.by_key().count("k"), 1);
    expectVariantPlain(decrypted.by_key().at("k"));
}


#endif

// AssociatedNameStrategy Tests
// Ported from TestProtobufSerdeWithAssociated* in confluent-kafka-go

namespace {
test::Author makeProtoAuthor() {
    test::Author obj;
    obj.set_name("Kafka");
    obj.set_id(123);
    obj.set_picture(std::string("\x01\x02\x03", 3));
    obj.add_works("Metamorphosis");
    obj.add_works("The Trial");
    obj.set_oneof_string("oneof");
    return obj;
}

void verifyProtoAuthor(const test::Author &result, const test::Author &expected) {
    EXPECT_EQ(result.name(), expected.name());
    EXPECT_EQ(result.id(), expected.id());
    EXPECT_EQ(result.picture(), expected.picture());
    EXPECT_EQ(result.works_size(), expected.works_size());
    for (int i = 0; i < expected.works_size(); ++i) {
        EXPECT_EQ(result.works(i), expected.works(i));
    }
    EXPECT_EQ(result.oneof_string(), expected.oneof_string());
}
}  // namespace

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategy) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("my-custom-subject", schema, false);

    AssociationCreateOrUpdateRequest req;
    req.setResourceName("topic1");
    req.setResourceNamespace("-");
    req.setResourceId("lkc-123:topic1");
    req.setResourceType("topic");
    AssociationCreateOrUpdateInfo assoc;
    assoc.setSubject("my-custom-subject");
    assoc.setAssociationType("value");
    req.setAssociations(std::vector<AssociationCreateOrUpdateInfo>{assoc});
    client->createAssociation(req);

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    auto bytes = ser.serialize(ser_ctx, obj);

    auto deser_config = DeserializerConfig::createDefault();
    deser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;
    ProtobufDeserializer<test::Author> deser(client, rule_registry, deser_config);
    auto result_ptr = deser.deserialize(ser_ctx, bytes);
    auto *result = dynamic_cast<const test::Author *>(result_ptr.get());
    ASSERT_NE(result, nullptr);
    verifyProtoAuthor(*result, obj);
}

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategyFallbackToTopic) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("topic1-value", schema, false);

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    auto bytes = ser.serialize(ser_ctx, obj);

    auto deser_config = DeserializerConfig::createDefault();
    ProtobufDeserializer<test::Author> deser(client, rule_registry, deser_config);
    auto result_ptr = deser.deserialize(ser_ctx, bytes);
    auto *result = dynamic_cast<const test::Author *>(result_ptr.get());
    ASSERT_NE(result, nullptr);
    verifyProtoAuthor(*result, obj);
}

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategyFallbackNone) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("topic1-value", schema, false);

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;
    ser_config.subject_name_strategy_config = {
        {FALLBACK_TYPE_CONFIG, "NONE"}};

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    EXPECT_THROW(ser.serialize(ser_ctx, obj), SerializationError);
}

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategyMultipleAssociations) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("subject1", schema, false);
    client->registerSchema("subject2", schema, false);

    auto makeReq = [](const std::string &resource_id,
                      const std::string &subject_name) {
        AssociationCreateOrUpdateRequest r;
        r.setResourceName("topic1");
        r.setResourceNamespace("-");
        r.setResourceId(resource_id);
        r.setResourceType("topic");
        AssociationCreateOrUpdateInfo a;
        a.setSubject(subject_name);
        a.setAssociationType("value");
        r.setAssociations(std::vector<AssociationCreateOrUpdateInfo>{a});
        return r;
    };
    client->createAssociation(makeReq("lkc-123:topic1", "subject1"));
    client->createAssociation(makeReq("lkc-456:topic1", "subject2"));

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    EXPECT_THROW(ser.serialize(ser_ctx, obj), SerializationError);
}

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategyWithKafkaClusterID) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("my-custom-subject", schema, false);

    AssociationCreateOrUpdateRequest req;
    req.setResourceName("topic1");
    req.setResourceNamespace("lkc-my-cluster");
    req.setResourceId("lkc-my-cluster:topic1");
    req.setResourceType("topic");
    AssociationCreateOrUpdateInfo assoc;
    assoc.setSubject("my-custom-subject");
    assoc.setAssociationType("value");
    req.setAssociations(std::vector<AssociationCreateOrUpdateInfo>{assoc});
    client->createAssociation(req);

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;
    ser_config.subject_name_strategy_config = {
        {KAFKA_CLUSTER_ID_CONFIG, "lkc-my-cluster"}};

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;
    auto bytes = ser.serialize(ser_ctx, obj);

    auto deser_config = DeserializerConfig::createDefault();
    deser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;
    deser_config.subject_name_strategy_config = {
        {KAFKA_CLUSTER_ID_CONFIG, "lkc-my-cluster"}};
    ProtobufDeserializer<test::Author> deser(client, rule_registry, deser_config);
    auto result_ptr = deser.deserialize(ser_ctx, bytes);
    auto *result = dynamic_cast<const test::Author *>(result_ptr.get());
    ASSERT_NE(result, nullptr);
    verifyProtoAuthor(*result, obj);
}

TEST(ProtobufTest, ProtoSerdeWithAssociatedNameStrategyCaching) {
    std::vector<std::string> urls = {"mock://"};
    auto client_config = std::make_shared<const ClientConfiguration>(urls);
    auto client = SchemaRegistryClient::newClient(client_config);

    auto obj = makeProtoAuthor();
    Schema schema;
    schema.setSchemaType(std::make_optional<std::string>("PROTOBUF"));
    schema.setSchema(std::make_optional<std::string>(
        protobuf::utils::schemaToString(obj.GetDescriptor()->file())));
    client->registerSchema("my-cached-subject", schema, false);

    AssociationCreateOrUpdateRequest req;
    req.setResourceName("topic1");
    req.setResourceNamespace("-");
    req.setResourceId("lkc-123:topic1");
    req.setResourceType("topic");
    AssociationCreateOrUpdateInfo assoc;
    assoc.setSubject("my-cached-subject");
    assoc.setAssociationType("value");
    req.setAssociations(std::vector<AssociationCreateOrUpdateInfo>{assoc});
    client->createAssociation(req);

    auto ser_config = SerializerConfig::createDefault();
    ser_config.auto_register_schemas = false;
    ser_config.use_schema = SchemaSelector::useLatestVersion();
    ser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;

    auto deser_config = DeserializerConfig::createDefault();
    deser_config.subject_name_strategy_type = SubjectNameStrategyType::Associated;

    auto rule_registry = std::make_shared<RuleRegistry>();
    ProtobufSerializer<test::Author> ser(client, std::nullopt, rule_registry, ser_config);
    ProtobufDeserializer<test::Author> deser(client, rule_registry, deser_config);
    SerializationContext ser_ctx;
    ser_ctx.topic = "topic1";
    ser_ctx.serde_type = SerdeType::Value;
    ser_ctx.serde_format = SerdeFormat::Protobuf;

    for (int i = 0; i < 5; ++i) {
        auto bytes = ser.serialize(ser_ctx, obj);
        auto result_ptr = deser.deserialize(ser_ctx, bytes);
        auto *result = dynamic_cast<const test::Author *>(result_ptr.get());
        ASSERT_NE(result, nullptr);
        verifyProtoAuthor(*result, obj);
    }
}