// Port of upstream tests/active_claim_queries_no_alloc.rs.
#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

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

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool ready = false;
};

TEST(ActiveClaimQueriesNoAlloc, HeldKnownActiveQueriesAllocateAndPinNothing) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto made_store = packet_store::PacketStore::make(65536, 128, 65536);
    ASSERT_TRUE(made_store.is_ok());
    auto store = made_store.value();
    packet_store::set_default_store(store);
#endif
    auto ep_r = config::register_endpoint("ACTIVE_ALLOC_LEAF", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "ACTIVE_ALLOC_DATA", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto other_r = config::register_data_type_with_description(
        "ACTIVE_ALLOC_OTHER", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
        ReliableMode::Unordered, 200);
    ASSERT_TRUE(other_r.is_ok());
    const DataType other = other_r.value();
    auto router = Router::make(RouterConfig().with_sender("active-allocation-host"));
    auto gate = std::make_shared<Gate>();
    // `mpsc::sync_channel(1)`: the side callback signals once it holds the
    // packet in flight.
    auto entered_promise = std::make_shared<std::promise<void>>();
    auto entered_future = entered_promise->get_future();
    auto side = router->add_side_packed(
        "held", ArcFn<Result<void>(std::span<const uint8_t>)>(
                    [gate, entered_promise, ty](std::span<const uint8_t> wire) -> Result<void> {
                        auto info = wire_format::peek_frame_info(wire);
                        if (info.is_ok() && info.value().envelope.ty == ty) {
                            entered_promise->set_value();
                            std::unique_lock<std::mutex> lock(gate->mu);
                            gate->cv.wait(lock, [&] { return gate->ready; });
                        }
                        return Ok();
                    }));
    auto announce = discovery::build_discovery_announce("active-allocation-leaf", 1, eps);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx_from_side(announce.value(), side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    {
        auto packet = Packet::new_with_nonce(ty, eps, "active-allocation-host", 100, 22,
                                             SharedSlice<uint8_t>::copy_from({7}));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(router->tx_packed_queue(wire_format::pack_packet(packet.value())).is_ok());
    }
    auto worker = router;
    Result<void> finished = Ok();
    std::thread task([worker, &finished] { finished = worker->process_all_queues_with_timeout(0); });
    bool entered = entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto before = store->stats();
#endif
    COUNT = 0;
    bool exact = true;
    for (int i = 0; i < 1000; ++i) {
        exact &= router->has_pending_reliable_tx_type(ty);
        exact &= !router->has_pending_reliable_tx_type(other);
    }
    size_t allocations = *COUNT;
    COUNT.reset();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    auto after = store->stats();
#endif
    {
        std::lock_guard<std::mutex> lock(gate->mu);
        gate->ready = true;
        gate->cv.notify_all();
    }
    task.join();
    EXPECT_TRUE(entered);
    EXPECT_TRUE(finished.is_ok());
    EXPECT_TRUE(exact);
    EXPECT_EQ(allocations, 0u);
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_GT(before.live_handles, 0u);
    EXPECT_EQ(before, after) << "queries must not pin/materialize/compact held bytes";
    std::fprintf(stderr, "ACTIVE_QUERY_ARENA before=%s after=%s\n", before.debug_string().c_str(),
                 after.debug_string().c_str());
#endif
    std::fprintf(stderr, "ACTIVE_QUERY_ALLOCATION calls=2000 allocations=%zu\n", allocations);
}

}  // namespace
#endif
