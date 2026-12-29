// Port of src/router/rx_item.rs.
#include "router.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cstdlib>

#include "memory_admission.hpp"

namespace sedsnet::router {

namespace {

std::span<const uint8_t> bytes_span(const SharedBytes& bytes) { return static_cast<std::span<const uint8_t>>(bytes); }

bool is_crc_mismatch(const TelemetryError& error) { return error.is(TelemetryError::Kind::Unpack, "crc32 mismatch"); }

}  // namespace

Result<void> Router::rx_item(const RouterRxItem& item, bool called_from_queue) const {
    // Reuse this borrowed envelope for accounting and role/return-route
    // checks in this invocation. Dispatch still re-parses current routing
    // metadata; only the CRC, verified once at ingress on immutable bytes,
    // survives queueing.
    std::optional<ReliableLocalAdmissionGuard> local_admission_guard;
    const SharedBytes* packed_bytes = item.data.as_packed();
    const Packet* packet = item.data.as_packet();
    std::optional<Result<wire_format::RoutingFrameInfo>> packed_frame;
    if (packed_bytes != nullptr) {
        packed_frame.emplace(wire_format::peek_routing_frame_info_unchecked(bytes_span(*packed_bytes)));
    }
    const wire_format::RoutingFrameInfo* frame_ok =
        (packed_frame.has_value() && packed_frame->is_ok()) ? &packed_frame->value() : nullptr;
    // `packed_frame.as_ref().expect("packed frame").as_ref().map_err(Clone::clone)`.
    auto packed_frame_result = [&]() -> Result<const wire_format::RoutingFrameInfo*> {
        if (!packed_frame.has_value()) SEDSNET_PANIC("packed frame");  // expect("packed frame")
        if (packed_frame->is_err()) {
            return packed_frame->error();
        }
        return &packed_frame->value();
    };
    if (memory_admission::supports_work_kinds() && item.src.has_value() && packed_bytes != nullptr) {
        SEDS_TRY(admit_received_frame_with_view(*item.src, bytes_span(*packed_bytes), frame_ok));
    }
    if (called_from_queue && item.src.has_value() && packed_bytes != nullptr && frame_ok != nullptr) {
        SEDS_TRY_ASSIGN(const bool transit, try_plain_transit(item, *item.src, *packed_bytes, *frame_ok));
        if (transit) {
            return {};
        }
    }
    const wire_format::RoutingEnvelope* packed_routing = frame_ok != nullptr ? &frame_ok->envelope : nullptr;
    if (item.src.has_value()) {
        const RouterSideId src = *item.src;
        SEDS_TRY(ensure_side_ingress_enabled(src));
        if (packet != nullptr) {
            const size_t bytes = wire_format::packet_wire_size(*packet);
            note_side_rx(src, packet->data_type(), bytes, true);
        } else if (packed_routing != nullptr) {
            note_side_rx(src, packed_routing->ty, packed_bytes->len(), true);
        }
        // A packet from a newer time-base epoch: re-anchor promptly.
#if SEDSNET_FEATURE_TIMESYNC
        if (packet != nullptr) {
            timesync_note_rx_epoch(packet->time_epoch(), packet->timestamp());
        } else if (packed_routing != nullptr) {
            timesync_note_rx_epoch(packed_routing->time_epoch, packed_routing->timestamp_ms);
        }
#endif
        if (packet != nullptr) {
            if ((is_reliable_type(packet->data_type()) || !packet->wire_target_senders().empty()) &&
                !is_internal_control_type(packet->data_type())) {
                SEDS_TRY_ASSIGN(auto guard, begin_reliable_local_admission(src, packet->packet_id()));
                if (guard.has_value()) {
                    local_admission_guard.emplace(std::move(*guard));
                } else {
                    SEDS_TRY(queue_duplicate_proxy_edge_receipt(item, packet->packet_id()));
                    return {};
                }
            }
        } else if (packed_routing != nullptr &&
                   (is_reliable_type(packed_routing->ty) || packed_routing->target_sender_count() != 0) &&
                   !is_internal_control_type(packed_routing->ty)) {
            auto packet_id = wire_format::packet_id_from_wire_unchecked(bytes_span(*packed_bytes));
            if (packet_id.is_ok()) {
                SEDS_TRY_ASSIGN(auto guard, begin_reliable_local_admission(src, *packet_id));
                if (guard.has_value()) {
                    local_admission_guard.emplace(std::move(*guard));
                } else {
                    SEDS_TRY(queue_duplicate_proxy_edge_receipt(item, *packet_id));
                    return {};
                }
            }
        }
    }
    if (packet != nullptr) {
        if (!is_internal_control_type(packet->data_type())) {
            SEDS_TRY(cache_managed_variable_packet(*packet, true, item.src, false));
        }
    } else if (packed_routing != nullptr && !is_internal_control_type(packed_routing->ty) &&
               is_managed_variable_type(packed_routing->ty)) {
        SEDS_TRY_ASSIGN(Packet pkt, unpack_packet_for_role(bytes_span(*packed_bytes)));
        SEDS_TRY(pkt.validate());
        SEDS_TRY(cache_managed_variable_packet(pkt, true, item.src, false));
    }
    if (local_admission_guard.has_value()) {
        SEDS_TRY(local_admission_guard->check());
    }
    std::vector<SharedBytes> released_buffered;
    if (item.src.has_value() && packed_bytes != nullptr) {
        const RouterSideId src = *item.src;
        const SharedBytes& bytes = *packed_bytes;
        RouterSideOptions opts;
        bool handler_is_packed = false;
        bool hop_reliable_enabled = false;
        std::optional<RouterTxHandlerFn> control_binding;
        {
            auto st = this->state.lock();
            SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*st, src));
            opts = side_entry->opts;
            handler_is_packed =
                side_entry->tx_handler.as_packed() != nullptr || side_entry->tx_handler.as_packed_with_priority() != nullptr;
            hop_reliable_enabled = opts.reliable_enabled && cfg.reliable_enabled() &&
                                   !side_has_multiple_announcers_locked(*st, src, clock->now_ms());
            if (frame_ok != nullptr && is_bound_network_control(frame_ok->envelope.ty)) {
                control_binding = side_entry->tx_handler;
            }
        }

        if (opts.reliable_enabled && cfg.reliable_enabled() && handler_is_packed && frame_ok != nullptr &&
            is_bound_network_control(frame_ok->envelope.ty) && frame_ok->reliable.has_value() &&
            frame_ok->reliable->seq != 0 && frame_ok->reliable->flags == 0) {
            SEDS_TRY_ASSIGN(const wire_format::RoutingFrameInfo* frame, packed_frame_result());
            const DataType ty = frame->envelope.ty;
            bool sticky = false;
            {
                auto st = this->state.lock();
                auto row = st->reliable_rx.find(reliable_key(src, ty));
                sticky = row != st->reliable_rx.end() && row->second.control_mode == ControlRxMode::BoundReceipt;
            }
            if (!hop_reliable_enabled || sticky) {
                if (!control_binding.has_value()) SEDSNET_PANIC("Schema side owner");  // expect("Schema side owner")
                return receive_bound_control(src, ty, bytes, called_from_queue, *control_binding);
            }
        }

        if (hop_reliable_enabled && handler_is_packed) {
            auto frame_result = packed_frame_result();
            if (frame_result.is_err()) {
                const TelemetryError e = frame_result.error();
                if (is_crc_mismatch(e)) {
                    auto peeked = wire_format::peek_frame_info_unchecked(bytes_span(bytes));
                    if (peeked.is_ok() && is_reliable_type(peeked->envelope.ty) && peeked->reliable.has_value()) {
                        const wire_format::ReliableHeader hdr = *peeked->reliable;
                        const bool unordered = (hdr.flags & wire_format::RELIABLE_FLAG_UNORDERED) != 0;
                        const bool unsequenced = (hdr.flags & wire_format::RELIABLE_FLAG_UNSEQUENCED) != 0;

                        if (!unsequenced) {
                            uint32_t requested = 0;
                            if (unordered) {
                                requested = hdr.seq;
                            } else {
                                auto st = this->state.lock();
                                ReliableRxState& rx_state = reliable_rx_state_mut(*st, src, peeked->envelope.ty);
                                requested = std::min(rx_state.expected_seq, hdr.seq);
                            }
                            SEDS_TRY(queue_reliable_packet_request(src, peeked->envelope.ty, requested,
                                                                   called_from_queue));
                        }
                    }
                    return {};
                }
                return e;
            }
            const wire_format::RoutingFrameInfo& frame = *frame_result.value();
            if (is_reliable_type(frame.envelope.ty) && frame.reliable.has_value()) {
                const wire_format::ReliableHeader hdr = *frame.reliable;
                const DataType ty = frame.envelope.ty;
                if (frame.ack_only()) {
                    handle_reliable_ack(src, ty, hdr.ack);
                    return {};
                }
                const bool unordered = (hdr.flags & wire_format::RELIABLE_FLAG_UNORDERED) != 0;
                const bool unsequenced = (hdr.flags & wire_format::RELIABLE_FLAG_UNSEQUENCED) != 0;

                if (!unsequenced) {
                    if (unordered) {
                        SEDS_TRY(queue_reliable_ack(src, ty, hdr.seq, called_from_queue));
                    } else {
                        std::vector<SharedBytes> release;
                        std::optional<uint32_t> last_delivered;
                        std::optional<uint32_t> ack_old;
                        std::optional<uint32_t> request_missing;
                        std::optional<uint32_t> partial_ack;
                        {
                            auto st = this->state.lock();
                            ReliableRxState* rx_state = &reliable_rx_state_mut(*st, src, ty);
                            const uint32_t expected_seq = rx_state->expected_seq;
                            if (hdr.seq < expected_seq) {
                                ack_old = expected_seq == 0 ? 0 : expected_seq - 1;
                            } else if (hdr.seq > expected_seq) {
                                request_missing = expected_seq;
                                partial_ack = hdr.seq;
                                SEDS_TRY(st->buffer_reliable_rx(src, ty, hdr.seq, bytes));
                            } else {
                                release.push_back(bytes);
                                last_delivered = hdr.seq;
                                uint32_t next_expected = hdr.seq + 1;
                                for (;;) {
                                    auto buffered = rx_state->buffered.find(next_expected);
                                    if (buffered == rx_state->buffered.end()) break;
                                    release.push_back(std::move(buffered->second));
                                    rx_state->buffered.erase(buffered);
                                    last_delivered = next_expected;
                                    const uint32_t next = next_expected + 1;
                                    next_expected = next == 0 ? 1 : next;
                                }
                                rx_state->expected_seq = next_expected;
                            }
                        }

                        if (ack_old.has_value()) {
                            SEDS_TRY(queue_reliable_ack(src, ty, *ack_old, called_from_queue));
                            return {};
                        }
                        if (request_missing.has_value()) {
                            if (partial_ack.has_value()) {
                                SEDS_TRY(queue_reliable_partial_ack(src, ty, *partial_ack, called_from_queue));
                            }
                            SEDS_TRY(queue_reliable_packet_request(src, ty, *request_missing, called_from_queue));
                            return {};
                        }

                        if (last_delivered.has_value()) {
                            SEDS_TRY(queue_reliable_ack(src, ty, *last_delivered, called_from_queue));
                        }

                        for (size_t i = 1; i < release.size(); ++i) {
                            released_buffered.push_back(std::move(release[i]));
                        }
                    }
                }
            }
        } else {
            auto frame_result = packed_frame_result();
            if (frame_result.is_ok()) {
                if (frame_result.value()->ack_only()) {
                    return {};
                }
            } else {
                if (is_crc_mismatch(frame_result.error())) {
                    return {};
                }
                return frame_result.error();
            }
        }
    }

    // Exact Schema-hop receipts precede the generic recent-ID cache: an
    // overheard receipt on another side cannot poison its real ingress.
    if (item.src.has_value()) {
        const RouterSideId side = *item.src;
        std::optional<Packet> receipt;
        if (packet != nullptr) {
            if (packet->data_type() == DataType::RELIABLE_ACK && packet->wire_target_senders().size() == 2) {
                receipt = *packet;
            }
        } else if (packed_routing != nullptr && packed_routing->ty == DataType::RELIABLE_ACK &&
                   packed_routing->target_sender_count() == 2) {
            SEDS_TRY_ASSIGN(Packet unpacked, unpack_packet_for_role(bytes_span(*packed_bytes)));
            receipt = std::move(unpacked);
        }
        if (receipt.has_value() && is_end_to_end_ack_packet(*receipt)) {
            SEDS_TRY_ASSIGN(const uint64_t packet_id, decode_end_to_end_reliable_ack(receipt->payload()));
            SEDS_TRY_ASSIGN(const bool retired, retire_bound_control_hop_receipt(side, *receipt, packet_id));
            if (retired) {
                return {};
            }
        }
    }

    // The origin from the header parsed above (no second parse).
    std::optional<RemoteOrigin> remote;
    if (packed_bytes != nullptr && frame_ok != nullptr) {
        remote = RemoteOrigin::of_frame(*frame_ok);
    } else {
        remote = item_remote_origin(item.data);
    }
    SEDS_TRY_ASSIGN(const ReplayVerdict verdict, rx_dedupe_with_origin(item.data, remote));
    bool duplicate = false;
    switch (verdict) {
        case ReplayVerdict::New:
            duplicate = false;
            break;
        case ReplayVerdict::Duplicate:
            duplicate = true;
            break;
        // Below its source's window or from its previous boot: neither
        // delivered nor receipted (an outstanding sender retries).
        // (`Deferred` is judged by packet ID and never returned.)
        case ReplayVerdict::Stale:
        case ReplayVerdict::Deferred:
            return {};
    }
    if (duplicate && local_admission_guard.has_value()) {
        SEDS_TRY(local_admission_guard->begin_commit(true));
    }
    {
        // Reuse the already CRC-validated header. Ordinary telemetry must not
        // pay another full-frame CRC pass for the managed GET path.
        DataType ty;
        if (packet != nullptr) {
            ty = packet->data_type();
        } else {
            SEDS_TRY_ASSIGN(const wire_format::RoutingFrameInfo* frame, packed_frame_result());
            ty = frame->envelope.ty;
        }
        SEDS_TRY(forward_requested_managed_observation(item, duplicate, ty));
    }
    if (duplicate) {
        bool shared_pending = false;
        if (item.src.has_value()) {
            // SDK protocols use reliable transport too, but their echoed
            // identities are not outstanding application-owner retries.
            // Re-forwarding catalogs here lets parallel bridges amplify the
            // same packet without bound.
            auto data_ty = item_data_type(item.data);
            if (data_ty.is_ok() && is_reliable_type(*data_ty) && !is_internal_control_type(*data_ty)) {
                SEDS_TRY_ASSIGN(wire_format::TargetSenderSet targets, item_target_senders(item.data));
                if (targets.is_empty()) {
                    SEDS_TRY_ASSIGN(RemoteSidePlan plan, remote_side_plan_with_selection(item.data, item.src, false));
                    auto st = this->state.lock();
                    for (RouterSideId side : plan.target) {
                        if (side_has_multiple_announcers_locked(*st, side, clock->now_ms())) {
                            shared_pending = true;
                            break;
                        }
                    }
                }
            }
        }
        if (shared_pending) {
            SEDS_TRY(relay_send(item.data, item.src, called_from_queue));
        }
        // Every owner behind this relay already acknowledged: the sender
        // missed the receipt, so answer with the cached one instead of
        // dropping its copy (bounded, rate-limited).
        if (!shared_pending && item.src.has_value()) {
            SEDS_TRY(replay_forwarded_receipts(item.data, *item.src, called_from_queue));
        }
        // A completed segment proxy still answers a back edge's copy.
        if (local_admission_guard.has_value()) {
            SEDS_TRY(queue_duplicate_proxy_edge_receipt(item, local_admission_guard->packet_id));
        }

        // A final-ACK retry must cross a router again. Do not redeliver it
        // locally, and rate-limit repeated forwarding to avoid echo loops.
        bool forward_retry = false;
        if (!shared_pending) {
            if (item.src.has_value()) {
                SEDS_TRY_ASSIGN(forward_retry, item_targets_another_sender(item.data));
            }
            if (!forward_retry && item.src.has_value()) {
                SEDS_TRY_ASSIGN(const bool remote_route, should_route_remote(item.data, item.src));
                if (remote_route) {
                    SEDS_TRY_ASSIGN(auto route_info, item_route_info(item.data));
                    SEDS_TRY_ASSIGN(forward_retry,
                                    item_targets_router_as_intermediate_hop(item.data, route_info.first));
                }
            }
        }
        if (forward_retry) {
            const uint64_t id = get_hash(item.data);
            // A duplicate (per its source's anti-replay window) whose return
            // route was evicted and is relearned by this very copy is the
            // sender's retry: forward it now. Rate-limiting it against the
            // route's own relearning time dropped every retry while other
            // traffic kept evicting the route (recent_rx no longer holds
            // frames that carry an origin, so admission cannot tell).
            const bool relearned = local_admission_guard.has_value() && local_admission_guard->created_route &&
                                   local_admission_guard->packet_id == id;
            bool replay = false;
            {
                auto st = this->state.lock();
                auto route = st->reliable_return_routes.find(id);
                if (route != st->reliable_return_routes.end()) {
                    const uint64_t now = clock->now_ms();
                    if (relearned) {
                        route->second.last_replay_ms = now;
                        replay = true;
                    } else if (sat_sub_u64(now, route->second.last_replay_ms) < config::runtime_reliable_retransmit_ms()) {
                        replay = false;
                    } else {
                        route->second.last_replay_ms = now;
                        replay = true;
                    }
                }
            }
            if (replay) {
                SEDS_TRY(relay_send(item.data, item.src, called_from_queue));
            }
        }
        if (item.src.has_value()) {
            const SharedStr local_sender = sender_arc();
            const ReliableLocalAdmissionGuard* guard_ptr =
                local_admission_guard.has_value() ? &*local_admission_guard : nullptr;
            // The match-arm guard of upstream, evaluated left to right with
            // `?` on each fallible step.
            auto ack_wanted = [&](const Packet& pkt) -> Result<bool> {
                if (!(is_reliable_type(pkt.data_type()) || !pkt.wire_target_senders().empty())) return false;
                if (pkt.sender() == local_sender.view()) return false;
                SEDS_TRY_ASSIGN(const bool local, item_targets_local_sender(item.data));
                if (!local) return false;
                if (!packet_has_local_delivery(pkt)) return false;
                SEDS_TRY_ASSIGN(const bool remote_route, should_route_remote(item.data, item.src));
                if (remote_route) {
                    SEDS_TRY_ASSIGN(const bool intermediate,
                                    item_targets_router_as_intermediate_hop(item.data, pkt.endpoints()));
                    if (intermediate) return false;
                }
                return true;
            };
            if (packet != nullptr) {
                SEDS_TRY_ASSIGN(const bool wanted, ack_wanted(*packet));
                if (wanted) {
                    SEDS_TRY(queue_admitted_end_to_end_ack(packet->packet_id(), packet->sender(), called_from_queue,
                                                           guard_ptr));
                }
            } else {
                auto unpacked = unpack_packet_for_role(bytes_span(*packed_bytes));
                if (unpacked.is_ok()) {
                    const Packet& pkt = unpacked.value();
                    SEDS_TRY_ASSIGN(const bool wanted, ack_wanted(pkt));
                    if (wanted) {
                        uint64_t packet_id = 0;
                        if (guard_ptr != nullptr) {
                            packet_id = guard_ptr->packet_id;
                        } else {
                            auto from_wire = wire_format::packet_id_from_wire_unchecked(bytes_span(*packed_bytes));
                            packet_id = from_wire.is_ok() ? *from_wire : pkt.packet_id();
                        }
                        SEDS_TRY(queue_admitted_end_to_end_ack(packet_id, pkt.sender(), called_from_queue, guard_ptr));
                    }
                }
            }
        }
        return {};
    }

    SEDS_TRY(dispatch_rx_data(item, called_from_queue, local_admission_guard.has_value() ? &*local_admission_guard : nullptr));
    if (local_admission_guard.has_value()) {
        local_admission_guard->end_commit();
    }

    for (SharedBytes& release_bytes : released_buffered) {
        RouterItem release_data = RouterItem::from_packed(release_bytes);
        if (local_admission_guard.has_value()) {
            SEDS_TRY(local_admission_guard->check());
        }
        const uint64_t release_id = get_hash(release_data);
        const std::optional<DataType> release_type = wire_format::scheduling_type(bytes_span(release_bytes));
        if (!release_type.has_value()) {
            return TelemetryError::InvalidType();
        }
        std::optional<ReliableLocalAdmissionGuard> release_guard;
        if (!is_internal_control_type(*release_type) && item.src.has_value()) {
            SEDS_TRY_ASSIGN(auto guard,
                            begin_reliable_local_admission_with_parent(
                                *item.src, release_id, local_admission_guard.has_value() ? &*local_admission_guard : nullptr));
            if (guard.has_value()) {
                release_guard.emplace(std::move(*guard));
            }
        }
        // Released frames pass the same duplicate checks as any other (their
        // source's anti-replay window included).
        SEDS_TRY_ASSIGN(const bool release_duplicate, is_duplicate_pkt(release_data));
        if (release_duplicate) {
            continue;
        }
        SEDS_TRY_ASSIGN(const uint8_t release_priority, router_item_priority(release_data));
        RouterRxItem release_item{item.src, std::move(release_data), release_priority};
        SEDS_TRY(dispatch_rx_data(release_item, called_from_queue, release_guard.has_value() ? &*release_guard : nullptr));
    }

    return {};
}

bool Router::is_plain_transit(const wire_format::RoutingFrameInfo& frame) const {
    const wire_format::RoutingEnvelope& env = frame.envelope;
    if (memory_admission::supports_work_kinds() || is_internal_control_type(env.ty) || env.is_reliable ||
        frame.reliable.has_value() || env.target_sender_count() != 0 || is_reliable_type(env.ty) ||
        is_managed_variable_type(env.ty)) {
        return false;
    }
    for (DataEndpoint ep : env.endpoints()) {
        if (endpoint_has_packet_handler(ep) || endpoint_has_packed_handler(ep)) {
            return false;
        }
    }
    return true;
}

}  // namespace sedsnet::router
