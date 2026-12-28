// Port of the runtime schema integration tests that need only the schema
// layer (plus packets): tests/runtime_schema_cohesion.rs,
// tests/runtime_schema_process.rs, tests/embedded_dynamic_schema.rs,
// tests/embedded_lookup_cache.rs and tests/embedded_schema_memory.rs.
// Router/Relay/discovery parts are left out (see each test).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "config.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::config;
using packet::Packet;

/// Runs `body` in a child process that re-executes only the current test,
/// so it sees an untouched process-global schema (upstream runs these cases
/// in fresh processes too).
template <class Body>
void run_isolated(Body body) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            body();
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

OwnedDataTypeDefinition owned_type(DataType id, std::string name, MessageElement element,
                                   std::vector<DataEndpoint> eps, ReliableMode reliable, uint8_t priority) {
    OwnedDataTypeDefinition d;
    d.id = id;
    d.name = std::move(name);
    d.element = element;
    d.endpoints = std::move(eps);
    d.reliable = reliable;
    d.priority = priority;
    d.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    return d;
}

bool contains(const std::vector<DataEndpoint>& v, DataEndpoint e) {
    return std::find(v.begin(), v.end(), e) != v.end();
}

// ---- tests/runtime_schema_cohesion.rs ----------------------------------------
// The final Router delivery step is left out (Router layer).

TEST(RuntimeSchemaCohesion, RuntimeDeclarationsAndComplementaryCatalogsFormOneRoutableSchema) {
    for (const auto& definition : export_schema().endpoints) {
        if (definition.id.value >= 200 && definition.id.value <= 202) {
            EXPECT_EQ(DataEndpoint::identity(definition.name), definition.id);
        }
    }
    for (const auto& definition : export_schema().types) {
        if (definition.id.value <= 18) EXPECT_EQ(DataType::identity(definition.name), definition.id);
    }

    auto a_r = register_endpoint("COHESION_A", false);
    ASSERT_TRUE(a_r.is_ok());
    DataEndpoint a = a_r.value();
    DataEndpoint b = DataEndpoint::identity("COHESION_B");
    EXPECT_FALSE(endpoint_exists(b));
    MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    DataEndpoint a_eps[] = {a};
    auto ty_r = register_data_type("COHESION_FLOW", element, a_eps, ReliableMode::None, 10);
    ASSERT_TRUE(ty_r.is_ok());
    DataType ty = ty_r.value();
    EXPECT_EQ(ty, DataType::identity("COHESION_FLOW"));
    EXPECT_EQ(a, DataEndpoint::identity("COHESION_A"));
    const float v25[] = {2.5f};
    auto before_r = Packet::from_f32_slice(ty, v25, a_eps, 123);
    ASSERT_TRUE(before_r.is_ok());
    const Packet& before = before_r.value();
    uint64_t receipt = before.packet_id();

    OwnedRuntimeSchemaSnapshot fragment;
    fragment.types.push_back(owned_type(ty, "COHESION_FLOW", element, {b}, ReliableMode::None, 12));
    auto report = merge_owned_schema_snapshot_with_budget(fragment, 65536);
    ASSERT_TRUE(report.is_ok());
    EXPECT_TRUE(report.value().changed());
    auto merged = data_type_definition(ty);
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(merged->priority, 12);
    EXPECT_EQ(merged->endpoints.size(), 2u);
    EXPECT_TRUE(contains(merged->endpoints, a) && contains(merged->endpoints, b));
    EXPECT_FALSE(endpoint_exists(b));
    EXPECT_EQ(before.packet_id(), receipt);
    auto decoded = wire_format::unpack_packet(wire_format::pack_packet(before).span());
    ASSERT_TRUE(decoded.is_ok());
    ASSERT_EQ(decoded.value().endpoints().size(), 1u);
    EXPECT_EQ(decoded.value().endpoints()[0], a);
    EXPECT_EQ(decoded.value().packet_id(), receipt);
    EXPECT_EQ(decoded.value().data_as_f32().value(), std::vector<float>{2.5f});

    DataEndpoint b_eps[] = {b};
    const float v35[] = {3.5f};
    auto unresolved_r = Packet::from_f32_slice(ty, v35, b_eps, 124);
    ASSERT_TRUE(unresolved_r.is_ok());
    uint64_t unresolved_receipt = unresolved_r.value().packet_id();
    auto unresolved = wire_format::unpack_packet(wire_format::pack_packet(unresolved_r.value()).span());
    ASSERT_TRUE(unresolved.is_ok());
    ASSERT_EQ(unresolved.value().endpoints().size(), 1u);
    EXPECT_EQ(unresolved.value().endpoints()[0], b);
    auto b_reg = register_endpoint("COHESION_B", false);
    ASSERT_TRUE(b_reg.is_ok());
    EXPECT_EQ(b_reg.value(), b);
    EXPECT_EQ(unresolved.value().packet_id(), unresolved_receipt);

    auto effective = export_schema();
    EXPECT_EQ(std::count_if(effective.types.begin(), effective.types.end(), [&](const auto& t) { return t.id == ty; }),
              1);
    auto found = std::find_if(effective.types.begin(), effective.types.end(), [&](const auto& t) { return t.id == ty; });
    ASSERT_NE(found, effective.types.end());
    EXPECT_EQ(*found, *merged);
    size_t retained = schema_bytes_used();
    auto again = merge_owned_schema_snapshot_with_budget(fragment, 65536);
    ASSERT_TRUE(again.is_ok());
    EXPECT_FALSE(again.value().changed());
    EXPECT_EQ(schema_bytes_used(), retained);
}

// ---- tests/runtime_schema_process.rs -----------------------------------------
// Upstream runs three processes that exchange discovery schema packets and
// ends with Router delivery. The discovery/Router layers are out of scope
// here; this keeps the receive role's schema assertions, merging the two
// senders' declarations directly.

TEST(RuntimeSchemaProcess, ReceiverMergesComplementarySenderSchemas) {
    DataEndpoint a = DataEndpoint::identity("PROCESS_SCHEMA_A");
    DataEndpoint b = DataEndpoint::identity("PROCESS_SCHEMA_B");
    DataType ty = DataType::identity("PROCESS_SCHEMA_FLOW");
    MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    EXPECT_FALSE(data_type_exists(ty));
    auto node = [&](const char* name, DataEndpoint ep, uint8_t priority) {
        OwnedRuntimeSchemaSnapshot s;
        s.endpoints.push_back(OwnedEndpointDefinition{ep, name, "", false});
        s.types.push_back(owned_type(ty, "PROCESS_SCHEMA_FLOW", element, {ep}, ReliableMode::None, priority));
        return s;
    };
    // Node a knows the type (its own declaration) and addresses b, which it
    // has never heard of.
    ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(node("PROCESS_SCHEMA_A", a, 10), 65536).is_ok());
    EXPECT_FALSE(endpoint_exists(b));
    DataEndpoint b_eps[] = {b};
    const float v[] = {7.5f};
    auto packet = Packet::from_f32_slice(ty, v, b_eps, 123);
    ASSERT_TRUE(packet.is_ok());
    auto bytes = wire_format::pack_packet(packet.value());
    uint64_t expected = packet.value().packet_id();
    auto before = wire_format::unpack_packet(bytes.span());
    ASSERT_TRUE(before.is_ok());
    ASSERT_EQ(before.value().endpoints().size(), 1u);
    EXPECT_EQ(before.value().endpoints()[0], b);
    EXPECT_EQ(before.value().packet_id(), expected);
    ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(node("PROCESS_SCHEMA_B", b, 20), 65536).is_ok());
    auto definition = data_type_definition(ty);
    ASSERT_TRUE(definition.has_value());
    EXPECT_EQ(definition->priority, 20);
    EXPECT_TRUE(contains(definition->endpoints, a) && contains(definition->endpoints, b));
    EXPECT_EQ(definition->endpoints.size(), 2u);
    auto after = wire_format::unpack_packet(bytes.span());
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(after.value().packet_id(), expected);
}

#if !SEDSNET_FEATURE_STD

// ---- tests/embedded_dynamic_schema.rs ----------------------------------------
// Upstream delivers each snapshot through a Router and a Relay as a
// discovery schema packet; here the snapshots are merged directly. The
// re-advertisement check (decode_discovery_schema of build_discovery_schema)
// and the flash-alias replacement loops (they need the generated flash
// catalog) are left out.

TEST(EmbeddedDynamicSchema, ExistingFirmwareLearnsSchemaAdditions) {
    run_isolated([] {
        EXPECT_EQ(schema_bytes_used(), 0u);
        const char* names[] = {"FUTURE_ANALOG_A", "FUTURE_ANALOG_B"};
        for (uint32_t index = 0; index < 2; ++index) {
            DataEndpoint ep(9000 + index);
            DataType ty(9000 + index);
            OwnedRuntimeSchemaSnapshot snapshot;
            snapshot.endpoints.push_back(
                OwnedEndpointDefinition{ep, "FUTURE_DEST_" + std::to_string(index), "", false});
            snapshot.types.push_back(owned_type(ty, names[index],
                                                MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
                                                {ep}, ReliableMode::None, 10));
            EXPECT_FALSE(data_type_exists(ty));
            auto learned = merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX);
            EXPECT_TRUE(learned.is_ok());
            EXPECT_EQ(data_type_definition(ty), snapshot.types[0]);
            EXPECT_EQ(endpoint_definition(ep), snapshot.endpoints[0]);
            EXPECT_EQ(DataType::try_named(names[index]), ty);
            size_t retained = schema_bytes_used();
            EXPECT_TRUE(retained > 0 && retained < 8192);
            auto report = merge_owned_schema_snapshot_with_budget(snapshot, retained);
            EXPECT_TRUE(report.is_ok() && !report.value().changed());
            EXPECT_EQ(schema_bytes_used(), retained);
            auto rejected = snapshot;
            rejected.endpoints[0].id = DataEndpoint(9100 + index);
            rejected.endpoints[0].name += "_REJECTED";
            EXPECT_TRUE(merge_owned_schema_snapshot_with_budget(rejected, retained).is_err());
            EXPECT_FALSE(endpoint_exists(DataEndpoint(9100 + index)));
            EXPECT_EQ(schema_bytes_used(), retained);
        }
        auto exported = export_schema();
        for (const char* name : names) {
            EXPECT_TRUE(std::any_of(exported.types.begin(), exported.types.end(),
                                    [&](const auto& d) { return d.name == name; }));
        }
    });
}

// ---- tests/embedded_lookup_cache.rs ------------------------------------------
// Upstream warms the compiled (flash) lookup of GPS_DATA; the C++ build has
// no generated flash catalog, so the definition is learned first and the
// same warm-up / overlay-replacement sequence runs on it.

TEST(EmbeddedLookupCache, LookupWarmupDoesNotHideOverlayMetadataUpdates) {
    DataType id = DataType::identity("LOOKUP_CACHE_GPS_DATA");
    OwnedRuntimeSchemaSnapshot seed;
    seed.types.push_back(owned_type(id, "LOOKUP_CACHE_GPS_DATA",
                                    MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                                    {DataEndpoint::DISCOVERY}, ReliableMode::None, 40));
    seed.types[0].description = "position";
    ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(seed, SIZE_MAX).is_ok());
    auto original = data_type_definition(id);
    ASSERT_TRUE(original.has_value());
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(data_type_definition(id), original);
        EXPECT_TRUE(data_type_exists(id));
        for (const auto& definition : export_schema().types) EXPECT_TRUE(data_type_exists(definition.id));
    }
    auto changed = *original;
    changed.priority = static_cast<uint8_t>(original->priority + 1);
    changed.description += " learned overlay";
    OwnedRuntimeSchemaSnapshot update;
    update.types.push_back(changed);
    auto report = merge_owned_schema_snapshot_with_budget(update, SIZE_MAX);
    ASSERT_TRUE(report.is_ok());
    EXPECT_EQ(report.value().types_replaced, 1u);
    auto merged = data_type_definition(id);
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(merged->priority, changed.priority);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(data_type_definition(id), merged);
        EXPECT_EQ(message_priority(id), changed.priority);
        EXPECT_TRUE(data_type_exists(id));
    }
}

// ---- tests/embedded_schema_memory.rs -----------------------------------------
// `embedded_schema_encodes_directly_into_one_large_allocation` (allocation
// counting through discovery/Router/Relay) is left out; the GPS_DATA and
// allocation-count half of the named-lookup test needs the flash catalog and
// a counting allocator.

TEST(EmbeddedSchemaMemory, NamedIdLookupUsesRetainedSchemaStorage) {
    run_isolated([] {
        auto schema = export_schema();
        for (const auto& def : schema.endpoints) {
            EXPECT_TRUE(endpoint_exists(def.id)) << "missing " << def.name;
            EXPECT_EQ(endpoint_definition(def.id), def);
        }
        for (const auto& def : schema.types) {
            EXPECT_TRUE(data_type_exists(def.id)) << "missing " << def.name;
            EXPECT_EQ(data_type_definition(def.id), def);
        }
        EXPECT_FALSE(endpoint_exists(DataEndpoint(UINT32_MAX)));
        EXPECT_FALSE(data_type_exists(DataType(UINT32_MAX)));
        EXPECT_EQ(schema_bytes_used(), 0u) << "flash schema must not consume the runtime RAM budget";
        for (int i = 0; i < 1000; ++i) {
            EXPECT_EQ(DataType::try_named("SEDSNET_DISCOVERY_SCHEMA"), DataType::DISCOVERY_SCHEMA);
            EXPECT_EQ(DataEndpoint::try_named("SEDSNET_DISCOVERY"), DataEndpoint::DISCOVERY);
            EXPECT_EQ(DataType::try_named("ID_LOOKUP_MISSING"), std::nullopt);
        }
    });
}

TEST(EmbeddedSchemaMemory, SchedulingMetadataFollowsReplacedRuntimeDefinitions) {
    DataType ty = DataType::identity("LIVE_EMBEDDED_DELIVERY_META");
    EXPECT_EQ(message_priority(ty), 0);
    EXPECT_EQ(reliable_mode(ty), ReliableMode::None);
    OwnedRuntimeSchemaSnapshot first;
    first.types.push_back(owned_type(ty, "LIVE_EMBEDDED_DELIVERY_META",
                                     MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                     {DataEndpoint::DISCOVERY}, ReliableMode::Unordered, 123));
    ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(first, SIZE_MAX).is_ok());
    EXPECT_EQ(message_priority(ty), 123);
    EXPECT_EQ(reliable_mode(ty), ReliableMode::Unordered);
    for (auto [mode, priority] : {std::pair<ReliableMode, uint8_t>{ReliableMode::Unordered, 231},
                                  {ReliableMode::Ordered, 241},
                                  {ReliableMode::None, 0}}) {
        auto definition = data_type_definition(ty);
        ASSERT_TRUE(definition.has_value());
        definition->reliable = mode;
        definition->priority = priority;
        OwnedRuntimeSchemaSnapshot update;
        update.types.push_back(*definition);
        ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(update, SIZE_MAX).is_ok());
        auto current = data_type_definition(ty);
        ASSERT_TRUE(current.has_value());
        EXPECT_EQ(reliable_mode(ty), current->reliable);
        EXPECT_EQ(is_reliable_type(ty), current->reliable != ReliableMode::None);
        EXPECT_EQ(message_priority(ty), current->priority);
        if (mode == ReliableMode::Unordered && priority == 231) EXPECT_EQ(current->priority, 231);
    }
}

#endif  // !SEDSNET_FEATURE_STD

}  // namespace
