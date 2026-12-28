// Port of src/router/discovery_state.rs: discovery records, subscription
// admission and the per-side heard-sender slots.
#include "router.hpp"

#include "memory_admission.hpp"

namespace sedsnet::router {

bool operator==(const DiscoverySenderState& a, const DiscoverySenderState& b) {
    const bool boards_equal = (a.topology_boards == b.topology_boards) ||
                              (a.topology_boards && b.topology_boards && *a.topology_boards == *b.topology_boards);
    return a.advertised_address == b.advertised_address && a.reachable == b.reachable &&
           a.advertised_reachable == b.advertised_reachable &&
           a.reachable_network_variables == b.reachable_network_variables &&
           a.reachable_timesync_sources == b.reachable_timesync_sources &&
           a.advertised_reachable_timesync_sources == b.advertised_reachable_timesync_sources &&
           a.link_capabilities == b.link_capabilities && boards_equal && a.has_full_topology == b.has_full_topology &&
           a.has_schema == b.has_schema && a.schema_refusals == b.schema_refusals &&
           a.schema_retry_at_ms == b.schema_retry_at_ms && a.has_hop_local_evidence == b.has_hop_local_evidence &&
           a.last_hop_local_ms == b.last_hop_local_ms && a.last_seen_ms == b.last_seen_ms;
}

Result<void> reserve_managed_subscriptions(std::vector<ManagedVariableSubscription>& requests, size_t additional) {
    if (additional > SIZE_MAX - requests.size()) return Err(TelemetryError::Io("memory pressure"));
    const size_t needed = requests.size() + additional;
    if (needed <= requests.capacity()) return Ok();
    if (needed != 0 && rust_size::MANAGED_VARIABLE_SUBSCRIPTION > SIZE_MAX / needed) {
        return Err(TelemetryError::Io("memory pressure"));
    }
    const size_t bytes = needed * rust_size::MANAGED_VARIABLE_SUBSCRIPTION;
    SEDS_TRY(memory_admission::check(bytes, bytes));
    requests.reserve(needed);
    return Ok();
}

DiscoverySideState::DiscoverySideState(const DiscoverySideState& other)
    : reachable(other.reachable),
      reachable_network_variables(other.reachable_network_variables),
      requested_network_variables(other.requested_network_variables),
      reachable_timesync_sources(other.reachable_timesync_sources),
      last_seen_ms(other.last_seen_ms) {
    for (const auto& [name, sender] : other.announcers) {
        announcers.emplace(name, std::make_unique<DiscoverySenderState>(*sender));
    }
}

DiscoverySideState& DiscoverySideState::operator=(const DiscoverySideState& other) {
    if (this != &other) {
        DiscoverySideState copy(other);
        *this = std::move(copy);
    }
    return *this;
}

Result<DiscoverySideState> DiscoverySideState::try_clone() const {
    // A refused new record leaves the authoritative route unchanged.
    SEDS_TRY_ASSIGN(auto cloned_announcers, peer_record::try_clone_map(announcers));
    std::vector<ManagedVariableSubscription> requests;
    SEDS_TRY(reserve_managed_subscriptions(requests, requested_network_variables.size()));
    requests.insert(requests.end(), requested_network_variables.begin(), requested_network_variables.end());
    DiscoverySideState out;
    out.reachable = reachable;
    out.reachable_network_variables = reachable_network_variables;
    out.requested_network_variables = std::move(requests);
    out.reachable_timesync_sources = reachable_timesync_sources;
    out.last_seen_ms = last_seen_ms;
    out.announcers = std::move(cloned_announcers);
    return out;
}

bool operator==(const DiscoverySideState& a, const DiscoverySideState& b) {
    if (!(a.reachable == b.reachable && a.reachable_network_variables == b.reachable_network_variables &&
          a.requested_network_variables == b.requested_network_variables &&
          a.reachable_timesync_sources == b.reachable_timesync_sources && a.last_seen_ms == b.last_seen_ms &&
          a.announcers.size() == b.announcers.size())) {
        return false;
    }
    auto ia = a.announcers.begin();
    auto ib = b.announcers.begin();
    for (; ia != a.announcers.end(); ++ia, ++ib) {
        if (ia->first != ib->first || !(*ia->second == *ib->second)) return false;
    }
    return true;
}

HeardSenderState& heard_slot(std::vector<std::pair<RouterSideId, HeardSenderState>>& heard, RouterSideId side) {
    for (auto& [s, state] : heard) {
        if (s == side) return state;
    }
    heard.emplace_back(side, HeardSenderState{});
    return heard.back().second;
}

}  // namespace sedsnet::router
