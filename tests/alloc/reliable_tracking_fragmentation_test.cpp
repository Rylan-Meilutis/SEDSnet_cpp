// Port of upstream tests/reliable_tracking_fragmentation.rs.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

#include "alloc_support.hpp"
#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"

// Upstream's allocator counts every `alloc`, `alloc_zeroed` and `realloc`
// (any thread) while the global TRACK flag is set, and records the largest
// requested block.
namespace {
std::atomic<bool> TRACK{false};
std::atomic<size_t> LARGEST{0};
std::atomic<size_t> ALLOCATIONS{0};
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (TRACK.load(std::memory_order_relaxed)) {
        ALLOCATIONS.fetch_add(1, std::memory_order_relaxed);
        size_t cur = LARGEST.load(std::memory_order_relaxed);
        while (size > cur && !LARGEST.compare_exchange_weak(cur, size, std::memory_order_relaxed)) {
        }
    }
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

constexpr bool RELIABLE = true;

TEST(ReliableTrackingFragmentation, ReliableTrackingFitsFragmentedHeapAndPreservesPendingOwner) {
    auto ep_r = config::register_endpoint("PENDING_COPY_READER", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "PENDING_COPY_CONTROL", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Ordered, 16);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto node = Router::new_with_clock(RouterConfig().with_sender("GS"),
                                       router::make_fn_clock([] { return uint64_t{0}; }));
    RouterSideOptions opts;
    opts.reliable_enabled = RELIABLE;
    opts.header_template_enabled = false;
    auto side = node->add_side_packed_with_options(
        "radio", ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); }),
        opts);
    discovery::TopologyBoardNode board;
    board.sender_id = "FC";
    board.reachable_endpoints = {ep};
    board.connections = {"GS"};
    auto topology = discovery::build_discovery_topology("FC", 0, std::span<const discovery::TopologyBoardNode>(&board, 1));
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(node->rx_from_side(topology.value(), side).is_ok());
    TRACK.store(true, std::memory_order_relaxed);
    {
        auto packet = Packet::make(ty, eps, "GS", 1, SharedSlice<uint8_t>::copy_from({1}));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(node->tx(std::move(packet).value()).is_ok());
    }
    TRACK.store(false, std::memory_order_relaxed);
    size_t largest = LARGEST.load(std::memory_order_relaxed);
    std::fprintf(stderr, "largest reliable tracking allocation: %zu\n", largest);
    EXPECT_LE(largest, 2432u) << "reliable command needs a " << largest
                              << "-byte block; hardware had only 2432 contiguous bytes";
    ASSERT_EQ(node->export_reliable_pending_stats().size(), 1u);
    std::array<diagnostics::ReliablePendingRow, 2> rows{};
    ALLOCATIONS.store(0, std::memory_order_relaxed);
    TRACK.store(true, std::memory_order_relaxed);
    size_t total = node->copy_reliable_pending_stats(0, rows);
    TRACK.store(false, std::memory_order_relaxed);
    EXPECT_EQ(ALLOCATIONS.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(total, 1u);
    EXPECT_EQ(rows[0].data_type, ty.as_u32());
    EXPECT_EQ(rows[0].pending_count, 1u);
    EXPECT_NE(rows[0].pending_owners[0], 0u);
    EXPECT_EQ(rows[0].pending_owners[1], 0u);
    EXPECT_EQ(rows[0].pending_owners[2], 0u);
    EXPECT_EQ(rows[0].pending_owners[3], 0u);
    EXPECT_TRUE(rows[1] == diagnostics::ReliablePendingRow{});
    auto original = node->export_reliable_pending_stats();
    EXPECT_EQ(node->copy_reliable_pending_stats(1, rows), 1u);
    EXPECT_TRUE((rows == std::array<diagnostics::ReliablePendingRow, 2>{}));
    EXPECT_TRUE(node->export_reliable_pending_stats() == original);
    EXPECT_EQ(sizeof(diagnostics::ReliablePendingRow), 64u);
}

}  // namespace
#endif
