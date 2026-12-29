// Port of src/router/side_events.rs: side TX/RX outcome notes and the
// managed-variable packet cache.
#include "router.hpp"
#include "platform.hpp"

namespace sedsnet::router {

namespace {

/// `side_runtime_stats.entry(side).or_default()`.
SideRuntimeStatsInner& side_stats_entry(RouterInner& st, RouterSideId side) {
    auto& slot = st.side_runtime_stats[side];
    if (!slot) slot = std::make_unique<SideRuntimeStatsInner>();
    return *slot;
}

/// Rust `str::parse::<u32>()`: an optional `+`, then at least one ASCII
/// digit, no overflow.
std::optional<uint32_t> parse_u32(std::string_view text) {
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value > UINT32_MAX) return std::nullopt;
    }
    return static_cast<uint32_t>(value);
}

}  // namespace

Result<const RouterSide*> Router::side_ref(const RouterInner& st, RouterSideId side) {
    const auto& sides = st.sides.get();
    if (side < sides.size() && sides[side].has_value()) return &*sides[side];
    return Err(TelemetryError::HandlerError("router: invalid side id"));
}

void Router::note_side_tx_complete(RouterSideId side, DataType ty, size_t bytes, bool relayed, size_t attempts,
                                   uint64_t started_ms) const {
    const uint64_t ended_ms = clock->now_ms();
    auto st = state.lock();
    record_side_tx_sample_locked(*st, side, bytes, started_ms, ended_ms);
    note_side_tx_success_locked(*st, side, ty, bytes, relayed, attempts, ended_ms);
}

void Router::note_side_tx_success_locked(RouterInner& st, RouterSideId side, DataType ty, size_t bytes, bool relayed,
                                         size_t attempts, uint64_t now_ms) const {
    if (ty == DataType::DISCOVERY_ANNOUNCE && !relayed) {
        if (auto it = st.discovery_side_throttle.find(side); it != st.discovery_side_throttle.end()) {
            it->second.last_liveness_tx_ms = now_ms;
        }
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (is_timesync_type(ty)) {
        const uint64_t now = now_ms;
        if (side_is_slow_control_link_locked(st, side, now)) {
            st.timesync_side_throttle[side].next_allowed_ms =
                sat_add_u64(now, discovery::TIMESYNC_SLOW_LINK_MIN_INTERVAL_MS);
        } else {
            st.timesync_side_throttle.erase(side);
        }
    }
#endif
    SideRuntimeStatsInner& entry = side_stats_entry(st, side);
    entry.note_tx(ty, bytes, relayed, sat_sub(attempts, 1));
}

void Router::note_side_tx_failure(RouterSideId side, DataType ty, size_t attempts) const {
    auto st = state.lock();
    if (side < 64) st->tx_failed_sides |= uint64_t{1} << side;
    st->total_handler_failures = sat_add_u64(st->total_handler_failures, 1);
    st->total_handler_retries = sat_add_u64(st->total_handler_retries, static_cast<uint64_t>(attempts));
    SideRuntimeStatsInner& entry = side_stats_entry(*st, side);
    entry.note_tx_failure(ty, attempts);
    // A refusal is backpressure: the side's driver is full.
#if SEDSNET_FEATURE_PATH_ESTIMATION
    if (auto it = st->adaptive_route_stats.find(side); it != st->adaptive_route_stats.end()) {
        it->second.note_refusal(clock->now_ms());
    }
#endif
}

void Router::note_side_rx(RouterSideId side, DataType ty, size_t bytes, bool relayed) const {
    auto st = state.lock();
    side_stats_entry(*st, side).note_rx(ty, bytes, relayed);
}

void Router::note_side_local_delivery(RouterSideId side, DataType ty) const {
    auto st = state.lock();
    side_stats_entry(*st, side).note_local_delivery(ty);
}

void Router::note_side_local_handler_failure(RouterSideId side, DataType ty, size_t retries) const {
    auto st = state.lock();
    side_stats_entry(*st, side).note_local_handler_failure(ty, retries);
}

Result<void> Router::cache_managed_variable_packet(const Packet& pkt, bool notify_handlers,
                                                   std::optional<RouterSideId> source_side, bool local) const {
    std::optional<uint32_t> addr;
    {
        constexpr std::string_view prefix = "@addr:";
        const std::string_view sender = pkt.sender();
        if (sender.substr(0, prefix.size()) == prefix) addr = parse_u32(sender.substr(prefix.size()));
    }
    const uint32_t sender_address = addr ? *addr : packet::sender_address_u32(pkt.sender());
    std::vector<NetworkVariableUpdateHandler> handlers;
    {
        auto st = state.lock();
        const uint32_t ty = pkt.data_type().as_u32();
        if (!st->is_managed_variable(ty)) return Ok();
        // "local services enabled"
        if (!st->local_services) SEDSNET_PANIC("local services enabled");
        LocalServicesState& local_services = *st->local_services;
        const ManagedVariableCacheEntry* existing = nullptr;
        if (auto it = local_services.managed_variable_latest.find(ty);
            it != local_services.managed_variable_latest.end()) {
            existing = it->second.get();
        }
        // Sender-local timestamps can order updates from one authoritative
        // writer even before network time is available. They cannot order
        // a restored local seed against a remote writer, and packet nonces
        // are deliberately pseudo-random deduplication keys rather than
        // revisions. Accept equal-timestamp updates in arrival order so
        // rapid toggles made during one clock tick are not discarded.
        // The time-base epoch orders first: a write made after a network
        // time step back supersedes the writer's earlier ones, and a late
        // copy stamped before the step never supersedes it.
        if (existing != nullptr && sender_address == existing->sender_address &&
            managed_stamp_is_older(pkt, existing->packet)) {
            return Ok();
        }
        auto [packet_is_own, own] =
            existing != nullptr ? existing->own_after(pkt, local) : std::pair<bool, Box<Packet>>(local, Box<Packet>());
        // A proxy may change only the frozen transport recipients when
        // returning this exact source observation. That is not a new
        // application revision and must not replay update side effects.
        const bool changed = existing == nullptr || existing->packet.packet_id() != pkt.packet_id();
        std::optional<size_t> upstream;
        if (existing != nullptr && !changed) upstream = existing->upstream;
        if (!upstream && source_side && *source_side != SIZE_MAX) upstream = *source_side + 1;
        // A B-tree leaf reserves eleven values, even for one variable.
        // Keep that sparse root small; reuse each box on later updates so
        // frequent state changes introduce no allocator churn.
        ManagedVariableCacheEntry updated{pkt, sender_address, packet_is_own, std::move(own), clock->now_ms(),
                                          upstream};
        local_services.note_managed_cache();
        if (auto it = local_services.managed_variable_latest.find(ty);
            it != local_services.managed_variable_latest.end() && it->second) {
            *it->second = std::move(updated);
        } else {
            local_services.managed_variable_latest.insert_or_assign(ty, Box<ManagedVariableCacheEntry>(std::move(updated)));
        }
        if (notify_handlers && changed) {
            if (auto it = local_services.network_variable_update_handlers.find(ty);
                it != local_services.network_variable_update_handlers.end()) {
                handlers = it->second;
            }
        }
    }
    for (const NetworkVariableUpdateHandler& handler : handlers) {
        SEDS_TRY(handler.handler(pkt));
    }
    return Ok();
}

Result<void> Router::remember_managed_variable_packet(const Packet& pkt, bool local) const {
    return cache_managed_variable_packet(pkt, true, std::nullopt, local);
}

std::optional<Packet> Router::own_network_variable(DataType ty) const {
    auto st = state.lock();
    if (!st->local_services) return std::nullopt;
    const auto& latest = st->local_services->managed_variable_latest;
    auto it = latest.find(ty.as_u32());
    if (it == latest.end() || !it->second) return std::nullopt;
    const Packet* own = it->second->own_packet();
    if (own == nullptr) return std::nullopt;
    return *own;
}

std::optional<Packet> Router::managed_variable_latest(DataType ty) const {
    auto st = state.lock();
    if (!st->local_services) return std::nullopt;
    const auto& latest = st->local_services->managed_variable_latest;
    auto it = latest.find(ty.as_u32());
    if (it == latest.end() || !it->second) return std::nullopt;
    return it->second->packet;
}

std::optional<std::pair<Packet, uint64_t>> Router::managed_variable_latest_with_age(DataType ty) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (!st->local_services) return std::nullopt;
    const auto& latest = st->local_services->managed_variable_latest;
    auto it = latest.find(ty.as_u32());
    if (it == latest.end() || !it->second) return std::nullopt;
    return std::make_pair(it->second->packet, sat_sub_u64(now_ms, it->second->cached_at_ms));
}

bool Router::is_managed_variable_type(DataType ty) const {
    if ((managed_filter->load(std::memory_order_acquire) & ManagedTypes::filter_bit(ty.as_u32())) == 0) {
        return false;
    }
    auto st = state.lock();
    return st->is_managed_variable(ty.as_u32());
}

NetworkVariablePermissions Router::managed_variable_permissions_locked(const RouterInner& st, DataType ty) {
    if (!st.local_services) return NetworkVariablePermissions::NONE;
    const auto& permissions = st.local_services->managed_variable_permissions;
    auto it = permissions.find(ty.as_u32());
    return it != permissions.end() ? it->second : NetworkVariablePermissions::READ_WRITE;
}

bool Router::can_read_managed_variable(DataType ty) const {
    auto st = state.lock();
    return managed_variable_permissions_locked(*st, ty).read;
}

bool Router::can_write_managed_variable(DataType ty) const {
    auto st = state.lock();
    return managed_variable_permissions_locked(*st, ty).write;
}

Result<void> Router::ensure_side_ingress_enabled(RouterSideId side) const {
    auto st = state.lock();
    SEDS_TRY_ASSIGN(const RouterSide* side_ref_, side_ref(*st, side));
    if (side_ref_->opts.ingress_enabled) return Ok();
    return Err(TelemetryError::HandlerError("router: ingress disabled for side id"));
}

bool Router::default_route_enabled(std::optional<RouterSideId> src, RouterSideId dst) const {
    return src != std::optional<RouterSideId>(dst);
}

}  // namespace sedsnet::router
