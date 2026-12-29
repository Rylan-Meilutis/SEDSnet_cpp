// Port of upstream src/tests/peer_record_footprint.rs.
//
// New metadata allocation failures must leave authoritative routes/clocks
// intact. A peer record is refused through the memory-admission probe: the
// record allocation is the one whose `additional` is `largest + 5 words`
// (`peer_record::allocation_bytes`).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "peer_record.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync/network_time.hpp"
#include "timesync/protocol.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

namespace {

using namespace sedsnet;
using router::DiscoverySenderState;
using router::DiscoverySideState;
using router::make_fn_clock;
using router::Router;
using router::RouterConfig;
using router::RouterInner;
using timesync::PartialNetworkTime;
using timesync::TimeSyncConfig;

std::atomic<size_t> SEEN{0};
std::atomic<size_t> FAIL_AT{0};

bool record_probe(size_t additional, size_t largest) {
    size_t slack = 5 * sizeof(size_t);
    size_t bound = largest > SIZE_MAX - slack ? SIZE_MAX : largest + slack;
    if (additional == bound) {
        size_t n = SEEN.fetch_add(1, std::memory_order_relaxed) + 1;
        return n != FAIL_AT.load(std::memory_order_relaxed);
    }
    return true;
}

struct Reset {
    ~Reset() {
        memory_admission::set_probe(nullptr);
        FAIL_AT.store(0, std::memory_order_relaxed);
        SEEN.store(0, std::memory_order_relaxed);
    }
};

void fail_record(size_t n) {
    SEEN.store(0, std::memory_order_relaxed);
    FAIL_AT.store(n, std::memory_order_relaxed);
    memory_admission::set_probe(&record_probe);
}

bool is_memory_pressure(const TelemetryError& e) { return e == TelemetryError::Io("memory pressure"); }

template <class T>
bool is_memory_pressure(const Result<T>& r) {
    return r.is_err() && is_memory_pressure(r.error());
}

std::unique_ptr<router::Clock> fixed_clock(uint64_t ms) {
    return make_fn_clock([ms]() -> uint64_t { return ms; });
}

discovery::LinkCapabilities footprint_caps() {
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = 0;
    caps.profile = 0;
    caps.max_frame_bytes = 64;
    caps.compact_header_target_bytes = 40;
    caps.max_side_transport_templates = 8;
    return caps;
}

discovery::AddressAdvertisement conflict_ad(std::string hostname, uint32_t address) {
    discovery::AddressAdvertisement ad;
    ad.hostname = std::move(hostname);
    ad.address = address;
    ad.requested_address = 0;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 0;
    ad.owner_hash = 0;
    ad.link_capabilities = footprint_caps();
    return ad;
}

template <class T>
std::vector<uintptr_t> record_addresses(const peer_record::PeerMap<T>& map) {
    std::vector<uintptr_t> out;
    for (const auto& [name, value] : map) out.push_back(reinterpret_cast<uintptr_t>(value.get()));
    return out;
}

TEST(RoutingPeerRecordFootprint, FailedDiscoveryWorkingCopyKeepsEveryOriginalAnnouncer) {
    Reset reset;
    DiscoverySideState route;
    for (const char* name : {"PB", "FC", "RF"}) {
        auto state = std::make_unique<DiscoverySenderState>();
        state->last_seen_ms = 17;
        state->advertised_reachable.push_back(DataEndpoint::TIME_SYNC);
        route.announcers.insert_or_assign(name, std::move(state));
    }
    DiscoverySideState original = route;
    auto addresses = record_addresses(route.announcers);
    for (size_t n = 1; n <= 3; ++n) {
        fail_record(n);
        EXPECT_TRUE(is_memory_pressure(route.try_clone()));
        EXPECT_TRUE(route == original);
        EXPECT_EQ(record_addresses(route.announcers), addresses);
    }
    fail_record(0);
    auto cloned = route.try_clone();
    ASSERT_TRUE(cloned.is_ok());
    EXPECT_TRUE(cloned.value() == original);
    EXPECT_EQ(SEEN.load(std::memory_order_relaxed), 3u);
    size_t charged = RouterInner::discovery_route_byte_cost(0, route);
    EXPECT_GE(charged, 3 * peer_record::allocation_bytes<DiscoverySenderState>());
}

TEST(RoutingPeerRecordFootprint, ColdPeerRefusalPrecedesHostnameConflictAndWarmRefreshReusesRecord) {
    Reset reset;
    auto router = Router::new_with_clock(RouterConfig().with_sender("LOCAL"), fixed_clock(0));
    SharedStr old = *router->sender_.lock();
    auto local_ptr = reinterpret_cast<uintptr_t>(router->state.lock()->address_book.find(old.view())->second.get());
    auto ad = conflict_ad(std::string(old.view()), router->current_address());
    fail_record(1);
    EXPECT_TRUE(is_memory_pressure(router->ingest_address_advertisement(ad)));
    EXPECT_EQ(*router->sender_.lock(), old);
    EXPECT_EQ(router->state.lock()->address_book.size(), 1u);
    fail_record(0);
    ASSERT_TRUE(router->ingest_address_advertisement(ad).is_ok());
    SharedStr current = *router->sender_.lock();
    EXPECT_NE(current, old);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(router->state.lock()->address_book.find(current.view())->second.get()),
              local_ptr);
    EXPECT_EQ(SEEN.load(std::memory_order_relaxed), 1u);
    auto peer_ptr = reinterpret_cast<uintptr_t>(router->state.lock()->address_book.find(old.view())->second.get());
    fail_record(1);
    ASSERT_TRUE(router->ingest_address_advertisement(ad).is_ok());
    EXPECT_EQ(SEEN.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(router->state.lock()->address_book.find(old.view())->second.get()),
              peer_ptr);
}

TEST(RoutingPeerRecordFootprint, TimesyncAnnounceStagesAllThreePeerRecordsBeforeCommit) {
    Reset reset;
    for (size_t n = 1; n <= 3; ++n) {
        memory_admission::set_probe(nullptr);
        auto router = Router::new_with_clock(RouterConfig().with_sender("FC").with_timesync(TimeSyncConfig{}),
                                             fixed_clock(1'000));
        ASSERT_TRUE(router->try_set_local_network_time(PartialNetworkTime::from_unix_ms(100'000)).is_ok());
        auto packet = timesync::build_timesync_announce_with_sender("GS", 0, 200'000).value();
        auto before = router->timesync->lock()->clock.current_time(1'000'000'000);
        fail_record(n);
        EXPECT_TRUE(is_memory_pressure(router->handle_internal_timesync_packet(packet, std::nullopt, false))) << n;
        auto st = router->timesync->lock();
        EXPECT_TRUE(st->remote_sources.empty());
        EXPECT_EQ(st->tracker->best_active_source(1'000), nullptr);
        EXPECT_EQ(st->clock.current_time(1'000'000'000), before);
    }
}

TEST(RoutingPeerRecordFootprint, LocalTimeFragmentRefusalPreservesThePreviousFullReading) {
    Reset reset;
    for (size_t n = 1; n <= 3; ++n) {
        memory_admission::set_probe(nullptr);
        auto router =
            Router::new_with_clock(RouterConfig().with_sender("FC").with_timesync(TimeSyncConfig{}), fixed_clock(0));
        ASSERT_TRUE(router->try_set_local_network_time(PartialNetworkTime::from_unix_ms(100'000)).is_ok());
        auto before = router->timesync->lock()->clock.current_time(0);
        PartialNetworkTime partial;
        partial.year = 2026;
        partial.hour = 4;
        partial.nanosecond = 7;
        fail_record(n);
        EXPECT_TRUE(is_memory_pressure(router->try_set_local_network_time(partial))) << n;
        EXPECT_EQ(router->timesync->lock()->clock.current_time(0), before);
    }
}

TEST(RoutingPeerRecordFootprint, RefusedColdAddressRecordDoesNotPublishItsDiscoveryRoute) {
    Reset reset;
    DataEndpoint ep = config::register_endpoint("FOOTPRINT_COLD_ROUTE", false).value();
    auto router = Router::new_with_clock(RouterConfig().with_sender("LOCAL"), fixed_clock(0));
    auto side = router->add_side_packed("can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    discovery::AddressAdvertisement ad;
    ad.hostname = "REMOTE";
    ad.address = 42;
    ad.requested_address = 42;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 0;
    ad.owner_hash = 77;
    ad.reachable_endpoints = {ep};
    ad.link_capabilities = footprint_caps();
    auto packet = discovery::build_discovery_address("REMOTE", 0, ad).value();
    // First record is the working announcer; second is the cold address record.
    fail_record(2);
    EXPECT_TRUE(is_memory_pressure(router->learn_discovery_packet(packet, side, false)));
    {
        auto state = router->state.lock();
        EXPECT_EQ(state->discovery_routes.find(side), nullptr);
        EXPECT_EQ(state->address_book.size(), 1u);
    }
    fail_record(0);
    ASSERT_TRUE(router->learn_discovery_packet(packet, side, false).is_ok());
    auto state = router->state.lock();
    EXPECT_EQ(state->address_book.find("REMOTE")->second->owner_hash, 77u);
    const DiscoverySideState* route = state->discovery_routes.find(side);
    ASSERT_NE(route, nullptr);
    EXPECT_NE(std::find(route->reachable.begin(), route->reachable.end(), ep), route->reachable.end());
}

TEST(RoutingPeerRecordFootprint, RelayConflictReservesMissingLocalRecordBeforeIdentityChanges) {
    Reset reset;
    auto router = Router::new_with_clock(RouterConfig::relay().with_sender("RELAY"), fixed_clock(0));
    SharedStr old = router->state.lock()->local_address.hostname;
    EXPECT_TRUE(router->state.lock()->address_book.empty());
    auto ad = conflict_ad(std::string(old.view()), router->current_address());
    fail_record(2);
    EXPECT_TRUE(is_memory_pressure(router->ingest_address_advertisement(ad)));
    EXPECT_EQ(router->state.lock()->local_address.hostname, old);
    EXPECT_TRUE(router->state.lock()->address_book.empty());
    fail_record(0);
    ASSERT_TRUE(router->ingest_address_advertisement(ad).is_ok());
    EXPECT_NE(router->state.lock()->local_address.hostname, old);
    EXPECT_EQ(router->state.lock()->address_book.size(), 2u);
}

TEST(RoutingPeerRecordFootprint, LeaveSnapshotRecordRefusalPreservesEveryRoute) {
    Reset reset;
    auto router = Router::new_with_clock(RouterConfig().with_sender("LOCAL"), fixed_clock(0));
    auto side = router->add_side_packed("can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    {
        auto st = router->state.lock();
        DiscoverySideState route;
        for (const char* sender : {"LEAVING", "RETAINED"}) {
            route.announcers.insert_or_assign(sender, std::make_unique<DiscoverySenderState>());
        }
        st->discovery_routes.get_mut().insert_or_assign(side, std::move(route));
    }
    auto before = router->state.lock()->discovery_routes.get();
    auto leave = discovery::build_discovery_leave("LEAVING", 0).value();
    fail_record(2);
    EXPECT_TRUE(is_memory_pressure(router->learn_discovery_packet(leave, side, false)));
    EXPECT_TRUE(router->state.lock()->discovery_routes.get() == before);
    fail_record(0);
    ASSERT_TRUE(router->learn_discovery_packet(leave, side, false).is_ok());
    auto st = router->state.lock();
    const auto& announcers = st->discovery_routes.get().at(side).announcers;
    EXPECT_EQ(announcers.find("LEAVING"), announcers.end());
    EXPECT_NE(announcers.find("RETAINED"), announcers.end());
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
