// Port of upstream tests/runtime_schema_cohesion.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::config;
using packet::Packet;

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

    auto received = std::make_shared<std::atomic<size_t>>(0);
    auto count = received;
    std::vector<router::EndpointHandler> handlers;
    handlers.push_back(router::EndpointHandler::new_packet_handler(a, [count](const Packet& packet) -> Result<void> {
        EXPECT_EQ(packet.data_as_f32().value(), std::vector<float>{2.5f});
        count->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    auto router = router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                                 router::make_fn_clock([]() -> uint64_t { return 0; }));
    auto side = router->add_side_packed("peer", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_TRUE(router->rx_packed_from_side(wire_format::pack_packet(before).span(), side).is_ok());
    EXPECT_EQ(received->load(std::memory_order_relaxed), 1u);
}

}  // namespace
