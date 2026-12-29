// Port of upstream src/tests/shared_routing_roles.rs.
#include "routing_support.hpp"

#include <array>
#include <memory>
#include <mutex>
#include <vector>

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using routing_config::RoutingRole;

struct Capture {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> lk(m);
        frames.emplace_back(b.begin(), b.end());
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> lk(m);
        return frames;
    }
    void clear() {
        std::lock_guard<std::mutex> lk(m);
        frames.clear();
    }
};

Result<void> ok_frame(std::span<const uint8_t>) { return Ok(); }

Packet gps_packet() {
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const std::array<uint8_t, 12> zeros{};
    return Packet::make(DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&ep, 1), "SOURCE", 123,
                        sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(zeros)))
        .value();
}

TEST(RoutingSharedRoutingRoles, RelayRoleAllocatesNoLocalServicesAndCannotOriginateApplicationData) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::relay(), zero_clock());
    EXPECT_EQ(node->cfg.role, RoutingRole::Relay);
    EXPECT_EQ(node->state.lock()->local_services, nullptr);
    EXPECT_FALSE(node->invalidate_network_variable_cache(DataType::named("GPS_DATA")));
    EXPECT_EQ(node->clear_network_variable_caches(), 0u);
    EXPECT_EQ(node->state.lock()->local_services, nullptr);
    EXPECT_EQ(node->isr_rx_queue, nullptr);
    EXPECT_EQ(node->cfg.local, nullptr);
#if SEDSNET_FEATURE_TIMESYNC
    EXPECT_EQ(node->timesync, nullptr);
    EXPECT_FALSE(node->network_time().has_value());
    {
        auto polled = node->poll_timesync();
        ASSERT_TRUE(polled.is_ok());
        EXPECT_FALSE(polled.value());
    }
#endif
    EXPECT_TRUE(node->address_book().empty());
    const Packet packet = gps_packet();
    const auto wire = wire_format::pack_packet(packet);
    const std::array<uint8_t, 12> zeros{};
    const std::span<const uint8_t> data(zeros);
    const Result<void> results[] = {
        node->tx(packet),
        node->try_tx_queue(packet),
        node->tx_queue(packet),
        node->tx_packed(wire),
        node->tx_packed_queue(wire),
        node->log<uint8_t>(DataType::named("GPS_DATA"), data),
        node->log_queue<uint8_t>(DataType::named("GPS_DATA"), data),
    };
    for (const auto& result : results) {
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(result.error().kind(), TelemetryError::Kind::PermissionDenied);
    }
    const auto stats = node->export_runtime_stats();
    EXPECT_EQ(stats.queues.tx_len, 0u);
    EXPECT_EQ(stats.reliable.end_to_end_pending_count, 0u);
    EXPECT_EQ(node->state.lock()->local_cache_bytes(), 0u);
}

TEST(RoutingSharedRoutingRoles, RelayRoleForwardsThroughSharedEngineAndKeepsProtocolControlEnabled) {
    ensure_common_test_schema();
    auto node = Router::new_with_clock(RouterConfig::relay(), StepClock::new_box(100, 0));
    auto sent = std::make_shared<Capture>();
    const RouterSideId ingress = node->add_side_packed("ingress", ok_frame);
    node->add_side_packed("egress", [sent](std::span<const uint8_t> bytes) -> Result<void> {
        sent->push(bytes);
        return Ok();
    });
    ASSERT_TRUE(node->announce_discovery().is_ok());
    ASSERT_TRUE(node->process_all_queues().is_ok());
    {
        bool any = false;
        for (const auto& bytes : sent->snapshot()) {
            auto p = wire_format::unpack_packet(bytes);
            any = any || (p.is_ok() && discovery::is_discovery_type(p.value().data_type()));
        }
        EXPECT_TRUE(any);
    }
    sent->clear();
    const Packet packet = gps_packet();
    const uint64_t id = packet.packet_id();
    ASSERT_TRUE(node->rx_queue_from_side(packet, ingress).is_ok());
    EXPECT_EQ(node->export_runtime_stats().queues.rx_len, 1u);
    node->set_sender("RENAMED_RELAY");
    EXPECT_EQ(std::string_view(node->sender()), "RENAMED_RELAY");
    EXPECT_TRUE(node->address_book().empty());
    EXPECT_EQ(node->export_runtime_stats().queues.rx_len, 1u);
    ASSERT_TRUE(node->process_all_queues().is_ok());
    {
        bool any = false;
        for (const auto& bytes : sent->snapshot()) {
            auto p = wire_format::unpack_packet(bytes);
            any = any || (p.is_ok() && p.value().packet_id() == id);
        }
        EXPECT_TRUE(any);
    }
    EXPECT_EQ(node->state.lock()->local_services, nullptr);
}

TEST(RoutingSharedRoutingRoles, RepeatedProtocolCatalogCannotAmplifyAcrossParallelBridges) {
    ensure_common_test_schema();
    for (bool relay_role : {false, true}) {
        for (bool packed : {false, true}) {
            RouterConfig cfg = relay_role ? RouterConfig::relay() : RouterConfig{}.with_sender("BRIDGE");
            auto node = Router::new_with_clock(std::move(cfg), zero_clock());
            const RouterSideId ingress = node->add_side_packed("ingress", ok_frame);
            auto sent = std::make_shared<Capture>();
            const RouterSideId egress = node->add_side_packed("shared-egress", [sent](std::span<const uint8_t> bytes) -> Result<void> {
                sent->push(bytes);
                return Ok();
            });
            const DataEndpoint radio = DataEndpoint::named("RADIO");
            for (const char* peer : {"SINK_A", "SINK_B"}) {
                ASSERT_TRUE(node->rx_queue_from_side(
                                    discovery::build_discovery_announce(peer, 0, std::span<const DataEndpoint>(&radio, 1)).value(),
                                    egress)
                                .is_ok());
                ASSERT_TRUE(node->drain_queues_with_timeout(0).is_ok());
            }
            const Packet catalog = discovery::build_discovery_schema("SOURCE", 0).value();
            const uint64_t id = catalog.packet_id();
            const auto wire = wire_format::pack_packet(catalog);
            auto deliver = [&] {
                if (packed) {
                    ASSERT_TRUE(node->rx_packed_queue_from_side(wire.span(), ingress).is_ok());
                } else {
                    ASSERT_TRUE(node->rx_queue_from_side(catalog, ingress).is_ok());
                }
                ASSERT_TRUE(node->drain_queues_with_timeout(0).is_ok());
            };
            deliver();
            auto count = [&] {
                size_t n = 0;
                for (const auto& b : sent->snapshot()) {
                    auto p = wire_format::unpack_packet(b);
                    if (p.is_ok() && p.value().packet_id() == id) ++n;
                }
                return n;
            };
            EXPECT_EQ(count(), 1u) << "first complete catalog must still cross the bridge";
            for (int i = 0; i < 16; ++i) deliver();
            EXPECT_EQ(count(), 1u) << "protocol catalog echoes are not application owner retries: role=" << relay_role
                                   << " packed=" << packed;
            EXPECT_EQ(node->export_runtime_stats().queues.rx_len, 0u);
            EXPECT_EQ(node->export_runtime_stats().queues.tx_len, 0u);
        }
    }
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
