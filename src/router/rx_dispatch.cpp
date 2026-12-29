// Port of src/router/rx_dispatch.rs.
#include "router.hpp"

#include <cstdlib>

namespace sedsnet::router {

namespace {

std::span<const uint8_t> bytes_span(const SharedBytes& bytes) { return static_cast<std::span<const uint8_t>>(bytes); }

bool is_reliable_control(DataType ty) {
    return ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK ||
           ty == DataType::RELIABLE_PACKET_REQUEST;
}

#if SEDSNET_FEATURE_TIMESYNC
bool is_timesync_packet_type(DataType ty) {
    return ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
           ty == DataType::TIME_SYNC_RESPONSE;
}
#endif

}  // namespace

Result<bool> Router::try_plain_transit(const RouterRxItem& item, RouterSideId src, const SharedBytes& bytes,
                                       const wire_format::RoutingFrameInfo& frame) const {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    if (plain_transit_test_switch::disabled()) {
        return false;
    }
#endif
    if (!is_plain_transit(frame)) {
        return false;
    }
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    plain_transit_test_switch::note_taken(0);
#endif
    const wire_format::RoutingEnvelope& env = frame.envelope;
    const DataType ty = env.ty;
    const std::optional<RemoteOrigin> remote = RemoteOrigin::of_frame(frame);
    const uint64_t now_ms = clock->now_ms();
    std::optional<std::pair<RoutePlanKey, uint64_t>> plan_key;
    if (auto key = route_plan_key_for(env, src)) {
        plan_key = std::make_pair(std::move(*key), clock->now_ms());
    }
    auto note_epoch = [&]() {
#if SEDSNET_FEATURE_TIMESYNC
        timesync_note_rx_epoch(env.time_epoch, env.timestamp_ms);
#endif
    };
    auto st = this->state.lock();
    SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*st, src));
    if (!side_entry->opts.ingress_enabled) {
        return TelemetryError::HandlerError("router: ingress disabled for side id");
    }
    {
        auto& stats = st->side_runtime_stats[src];
        if (!stats) {
            stats = std::make_unique<SideRuntimeStatsInner>();
        }
        stats->note_rx(ty, bytes.len(), true);
    }
    // An origin is judged by its source's window (no packet ID needed); a
    // frame without one, or whose source finds no free window, by ID.
    std::optional<bool> by_origin;
    if (remote.has_value()) {
        if (remote->source == st->own_source) {
            if (remote->origin.epoch == origin_epoch) {
                st->rx_replay.stats.echoes += 1;
                by_origin = true;
            }
        } else {
            switch (st->rx_replay.check(*remote, now_ms)) {
                case ReplayVerdict::New:
                    by_origin = false;
                    break;
                case ReplayVerdict::Deferred:
                    break;
                default:
                    by_origin = true;
                    break;
            }
        }
    }
    bool duplicate = false;
    if (by_origin.has_value()) {
        duplicate = *by_origin;
    } else {
        const std::optional<uint64_t> plain_id = wire_format::plain_packet_id(bytes_span(bytes), frame);
        const uint64_t id = plain_id.has_value() ? *plain_id : get_hash(item.data);
        bool completed = false;
        {
            auto route = st->reliable_return_routes.find(id);
            completed = route != st->reliable_return_routes.end() && route->second.delivery_completed;
        }
        duplicate = st->recent_rx.contains_id(id) || completed;
        if (!duplicate) {
            Result<void> pushed = st->push_recent_rx(id);
            if (pushed.is_err()) {
                {
                    auto dropped = std::move(st);
                }
                note_epoch();
                return std::move(pushed).error();
            }
        }
    }
    std::optional<std::optional<RouterSideId>> cached;
    if (!duplicate && plan_key.has_value()) {
        cached = cached_route_plan_locked(*st, plan_key->first, std::nullopt, plan_key->second);
    }
    Result<void> queued;
    if (cached.has_value()) {
        const uint8_t priority = st->is_managed_variable(ty.as_u32())
                                     ? transport_priority(DataType::MANAGED_VARIABLE_VALUE)
                                     : packed_type_priority(bytes_span(bytes), frame).second;
        // Plain transit is always disposable bulk.
        if (cached->has_value()) {
            TxQueued row;
            row.disposable = TX_FRESH;
            row.item = RouterTxItem::ToSide{src, **cached, item.data};
            row.ignore_local = true;
            row.priority = priority;
            row.delivery_state = QueuedDelivery::Untracked;
            row.accepted_type = 0;
            row.deferred_since_ms = 0;
            row.retry_after_ms = 0;
            queued = st->push_transmit_classified(std::move(row), true);
        }
    }
    {
        auto dropped = std::move(st);
    }
    note_epoch();
    if (duplicate || cached.has_value()) {
        SEDS_TRY(queued);
        return true;
    }
    SEDS_TRY(enqueue_to_sides(item.data, src, true));
    return true;
}

Result<void> Router::dispatch_rx_data(const RouterRxItem& item, bool called_from_queue,
                                      const ReliableLocalAdmissionGuard* admission) const {
    if (const Packet* pkt_ptr = item.data.as_packet()) {
        const Packet& pkt = *pkt_ptr;
        SEDS_TRY(pkt.validate());
        if (item.src.has_value()) {
            refresh_peer_liveness(*item.src, packet::sender_address_u32(pkt.sender()));
        }

        SEDS_TRY_ASSIGN(const bool internal, handle_internal_reliable_packet(pkt, item.src, called_from_queue));
        if (internal) {
            return {};
        }

        if (pkt.data_type() == DataType::P2P_MESSAGE) {
            SEDS_TRY_ASSIGN(const bool local, item_targets_local_sender(item.data));
            if (local) {
                SEDS_TRY(dispatch_p2p_packet(pkt));
                if (item.src.has_value()) {
                    SEDS_TRY(queue_admitted_end_to_end_ack(pkt.packet_id(), pkt.sender(), called_from_queue, admission));
                }
            }
            SEDS_TRY_ASSIGN(const bool remote, should_route_remote(item.data, item.src));
            if (remote) {
                SEDS_TRY(relay_send(RouterItem::from_packet(pkt), item.src, called_from_queue));
            }
            return {};
        }

#if SEDSNET_FEATURE_TIMESYNC
        if (is_timesync_packet_type(pkt.data_type())) {
            SEDS_TRY(handle_internal_timesync_packet(pkt, item.src, called_from_queue));
            return {};
        }
#endif

        SEDS_TRY_ASSIGN(const bool learned, learn_discovery_packet(pkt, item.src, called_from_queue));
        if (learned) {
            // Reachability advertisements are hop-local. Learning one
            // schedules this Router's own aggregated, split-horizon snapshot;
            // transparently relaying the original packet would make a distant
            // sender look physically adjacent.
            if (!discovery_is_hop_local_advertisement(pkt.data_type(), !routing_config::local_services(cfg.role))) {
                SEDS_TRY_ASSIGN(const bool remote, should_route_remote(item.data, item.src));
                if (remote) {
                    SEDS_TRY(relay_send(RouterItem::from_packet(pkt), item.src, called_from_queue));
                }
            }
            return {};
        }

        note_heard_sender(pkt.sender(), item.src);
        const EndpointList eps = EndpointList::sorted_unique(pkt.endpoints());
        bool had_local_handler = false;
        for (DataEndpoint ep : eps) {
            if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
                had_local_handler = true;
                break;
            }
        }
        const bool had_local_delivery = had_local_handler || is_managed_variable_type(pkt.data_type());

        SEDS_TRY_ASSIGN(const bool targets_local, item_targets_local_sender(item.data));
        // A frame addressed to this router alone, which handles it, has
        // arrived (see the packed branch below).
        bool has_remote = false;
        if (!(targets_local && had_local_handler && pkt.wire_target_senders().size() == 1)) {
            SEDS_TRY_ASSIGN(has_remote, should_route_remote(item.data, item.src));
        }

        bool has_packed_local = false;
        for (DataEndpoint ep : eps) {
            if (endpoint_has_packed_handler(ep)) {
                has_packed_local = true;
                break;
            }
        }
        std::optional<sedsnet::SharedSlice<uint8_t>> bytes_opt;
        if (has_packed_local) {
            bytes_opt = wire_format::pack_packet(pkt);
        }

        std::optional<TelemetryError> local_delivery_error;
        if (targets_local) {
            for (DataEndpoint dest : eps) {
                for (const EndpointHandler& h : cfg.handlers()) {
                    if (h.endpoint != dest) continue;
                    Result<void> result;
                    if (h.handler.as_packed() != nullptr) {
                        if (bytes_opt.has_value()) {
                            result = call_handler_with_retries(dest, h, bytes_opt->span(), &pkt, nullptr,
                                                               called_from_queue);
                        } else {
                            const sedsnet::SharedSlice<uint8_t> bytes = wire_format::pack_packet(pkt);
                            result = call_handler_with_retries(dest, h, bytes.span(), &pkt, nullptr, called_from_queue);
                        }
                    } else {
                        result = call_handler_with_retries(dest, h, std::nullopt, &pkt, nullptr, called_from_queue);
                    }
                    if (result.is_err()) {
                        if (item.src.has_value()) {
                            note_side_local_handler_failure(*item.src, pkt.data_type(),
                                                            config::runtime_max_handler_retries());
                        }
                        if (!local_delivery_error.has_value()) {
                            local_delivery_error = std::move(result).error();
                        }
                    }
                }
            }
        }

        if (admission != nullptr) {
            SEDS_TRY(admission->begin_commit(!local_delivery_error.has_value()));
        }

        if (item.src.has_value() && had_local_delivery && !local_delivery_error.has_value() && targets_local) {
            note_side_local_delivery(*item.src, pkt.data_type());
        }

        if (item.src.has_value() && had_local_delivery && !local_delivery_error.has_value() && targets_local &&
            (is_reliable_type(pkt.data_type()) || !pkt.wire_target_senders().empty())) {
            bool intermediate = false;
            if (has_remote) {
                SEDS_TRY_ASSIGN(intermediate, item_targets_router_as_intermediate_hop(item.data, pkt.endpoints()));
            }
            if (!intermediate) {
                SEDS_TRY(queue_admitted_end_to_end_ack(pkt.packet_id(), pkt.sender(), called_from_queue, admission));
            }
        }

        if (admission != nullptr) {
            SEDS_TRY(admission->check());
        }
        if (has_remote) {
            SEDS_TRY(relay_send(RouterItem::from_packet(pkt), item.src, called_from_queue));
        }

        // Do not ACK or retain successful-delivery dedupe after a refused
        // local handoff. Other destinations still receive their forwarding
        // attempt; the origin can retry this same identity.
        if (local_delivery_error.has_value()) {
            return std::move(*local_delivery_error);
        }
        return {};
    }

    const SharedBytes& bytes = *item.data.as_packed();
    const std::span<const uint8_t> wire = bytes_span(bytes);
    // Pure best-effort transit needs routing metadata, not an owned sender
    // string or endpoint array. Commands, local handlers, managed variables
    // and internal protocols retain their normal path.
    SEDS_TRY_ASSIGN(wire_format::RoutingEnvelope routing, wire_format::peek_routing_envelope_unchecked(wire));
    if (!is_internal_control_type(routing.ty) && !routing.is_reliable && routing.target_sender_count() == 0 &&
        !is_managed_variable_type(routing.ty)) {
        bool any_handler = false;
        for (DataEndpoint ep : routing.endpoints()) {
            if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
                any_handler = true;
                break;
            }
        }
        if (!any_handler) {
            // relay_send already resolves the eligible sides, including an
            // empty plan. A preliminary selection duplicates scratch
            // allocations and advances weighted cursors twice.
            return relay_send(item.data, item.src, called_from_queue);
        }
    }

    SEDS_TRY_ASSIGN(wire_format::TelemetryEnvelope env, wire_format::peek_envelope_unchecked(wire));

    if (is_reliable_control(env.ty)) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        SEDS_TRY_ASSIGN(const bool handled, handle_internal_reliable_packet(pkt, item.src, called_from_queue));
        // Hop-level ACKs terminate here. End-to-end ACKs for a packet
        // originated farther upstream continue along the learned packet
        // return route.
        if (!handled) {
            SEDS_TRY_ASSIGN(const bool remote, should_route_remote(item.data, item.src));
            if (remote) {
                SEDS_TRY(relay_send(RouterItem::from_packet(std::move(pkt)), item.src, called_from_queue));
            }
        }
        return {};
    }

    if (env.ty == DataType::P2P_MESSAGE) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        SEDS_TRY_ASSIGN(const bool local, item_targets_local_sender(item.data));
        if (local) {
            SEDS_TRY(dispatch_p2p_packet(pkt));
            if (item.src.has_value()) {
                auto from_wire = wire_format::packet_id_from_wire_unchecked(wire);
                const uint64_t packet_id = from_wire.is_ok() ? *from_wire : pkt.packet_id();
                SEDS_TRY(queue_end_to_end_reliable_ack_for_packet_id(packet_id, pkt.sender(), called_from_queue));
            }
        }
        SEDS_TRY_ASSIGN(const bool remote, should_route_remote(item.data, item.src));
        if (remote) {
            SEDS_TRY(relay_send(RouterItem::from_packet(std::move(pkt)), item.src, called_from_queue));
        }
        return {};
    }

#if SEDSNET_FEATURE_TIMESYNC
    if (is_timesync_packet_type(env.ty)) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        SEDS_TRY(handle_internal_timesync_packet(pkt, item.src, called_from_queue));
        return {};
    }
#endif

    if (discovery::is_discovery_type(env.ty)) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        SEDS_TRY(learn_discovery_packet(pkt, item.src, called_from_queue));
        if (!discovery_is_hop_local_advertisement(env.ty, !routing_config::local_services(cfg.role))) {
            SEDS_TRY_ASSIGN(const bool remote, should_route_remote(item.data, item.src));
            if (remote) {
                SEDS_TRY(relay_send(RouterItem::from_packet(std::move(pkt)), item.src, called_from_queue));
            }
        }
        return {};
    }

    note_heard_address(env.source_address, item.src);
    bool any_packet_needed = false;
    for (DataEndpoint ep : env.endpoints.span()) {
        if (endpoint_has_packet_handler(ep)) {
            any_packet_needed = true;
            break;
        }
    }

    std::optional<Packet> pkt_opt;
    if (any_packet_needed) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        pkt_opt = std::move(pkt);
    }

    const EndpointList eps = EndpointList::sorted_unique(env.endpoints.span());
    bool had_local_handler = false;
    for (DataEndpoint ep : eps) {
        if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
            had_local_handler = true;
            break;
        }
    }
    const bool had_local_delivery = had_local_handler || is_managed_variable_type(env.ty);

    SEDS_TRY_ASSIGN(const bool targets_local, item_targets_local_sender(item.data));
    // A frame addressed to this router alone, which handles it, has arrived.
    // A side that "reaches" this router does so through another router on a
    // redundant path: forwarding it there loops it between the paths until
    // the duplicate filter has forgotten it, and it is delivered again.
    bool has_remote = false;
    if (!(targets_local && had_local_handler && env.target_senders.size() == 1)) {
        SEDS_TRY_ASSIGN(has_remote, should_route_remote(item.data, item.src));
    }

    std::optional<TelemetryError> local_delivery_error;
    if (targets_local) {
        for (DataEndpoint dest : eps) {
            for (const EndpointHandler& h : cfg.handlers()) {
                if (h.endpoint != dest) continue;
                Result<void> result;
                if (h.handler.as_packed() != nullptr) {
                    result = call_handler_with_retries(dest, h, wire, pkt_opt.has_value() ? &*pkt_opt : nullptr, &env,
                                                       called_from_queue);
                } else {
                    if (!pkt_opt.has_value()) {
                        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
                        SEDS_TRY(pkt.validate());
                        pkt_opt = std::move(pkt);
                    }
                    result = call_handler_with_retries(dest, h, std::nullopt, &*pkt_opt, &env, called_from_queue);
                }
                if (result.is_err()) {
                    if (item.src.has_value()) {
                        note_side_local_handler_failure(*item.src, env.ty, config::runtime_max_handler_retries());
                    }
                    if (!local_delivery_error.has_value()) {
                        local_delivery_error = std::move(result).error();
                    }
                }
            }
        }
    }

    if (admission != nullptr) {
        SEDS_TRY(admission->begin_commit(!local_delivery_error.has_value()));
    }

    if (item.src.has_value() && had_local_delivery && !local_delivery_error.has_value() && targets_local &&
        (is_reliable_type(env.ty) || !env.target_senders.empty())) {
        bool intermediate = false;
        if (has_remote) {
            SEDS_TRY_ASSIGN(intermediate, item_targets_router_as_intermediate_hop(item.data, env.endpoints.span()));
        }
        if (!intermediate) {
            uint64_t packet_id = 0;
            if (admission != nullptr) {
                packet_id = admission->packet_id;
            } else {
                auto from_wire = wire_format::packet_id_from_wire_unchecked(wire);
                if (from_wire.is_ok()) {
                    packet_id = *from_wire;
                } else if (pkt_opt.has_value()) {
                    packet_id = pkt_opt->packet_id();
                } else {
                    return TelemetryError::Unpack("missing packet id");
                }
            }
            SEDS_TRY(queue_admitted_end_to_end_ack(packet_id, env.sender.view(), called_from_queue, admission));
        }
    }

    if (admission != nullptr) {
        SEDS_TRY(admission->check());
    }
    if (has_remote) {
        RouterItem relay_item =
            pkt_opt.has_value() ? RouterItem::from_packet(*pkt_opt) : RouterItem::from_packed(bytes);
        SEDS_TRY(relay_send(std::move(relay_item), item.src, called_from_queue));
    }

    // Do not ACK or retain successful-delivery dedupe after a refused local
    // handoff. Other destinations still receive their forwarding attempt; the
    // origin can retry this same identity.
    if (local_delivery_error.has_value()) {
        return std::move(*local_delivery_error);
    }
    return {};
}

Result<void> Router::dispatch_local_for_item(const RouterItem& item, bool called_from_queue) const {
    if (const Packet* pkt_ptr = item.as_packet()) {
        const Packet& pkt = *pkt_ptr;
        SEDS_TRY(pkt.validate());
        if (is_internal_control_type(pkt.data_type())) {
            return {};
        }
        SEDS_TRY(ensure_e2e_policy_supported_for_type(pkt.data_type()));
        SEDS_TRY_ASSIGN(const bool local, item_targets_local_sender(item));
        if (!local) {
            return {};
        }

        const EndpointList eps = EndpointList::sorted_unique(pkt.endpoints());

        bool has_packed_local = false;
        for (DataEndpoint ep : eps) {
            if (endpoint_has_packed_handler(ep)) {
                has_packed_local = true;
                break;
            }
        }
        std::optional<sedsnet::SharedSlice<uint8_t>> bytes_opt;
        if (has_packed_local) {
            bytes_opt = wire_format::pack_packet(pkt);
        }

        for (DataEndpoint dest : eps) {
            for (const EndpointHandler& h : cfg.handlers()) {
                if (h.endpoint != dest) continue;
                if (h.handler.as_packed() != nullptr) {
                    if (bytes_opt.has_value()) {
                        SEDS_TRY(call_handler_with_retries(dest, h, bytes_opt->span(), &pkt, nullptr, called_from_queue));
                    } else {
                        const sedsnet::SharedSlice<uint8_t> bytes = wire_format::pack_packet(pkt);
                        SEDS_TRY(call_handler_with_retries(dest, h, bytes.span(), &pkt, nullptr, called_from_queue));
                    }
                } else {
                    SEDS_TRY(call_handler_with_retries(dest, h, std::nullopt, &pkt, nullptr, called_from_queue));
                }
            }
        }
        return {};
    }

    const SharedBytes& bytes = *item.as_packed();
    const std::span<const uint8_t> wire = bytes_span(bytes);
    SEDS_TRY_ASSIGN(wire_format::TelemetryEnvelope env, wire_format::peek_envelope_unchecked(wire));
    if (is_internal_control_type(env.ty)) {
        return {};
    }
    // Crypto is needed only to consume the payload here. A node with no
    // handler for these endpoints (a relay) forwards the sealed bytes
    // unchanged without holding the key.
    {
        Result<void> policy = ensure_e2e_policy_supported_for_type(env.ty);
        if (policy.is_err()) {
            bool any_handler = false;
            for (DataEndpoint ep : env.endpoints.span()) {
                if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
                    any_handler = true;
                    break;
                }
            }
            if (any_handler) {
                return policy;
            }
        }
    }
    SEDS_TRY_ASSIGN(const bool local, item_targets_local_sender(item));
    if (!local) {
        return {};
    }

    bool any_packet_needed = false;
    for (DataEndpoint ep : env.endpoints.span()) {
        if (endpoint_has_packet_handler(ep)) {
            any_packet_needed = true;
            break;
        }
    }

    std::optional<Packet> pkt_opt;
    if (any_packet_needed) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
        SEDS_TRY(pkt.validate());
        pkt_opt = std::move(pkt);
    }

    const EndpointList eps = EndpointList::sorted_unique(env.endpoints.span());

    for (DataEndpoint dest : eps) {
        for (const EndpointHandler& h : cfg.handlers()) {
            if (h.endpoint != dest) continue;
            if (h.handler.as_packed() != nullptr) {
                SEDS_TRY(call_handler_with_retries(dest, h, wire, pkt_opt.has_value() ? &*pkt_opt : nullptr, &env,
                                                   called_from_queue));
            } else {
                if (!pkt_opt.has_value()) {
                    SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(wire));
                    SEDS_TRY(pkt.validate());
                    pkt_opt = std::move(pkt);
                }
                SEDS_TRY(call_handler_with_retries(dest, h, std::nullopt, &*pkt_opt, &env, called_from_queue));
            }
        }
    }

    return {};
}

}  // namespace sedsnet::router
