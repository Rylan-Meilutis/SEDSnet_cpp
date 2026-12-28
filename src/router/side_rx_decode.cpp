// Port of src/router/side_rx_decode.rs.
#include "router.hpp"

#include <algorithm>

#include "admission_fairness.hpp"
#include "memory_admission.hpp"

namespace sedsnet::router {

namespace {

bool is_memory_pressure(const TelemetryError& error) { return error.is(TelemetryError::Kind::Io, "memory pressure"); }

}  // namespace

Result<std::optional<SharedBytes>> Router::decode_side_transport_frame(RouterSideId side,
                                                                       std::span<const uint8_t> bytes) const {
    return decode_side_transport_frame_inner(side, bytes, false);
}

Result<std::optional<SharedBytes>> Router::decode_side_transport_frame_inner(RouterSideId side,
                                                                             std::span<const uint8_t> bytes,
                                                                             bool crc_verified) const {
    return decode_side_transport_frame_with(side, bytes, crc_verified, false);
}

Result<std::optional<SharedBytes>> Router::decode_side_transport_frame_with(RouterSideId side,
                                                                            std::span<const uint8_t> bytes,
                                                                            bool crc_verified,
                                                                            bool check_ingress) const {
    using Out = std::optional<SharedBytes>;
    // Reclaim abandoned transfers before admission, even when new work is
    // refused.
    const uint64_t now_ms = clock->now_ms();
    auto wrapper = side_transport::parse_side_transport_wrapper(bytes);
    // A compact frame's template lookup shares the expiry's lock and clock
    // reading. A compact frame is checked (its own CRC32) before anything
    // reads it; a damaged frame never evicts or refreshes anything.
    std::optional<Result<std::tuple<uint32_t, uint8_t, size_t>>> compact_template;
    if (wrapper.is_ok() && wrapper->has_value() && (*wrapper)->first == side_transport::SIDE_TRANSPORT_KIND_COMPACT) {
        Result<void> crc = side_transport::check_frame_crc(bytes);
        if (crc.is_err()) {
            compact_template.emplace(std::move(crc).error());
        } else {
            compact_template.emplace(side_transport::template_id_and_gen(bytes));
        }
    }
    // (off, Some((template, base)))
    std::optional<std::pair<size_t, std::optional<std::pair<side_transport::SideHeaderTemplate, uint64_t>>>> compact;
    {
        auto st = this->state.lock();
        if (check_ingress) {
            SEDS_TRY_ASSIGN(const RouterSide* entry, side_ref(*st, side));
            if (!entry->opts.ingress_enabled) {
                return TelemetryError::HandlerError("router: ingress disabled for side id");
            }
        }
        expire_side_chunks_locked(*st, now_ms);
        if (compact_template.has_value()) {
            SEDS_TRY_ASSIGN(auto found, std::move(*compact_template));
            const auto [template_id, generation, off] = found;
            std::optional<side_transport::SideHeaderTemplate> tmpl;
            std::optional<uint64_t> base;
            auto state_it = st->side_transport.find(side);
            if (state_it != st->side_transport.end()) {
                const SideTransportState& transport = *state_it->second;
                auto t = transport.rx_templates_by_id.find(template_id);
                if (t != transport.rx_templates_by_id.end()) {
                    tmpl = t->second;
                }
                // Another generation of this id (a FULL frame redefined it or
                // moved its base, and was lost here) is an unknown template.
                auto b = transport.rx_last_timestamps.find(template_id);
                if (b != transport.rx_last_timestamps.end()) {
                    const auto [packed_base, known] = side_transport::unpack_template_base(b->second);
                    if (known == generation) {
                        base = packed_base;
                    }
                }
            }
            std::optional<std::pair<side_transport::SideHeaderTemplate, uint64_t>> zipped;
            if (tmpl.has_value() && base.has_value()) {
                zipped = std::make_pair(std::move(*tmpl), *base);
            }
            compact = std::make_pair(off, std::move(zipped));
        }
    }
    SEDS_TRY_ASSIGN(auto wrapped, std::move(wrapper));
    if (!wrapped.has_value()) {
        if (!crc_verified) {
            SEDS_TRY(wire_format::verify_frame_crc(bytes));
        }
        SEDS_TRY_ASSIGN(const bool consumed, consume_known_packed_discovery(side, bytes));
        if (consumed) {
            return Out();
        }
        const std::optional<wire_format::RoutingFrameInfo> view = refresh_ingress_peer_liveness(side, bytes);
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_INGRESS_TARGET_FILTER
        if (!bytes.empty() && (bytes[0] & 0x10) == 0 && view.has_value() && targets_only_ingress(side, *view)) {
            return Out();
        }
#endif
        SEDS_TRY(admit_received_frame_with_view(side, bytes, view.has_value() ? &*view : nullptr));
        return Out(shared_bytes::convert<SharedBytes>(sedsnet::SharedBytes::copy_from(bytes)));
    }
    const uint8_t kind = wrapped->first;
    if (kind == side_transport::SIDE_TRANSPORT_KIND_FULL) {
        // One check covers the prefix and the canonical frame, whose own
        // CRC32 is recovered exactly. Discovery and admission read the
        // verified view in place; the canonical frame is built only once it
        // is admitted.
        SEDS_TRY_ASSIGN(auto full, side_transport::decode_full_frame_view(bytes));
        const auto [template_id, generation, base_delta, view_bytes] = full;
        bool header_templates_enabled = false;
        {
            auto st = this->state.lock();
            const auto& sides = st->sides.get();
            if (side < sides.size() && sides[side].has_value()) {
                header_templates_enabled = sides[side]->opts.header_template_enabled;
            }
        }
        SEDS_TRY_ASSIGN(const bool consumed, consume_known_packed_discovery(side, view_bytes));
        if (consumed) {
            return Out();
        }
        const std::optional<wire_format::RoutingFrameInfo> view = refresh_ingress_peer_liveness(side, view_bytes);
        SEDS_TRY(admit_received_frame_with_view(side, view_bytes, view.has_value() ? &*view : nullptr));
        auto raw = side_transport::canonical_from_full_view(view_bytes);
        if (header_templates_enabled) {
            auto extracted = side_transport::extract_side_header_template(static_cast<std::span<const uint8_t>>(raw));
            if (extracted.is_ok()) {
                const uint64_t base = extracted->timestamp + static_cast<uint64_t>(base_delta);
                auto st = this->state.lock();
                size_t max_templates = DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT;
                {
                    const auto& sides = st->sides.get();
                    if (side < sides.size() && sides[side].has_value()) {
                        max_templates = sides[side]->opts.max_side_transport_templates;
                    }
                }
                bool evicted = false;
                auto state_it = st->side_transport.find(side);
                if (state_it != st->side_transport.end()) {
                    SideTransportState& side_state = *state_it->second;
                    evicted = side_state.insert_rx_template(template_id, std::move(extracted->template_), max_templates);
                    if (max_templates > 0) {
                        side_state.rx_last_timestamps[template_id] = side_transport::pack_template_base(base, generation);
                    }
                }
                if (evicted) {
                    auto& stats = st->side_runtime_stats[side];
                    if (!stats) {
                        stats = std::make_unique<SideRuntimeStatsInner>();
                    }
                    stats->note_side_transport_template_eviction();
                }
            }
        }
        return Out(shared_bytes::convert<SharedBytes>(std::move(raw)));
    }
    if (kind == side_transport::SIDE_TRANSPORT_KIND_COMPACT) {
        if (!compact.has_value()) {
            return TelemetryError::Unpack("short side compact frame");
        }
        const size_t off = compact->first;
        // A full template frame can be lost on a datagram/radio side. Drop
        // this compact frame without tearing down the transport; the sender
        // periodically emits a full refresh.
        if (!compact->second.has_value()) {
            if (!routing_config::local_services(cfg.role)) {
                return TelemetryError::Unpack("unknown side compact template");
            }
            return Out();
        }
        const side_transport::SideHeaderTemplate& tmpl = compact->second->first;
        const uint64_t base = compact->second->second;
        const size_t reconstructed_bound = sat_add(sat_add(bytes.size(), tmpl.header().size()), 32);
        // The retained full template is validated before compact
        // reconstruction. Preserve the same control priority as canonical
        // ingress while reclaiming only bulk. Only memory pressure needs the
        // class; decided once, when asked.
        std::optional<bool> protected_bytes;
        auto is_protected = [&]() {
            if (!protected_bytes.has_value()) {
                const std::optional<DataType> ty = tmpl.data_type();
                protected_bytes = ty.has_value() && (message_priority(*ty) >= 200 || is_managed_variable_type(*ty));
            }
            return *protected_bytes;
        };
        const bool ack = tmpl.is_ack();
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
        std::optional<std::optional<std::pair<uint32_t, uint8_t>>> fair_incoming;
        std::optional<std::pair<uint32_t, uint8_t>> fair_victim;
#endif
        Result<void> admitted;
        for (;;) {
            Result<void> result = memory_admission::check_compact_reconstruction(reconstructed_bound, ack);
            if (result.is_err() && is_memory_pressure(result.error())) {
                if (is_protected()) {
                    auto st = this->state.lock();
                    const std::optional<RouterQueueKind> queue = st->lower_priority_shared_queue(199);
                    const bool reclaimed = queue.has_value() && st->pop_shared_queue_item(*queue);
                    if (!reclaimed) {
                        admitted = TelemetryError::Io("memory pressure");
                        break;
                    }
                    continue;
                }
                // Compact reports need the same fairness before allocation as
                // canonical ingress. Otherwise they never reach the canonical
                // admission/reclaim path.
#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
                if (!fair_incoming.has_value()) {
                    fair_incoming = admission_fairness::compact_incoming(tmpl);
                }
                if (fair_incoming->has_value() &&
                    reclaim_for_incoming((*fair_incoming)->first, (*fair_incoming)->second, fair_victim)) {
                    continue;
                }
#endif
                admitted = TelemetryError::Io("memory pressure");
                break;
            }
            admitted = std::move(result);
            break;
        }
        // The frame was checked at ingress; a refused allocation still keeps
        // its known peer alive.
        Result<SharedBytes> frame = admitted.is_err()
                                        ? Result<SharedBytes>(admitted.error())
                                        : [&]() -> Result<SharedBytes> {
            SEDS_TRY_ASSIGN(auto rebuilt, side_transport::reconstruct_side_compact_frame(tmpl, bytes, off, base));
            return shared_bytes::convert<SharedBytes>(std::move(rebuilt));
        }();
        if (!(frame.is_err() && frame.error().is(TelemetryError::Kind::Unpack))) {
            if (const std::optional<uint32_t> address = tmpl.source_address()) {
                auto st = this->state.lock();
                refresh_peer_liveness_locked(*st, side, *address, now_ms);
            }
        }
        SEDS_TRY_ASSIGN(SharedBytes rebuilt, std::move(frame));
        // Byte reconstruction is not decoder/forwarding admission. Check the
        // canonical frame before queueing, and recheck at dispatch if routes,
        // schemas or available memory have changed.
        if (memory_admission::supports_work_kinds()) {
            SEDS_TRY(admit_received_frame(side, static_cast<std::span<const uint8_t>>(rebuilt)));
        }
        return Out(std::move(rebuilt));
    }
    if (kind == side_transport::SIDE_TRANSPORT_KIND_CHUNK) {
        SEDS_TRY_ASSIGN(std::span<const uint8_t> body, side_transport::checked_chunk_body(bytes));
        SEDS_TRY_ASSIGN(auto header, side_transport::parse_chunk_header(body));
        const auto [transfer_id, index, total, header_len] = header;
        const std::span<const uint8_t> payload = body.subspan(header_len);
        std::optional<std::vector<uint8_t>> assembled;
        {
            auto st = this->state.lock();
            const uint64_t chunk_now_ms = clock->now_ms();
            // A refusal discards the assembly; name a refused catalog's
            // sender from its first chunk (this one or the retained one).
            std::optional<uint32_t> refused_schema;
            if (index == 0) {
                refused_schema = wire_format::chunked_schema_source(payload);
            } else {
                auto state_it = st->side_transport.find(side);
                if (state_it != st->side_transport.end()) {
                    auto assembly = state_it->second->rx_chunks.find(transfer_id);
                    if (assembly != state_it->second->rx_chunks.end() && !assembly->second.received.empty() &&
                        assembly->second.received.front().has_value()) {
                        refused_schema = wire_format::chunked_schema_source(
                            static_cast<std::span<const uint8_t>>(*assembly->second.received.front()));
                    }
                }
            }
            Result<void> room = st->make_side_chunk_room(side, transfer_id, index, total, payload.size());
            if (room.is_err() && room.error().is(TelemetryError::Kind::PacketTooLarge) && refused_schema.has_value()) {
                note_schema_refused_locked(*st, side, *refused_schema, chunk_now_ms);
            }
            SEDS_TRY(room);
            // A CRC-validated retry of a retained fragment needs no
            // allocation. Do not discard other traffic or reject the retry
            // because unrelated work consumed the idle reserve.
            std::optional<size_t> retained;
            {
                auto state_it = st->side_transport.find(side);
                if (state_it != st->side_transport.end()) {
                    auto entry = state_it->second->rx_chunks.find(transfer_id);
                    if (entry != state_it->second->rx_chunks.end()) {
                        if (entry->second.contains_index(index)) {
                            // Retries are not progress: only new fragments
                            // extend the timeout of a retained, incomplete
                            // transfer.
                            return Out();
                        }
                        // Budget only insertion into an existing bounded
                        // tree. The full packet has independent
                        // assembly/decode guards.
                        retained = entry->second.received_len();
                    }
                }
            }
            for (;;) {
                Result<void> result = memory_admission::check_retained_fragment(bytes, retained);
                if (result.is_err() && is_memory_pressure(result.error())) {
                    const std::optional<RouterQueueKind> queue = st->lower_priority_shared_queue(199);
                    if ((queue.has_value() && st->pop_shared_queue_item(*queue)) ||
                        st->reclaim_oldest_side_chunk(std::make_pair(side, transfer_id))) {
                        continue;
                    }
                    return TelemetryError::Io("memory pressure");
                }
                SEDS_TRY(result);
                break;
            }
            auto state_it = st->side_transport.find(side);
            if (state_it == st->side_transport.end()) {
                return TelemetryError::BadArg();
            }
            SideTransportState& side_state = *state_it->second;
            side_transport::SideChunkAssembly& entry = side_state.rx_chunks[transfer_id];
            entry.total = total;
            SEDS_TRY_ASSIGN(const size_t added, entry.insert_with(index, chunk_now_ms, [&]() {
                return sedsnet::SharedBytes::copy_from(payload);
            }));
            side_state.rx_chunk_bytes = sat_add(side_state.rx_chunk_bytes, added);
            if (entry.received_len() == static_cast<size_t>(total)) {
                std::optional<side_transport::SideChunkAssembly> taken = side_state.take_chunk(transfer_id, false);
                if (!taken.has_value()) {
                    return TelemetryError::Unpack("side chunk missing");
                }
                Result<std::vector<uint8_t>> whole = std::move(*taken).assemble();
                if (whole.is_err()) {
                    side_state.rx_chunk_reclaims =
                        side_state.rx_chunk_reclaims == UINT32_MAX ? UINT32_MAX : side_state.rx_chunk_reclaims + 1;
                    return std::move(whole).error();
                }
                assembled = std::move(whole).value();
            }
        }
        if (assembled.has_value()) {
            // The reassembled frame is verified as it re-enters.
            return decode_side_transport_frame_inner(side, std::span<const uint8_t>(*assembled), false);
        }
        return Out();
    }
    return TelemetryError::Unpack("unknown side transport frame");
}

Result<void> Router::packed_handler_call(RouterSideId side, const RouterTxHandlerFn& handler,
                                         std::span<const uint8_t> bytes, uint8_t priority,
                                         EgressService _service) const {
    Result<void> result;
    if (const PackedHandlerFn* packed = handler.as_packed()) {
        result = (*packed)(bytes);
    } else if (const PrioritizedPackedHandlerFn* prioritized = handler.as_packed_with_priority()) {
        result = (*prioritized)(bytes, priority);
    } else {
        result = TelemetryError::BadArg();
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (result.is_ok()) {
        timesync_note_handed_frame(side, bytes);
    }
#endif
#if SEDSNET_FEATURE_FEC
    if (result.is_ok()) {
        fec_after_tx(side, handler, bytes, priority);
    }
#endif
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (result.is_ok() && _service.token != 0 && _service.side != 0) {
        auto st = this->state.lock();
        const bool phase_ok = (_service.kind == 1 && st->latest_turn_phase == 3) ||
                              (_service.kind == 2 && st->latest_turn_phase == 4);
        if (st->latest_service_seq == _service.token && st->latest_side() == std::optional<RouterSideId>(side) &&
            side == static_cast<size_t>(_service.side - 1) && phase_ok) {
            const int32_t sent =
                bytes.size() > static_cast<size_t>(INT32_MAX) ? INT32_MAX : static_cast<int32_t>(bytes.size());
            auto sat_add_i32 = [](int32_t a, int32_t b) -> int32_t {
                const int64_t sum = static_cast<int64_t>(a) + static_cast<int64_t>(b);
                return sum > INT32_MAX ? INT32_MAX : (sum < INT32_MIN ? INT32_MIN : static_cast<int32_t>(sum));
            };
            if (_service.kind == 1) {
                int32_t cap = 0;
                const auto& sides = st->sides.get();
                if (side < sides.size() && sides[side].has_value()) {
                    const size_t raw = sat_mul(sides[side]->opts.max_frame_bytes, static_cast<size_t>(MAX_PRIORITY_BURST));
                    cap = static_cast<int32_t>(std::min(raw, static_cast<size_t>(INT32_MAX)));
                }
                st->latest_turn_credit = std::min(sat_add_i32(st->latest_turn_credit, sent), cap);
            } else if (_service.kind == 2) {
                const int32_t doubled = sat_add_i32(sent, sent);
                st->latest_turn_credit = sat_add_i32(st->latest_turn_credit, doubled == INT32_MIN ? INT32_MAX : -doubled);
            }
        }
    }
#else
    (void)side;
    (void)_service;
#endif
    return result;
}

}  // namespace sedsnet::router
