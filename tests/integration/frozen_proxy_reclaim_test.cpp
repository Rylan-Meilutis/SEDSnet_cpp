// Port of upstream tests/frozen_proxy_reclaim.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "error.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "packet_store.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD

namespace frozen_proxy_reclaim {

using namespace sedsnet;
using relay::Relay;
using relay::RelayConfig;
using router::Router;
using router::RouterConfig;

static std::mutex LOCK;
static std::atomic<size_t> CHECKS{0};

static bool pressure_until_two_payloads_are_reclaimed(size_t, size_t, uint32_t) {
    return CHECKS.fetch_add(1, std::memory_order_relaxed) >= 2;
}

struct Reset {
    Reset() = default;
    Reset(const Reset&) = delete;
    Reset& operator=(const Reset&) = delete;
    ~Reset() {
        memory_admission::set_probe_v2(nullptr);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        packet_store::set_default_store(nullptr);
#endif
    }
};

struct Fixture {
    DataEndpoint ep;
    DataType bulk;
    DataType control;
    std::vector<uint8_t> wire;
};

static Fixture fixture(const std::string& suffix) {
    auto ep = config::register_endpoint_id(DataEndpoint(266702084), "FLIGHT_CONTROLLER", false);
    EXPECT_TRUE(ep.is_ok());
    const std::span<const DataEndpoint> eps(&ep.value(), 1);
    EXPECT_TRUE(config::register_data_type_id(DataType(169036741), "FLIGHT_BUZZER",
                                              MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                              eps, ReliableMode::Ordered, 16)
                    .is_ok());
    auto bulk = config::register_data_type("PROXY_BULK_" + suffix,
                                           MessageElement::Static(64, MessageDataType::UInt8, MessageClass::Data), eps,
                                           ReliableMode::None, 0);
    EXPECT_TRUE(bulk.is_ok());
    auto control = config::register_data_type("PROXY_PRESERVE_" + suffix,
                                              MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                              eps, ReliableMode::None, 201);
    EXPECT_TRUE(control.is_ok());
    // Actual GS -> RF frame from bay-1792362672924079710. RF is a proxy,
    // not the buzzer owner. Schema priority is only16, but the frozen owner
    // contract and fixed one-byte shape qualify as bounded protected work.
    // (Re-encoded in the SEDSnet 7 layout by tools/wire_v6_to_v7.py, then
    // given the SEDSnet 10 origin field, unstamped: 00 00 before the payload.)
    const std::string hex = "2ec597cd5097d78ea20d849a967f0c0742010164422c5af1d8d685ea948889953418800000009861c5e2";
    std::vector<uint8_t> wire;
    for (size_t i = 0; i < hex.size(); i += 2) {
        wire.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    auto decoded = wire_format::unpack_packet(wire);
    EXPECT_TRUE(decoded.is_ok());
    if (decoded.is_ok()) {
        EXPECT_EQ(decoded->data_type(), DataType(169036741));
    }
    auto envelope = wire_format::peek_envelope(wire);
    EXPECT_TRUE(envelope.is_ok());
    if (envelope.is_ok()) {
        EXPECT_EQ(envelope->target_senders.to_vec(), (std::vector<uint64_t>{9644134183172063844ull}));
    }
    return Fixture{*ep, *bulk, *control, std::move(wire)};
}

static Packet packet(DataType ty, DataEndpoint ep, uint64_t t, size_t n) {
    auto out = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "DAQ", t,
                            SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(n, 1)));
    EXPECT_TRUE(out.is_ok());
    return std::move(out).value();
}

static void configure_store(bool arena) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    std::shared_ptr<packet_store::PacketStore> store;
    if (arena) {
        auto made = packet_store::PacketStore::make(8192, 32, 512);
        ASSERT_TRUE(made.is_ok());
        store = std::move(made).value();
    }
    packet_store::set_default_store(std::move(store));
#else
    ASSERT_FALSE(arena);
#endif
}

static void router_proxy_reclaim(bool arena) {
    std::lock_guard<std::mutex> guard(LOCK);
    Reset reset;
    configure_store(arena);
    auto [ep, bulk, control, wire] = fixture("ROUTER");
    auto router = Router::make(RouterConfig::make({}).with_sender("RF"));
    const auto side = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    router->clear_queues();
    for (uint64_t t = 1; t <= 2; ++t) ASSERT_TRUE(router->tx_queue(packet(bulk, ep, t, 64)).is_ok());
    ASSERT_TRUE(router->tx_queue(packet(control, ep, 3, 1)).is_ok());
    EXPECT_EQ(router->export_runtime_stats().queues.tx_len, 3u);
    CHECKS.store(0, std::memory_order_relaxed);
    memory_admission::set_probe_v2(&pressure_until_two_payloads_are_reclaimed);
    auto result = router->rx_packed_queue_from_side(wire, side);
    memory_admission::set_probe_v2(nullptr);
    ASSERT_TRUE(result.is_ok())
        << "a proxy must reclaim bulk for a bounded frozen command even without owning its variable: "
        << result.error().to_string();
    EXPECT_GE(CHECKS.load(std::memory_order_relaxed), 3u);
    const auto queues = router->export_runtime_stats().queues;
    EXPECT_EQ(queues.tx_len, 1u) << "previous protected control survives";
    EXPECT_EQ(queues.rx_len, 1u) << "new frozen control remains queued";
    router->clear_queues();
    ASSERT_TRUE(router->tx_queue(packet(bulk, ep, 4, 64)).is_ok());
    auto corrupt = wire;
    corrupt.back() ^= 1;
    CHECKS.store(0, std::memory_order_relaxed);
    memory_admission::set_probe_v2(&pressure_until_two_payloads_are_reclaimed);
    EXPECT_TRUE(router->rx_packed_queue_from_side(corrupt, side).is_err());
    memory_admission::set_probe_v2(nullptr);
    EXPECT_EQ(router->export_runtime_stats().queues.tx_len, 1u) << "bad CRC cannot evict payloads";
}

static void relay_proxy_reclaim(bool arena) {
    std::lock_guard<std::mutex> guard(LOCK);
    Reset reset;
    configure_store(arena);
    auto [ep, bulk, control, wire] = fixture("RELAY");
    Relay relay(RelayConfig{}.with_sender("RF"), router::make_fn_clock([]() -> uint64_t { return 0; }));
    const auto side = relay.add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    relay.clear_queues();
    for (uint64_t t = 1; t <= 2; ++t) ASSERT_TRUE(relay.rx_from_side(side, packet(bulk, ep, t, 64)).is_ok());
    ASSERT_TRUE(relay.rx_from_side(side, packet(control, ep, 3, 1)).is_ok());
    EXPECT_EQ(relay.export_runtime_stats().queues.rx_len, 3u);
    CHECKS.store(0, std::memory_order_relaxed);
    memory_admission::set_probe_v2(&pressure_until_two_payloads_are_reclaimed);
    auto result = relay.rx_packed_from_side(side, wire);
    memory_admission::set_probe_v2(nullptr);
    ASSERT_TRUE(result.is_ok())
        << "relay-only nodes must give frozen control the same pressure priority as routers: "
        << result.error().to_string();
    EXPECT_GE(CHECKS.load(std::memory_order_relaxed), 3u);
    EXPECT_EQ(relay.export_runtime_stats().queues.rx_len, 2u) << "only old protected and new frozen controls survive";
    relay.clear_queues();
    ASSERT_TRUE(relay.rx_from_side(side, packet(bulk, ep, 4, 64)).is_ok());
    auto corrupt = wire;
    corrupt.back() ^= 1;
    CHECKS.store(0, std::memory_order_relaxed);
    memory_admission::set_probe_v2(&pressure_until_two_payloads_are_reclaimed);
    EXPECT_TRUE(relay.rx_packed_from_side(side, corrupt).is_err());
    memory_admission::set_probe_v2(nullptr);
    EXPECT_EQ(relay.export_runtime_stats().queues.rx_len, 1u) << "bad CRC cannot evict payloads";
}

TEST(FrozenProxyReclaim, RouterProxyAdmitsCapturedFrozenControlByReclaimingOnlyBulk) { router_proxy_reclaim(false); }

TEST(FrozenProxyReclaim, RelayProxyAdmitsCapturedFrozenControlByReclaimingOnlyBulk) { relay_proxy_reclaim(false); }

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(FrozenProxyReclaim, RouterArenaProxyReclaimsPayloadsForCapturedControl) { router_proxy_reclaim(true); }

TEST(FrozenProxyReclaim, RelayArenaProxyReclaimsPayloadsForCapturedControl) { relay_proxy_reclaim(true); }
#endif

static std::atomic<size_t> DISPATCH_ADMISSIONS{0};

static bool refuse_third_control_admission_once(size_t additional, size_t, uint32_t) {
    // The protected estimate of the captured 42-byte frame.
    return additional != 2174 || DISPATCH_ADMISSIONS.fetch_add(1, std::memory_order_seq_cst) != 2;
}

TEST(FrozenProxyReclaim, ProxyPressureRetryWithinReplayWindowIsForwarded) {
    using discovery::build_discovery_topology;
    using discovery::TopologyBoardNode;
    std::lock_guard<std::mutex> guard(LOCK);
    Reset reset;
    auto [ep, bulk, control, wire] = fixture("DISPATCH_RETRY");
    (void)bulk;
    (void)control;
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto now = clock;
    auto router = Router::new_with_clock(
        RouterConfig::make({}).with_sender("RF"),
        router::make_fn_clock([now]() -> uint64_t { return now->load(std::memory_order_seq_cst); }));
    const auto radio = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto forwards = std::make_shared<std::atomic<size_t>>(0);
    auto received = forwards;
    const auto can = router->add_side_packed("can", [received](std::span<const uint8_t> bytes) -> Result<void> {
        auto envelope = wire_format::peek_envelope(bytes);
        if (envelope.is_err()) return Err(std::move(envelope).error());
        if (envelope->ty == DataType(169036741)) received->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });
    const std::vector<TopologyBoardNode> boards{TopologyBoardNode{
        .sender_id = "FC",
        .reachable_endpoints = {ep},
        .reachable_timesync_sources = {},
        .connections = {"RF"},
    }};
    auto topology = build_discovery_topology("FC", 0, boards);
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(router->rx_from_side(*topology, can).is_ok());
    router->clear_queues();
    DISPATCH_ADMISSIONS.store(0, std::memory_order_seq_cst);
    memory_admission::set_probe_v2(&refuse_third_control_admission_once);
    auto first = router->rx_packed_from_side(wire, radio);
    memory_admission::set_probe_v2(nullptr);
    EXPECT_TRUE(first.is_err() && first.error().is(TelemetryError::Kind::Io, "memory pressure"))
        << (first.is_ok() ? std::string("Ok(())") : first.error().to_string())
        << "; admissions=" << DISPATCH_ADMISSIONS.load(std::memory_order_seq_cst);
    EXPECT_EQ(forwards->load(std::memory_order_seq_cst), 0u);
    // Actual failed runs retry at about230ms; pressure refusal must still
    // permit forwarding within the normal replay window once headroom returns.
    clock->store(230, std::memory_order_seq_cst);
    ASSERT_TRUE(router->rx_packed_from_side(wire, radio).is_ok());
    EXPECT_EQ(forwards->load(std::memory_order_seq_cst), 1u)
        << "an unprocessed proxy command was treated as a completed duplicate";
}

}  // namespace frozen_proxy_reclaim

#endif  // SEDSNET_FEATURE_STD
