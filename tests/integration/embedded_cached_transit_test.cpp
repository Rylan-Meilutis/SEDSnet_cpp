// Port of upstream tests/embedded_cached_transit.rs. The harness is single
// threaded; upstream's no-op telemetry_lock/telemetry_unlock hooks ("The
// real board supplies recursive RTOS locks") are in telemetry_lock_hooks.cpp.
#include <gtest/gtest.h>

#include "config.hpp"

#if !SEDSNET_FEATURE_STD

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

namespace embedded_cached_transit {

using namespace sedsnet;
using discovery::TopologyBoardNode;
using relay::Relay;
using relay::RelaySideOptions;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

static bool only_cached(size_t additional, size_t largest, uint32_t work) {
    return work == memory_admission::WORK_CACHED_TRANSIT && additional <= 1280 && largest <= 256;
}

/// `enum Bridge { Router(Box<Router>, input, output), Relay(Box<Relay>, input, output) }`.
struct Bridge {
    std::shared_ptr<Router> router;
    std::unique_ptr<Relay> relay;
    size_t input = 0;
    size_t output = 0;

    Result<void> receive(std::span<const uint8_t> bytes) const {
        if (router) return router->rx_packed_queue_from_side(bytes, input);
        return relay->rx_packed_from_side(input, bytes);
    }
    void learn_output(const Packet& p) const {
        if (router) {
            ASSERT_TRUE(router->rx_from_side(p, output).is_ok());
        } else {
            ASSERT_TRUE(relay->rx_from_side(output, p).is_ok());
        }
    }
    void learn_input(const Packet& p) const {
        if (router) {
            ASSERT_TRUE(router->rx_from_side(p, input).is_ok());
        } else {
            ASSERT_TRUE(relay->rx_from_side(input, p).is_ok());
        }
    }
    Result<void> drain() const {
        if (router) return router->drain_queues_with_timeout(0);
        return relay->drain_queues_with_timeout(0);
    }
};

static Packet packet(DataType ty, DataEndpoint ep, const char* sender, uint64_t timestamp) {
    const float value = static_cast<float>(timestamp);
    uint8_t le[4];
    std::memcpy(le, &value, 4);  // f32::to_le_bytes (little-endian host)
    const DataEndpoint eps[] = {ep};
    auto made = Packet::make(ty, eps, sender, timestamp, SharedSlice<uint8_t>::copy_from(le));
    if (made.is_err()) std::abort();
    return made.value();
}

static std::vector<uint8_t> packed(const Packet& p) {
    auto bytes = wire_format::pack_packet(p);
    return std::vector<uint8_t>(bytes.span().begin(), bytes.span().end());
}

static bool is_memory_pressure(const Result<void>& r) {
    return r.is_err() && r.error() == TelemetryError::Io("memory pressure");
}

static void exercise(bool use_relay) {
    memory_admission::set_probe(nullptr);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto store_made = packet_store::PacketStore::make(2048, 16, 512);
    ASSERT_TRUE(store_made.is_ok());
    std::shared_ptr<packet_store::PacketStore> store = store_made.value();
    packet_store::set_default_store(store);
#endif
    const std::string suffix = use_relay ? "RELAY" : "ROUTER";
    auto ep_made = config::register_endpoint_with_description("CACHE_SINK_" + suffix, "", false);
    ASSERT_TRUE(ep_made.is_ok());
    const DataEndpoint ep = ep_made.value();
    const DataEndpoint eps[] = {ep};
    std::array<DataType, 3> types{};
    for (size_t i = 0; i < 3; ++i) {
        auto ty = config::register_data_type_with_description(
            "CACHE_" + suffix + "_" + std::to_string(i), "",
            MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None, 0);
        ASSERT_TRUE(ty.is_ok());
        types[i] = ty.value();
    }
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto tick = [clock] { return clock->load(std::memory_order_relaxed); };
    auto count_output = [sent](std::span<const uint8_t>) -> Result<void> {
        sent->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    };
    auto ignore = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    auto bridge = std::make_unique<Bridge>();
    if (use_relay) {
        bridge->relay = std::make_unique<Relay>(router::make_fn_clock(tick));
        RelaySideOptions opts = RelaySideOptions{}.with_small_packet_transport(64);
        opts.max_side_transport_templates = 1;
        bridge->input = bridge->relay->add_side_packed_with_options("can", ignore, opts);
        bridge->output = bridge->relay->add_side_packed_with_options("uart", count_output, opts);
    } else {
        bridge->router = Router::new_with_clock(RouterConfig{}, router::make_fn_clock(tick));
        bridge->router->set_sender("GATEWAY");
        RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(64);
        opts.max_side_transport_templates = 1;
        bridge->input = bridge->router->add_side_packed_with_options("can", ignore, opts);
        bridge->output = bridge->router->add_side_packed_with_options("uart", count_output, opts);
    }
    const TopologyBoardNode gs{"GS", {ep}, {}, {}};
    auto topology = discovery::build_discovery_topology("GS", 0, std::span<const TopologyBoardNode>(&gs, 1));
    ASSERT_TRUE(topology.is_ok());
    ASSERT_NO_FATAL_FAILURE(bridge->learn_output(topology.value()));
    ASSERT_TRUE(bridge->drain().is_ok());
    ASSERT_TRUE(bridge->receive(packed(packet(types[0], ep, "DAQ", 0))).is_ok());
    ASSERT_TRUE(bridge->drain().is_ok());
    auto announce = discovery::build_discovery_announce("DAQ", 0, {});
    ASSERT_TRUE(announce.is_ok());
    ASSERT_NO_FATAL_FAILURE(bridge->learn_input(announce.value()));
    ASSERT_TRUE(bridge->drain().is_ok());
    ASSERT_TRUE(bridge->receive(packed(packet(types[1], ep, "DAQ", 0))).is_ok());
    ASSERT_TRUE(bridge->drain().is_ok());
    const size_t before = sent->load(std::memory_order_relaxed);
    memory_admission::set_probe_v2(only_cached);
    for (uint64_t timestamp = 1; timestamp <= 32; ++timestamp) {
        ASSERT_TRUE(bridge->receive(packed(packet(types[0], ep, "DAQ", timestamp))).is_ok());
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        ASSERT_GT(store->stats().live_handles, 0u) << "compact test must exercise an active packet arena";
#endif
        ASSERT_TRUE(bridge->drain().is_ok());
    }
    EXPECT_EQ(sent->load(std::memory_order_relaxed) - before, 32u)
        << suffix << ": evicted optional dictionary must not stop warm data";
    const auto cold = packed(packet(types[2], ep, "DAQ", 99));
    EXPECT_TRUE(is_memory_pressure(bridge->receive(cold)));
    const auto unknown = packed(packet(types[0], ep, "UNKNOWN", 99));
    EXPECT_TRUE(is_memory_pressure(bridge->receive(unknown)));
    auto invalid = packed(packet(types[0], ep, "DAQ", 99));
    invalid.back() ^= 1;
    EXPECT_TRUE(bridge->receive(invalid).is_err());
    ASSERT_TRUE(bridge->receive(packed(packet(types[0], ep, "DAQ", 100))).is_ok());
    clock->store(200000, std::memory_order_relaxed);
    EXPECT_TRUE(is_memory_pressure(bridge->drain()));
    memory_admission::set_probe(nullptr);
    bridge.reset();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_EQ(store->stats().live_handles, 0u);
    packet_store::set_default_store(nullptr);
#endif
}

TEST(EmbeddedCachedTransit, NoStdRouterAndRelaySurviveDictionaryEvictionUnderPressure) {
    ASSERT_NO_FATAL_FAILURE(exercise(false));
    ASSERT_NO_FATAL_FAILURE(exercise(true));
}

}  // namespace embedded_cached_transit

#endif  // !SEDSNET_FEATURE_STD
