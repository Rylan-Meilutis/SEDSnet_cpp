// Port of src/router/item_routing.rs: item priorities, E2E sealing policy,
// target senders and wire contracts.
#include "small_map.hpp"
#include "router.hpp"

#include <algorithm>
#if SEDSNET_FEATURE_STD
#include <cstdio>
#endif

#include "crypto.hpp"
#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

Result<std::pair<DataType, uint8_t>> Router::item_type_priority(const RouterItem& data) {
    if (const SharedBytes* bytes = data.as_packed()) {
        const std::span<const uint8_t> view(*bytes);
        SEDS_TRY_ASSIGN(auto frame, wire_format::peek_routing_frame_info_unchecked(view));
        return packed_type_priority(view, frame);
    }
    const Packet& pkt = *data.as_packet();
    const DataType ty = pkt.data_type();
    const bool control = pkt.payload().size() <= 16 && pkt.endpoints().size() <= 3 &&
                         small_frozen_control(ty, pkt.wire_target_senders().size(), pkt.wire_shape());
    const uint8_t priority = scheduler_priority(ty);
    return std::make_pair(ty, control ? std::max<uint8_t>(priority, 254) : priority);
}

std::pair<DataType, uint8_t> Router::packed_type_priority(std::span<const uint8_t> bytes,
                                                          const wire_format::RoutingFrameInfo& frame) {
    const wire_format::RoutingEnvelope& env = frame.envelope;
    // Hop ACKs carry the original data type. Their validated
    // control header, not that type's bulk priority, releases credit.
    if (bytes.size() <= 128 && frame.ack_only()) {
        return {env.ty, transport_priority(DataType::RELIABLE_ACK)};
    }
    bool control = bytes.size() <= 128 && !bytes.empty() && (bytes[0] & 0x11) == 0;
    if (control) {
        size_t count = 0;
        env.for_each_endpoint([&](DataEndpoint) { count += 1; });
        control = std::min<size_t>(count, 4) <= 3 &&
                  small_frozen_control(env.ty, env.target_sender_count(), env.wire_shape);
    }
    const uint8_t priority = scheduler_priority(env.ty);
    return {env.ty, control ? std::max<uint8_t>(priority, 254) : priority};
}

Result<uint8_t> Router::router_item_priority(const RouterItem& data) {
    SEDS_TRY_ASSIGN(const auto type_priority, item_type_priority(data));
    return type_priority.second;
}

Result<std::pair<DataType, uint8_t>> Router::item_service_type_priority(const RouterItem& data) const {
    SEDS_TRY_ASSIGN(const auto type_priority, item_type_priority(data));
    const DataType ty = type_priority.first;
    const uint8_t priority =
        is_managed_variable_type(ty) ? transport_priority(DataType::MANAGED_VARIABLE_VALUE) : type_priority.second;
    return std::make_pair(ty, priority);
}

Result<uint8_t> Router::item_service_priority(const RouterItem& data) const {
    SEDS_TRY_ASSIGN(const auto type_priority, item_service_type_priority(data));
    return type_priority.second;
}

uint8_t Router::router_item_priority_bumped(DataType ty) {
    const unsigned bumped = unsigned{scheduler_priority(ty)} + 16;
    return bumped > UINT8_MAX ? UINT8_MAX : static_cast<uint8_t>(bumped);
}

bool Router::is_transient_tx_error(const TelemetryError& err) {
    return err.is(TelemetryError::Kind::Io, "side tx busy") || err.is(TelemetryError::Kind::Io, "memory pressure") ||
           err.is(TelemetryError::Kind::Io, "reliable window full") ||
           err.is(TelemetryError::Kind::Io, "shared priority queue saturated");
}

#if SEDSNET_FEATURE_TIMESYNC
bool Router::timesync_has_usable_time_locked(const TimeSyncRuntime& st, uint64_t now_mono_ns) {
    if (st.disciplined_clock.has_unix_time(now_mono_ns)) return true;
    auto reading = st.clock.current_time(now_mono_ns);
    return reading && reading->unix_time_ms.has_value();
}
#endif

Result<void> Router::relay_send(RouterItem data_in, std::optional<RouterSideId> src, bool called_from_queue) const {
    if (called_from_queue) return enqueue_to_sides(std::move(data_in), src, true);

    SEDS_TRY_ASSIGN(auto cleared, clear_intermediate_hop_targets(std::move(data_in), false));
    if (!cleared) return Ok();
    const RouterItem data = std::move(*cleared);
    SEDS_TRY_ASSIGN(RemoteSidePlan plan, remote_side_plan(data, src));
    for (RouterSideId side : plan.target) {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
        SEDS_TRY_ASSIGN(const bool latest, queue_latest_egress(side, src, data));
        if (latest) continue;
#endif
        SEDS_TRY(tx_item_impl(RouterTxItem(RouterTxItem::ToSide{src, side, data}), true, false));
    }
    return Ok();
}

Result<std::pair<EndpointList, DataType>> Router::item_route_info(const RouterItem& data) const {
    if (const Packet* pkt = data.as_packet()) {
        SEDS_TRY(pkt->validate());
        return std::make_pair(EndpointList::sorted_unique(pkt->endpoints()), pkt->data_type());
    }
    SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
    return std::make_pair(EndpointList::sorted_unique(env.endpoints()), env.ty);
}

Result<Packet> Router::unpack_packet_for_role(std::span<const uint8_t> bytes) const {
    bool managed = false;
    if (memory_admission::supports_work_kinds()) {
        const auto ty = wire_format::scheduling_type(bytes);
        managed = ty && !is_internal_control_type(*ty) && is_managed_variable_type(*ty);
    }
    return wire_format::unpack_packet_with_role_unchecked(bytes, managed);
}

Result<DataType> Router::item_data_type(const RouterItem& data) {
    if (const Packet* pkt = data.as_packet()) return pkt->data_type();
    SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
    return env.ty;
}

bool Router::e2e_crypto_supported() const {
    return cfg.e2e_encryption() != RouterE2eEncryptionMode::Disabled && crypto::registered_crypto_available();
}

bool Router::should_require_e2e_for_type(DataType ty) const {
    if (is_internal_control_type(ty)) return false;
    switch (cfg.e2e_encryption()) {
        case RouterE2eEncryptionMode::Disabled:
            return message_e2e_encryption_policy(ty) == E2eEncryptionPolicy::RequireOn;
        case RouterE2eEncryptionMode::RequiredOnly:
            return message_e2e_encryption_policy(ty) == E2eEncryptionPolicy::RequireOn;
        case RouterE2eEncryptionMode::Preferred: {
            const E2eEncryptionPolicy policy = message_e2e_encryption_policy(ty);
            return policy == E2eEncryptionPolicy::PreferOn || policy == E2eEncryptionPolicy::RequireOn;
        }
        case RouterE2eEncryptionMode::ForceAll:
            return true;
    }
    return false;
}

Result<void> Router::ensure_e2e_policy_supported_for_type(DataType ty) const {
    if (should_require_e2e_for_type(ty) && !e2e_crypto_supported()) return Err(TelemetryError::BadArg());
    return Ok();
}

Result<void> Router::ensure_e2e_egress_supported(DataType ty, const RouterItem& data) const {
    Result<void> result = ensure_e2e_policy_supported_for_type(ty);
    if (result.is_err()) {
        if (const SharedBytes* b = data.as_packed(); b != nullptr && wire_format::frame_is_sealed(std::span<const uint8_t>(*b))) {
            return Ok();
        }
    }
    return result;
}

std::optional<wire_format::E2eSealConfig> Router::e2e_seal_config_for_type(DataType ty) const {
    if (should_require_e2e_for_type(ty) && e2e_crypto_supported()) {
        return wire_format::E2eSealConfig{cfg.e2e_key_id()};
    }
    return std::nullopt;
}

Result<SharedBytes> Router::pack_packet_for_router(const Packet& pkt,
                                                   std::optional<wire_format::ReliableHeader> reliable) const {
    const auto e2e = e2e_seal_config_for_type(pkt.data_type());
    if (!reliable && is_reliable_type(pkt.data_type())) {
        reliable = wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0};
    }
    SEDS_TRY_ASSIGN(auto packed,
                    wire_format::pack_routed_packet(pkt, reliable, pkt.wire_shape(), pkt.wire_target_senders(), e2e));
    return shared_bytes::convert<SharedBytes>(std::move(packed));
}

Result<SharedBytes> Router::pack_packet_for_contract(const Packet& pkt,
                                                     std::optional<wire_format::ReliableHeader> reliable,
                                                     std::optional<MessageElement> shape,
                                                     std::span<const uint64_t> target_senders) const {
    const auto e2e = e2e_seal_config_for_type(pkt.data_type());
    SEDS_TRY_ASSIGN(auto packed, wire_format::pack_routed_packet(pkt, reliable, shape, target_senders, e2e));
    return shared_bytes::convert<SharedBytes>(std::move(packed));
}

Result<SharedBytes> Router::prepare_packed_for_remote(
    SharedBytes bytes, std::optional<std::optional<wire_format::ReliableHeader>> reliable_override) const {
    // Both peeks parse the same admitted routing and reliable header.
    // Only sealing needs owned endpoint/target arrays.
    const std::span<const uint8_t> view(bytes);
    SEDS_TRY_ASSIGN(auto routing, wire_format::peek_routing_frame_info_unchecked(view));
    if (routing.ack_only() || !e2e_seal_config_for_type(routing.envelope.ty).has_value()) return bytes;
    SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info_unchecked(view));
    const std::optional<wire_format::ReliableHeader> reliable = reliable_override ? *reliable_override : frame.reliable;
    SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(view));
    return pack_packet_for_contract(pkt, reliable, frame.envelope.wire_shape, frame.envelope.target_senders.span());
}

// Best-effort telemetry does not become reliable merely because discovery
// currently sees one peer. Preserve explicit frozen receipt contracts and
// managed-variable delivery even when the current schema is best effort.
Result<bool> Router::item_requires_end_to_end_tracking(const RouterItem& data, DataType ty) const {
    if (is_reliable_type(ty) || is_managed_variable_type(ty)) return true;
    if (const Packet* packet = data.as_packet()) return !packet->wire_target_senders().empty();
    SEDS_TRY_ASSIGN(auto frame, wire_format::peek_routing_frame_info_unchecked(std::span<const uint8_t>(*data.as_packed())));
    return frame.reliable.has_value() || frame.envelope.target_sender_count() != 0;
}

Result<wire_format::TargetSenderSet> Router::item_target_senders(const RouterItem& data) const {
    if (const Packet* pkt = data.as_packet()) return wire_format::TargetSenderSet::Hashes(pkt->wire_target_senders());
    SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
    return env.target_sender_set();
}

Result<bool> Router::item_targets_another_sender(const RouterItem& data) const {
    const uint64_t local_hash = sender_hash(sender_arc().view());
    if (const Packet* pkt = data.as_packet()) {
        for (uint64_t v : pkt->wire_target_senders()) {
            if (v != local_hash) return true;
        }
        return false;
    }
    SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
    for (uint64_t target : env.target_senders()) {
        if (target != local_hash) return true;
    }
    return false;
}

Result<bool> Router::item_targets_local_sender(const RouterItem& data) const {
    const uint64_t local_hash = sender_hash(sender_arc().view());
    if (const Packet* pkt = data.as_packet()) {
        const auto targets = pkt->wire_target_senders();
        return targets.empty() || std::find(targets.begin(), targets.end(), local_hash) != targets.end();
    }
    SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
    if (env.target_sender_count() == 0) return true;
    for (uint64_t target : env.target_senders()) {
        if (target == local_hash) return true;
    }
    return false;
}

Result<bool> Router::item_targets_router_as_intermediate_hop(const RouterItem& data,
                                                             std::span<const DataEndpoint> endpoints) const {
    // Inspect borrowed owners once. ACK contracts identify receipt owners,
    // not managed-value proxies; unaddressed transit remains byte-identical.
    bool local_target = false;
    if (const Packet* pkt = data.as_packet()) {
        if (pkt->wire_target_senders().empty() || is_internal_control_type(pkt->data_type())) return false;
        const uint64_t local = sender_hash(sender_arc().view());
        const auto targets = pkt->wire_target_senders();
        local_target = std::find(targets.begin(), targets.end(), local) != targets.end();
    } else {
        SEDS_TRY_ASSIGN(auto env,
                        wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
        if (env.target_sender_count() == 0 || is_internal_control_type(env.ty)) return false;
        const uint64_t local = sender_hash(sender_arc().view());
        for (uint64_t owner : env.target_senders()) {
            if (owner == local) {
                local_target = true;
                break;
            }
        }
    }
    if (!local_target) return false;
    for (DataEndpoint endpoint : endpoints) {
        if (endpoint_has_packet_handler(endpoint) || endpoint_has_packed_handler(endpoint)) return false;
    }
    return true;
}

Result<std::optional<RouterItem>> Router::clear_intermediate_hop_targets(RouterItem data, bool called_from_queue) const {
    using Out = std::optional<RouterItem>;
    // Every explicitly targeted proxy resolves its own downstream segment,
    // including a publisher contract naming several independent bridges.
    // Ordinary broadcasts need no owned endpoint or target scratch.
    bool has_targets = false;
    if (const Packet* pkt = data.as_packet()) {
        has_targets = !pkt->wire_target_senders().empty();
    } else {
        SEDS_TRY_ASSIGN(auto env,
                        wire_format::peek_routing_envelope_unchecked(std::span<const uint8_t>(*data.as_packed())));
        has_targets = env.target_sender_count() != 0;
    }
    if (!has_targets) return Out(std::move(data));
    SEDS_TRY_ASSIGN(auto route_info, item_route_info(data));
    const EndpointList& endpoints = route_info.first;
    SEDS_TRY_ASSIGN(const bool intermediate,
                    item_targets_router_as_intermediate_hop(
                        data, std::span<const DataEndpoint>(endpoints.begin(), endpoints.size())));
    if (!intermediate) return Out(std::move(data));
    Packet pkt;
    std::optional<wire_format::ReliableHeader> reliable;
    std::optional<MessageElement> shape;
    if (const Packet* p = data.as_packet()) {
        pkt = *p;
        shape = p->wire_shape();
    } else {
        const std::span<const uint8_t> view(*data.as_packed());
        SEDS_TRY_ASSIGN(pkt, unpack_packet_for_role(view));
        SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info_unchecked(view));
        reliable = frame.reliable;
        SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(view));
        shape = env.wire_shape;
    }
    const uint64_t upstream_id = get_hash(data);
    // A completed proxy still owns the aggregate receipt. A delayed parent
    // retry must not recreate an ordered child cohort and block successors.
    // Keep the alias too, so late child receipts remain consumed locally.
    // A receipt still queued toward the parent (say, physically refused)
    // already answers this retry; never stack a second one behind it.
    std::optional<std::pair<std::pair<uint64_t, uint64_t>, bool>> completed_contract;
    {
        auto st = state.lock();
        if (auto it = st->reliable_return_routes.find(upstream_id);
            it != st->reliable_return_routes.end() && it->second.delivery_completed) {
            const bool queued = receipt_queued_locked(*st, it->second.side, upstream_id);
            if (it->second.upstream_contract) completed_contract.emplace(*it->second.upstream_contract, queued);
        }
    }
    if (completed_contract && completed_contract->second) return Out();
    if (completed_contract) {
        const auto [packet_id, publisher_hash] = completed_contract->first;
        SEDS_TRY(queue_end_to_end_reliable_ack_for_sender_hash(packet_id, publisher_hash, called_from_queue));
        return Out();
    }
    OrdMap<uint64_t, RouterSideId> destinations;
    {
        auto st = state.lock();
        std::optional<RouterSideId> upstream;
        if (auto it = st->reliable_return_routes.find(upstream_id); it != st->reliable_return_routes.end()) {
            upstream = it->second.side;
        }
        SEDS_TRY_ASSIGN(destinations, expected_end_to_end_destinations_locked(*st, data, upstream, true, true));
        if (destinations.empty()) {
            SEDS_TRY_ASSIGN(destinations, expected_end_to_end_destinations_locked(*st, data, upstream, false, true));
        }
    }
    std::vector<uint64_t> targets;
    targets.reserve(destinations.size());
    for (const auto& [target, side] : destinations) {
        (void)side;
        targets.push_back(target);
    }
    if (targets.empty()) {
        if (packet_has_local_delivery(pkt)) {
            SEDS_TRY(queue_end_to_end_reliable_ack_for_packet_id(upstream_id, pkt.sender(), called_from_queue));
            return Out(std::move(data));
        }
        if (!is_reliable_type(pkt.data_type()) && !reliable) return Err(TelemetryError::Io("no discovered route"));
    }
    // Preserve the publisher's packet identity across proxy hops. The
    // alias and frozen reader cohort distinguish downstream receipts;
    // changing the nonce here would defeat deduplication around cycles.
    SEDS_TRY_ASSIGN(SharedBytes forwarded_bytes, pack_packet_for_contract(pkt, reliable, shape, targets));
    SEDS_TRY_ASSIGN(const uint64_t downstream_id,
                    wire_format::packet_id_from_wire_unchecked(std::span<const uint8_t>(forwarded_bytes)));
    RouterItem forwarded = RouterItem::from_packed(std::move(forwarded_bytes));
    bool already_pending = false;
    {
        auto st = state.lock();
        already_pending = st->end_to_end_reliable_tx.count(downstream_id) != 0;
    }
    SEDS_TRY_ASSIGN(const bool ready, register_end_to_end_reliable_tx(forwarded, std::move(destinations)));
#if SEDSNET_FEATURE_STD
    if (reliable_trace_enabled()) {
        std::fprintf(stderr, "[sedsnet-reliable] proxy retain upstream=0x%llx downstream=0x%llx existing=%s ready=%s\n",
                     static_cast<unsigned long long>(upstream_id), static_cast<unsigned long long>(downstream_id),
                     already_pending ? "true" : "false", ready ? "true" : "false");
    }
#endif
    uint64_t publisher_hash = 0;
    {
        auto st = state.lock();
        auto found = st->reliable_return_routes.find(upstream_id);
        if (found == st->reliable_return_routes.end()) {
            st->end_to_end_reliable_tx.erase(downstream_id);
            return Err(TelemetryError::Io("no reliable return route"));
        }
        ReliableReturnRouteState route = found->second;
        publisher_hash = sender_hash(canonical_sender_locked(*st, pkt.sender()));
        route.upstream_contract = std::make_pair(upstream_id, publisher_hash);
        if (!remember_reliable_return_route_locked(*st, downstream_id)) {
            st->end_to_end_reliable_tx.erase(downstream_id);
            return Err(TelemetryError::Io("reliable return route window full"));
        }
        st->reliable_return_routes.insert_or_assign(downstream_id, route);
        // Accepted and queued downstream: this segment's receipt is due
        // now. The downstream cohort is this router's own contract, with
        // its own retries and exhaustion; a dead owner behind it must not
        // exhaust the publisher's write. Completion also turns a delayed
        // parent retry into a re-receipt (completed_contract above).
        if (auto upstream = st->reliable_return_routes.find(upstream_id); upstream != st->reliable_return_routes.end()) {
            upstream->second.delivery_completed = true;
            upstream->second.upstream_contract = std::make_pair(upstream_id, publisher_hash);
        }
    }
    SEDS_TRY(queue_end_to_end_reliable_ack_for_sender_hash(upstream_id, publisher_hash, called_from_queue));
    if (ready && !already_pending) return Out(std::move(forwarded));
    return Out();
}

bool Router::side_matches_target_senders_locked(const RouterInner& st, RouterSideId side,
                                                wire_format::TargetSenderSet target_senders, uint64_t now_ms) {
    const DiscoverySideState* route = st.discovery_routes.find(side);
    if (route == nullptr) return false;
    if (sat_sub_u64(now_ms, route->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) return false;
    for (const auto& [announcer, sender_state] : route->announcers) {
        if (sat_sub_u64(now_ms, sender_state->last_seen_ms) > discovery::DISCOVERY_ROUTE_TTL_MS) continue;
        if (target_senders.contains(sender_hash(announcer))) return true;
        if (sender_state->advertised_address && target_senders.contains(uint64_t{*sender_state->advertised_address})) {
            return true;
        }
        for (const discovery::TopologyBoardNode& board : *sender_state->topology_boards) {
            if (target_senders.contains(sender_hash(board.sender_id))) return true;
        }
    }
    return false;
}

Result<RouterItem> Router::attach_wire_contract_to_item(RouterItem data, std::span<const uint64_t> target_senders) const {
    Packet pkt;
    if (Packet* packet = data.as_packet()) {
        pkt = std::move(*packet);
    } else {
        SharedBytes& bytes = *data.as_packed();
        const std::span<const uint8_t> view(bytes);
        // Preserve an existing frozen cohort. A locally queued plain
        // packed frame needs the same contract as a Packet source.
        SEDS_TRY_ASSIGN(auto env, wire_format::peek_routing_envelope_unchecked(view));
        if (env.target_sender_count() != 0) return RouterItem::from_packed(std::move(bytes));
        SEDS_TRY_ASSIGN(pkt, unpack_packet_for_role(view));
    }
    std::optional<wire_format::ReliableHeader> reliable;
    if (is_reliable_type(pkt.data_type())) {
        reliable = wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0};
    }
    // A previously frozen Packet has the same immutable cohort as packed
    // input. New discovery may change routes, never its receipt owners.
    const std::span<const uint64_t> targets =
        pkt.wire_target_senders().empty() ? target_senders : pkt.wire_target_senders();
    std::optional<MessageElement> shape = pkt.wire_shape();
    if (!shape) shape = message_meta(pkt.data_type()).element;
    SEDS_TRY_ASSIGN(SharedBytes bytes, pack_packet_for_contract(pkt, reliable, shape, targets));
    return RouterItem::from_packed(std::move(bytes));
}

bool Router::endpoints_are_link_local_only(std::span<const DataEndpoint> eps) {
    if (eps.empty()) return false;
    return std::all_of(eps.begin(), eps.end(), [](DataEndpoint ep) { return ep.is_link_local_only(); });
}

Result<bool> Router::should_route_remote(const RouterItem& data, std::optional<RouterSideId> exclude) const {
    SEDS_TRY_ASSIGN(RemoteSidePlan plan, remote_side_plan_with_selection(data, exclude, false));
    return !plan.target.empty();
}

bool Router::has_explicit_route_policy_locked(const RouterInner& st, std::optional<RouterSideId> src, DataType ty) {
    for (const auto& [key, enabled] : st.route_overrides.get()) {
        (void)enabled;
        if (key.first == src) return true;
    }
    return has_typed_route_overrides_locked(st, src, ty);
}

Result<RemoteSidePlan> Router::remote_side_plan(const RouterItem& data, std::optional<RouterSideId> exclude) const {
    return remote_side_plan_with_selection(data, exclude, true);
}

}  // namespace sedsnet::router
