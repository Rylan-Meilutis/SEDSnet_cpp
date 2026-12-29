// Port of upstream src/tests/relay_restart_transport/liveness.rs: peer
// liveness renewal without periodic refresh bursts (relay_restart_transport.rs
// is a #[cfg(test)] relay_legacy_contracts.rs submodule).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using side_transport::SIDE_TRANSPORT_KIND_COMPACT;

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

Packet announce(std::string_view sender, uint64_t ts, std::span<const DataEndpoint> eps = {}) {
    auto p = discovery::build_discovery_announce(sender, ts, eps);
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

std::atomic<uint64_t> CALLS{0};

}  // namespace

TEST(RelayRestartLiveness, StableNetworkSendsLivenessWithoutPeriodicRouteOrSchemaRefresh) {
    ensure_common_test_schema();
    ManualClock now;
    PacketLog output;
    Relay node(RelayConfig::make().with_sender("STABLE"), now.boxed());
    const auto stable = node.add_side_packet("stable", output.handler());
    const discovery::TopologyBoardNode board{"PEER", {DataEndpoint::named("RADIO")}, {}, {"STABLE"}};
    auto baseline = discovery::build_discovery_topology("PEER", 0, std::span<const discovery::TopologyBoardNode>(&board, 1));
    ASSERT_TRUE(baseline.is_ok());
    auto schema = discovery::build_discovery_schema("PEER", 0);
    ASSERT_TRUE(schema.is_ok());
    ASSERT_TRUE(node.rx_from_side(stable, std::move(baseline).value()).is_ok());
    ASSERT_TRUE(node.rx_from_side(stable, std::move(schema).value()).is_ok());
    ASSERT_TRUE(node.process_rx_queue().is_ok());

    ASSERT_TRUE(node.announce_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    output.clear();
    for (uint64_t ms = 1'000; ms <= 300'000; ms += 1'000) {
        now.set(ms);
        if (ms % 10'000 == 0) {
            ASSERT_TRUE(node.rx_from_side(stable, announce("PEER", ms)).is_ok());
            ASSERT_TRUE(node.process_rx_queue().is_ok());
        }
        ASSERT_TRUE(node.poll_discovery().is_ok());
        ASSERT_TRUE(node.process_tx_queue().is_ok());
    }
    {
        const auto frames = output.snapshot();
        EXPECT_TRUE(frames.size() >= 14 && frames.size() <= 20) << "expected bounded liveness only: " << frames.size();
        bool all_pings = true;
        for (const auto& pkt : frames) {
            all_pings = all_pings && pkt.data_type() == DataType::DISCOVERY_ANNOUNCE && pkt.payload().empty();
        }
        EXPECT_TRUE(all_pings) << "unchanged routes must not be broadcast again, even after 120 seconds";
    }
    const auto new_side = node.add_side_packet("new_link", [](const Packet&) -> Result<void> { return Ok(); });
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    ASSERT_TRUE(node.rx_from_side(new_side, announce("NEW", 300'000, radio)).is_ok());
    ASSERT_TRUE(node.process_rx_queue().is_ok());
    ASSERT_TRUE(node.poll_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    bool topology = false;
    for (const auto& pkt : output.snapshot()) topology = topology || pkt.data_type() == DataType::DISCOVERY_TOPOLOGY;
    EXPECT_TRUE(topology) << "adding a link must still advertise changed topology";
}

TEST(RelayRestartLiveness, OrdinaryNativeAndPackedTrafficRenewOnlyTheMatchingPeer) {
    ensure_common_test_schema();
    ManualClock now;
    Relay node(RelayConfig::make().with_sender("GS"), now.boxed());
    const auto side = node.add_side_packet("CAN", [](const Packet&) -> Result<void> { return Ok(); });
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    for (const char* name : {"LIVE", "SILENT"}) {
        ASSERT_TRUE(node.rx_from_side(side, announce(name, 0, radio)).is_ok());
        ASSERT_TRUE(node.process_rx_queue().is_ok());
    }
    const DataType ty = DataType::named("GPS_DATA");
    for (uint64_t i = 1; i <= 18; ++i) {
        now.set(i * 10'000);
        auto packet = Packet::make(ty, radio, "LIVE", i * 10'000, filled(12, 0));
        ASSERT_TRUE(packet.is_ok());
        if (i % 2 == 0) {
            ASSERT_TRUE(node.rx_from_side(side, packet.value()).is_ok());
            ASSERT_TRUE(node.process_rx_queue().is_ok());
        } else {
            ASSERT_TRUE(node.rx_packed_from_side(side, wire_format::pack_packet(packet.value()).span()).is_ok());
            ASSERT_TRUE(node.process_rx_queue().is_ok());
        }
        ASSERT_TRUE(node.poll_discovery().is_ok());
        auto st = node.core.state.lock();
        const auto* route = st->discovery_routes.find(side);
        ASSERT_NE(route, nullptr) << "active ingress retained";
        EXPECT_EQ(route->announcers.at("LIVE")->last_seen_ms, i * 10'000);
        if (i >= 4) {
            EXPECT_FALSE(route->announcers.contains("SILENT")) << "one peer's traffic cannot renew another peer";
        }
    }
    now.set(211'000);
    ASSERT_TRUE(node.poll_discovery().is_ok());
    {
        auto st = node.core.state.lock();
        const auto* route = st->discovery_routes.find(side);
        EXPECT_FALSE(route != nullptr && route->announcers.contains("LIVE")) << "actual silence must expire the route";
    }
}

TEST(RelayRestartLiveness, DelayedLivenessSendDoesNotCauseAnImmediateRefreshBurst) {
    ensure_common_test_schema();
    ManualClock now;
    auto count = std::make_shared<std::atomic<uint64_t>>(0);
    Relay node(RelayConfig::make().with_sender("LATE"), now.boxed());
    node.add_side_packet("busy", [count](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE) count->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    ASSERT_TRUE(node.announce_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    now.set(20'000);
    ASSERT_TRUE(node.poll_discovery().is_ok());
    now.set(30'000);
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 1u);
    now.set(35'000);
    ASSERT_TRUE(node.poll_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 1u) << "queued timestamp is not the successful transmission time";
    now.set(45'000);
    ASSERT_TRUE(node.poll_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 2u);
}

TEST(RelayRestartLiveness, CompactFramesRefreshLivePeerAtIngressWithoutDispatch) {
    ensure_common_test_schema();
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    auto reg = config::register_data_type_with_description(
        "COMPACT_LIVENESS_RELAY_TEST", "compact ingress test",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), radio, ReliableMode::None, 0);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    struct RemoveTestType {
        DataType ty;
        ~RemoveTestType() { (void)config::remove_data_type(ty); }
    } remove_type{ty};
    ManualClock now;
    Relay node(RelayConfig::make().with_sender("GS"), now.boxed());
    Relay source(RelayConfig::make().with_sender("LIVE"), router::make_fn_clock([] { return uint64_t{0}; }));
    RelaySideOptions opts{};
    opts.header_template_enabled = true;
    opts.point_to_point = true;
    opts.max_frame_bytes = 0;
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const auto side = node.add_side_packed_with_options("CAN", ok, opts);
    const auto tx = source.add_side_packed_with_options("CAN", ok, opts);
    ASSERT_TRUE(node.rx_from_side(side, announce("LIVE", 0, radio)).is_ok());
    ASSERT_TRUE(node.process_rx_queue().is_ok());
    size_t compact = 0;
    std::optional<std::vector<uint8_t>> last_compact;
    auto live_seen = [&]() {
        return node.core.state.lock()->discovery_routes.get().at(side).announcers.at("LIVE")->last_seen_ms;
    };
    for (uint64_t i = 1; i <= 600; ++i) {
        now.set(i * 100);
        auto pkt = Packet::make(ty, radio, "LIVE", i * 100, filled(1, 0));
        ASSERT_TRUE(pkt.is_ok());
        auto raw = shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(pkt.value()));
        auto frames = source.core.encode_side_transport_frames(tx, opts, raw);
        ASSERT_TRUE(frames.is_ok());
        for (const auto& frame : collect_frames(std::move(frames).value())) {
            auto wrapper = side_transport::parse_side_transport_wrapper(frame);
            ASSERT_TRUE(wrapper.is_ok());
            ASSERT_TRUE(wrapper.value().has_value()) << "header templates enabled";
            if (wrapper.value()->first == SIDE_TRANSPORT_KIND_COMPACT) {
                compact += 1;
                last_compact = frame;
            }
            ASSERT_TRUE(node.core.decode_side_transport_frame(side, frame).is_ok());
        }
        EXPECT_EQ(live_seen(), i * 100)
            << "compact data must count even if forwarding bypasses the normal RX dispatcher";
    }
    EXPECT_GT(compact, 500u) << "fixture must exercise actual compact frames: " << compact;
    ASSERT_TRUE(last_compact.has_value()) << "compact fixture";
    const auto last = *last_compact;
    now.set(61'000);
    auto corrupt = last;
    corrupt.back() ^= 1;
    EXPECT_TRUE(node.core.decode_side_transport_frame(side, corrupt).is_err());
    EXPECT_EQ(live_seen(), 60'000u) << "bad CRC is not liveness";
    ProbeReset reset;
    memory_admission::set_probe([](size_t, size_t) { return false; });
    EXPECT_TRUE(node.core.decode_side_transport_frame(side, last).is_err());
    EXPECT_EQ(live_seen(), 61'000u) << "allocation refusal must not turn a live known peer into a stale route";
}

TEST(RelayRestartLiveness, StableNoopPollDoesNotReserveScratchOrShedData) {
    ensure_common_test_schema();
    ManualClock now;
    Relay node(RelayConfig::make().with_sender("QUIET"), now.boxed());
    node.add_side_packet("quiet", [](const Packet&) -> Result<void> { return Ok(); });
    ASSERT_TRUE(node.announce_discovery().is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    ProbeReset reset;
    CALLS.store(0, std::memory_order_relaxed);
    memory_admission::set_probe([](size_t, size_t) {
        CALLS.fetch_add(1, std::memory_order_relaxed);
        return false;
    });
    for (uint64_t ms = 1'000; ms < 10'000; ++ms) {
        now.set(ms);
        auto polled = node.poll_discovery();
        ASSERT_TRUE(polled.is_ok());
        EXPECT_FALSE(polled.value()) << "no metadata is due before liveness deadline";
    }
    EXPECT_EQ(CALLS.load(std::memory_order_relaxed), 0u)
        << "a no-op must not reserve snapshot memory or evict queued traffic";
}
