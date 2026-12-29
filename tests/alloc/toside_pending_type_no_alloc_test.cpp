// Port of upstream tests/toside_pending_type_no_alloc.rs.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

// Upstream counts this thread's allocations while COUNT is Some.
namespace {
thread_local std::optional<size_t> COUNT;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (COUNT) ++*COUNT;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;

ArcFn<Result<void>(std::span<const uint8_t>)> ok_side() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

TEST(TosidePendingTypeNoAlloc, QueuedTosideInspectionAllocatesAndPinsNothing) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto made_store = packet_store::PacketStore::make(262144, 256, 262144);
    ASSERT_TRUE(made_store.is_ok());
    auto store = made_store.value();
    packet_store::set_default_store(store);
#endif
    auto ep_r = config::register_endpoint("TOSIDE_ALLOC_DEST", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto bulk_r = config::register_data_type_with_description(
        "TOSIDE_ALLOC_BULK", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 16);
    ASSERT_TRUE(bulk_r.is_ok());
    const DataType bulk = bulk_r.value();
    auto stop_r = config::register_data_type_with_description(
        "TOSIDE_ALLOC_STOP", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Unordered, 240);
    ASSERT_TRUE(stop_r.is_ok());
    const DataType stop = stop_r.value();
    auto node = Router::make(RouterConfig().with_sender("toside-allocation-router"));
    auto upstream = node->add_side_packed("upstream", ok_side());
    auto downstream = node->add_side_packed("downstream", ok_side());
    auto announce = discovery::build_discovery_announce("toside-allocation-leaf", 1, eps);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(node->rx_from_side(announce.value(), downstream).is_ok());
    ASSERT_TRUE(node->process_all_queues_with_timeout(0).is_ok());
    node->clear_queues();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto baseline = store->stats();
#endif
    uint32_t noise = 0x13572468u;
    std::vector<uint8_t> data(1024);
    for (auto& b : data) {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        b = static_cast<uint8_t>(noise);
    }
    uint64_t id = 0;
    size_t raw_len = 0;
    {
        auto packet = Packet::make(bulk, eps, "toside-allocation-writer", 100, SharedSlice<uint8_t>::copy_from(data));
        ASSERT_TRUE(packet.is_ok());
        id = packet.value().packet_id();
        auto raw = wire_format::pack_packet(packet.value());
        raw_len = raw.size();
        ASSERT_TRUE(node->rx_packed_queue_from_side(raw, upstream).is_ok());
    }
    ASSERT_TRUE(node->process_rx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(node->queue_counters()[11], 0u) << "the proof must not be an E2E retained owner";
    EXPECT_TRUE(node->has_pending_reliable_tx_type(bulk));
    EXPECT_FALSE(node->has_pending_reliable_tx_type(stop));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto before = store->stats();
    EXPECT_GT(before.live_handles, baseline.live_handles);
    EXPECT_GE(before.live_bytes, baseline.live_bytes + raw_len);
    EXPECT_EQ(before.pinned_bytes, 0u);
#endif
    bool ok = true;
    COUNT = 0;
    for (int i = 0; i < 1000; ++i) {
        ok &= node->has_pending_reliable_tx_type(bulk);
        ok &= !node->has_pending_reliable_tx_type(stop);
    }
    size_t count = *COUNT;
    COUNT.reset();
    EXPECT_TRUE(ok);
    EXPECT_EQ(count, 0u);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_EQ(store->stats(), before);
    std::fprintf(stderr, "TOSIDE_PARKED_QUERY: baseline=%s before=%s after=%s\n", baseline.debug_string().c_str(),
                 before.debug_string().c_str(), store->stats().debug_string().c_str());
#endif
    std::fprintf(stderr,
                 "TOSIDE_QUERY_ALLOCATIONS: calls=2000 allocations=%zu id=%llu raw_len=%zu known_type=%u stop_type=%u\n",
                 count, static_cast<unsigned long long>(id), raw_len, bulk.as_u32(), stop.as_u32());
}

}  // namespace
#endif
