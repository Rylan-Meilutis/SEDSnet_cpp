// Port of upstream tests/sender_identity_no_alloc.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "sedsnet.h"
#include "wire_format.hpp"

// Upstream counts this thread's allocations while COUNT is Some. Its
// optional SEDSNET_ALLOC_TRACE diagnostic prints a Rust backtrace for each
// counted allocation; here the diagnostic prints the size of each counted
// allocation (no portable backtrace capture), suppressing its own
// allocations the same way through TRACING.
namespace {
thread_local std::optional<size_t> COUNT;
thread_local bool TRACING = false;
std::atomic<bool> TRACE{false};

/// Start counting this thread's allocations. Reads the environment first,
/// because upstream's read allocates.
void arm() {
    TRACE.store(std::getenv("SEDSNET_ALLOC_TRACE") != nullptr, std::memory_order_relaxed);
    COUNT = 0;
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (!TRACING) {
        bool counted = false;
        if (COUNT) {
            ++*COUNT;
            counted = true;
        }
        if (counted && TRACE.load(std::memory_order_relaxed)) {
            TRACING = true;
            std::fprintf(stderr, "SEDSNET_ALLOC_TRACE: counted allocation of %zu bytes\n", size);
            TRACING = false;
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

SedsResult discard(const uint8_t*, size_t, void*) { return SEDS_OK; }

std::unique_ptr<router::Clock> one_clock() {
    return router::make_fn_clock([] { return uint64_t{1}; });
}

TEST(SenderIdentityNoAlloc, SenderMatchRustAndCPredicatesAllocateNothing) {
    const std::string name = "identity-allocation-source";
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto frames_mu = std::make_shared<std::mutex>();
    auto producer = Router::new_with_clock(RouterConfig().with_hostname(name).with_static_address(101), one_clock());
    producer->add_side_packed("wire", ArcFn<Result<void>(std::span<const uint8_t>)>(
                                          [frames, frames_mu](std::span<const uint8_t> wire) -> Result<void> {
                                              std::lock_guard<std::mutex> lock(*frames_mu);
                                              frames->emplace_back(wire.begin(), wire.end());
                                              return Ok();
                                          }));
    ASSERT_TRUE(producer->announce_discovery().is_ok());
    ASSERT_TRUE(producer->process_all_queues_with_timeout(0).is_ok());
    std::lock_guard<std::mutex> frames_lock(*frames_mu);
    ASSERT_FALSE(frames->empty());
    const std::string compact =
        "@addr:" + std::to_string(wire_format::peek_envelope((*frames)[0]).value().source_address);
    auto receiver = Router::new_with_clock(
        RouterConfig().with_hostname("identity-allocation-receiver").with_static_address(5000), one_clock());
    auto side = receiver->add_side_packed(
        "source", ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> {
            return Ok();
        }));
    EXPECT_FALSE(receiver->sender_matches_hostname(compact, name));
    SedsRouter* c = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(c, nullptr);
    int32_t c_side = seds_router_add_side_packed(c, "source", 6, discard, nullptr, false);
    ASSERT_GE(c_side, 0);
    const char* expected = name.data();
    EXPECT_FALSE(seds_router_sender_matches_hostname(c, compact.data(), compact.size(), expected, name.size()));
    for (const auto& wire : *frames) {
        ASSERT_TRUE(receiver->rx_packed_from_side(wire, side).is_ok());
        EXPECT_EQ(seds_router_receive_packed_from_side(c, static_cast<uint32_t>(c_side), wire.data(), wire.size()),
                  SEDS_OK);
    }
    ASSERT_TRUE(receiver->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(seds_router_process_all_queues(c), SEDS_OK);
    const std::string assigned = "@addr:101";
    const std::string unknown = "@addr:4294967295";
    bool ok = true;
    arm();
    for (int i = 0; i < 1000; ++i) {
        ok &= receiver->sender_matches_hostname(name, name);
        ok &= receiver->sender_matches_hostname(compact, name);
        ok &= receiver->sender_matches_hostname(assigned, name);
        ok &= !receiver->sender_matches_hostname(unknown, name);
        ok &= seds_router_sender_matches_hostname(c, compact.data(), compact.size(), expected, name.size());
        ok &= seds_router_sender_matches_hostname(c, assigned.data(), assigned.size(), expected, name.size());
    }
    size_t allocations = *COUNT;
    COUNT.reset();
    EXPECT_TRUE(ok);
    EXPECT_EQ(allocations, 0u);
    seds_router_free(c);
    std::fprintf(stderr,
                 "SENDER_MATCH_ALLOCATION: calls=6000 Rust_and_C allocations=%zu compact=%s assigned=%s\n",
                 allocations, compact.c_str(), assigned.c_str());
}

/// The station predicate, Rust and C, allocates nothing either, and both agree.
TEST(SenderIdentityNoAlloc, StationMatchRustAndCPredicatesAllocateNothing) {
    auto receiver = Router::new_with_clock(RouterConfig().with_hostname("station-allocation-receiver"), one_clock());
    SedsRouter* c = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(c, nullptr);
    const std::string station = "RRLS";
    const std::string compact = "@addr:" + std::to_string(packet::sender_address_u32(station));
    const std::string other = "GS";
    bool ok = true;
    auto round = [&] {
        ok &= receiver->sender_matches_station(compact, station);
        ok &= !receiver->sender_matches_station(compact, other);
        ok &= receiver->sender_matches_station(station, station);
        ok &= seds_router_sender_matches_station(c, compact.data(), compact.size(), station.data(), station.size());
        ok &= !seds_router_sender_matches_station(c, compact.data(), compact.size(), other.data(), other.size());
    };
    // Warm up before counting, as upstream does (its first lock of a
    // pthread-backed std Mutex boxes the mutex; a one-time router cost, not
    // part of the measured calls).
    round();
    arm();
    for (int i = 0; i < 1000; ++i) round();
    std::optional<size_t> count = COUNT;
    COUNT.reset();
    EXPECT_TRUE(ok);
    EXPECT_EQ(count, std::optional<size_t>(0));
    seds_router_free(c);
}

}  // namespace
#endif
