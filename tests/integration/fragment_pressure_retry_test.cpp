// Port of upstream tests/fragment_pressure_retry.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "packet_store.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "side_chunk.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD

namespace fragment_pressure_retry {

using namespace sedsnet;
using discovery::build_discovery_topology;
using discovery::TopologyBoardNode;
using relay::Relay;
using relay::RelayConfig;
using relay::RelaySideOptions;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

static std::mutex LOCK;
static std::atomic<bool> ALLOW{true};

static bool probe(size_t, size_t) { return ALLOW.load(std::memory_order_seq_cst); }

struct Reset {
    Reset() = default;
    Reset(const Reset&) = delete;
    Reset& operator=(const Reset&) = delete;
    ~Reset() {
        memory_admission::set_probe(nullptr);
        ALLOW.store(true, std::memory_order_seq_cst);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        packet_store::set_default_store(nullptr);
#endif
    }
};

struct Fixture {
    DataEndpoint ep;
    DataType ty;
    Packet packet;
};

static Fixture fixture(const std::string& suffix) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto store = packet_store::PacketStore::make(65536, 512, 4096);
    EXPECT_TRUE(store.is_ok());
    packet_store::set_default_store(std::move(store).value());
#endif
    auto ep = config::register_endpoint("FRAGMENT_PRESSURE_" + suffix, false);
    EXPECT_TRUE(ep.is_ok());
    auto ty = config::register_data_type("FRAGMENT_PRESSURE_VALUE_" + suffix,
                                         MessageElement::Static(1024, MessageDataType::UInt8, MessageClass::Data),
                                         std::span<const DataEndpoint>(&ep.value(), 1), ReliableMode::None, 0);
    EXPECT_TRUE(ty.is_ok());
    uint32_t rng = 19;
    std::vector<uint8_t> bytes;
    bytes.reserve(1024);
    for (int i = 0; i < 1024; ++i) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        bytes.push_back(static_cast<uint8_t>(rng));
    }
    auto packet = Packet::make(*ty, std::span<const DataEndpoint>(&ep.value(), 1), "GB", 1,
                               SharedSlice<uint8_t>::from_vector(std::move(bytes)));
    EXPECT_TRUE(packet.is_ok());
    return Fixture{*ep, *ty, std::move(packet).value()};
}

static Packet baseline(DataEndpoint ep) {
    const std::vector<TopologyBoardNode> boards{TopologyBoardNode{
        .sender_id = "GS",
        .reachable_endpoints = {ep},
        .reachable_timesync_sources = {},
        .connections = {"GB"},
    }};
    auto out = build_discovery_topology("GS", 0, boards);
    EXPECT_TRUE(out.is_ok());
    return std::move(out).value();
}

static void check_fragments(const std::vector<std::vector<uint8_t>>& frames, const Packet& packet) {
    ASSERT_GT(frames.size(), 2u) << "test must exercise fragmented transfer";
    std::vector<uint8_t> bytes;
    const auto first = side_chunk::parse_chunk(frames[0]);
    ASSERT_TRUE(first.has_value());
    for (size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        const auto parsed = side_chunk::parse_chunk(frame);
        ASSERT_TRUE(parsed.has_value());
        const auto& [transfer, index, total, payload] = *parsed;
        EXPECT_EQ(size_t{index}, i) << "accepted fragments were retransmitted or skipped";
        EXPECT_EQ(size_t{total}, frames.size());
        EXPECT_EQ(transfer, std::get<0>(*first)) << "transfer identity changed while deferred";
        const size_t n = frame.size();
        const uint32_t trailer = uint32_t{frame[n - 4]} | (uint32_t{frame[n - 3]} << 8) |
                                 (uint32_t{frame[n - 2]} << 16) | (uint32_t{frame[n - 1]} << 24);
        EXPECT_EQ(crc32::crc32_software(std::span<const uint8_t>(frame.data(), n - 4)), trailer);
        bytes.insert(bytes.end(), payload.begin(), payload.end());
    }
    auto decoded = wire_format::unpack_packet(bytes);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->data_type(), packet.data_type());
    EXPECT_TRUE(std::ranges::equal(decoded->payload(), packet.payload()));
}

TEST(FragmentPressureRetry, RouterRetainsATransferWhenNextFragmentCannotBeAdmitted) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto [ep, ty, packet] = fixture("ROUTER");
    (void)ty;
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto now = clock;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GB"),
                                         router::make_fn_clock([now]() -> uint64_t { return now->load(std::memory_order_seq_cst); }));
    auto frames_mutex = std::make_shared<std::mutex>();
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto stopped = std::make_shared<std::atomic<bool>>(false);
    RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(64);
    opts.header_template_enabled = false;
    const auto side = router->add_side_packed_with_options(
        "uart",
        [frames_mutex, frames, once = stopped](std::span<const uint8_t> frame) -> Result<void> {
            {
                std::lock_guard<std::mutex> guard(*frames_mutex);
                frames->emplace_back(frame.begin(), frame.end());
            }
            if (!once->exchange(true, std::memory_order_seq_cst)) ALLOW.store(false, std::memory_order_seq_cst);
            return Ok();
        },
        opts);
    ASSERT_TRUE(router->rx_from_side(baseline(ep), side).is_ok());
    router->clear_queues();
    {
        std::lock_guard<std::mutex> guard(*frames_mutex);
        frames->clear();
    }
    stopped->store(false, std::memory_order_seq_cst);
    ALLOW.store(true, std::memory_order_seq_cst);
    ASSERT_TRUE(router->tx_queue(packet).is_ok());
    memory_admission::set_probe(&probe);
    auto result = router->dispatch_tx_queue_with_timeout(0);
    EXPECT_TRUE(result.is_ok()) << "workspace pressure must defer transmission, not become a handler failure: "
                                << (result.is_ok() ? std::string("Ok") : result.error().to_string());
    {
        std::lock_guard<std::mutex> guard(*frames_mutex);
        EXPECT_EQ(frames->size(), 1u);
    }
    EXPECT_EQ(router->export_runtime_stats().queues.tx_len, 1u);
    ALLOW.store(true, std::memory_order_seq_cst);
    clock->store(1, std::memory_order_seq_cst);
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(router->export_runtime_stats().queues.tx_len, 0u);
    std::lock_guard<std::mutex> guard(*frames_mutex);
    check_fragments(*frames, packet);
}

TEST(FragmentPressureRetry, RelayRetainsATransferWhenNextFragmentCannotBeAdmitted) {
    std::lock_guard<std::mutex> lock(LOCK);
    Reset reset;
    auto [ep, ty, packet] = fixture("RELAY");
    (void)ty;
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto now = clock;
    Relay relay(RelayConfig{}.with_sender("GB"),
                router::make_fn_clock([now]() -> uint64_t { return now->load(std::memory_order_seq_cst); }));
    const auto ingress = relay.add_side_packed("can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto frames_mutex = std::make_shared<std::mutex>();
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto stopped = std::make_shared<std::atomic<bool>>(false);
    RelaySideOptions opts = RelaySideOptions{}.with_small_packet_transport(64);
    opts.header_template_enabled = false;
    const auto side = relay.add_side_packed_with_options(
        "uart",
        [frames_mutex, frames, once = stopped](std::span<const uint8_t> frame) -> Result<void> {
            {
                std::lock_guard<std::mutex> guard(*frames_mutex);
                frames->emplace_back(frame.begin(), frame.end());
            }
            if (!once->exchange(true, std::memory_order_seq_cst)) ALLOW.store(false, std::memory_order_seq_cst);
            return Ok();
        },
        opts);
    ASSERT_TRUE(relay.rx_from_side(side, baseline(ep)).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    relay.clear_queues();
    {
        std::lock_guard<std::mutex> guard(*frames_mutex);
        frames->clear();
    }
    stopped->store(false, std::memory_order_seq_cst);
    ALLOW.store(true, std::memory_order_seq_cst);
    ASSERT_TRUE(relay.rx_from_side(ingress, packet).is_ok());
    memory_admission::set_probe(&probe);
    auto result = relay.drain_queues_with_timeout(0);
    EXPECT_TRUE(result.is_ok()) << "workspace pressure must preserve the relay's pending transfer: "
                                << (result.is_ok() ? std::string("Ok") : result.error().to_string());
    {
        std::lock_guard<std::mutex> guard(*frames_mutex);
        EXPECT_EQ(frames->size(), 1u);
    }
    EXPECT_EQ(relay.export_runtime_stats().queues.tx_len, 1u);
    ALLOW.store(true, std::memory_order_seq_cst);
    clock->store(1, std::memory_order_seq_cst);
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(relay.export_runtime_stats().queues.tx_len, 0u);
    std::lock_guard<std::mutex> guard(*frames_mutex);
    check_fragments(*frames, packet);
}

}  // namespace fragment_pressure_retry

#endif  // SEDSNET_FEATURE_STD
