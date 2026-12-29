// Port of upstream src/tests/unroutable_backoff.rs.
//
// Queued reliable packets whose destination has no route must not be
// re-dispatched on every queue call while the route stays absent. They park
// until routing changes, then go out at once and in priority order.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

constexpr size_t PARKED = 16;
constexpr size_t SIDE_A = 0;
constexpr size_t SIDE_B = 1;

DataType test_type(const char* name, const char* endpoint, ReliableMode mode, uint8_t priority) {
    sedsnet::test::ensure_common_test_schema();
    if (auto ty = DataType::try_named(name)) return *ty;
    const DataEndpoint eps[] = {DataEndpoint::named(endpoint)};
    auto ty = config::register_data_type_with_description(
        name, "data addressed to a remote endpoint",
        MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data), eps, mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

/// `runtime_reliable_retransmit_ms().saturating_mul(max_retries + 1)`.
uint64_t delivery_lifetime() {
    const uint64_t a = config::runtime_reliable_retransmit_ms();
    const uint64_t b = uint64_t{config::runtime_reliable_max_retries()} + 1;
    return (a != 0 && b > UINT64_MAX / a) ? UINT64_MAX : a * b;
}

using Frames = std::shared_ptr<std::pair<std::mutex, std::vector<std::pair<size_t, std::vector<uint8_t>>>>>;

struct Harness {
    std::shared_ptr<Router> router;
    std::shared_ptr<std::atomic<uint64_t>> now;
    Frames frames;
};

/// A node with two links and no discovered routes: with more than one link,
/// nothing addressed to a remote endpoint is routable.
Harness harness() {
    // Owners announce the shared test endpoints by name.
    sedsnet::test::ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("PARK_NODE"),
                                         sedsnet::test::reliable::manual_clock(now));
    Frames frames = std::make_shared<Frames::element_type>();
    const char* names[] = {"side_a", "side_b"};
    for (size_t index : {SIDE_A, SIDE_B}) {
        auto sink = frames;
        const RouterSideId id = router->add_side_packed_with_options(
            names[index],
            [sink, index](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(sink->first);
                sink->second.emplace_back(index, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                return Ok();
            },
            RouterSideOptions{});
        EXPECT_EQ(id, index);
    }
    return Harness{router, now, frames};
}

void queue(const Harness& h, DataType ty, const char* endpoint, size_t count, float base) {
    const DataEndpoint eps[] = {DataEndpoint::named(endpoint)};
    for (size_t index = 0; index < count; ++index) {
        const float v[] = {base + static_cast<float>(index), 1.0f};
        auto packet = Packet::from_f32_slice(ty, v, eps, h.now->load(std::memory_order_relaxed));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(h.router->tx_queue(std::move(packet).value()).is_ok());
    }
}

/// Drive `drain_queues_with_timeout(1)` once per simulated millisecond and
/// return how many queued items were handed to dispatch.
uint64_t idle_for(const Harness& h, uint64_t ms) {
    test_dispatch_counter::take();
    for (uint64_t i = 0; i < ms; ++i) {
        h.now->fetch_add(1, std::memory_order_relaxed);
        (void)h.router->drain_queues_with_timeout(1);
    }
    return test_dispatch_counter::take();
}

std::vector<std::pair<size_t, std::vector<uint8_t>>> frames_of(const Harness& h, DataType ty) {
    std::vector<std::pair<size_t, std::vector<uint8_t>>> out;
    std::lock_guard<std::mutex> g(h.frames->first);
    for (const auto& frame : h.frames->second) {
        if (sedsnet::test::reliable::packed_frame_type(frame.second) == std::optional<DataType>(ty)) out.push_back(frame);
    }
    return out;
}

size_t queued_of(const Harness& h, DataType ty) {
    auto st = h.router->state.lock();
    size_t n = 0;
    for (const TxQueued& item : st->transmit_queue.iter()) {
        if (item.accepted_type == ty.as_u32()) ++n;
    }
    return n;
}

/// A second router owning `endpoint`, linked to `side` of the harness. Its
/// discovery announcement gives the harness a route to that endpoint.
std::shared_ptr<std::atomic<size_t>> announce_owner(const Harness& h, size_t side, const char* endpoint) {
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto hits = delivered;
    auto owner = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(DataEndpoint::named(endpoint),
                                                                [hits](const Packet&) -> Result<void> {
                                                                    hits->fetch_add(1, std::memory_order_relaxed);
                                                                    return Ok();
                                                                })})
            .with_sender("ENDPOINT_OWNER"),
        sedsnet::test::reliable::manual_clock(h.now));
    auto out = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    owner->add_side_packed_with_options(
        "uplink",
        [out](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> g(out->first);
            out->second.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        RouterSideOptions{});
    EXPECT_TRUE(owner->announce_discovery().is_ok());
    EXPECT_TRUE(owner->process_tx_queue().is_ok());
    std::vector<std::vector<uint8_t>> drained;
    {
        std::lock_guard<std::mutex> g(out->first);
        drained.swap(out->second);
    }
    for (const auto& frame : drained) (void)h.router->rx_packed_from_side(frame, side);
    return delivered;
}

bool has_route(const Harness& h) { return !h.router->state.lock()->discovery_routes.get().empty(); }

TEST(TxUnroutableBackoff, UnroutableReliablePacketsCostNearZeroDispatchWhileParked) {
    const DataType ty = test_type("UNROUTABLE_PARK_IDLE", "RADIO", ReliableMode::Unordered, 10);
    Harness h = harness();
    queue(h, ty, "RADIO", PARKED, 0.0f);
    // Stay inside the delivery lifetime so expiry does not empty the queue.
    const uint64_t lifetime =
        delivery_lifetime();
    const uint64_t window = std::min<uint64_t>(lifetime > 10 ? lifetime - 10 : 0, 4'000);
    const uint64_t dispatches = idle_for(h, window);
    // Previously each parked packet was re-dispatched every millisecond:
    // PARKED * window dispatches. Now each is re-checked on a doubling
    // schedule capped at UNROUTABLE_RECHECK_MAX_MS.
    const uint64_t per_packet_bound = 12 + window / UNROUTABLE_RECHECK_MAX_MS;
    std::fprintf(stderr, "%zu parked unroutable packets: %llu dispatches in %llu ms (previously %llu)\n", PARKED,
                 static_cast<unsigned long long>(dispatches), static_cast<unsigned long long>(window),
                 static_cast<unsigned long long>(PARKED * window));
    EXPECT_LE(dispatches, PARKED * per_packet_bound)
        << dispatches << " dispatches for " << PARKED << " parked packets over " << window << " ms";
    EXPECT_EQ(queued_of(h, ty), PARKED) << "parking must not drop packets";
    EXPECT_TRUE(frames_of(h, ty).empty());
}

TEST(TxUnroutableBackoff, ParkedUnroutablePacketsGoOutAsSoonAsARouteAppears) {
    const DataType ty = test_type("UNROUTABLE_PARK_WAKE", "RADIO", ReliableMode::Unordered, 10);
    Harness h = harness();
    queue(h, ty, "RADIO", PARKED, 0.0f);
    // Long enough for the fallback re-check to reach its cap.
    idle_for(h, 1'500);
    EXPECT_TRUE(frames_of(h, ty).empty());
    h.now->fetch_add(3, std::memory_order_relaxed);  // Mid-interval, not on a re-check.
    auto delivered = announce_owner(h, SIDE_B, "RADIO");
    ASSERT_TRUE(has_route(h)) << "the owner's announcement must create a route";
    test_dispatch_counter::take();
    // Same millisecond: no time passes before the route is used.
    ASSERT_TRUE(h.router->drain_queues_with_timeout(1).is_ok());
    const auto sent = frames_of(h, ty);
    EXPECT_EQ(sent.size(), PARKED) << "every parked packet leaves at once";
    for (const auto& [side, bytes] : sent) EXPECT_EQ(side, SIDE_B);
    EXPECT_EQ(queued_of(h, ty), 0u);
    EXPECT_EQ(delivered->load(std::memory_order_relaxed), 0u) << "frames were captured, not delivered";
}

TEST(TxUnroutableBackoff, ParkedUnroutablePacketsStillExpireOnTime) {
    const DataType ty = test_type("UNROUTABLE_PARK_EXPIRY", "RADIO", ReliableMode::Unordered, 10);
    Harness h = harness();
    queue(h, ty, "RADIO", PARKED, 0.0f);
    const uint64_t lifetime =
        delivery_lifetime();
    // First dispatch parks them and starts the lifetime.
    idle_for(h, 1);
    idle_for(h, lifetime > 2 ? lifetime - 2 : 0);
    EXPECT_EQ(queued_of(h, ty), PARKED) << "not expired before the lifetime";
    // Each expiry is reported as an error from the queue call that finds it,
    // which ends that call, so one packet expires per call, as before parking.
    idle_for(h, 2);
    EXPECT_LT(queued_of(h, ty), PARKED) << "expiry starts at the lifetime, not a re-check later";
    idle_for(h, PARKED);
    EXPECT_EQ(queued_of(h, ty), 0u);
    EXPECT_TRUE(frames_of(h, ty).empty());
}

TEST(TxUnroutableBackoff, RoutableTrafficFlowsPastParkedUnroutablePackets) {
    const DataType parked = test_type("UNROUTABLE_PARK_MIXED", "SD_CARD", ReliableMode::Unordered, 10);
    const DataType routable = test_type("UNROUTABLE_PARK_ROUTABLE", "RADIO", ReliableMode::None, 10);
    Harness h = harness();
    announce_owner(h, SIDE_B, "RADIO");
    ASSERT_TRUE(has_route(h));
    queue(h, parked, "SD_CARD", PARKED, 0.0f);
    idle_for(h, 50);
    {
        std::lock_guard<std::mutex> g(h.frames->first);
        h.frames->second.clear();
    }
    constexpr uint64_t FLOW = 1'000;
    uint64_t dispatched = 0;
    for (uint64_t index = 0; index < FLOW; ++index) {
        h.now->fetch_add(1, std::memory_order_relaxed);
        queue(h, routable, "RADIO", 1, static_cast<float>(index));
        test_dispatch_counter::take();
        ASSERT_TRUE(h.router->drain_queues_with_timeout(1).is_ok());
        dispatched += test_dispatch_counter::take();
        ASSERT_EQ(frames_of(h, routable).size(), index + 1)
            << "each routable packet leaves in the call that follows it";
    }
    std::fprintf(stderr, "%llu routable packets beside %zu parked: %llu dispatches\n",
                 static_cast<unsigned long long>(FLOW), PARKED, static_cast<unsigned long long>(dispatched));
    // Parked packets add only their bounded re-checks.
    EXPECT_LE(dispatched, FLOW + PARKED * 12) << dispatched;
    EXPECT_EQ(queued_of(h, parked), PARKED);
    EXPECT_TRUE(frames_of(h, parked).empty());
}

TEST(TxUnroutableBackoff, ParkedPacketsKeepPriorityOrderOnceRoutable) {
    const DataType low = test_type("UNROUTABLE_PARK_LOW", "RADIO", ReliableMode::Unordered, 10);
    const DataType high = test_type("UNROUTABLE_PARK_HIGH", "RADIO", ReliableMode::Unordered, 120);
    Harness h = harness();
    queue(h, low, "RADIO", 4, 0.0f);
    queue(h, high, "RADIO", 4, 100.0f);
    idle_for(h, 700);
    announce_owner(h, SIDE_B, "RADIO");
    ASSERT_TRUE(h.router->drain_queues_with_timeout(1).is_ok());
    std::vector<DataType> order;
    {
        std::lock_guard<std::mutex> g(h.frames->first);
        for (const auto& [side, bytes] : h.frames->second) {
            auto ty = sedsnet::test::reliable::packed_frame_type(bytes);
            if (ty && (*ty == low || *ty == high)) order.push_back(*ty);
        }
    }
    auto dump = [&] {
        std::string s;
        for (DataType ty : order) s += ty == high ? "H" : "L";
        return s;
    };
    ASSERT_EQ(order.size(), 8u);
    // While parked, re-checking a lower-band packet with higher ones queued
    // owes that band one bounded fairness turn (unchanged queue policy). At
    // most that one turn precedes the higher band.
    size_t first_high = 0;
    while (first_high < order.size() && order[first_high] != high) ++first_high;
    ASSERT_LT(first_high, order.size());
    ASSERT_LE(first_high, 1u) << dump();
    for (size_t i = first_high; i < first_high + 4; ++i) EXPECT_EQ(order[i], high) << dump();
    for (size_t i = first_high + 4; i < order.size(); ++i) EXPECT_EQ(order[i], low) << dump();
}

/// The cached memory charge of discovered routes must always equal a fresh
/// recomputation: after learning, refreshing, liveness updates and expiry.
TEST(TxUnroutableBackoff, CachedDiscoveryRouteChargeTracksEveryChange) {
    Harness h = harness();
    auto check = [](const Harness& h) {
        auto st = h.router->state.lock();
        size_t fresh = 0;
        for (const auto& [side, route] : st->discovery_routes.get()) {
            fresh = sat_add(fresh, RouterInner::discovery_route_byte_cost(side, route));
        }
        EXPECT_EQ(st->discovery_routes.byte_cost(), fresh);
        return st->discovery_routes.get().size();
    };
    EXPECT_EQ(check(h), 0u);
    announce_owner(h, SIDE_B, "RADIO");
    EXPECT_EQ(check(h), 1u);
    announce_owner(h, SIDE_A, "SD_CARD");
    EXPECT_EQ(check(h), 2u);
    // Ordinary traffic from a known peer refreshes liveness only.
    idle_for(h, 10);
    EXPECT_EQ(check(h), 2u);
    // Expiry prunes both routes.
    h.now->fetch_add(discovery::DISCOVERY_ROUTE_TTL_MS + 1, std::memory_order_relaxed);
    (void)h.router->periodic(0);
    EXPECT_EQ(check(h), 0u);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
