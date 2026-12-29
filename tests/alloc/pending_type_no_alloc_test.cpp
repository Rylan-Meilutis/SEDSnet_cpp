// Port of upstream tests/pending_type_no_alloc.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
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

TEST(PendingTypeNoAlloc, KnownPackedPendingTypeQueriesAllocateAndPinNothing) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto made_store = packet_store::PacketStore::make(65536, 128, 65536);
    ASSERT_TRUE(made_store.is_ok());
    auto store = made_store.value();
    packet_store::set_default_store(store);
#endif
    auto ep_r = config::register_endpoint("PENDING_ALLOC_LEAF", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "PENDING_ALLOC_BULK", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Ordered, 16);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto other_r = config::register_data_type_with_description(
        "PENDING_ALLOC_OTHER", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Unordered, 200);
    ASSERT_TRUE(other_r.is_ok());
    const DataType other = other_r.value();
    auto observed = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::make(RouterConfig().with_sender("host"));
    auto side = router->add_side_packed(
        "busy", ArcFn<Result<void>(std::span<const uint8_t>)>([observed, ty](std::span<const uint8_t> wire) -> Result<void> {
            auto info = wire_format::peek_frame_info(wire);
            if (info.is_ok() && info.value().envelope.ty == ty) {
                observed->store(wire_format::packet_id_from_wire(wire).value(), std::memory_order_relaxed);
                return Err(TelemetryError::Io("test busy"));
            }
            return Ok();
        }));
    auto announce = discovery::build_discovery_announce("leaf", 123, eps);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx_from_side(announce.value(), side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    uint32_t noise = 0x13572468u;
    std::vector<uint8_t> payload(1024);
    for (auto& b : payload) {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        b = static_cast<uint8_t>(noise);
    }
    uint64_t id = 0;
    {
        auto packet = Packet::new_with_nonce(ty, eps, "host", 100, 77, SharedSlice<uint8_t>::copy_from(payload));
        ASSERT_TRUE(packet.is_ok());
        id = packet.value().packet_id();
        ASSERT_TRUE(router->tx_packed_queue(wire_format::pack_packet(packet.value())).is_ok());
    }
    (void)router->process_all_queues_with_timeout(0);
    // The diagnostic owner export materializes Packed bytes in compact builds;
    // use the exact submitted/observed wire ID and nonmaterializing owner count.
    EXPECT_EQ(observed->load(std::memory_order_relaxed), id);
    EXPECT_EQ(router->queue_counters()[11], 1u);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto before = store->stats();
    EXPECT_GT(before.live_handles, 0u) << "actual parked payload witness required";
    EXPECT_EQ(before.pinned_bytes, 0u);
#endif
    bool ok = true;
    COUNT = 0;
    for (int i = 0; i < 1000; ++i) {
        ok &= router->has_pending_reliable_tx_type(ty);
        ok &= !router->has_pending_reliable_tx_type(other);
    }
    size_t count = *COUNT;
    COUNT.reset();
    EXPECT_TRUE(ok);
    EXPECT_EQ(count, 0u);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    {
        auto after = store->stats();
        EXPECT_EQ(after, before) << "query must not materialize, pin or compact payloads";
        std::fprintf(stderr, "PENDING_QUERY_ARENA: before=%s after=%s\n", before.debug_string().c_str(),
                     after.debug_string().c_str());
    }
    auto export_before = store->stats();
#endif
    auto owners = router->export_reliable_pending_stats();
    ASSERT_EQ(owners.size(), 1u);
    EXPECT_EQ(owners[0].packet_id, id);
    EXPECT_EQ(owners[0].data_type, ty);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_EQ(store->stats(), export_before) << "known-type export must not materialize or pin the owner";
    std::fprintf(stderr, "PENDING_TYPE_EXPORT: before=%s after=%s returned_type=%u\n",
                 export_before.debug_string().c_str(), store->stats().debug_string().c_str(),
                 owners[0].data_type.as_u32());
#endif
    std::fprintf(stderr, "PENDING_QUERY_ALLOCATION: queries=2000 allocations=%zu exact_id=%llu type=%u\n", count,
                 static_cast<unsigned long long>(id), ty.as_u32());
}

}  // namespace
#endif
