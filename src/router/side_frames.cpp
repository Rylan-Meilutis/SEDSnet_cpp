// Port of src/router/side_frames.rs: resumable side frames, payload codec
// notes and side transport frame encoding.
#include "router.hpp"

#include "memory_admission.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

namespace {

/// `side_runtime_stats.entry(side).or_default()`.
SideRuntimeStatsInner& side_stats_entry(RouterInner& st, RouterSideId side) {
    auto& slot = st.side_runtime_stats[side];
    if (!slot) slot = std::make_unique<SideRuntimeStatsInner>();
    return *slot;
}

/// The side transport port holds `Arc<[u8]>` frames; the router's
/// `crate::SharedBytes` is arena-aware under `compact-packet-store`.
sedsnet::SharedBytes to_frame_bytes(SharedBytes bytes) {
    return shared_bytes::convert<sedsnet::SharedBytes>(std::move(bytes));
}

bool packed_handler(const RouterTxHandlerFn& handler) {
    return handler.as_packed() != nullptr || handler.as_packed_with_priority() != nullptr;
}

/// The side's entry is present and has a packed TX handler.
bool side_is_packed(const RouterInner& st, RouterSideId side) {
    const auto& sides = st.sides.get();
    return side < sides.size() && sides[side].has_value() && packed_handler(sides[side]->tx_handler);
}

}  // namespace

#if SEDSNET_TEST_HOOKS
// Remaining direct callers exercise the generic frame primitive in tests.
Result<void> Router::send_side_frames_resumable(RouterSideId side, side_transport::SideTransportFrames frames,
                                                DynFnMut<Result<void>(std::span<const uint8_t>)> send) const {
    return send_side_frames_resumable_with_service(side, std::move(frames), EgressService{}, send);
}
#endif

Result<void> Router::send_side_frames_resumable_with_service(
    RouterSideId side, side_transport::SideTransportFrames frames, EgressService service,
    DynFnMut<Result<void>(std::span<const uint8_t>)> send) const {
    const bool bootstraps_template = frames.bootstraps_template();
    Result<void> result;
    if (frames.len() == 1) {
        size_t next = 0;
        result = frames.send_resuming(next, send);
    } else {
        const uint64_t key = frames.progress_key();
        const bool history_dependent = frames.history_dependent();
        result = run_side_chunk_transfer<void>(side, key, history_dependent, service,
                                               [&](size_t& next) { return frames.send_resuming(next, send); });
    }
    if (result.is_err() && bootstraps_template) {
        // Encoding has already inserted the TX template, but a busy or
        // failed handler did not accept its bootstrap. Keep dictionary
        // eviction history and force a full refresh on the next attempt.
        // Never clear RX templates or allocate during this recovery.
        auto st = state.lock();
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
            it->second->refresh_transmit_header_templates();
        }
    }
    return result;
}

Result<side_transport::SideTransportFrames> Router::split_side_transport_frame(RouterSideId _side, SharedBytes frame,
                                                                                size_t max_frame_bytes) const {
    (void)_side;
    const SharedStr sender = sender_arc();
    const std::string_view text = sender.view();
    return side_transport::SideTransportFrames::split(
        to_frame_bytes(std::move(frame)), max_frame_bytes,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

void Router::note_payload_codec_packet(RouterSideId side, const Packet& pkt, bool accepted) const {
    const uint64_t now = clock->now_ms();
    auto st = state.lock();
    if (!side_is_packed(*st, side)) return;
    if (accepted && pkt.data_type() == DataType::DISCOVERY_LEAVE) {
        for (auto& [id, transport] : st->side_transport) {
            (void)id;
            (void)transport->payload_codec.discovery_packet(pkt, true, now, discovery::DISCOVERY_ROUTE_TTL_MS);
        }
    } else if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
        (void)it->second->payload_codec.discovery_packet(pkt, accepted, now, discovery::DISCOVERY_ROUTE_TTL_MS);
    }
    if (st->shared_queue_bytes_used() > st->memory.max_queue_budget) {
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
            it->second->payload_codec.evict(now, discovery::DISCOVERY_ROUTE_TTL_MS);
        }
    }
}

void Router::note_payload_codec_address(RouterSideId side, std::span<const uint8_t> payload, bool accepted) const {
    const uint64_t now = clock->now_ms();
    auto st = state.lock();
    if (!side_is_packed(*st, side)) return;
    if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
        (void)it->second->payload_codec.address_payload(payload, accepted, now, discovery::DISCOVERY_ROUTE_TTL_MS);
    }
    if (st->shared_queue_bytes_used() > st->memory.max_queue_budget) {
        if (auto it = st->side_transport.find(side); it != st->side_transport.end()) {
            it->second->payload_codec.evict(now, discovery::DISCOVERY_ROUTE_TTL_MS);
        }
    }
}

Result<SharedBytes> Router::payload_for_transport_side(RouterSideId side, SharedBytes raw) const {
    return payload_for_transport_side_at(side, std::move(raw), clock->now_ms());
}

Result<SharedBytes> Router::payload_for_transport_side_at(RouterSideId side, SharedBytes raw, uint64_t now_ms) const {
    bool allowed = false;
    size_t budget = 0;
    {
        auto st = state.lock();
        budget = st->memory.max_queue_budget;
        auto it = st->side_transport.find(side);
        if (it == st->side_transport.end()) return Err(TelemetryError::BadArg());
        SideTransportState& transport = *it->second;
        const uint64_t generation = transport.payload_codec.generation();
        if (transport.payload_codec_choice != generation) {
            transport.payload_codec_choice = generation;
            transport.tx_chunk_progress.reset();
            transport.refresh_transmit_header_templates();
        }
        allowed = transport.payload_codec.allowed(now_ms);
    }
    SEDS_TRY_ASSIGN(auto frame, wire_format::payload_encoding_for_side(std::span<const uint8_t>(raw), allowed, budget));
    if (frame) return shared_bytes::convert<SharedBytes>(std::move(*frame));
    return raw;
}

Result<std::optional<payload_codec::QueueReservation<RouterInner>>> Router::prepare_queued_payload(
    RouterSideId side, RouterItem& data) const {
    using Out = std::optional<payload_codec::QueueReservation<RouterInner>>;
    SharedBytes* bytes = data.as_packed();
    if (bytes == nullptr) return Out();
    {
        const std::span<const uint8_t> view(*bytes);
        if (view.empty() || (view[0] & 0x11) != 1) return Out();
    }
    bool capable = false;
    {
        auto st = state.lock();
        auto it = st->side_transport.find(side);
        capable = it != st->side_transport.end() && it->second->payload_codec.allowed(clock->now_ms());
    }
    if (capable) return Out();
    SEDS_TRY_ASSIGN(const size_t bound, wire_format::decoded_frame_upper_bound(std::span<const uint8_t>(*bytes)));
    constexpr size_t extra = rust_size::SHARED_BYTES + sizeof(bool) + sizeof(uint8_t) + sizeof(uint64_t);
    if (bound > SIZE_MAX - extra) return Err(TelemetryError::Io("memory pressure"));
    const size_t required = bound + extra;
    SEDS_TRY_ASSIGN(auto reservation, payload_codec::QueueReservation<RouterInner>::acquire(state, required));
    SEDS_TRY_ASSIGN(*bytes, payload_for_transport_side(side, *bytes));
    return Out(std::move(reservation));
}

Result<side_transport::SideTransportFrames> Router::encode_side_transport_frames(RouterSideId side,
                                                                                  RouterSideOptions opts,
                                                                                  SharedBytes raw) const {
    return encode_side_transport_frames_known(side, std::move(opts), std::move(raw), std::nullopt);
}

Result<side_transport::SideTransportFrames> Router::encode_side_transport_frames_known(
    RouterSideId side, RouterSideOptions opts, SharedBytes raw_in, std::optional<bool> known_reliable) const {
    using side_transport::SideTransportFrames;
    const uint64_t now_ms = clock->now_ms();
    SEDS_TRY_ASSIGN(SharedBytes raw, payload_for_transport_side_at(side, std::move(raw_in), now_ms));
    if (!opts.header_template_enabled && opts.max_frame_bytes == 0) {
        return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
    }

    const size_t raw_len = raw.len();
    if (opts.max_frame_bytes != 0 && raw_len > opts.max_frame_bytes) {
        // Canonical bytes keep a partially accepted transfer independent
        // of dictionary churn while other traffic is serviced.
        SEDS_TRY_ASSIGN(SideTransportFrames frames, split_side_transport_frame(side, std::move(raw), opts.max_frame_bytes));
        auto st = state.lock();
        SideRuntimeStatsInner& stats = side_stats_entry(*st, side);
        stats.note_side_transport_full(raw_len, frames.wire_len());
        stats.note_side_transport_chunks(frames.len());
        return frames;
    }
    // A bundling writer packs canonical frames itself; templates or a
    // side wrapper would only hide them from it.
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    if (side_compact_bundle_active(side)) {
        auto st = state.lock();
        side_stats_entry(*st, side).note_side_transport_full(raw_len, raw_len);
        return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
    }
#endif

    if (!opts.header_template_enabled) {
        // Canonical frames identify themselves by their first byte; a
        // side without templates sends them bare.
        {
            auto st = state.lock();
            side_stats_entry(*st, side).note_side_transport_full(raw_len, raw_len);
        }
        return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
    }

    // The canonical bytes stay pinned for the rest of the encode (the
    // extracted template view borrows them).
    const std::span<const uint8_t> raw_view(raw);
    bool reliable = false;
    if (known_reliable) {
        reliable = *known_reliable;
    } else {
        SEDS_TRY_ASSIGN(auto frame, wire_format::peek_routing_frame_info_unchecked(raw_view));
        const DataType ty = frame.envelope.ty;
        reliable = is_reliable_type(ty) || frame.reliable.has_value()
                   // Managed-variable delivery freezes destination owners even
                   // when the application schema itself is best effort. Its
                   // end-to-end receipt must not depend on a lossy dictionary
                   // bootstrap, and transports must be able to prioritize it
                   // independently of queued schema/template frames.
                   || frame.envelope.target_sender_count() != 0 || ty == DataType::RELIABLE_ACK ||
                   ty == DataType::RELIABLE_PARTIAL_ACK || ty == DataType::RELIABLE_PACKET_REQUEST;
    }
    // Parsed once; only a frame that will use the dictionary needs it.
    // Frames that carry a reliable header have no template.
    std::optional<side_transport::SideFrameParts> extracted;
    if (!reliable) extracted = side_transport::extract_side_header_template_view(raw_view).ok();
    reliable = reliable || !extracted.has_value();

    std::optional<lock::RouterMutex<RouterInner>::Guard> st(state.lock());
    // Shared buses cannot retain one coherent dictionary across
    // independent producers. Do not build owned templates or wrap
    // canonical bytes when no dictionary can be used.
    const bool without_dictionary =
        opts.max_side_transport_templates == 0 || side_has_multiple_announcers_locked(**st, side, now_ms);
    if (without_dictionary || reliable) {
        if (without_dictionary) {
            auto it = (*st)->side_transport.find(side);
            if (it == (*st)->side_transport.end()) return Err(TelemetryError::BadArg());
            const size_t removed = it->second->trim_tx_templates_to(0);
            for (size_t i = 0; i < removed; ++i) side_stats_entry(**st, side).note_side_transport_template_eviction();
        }
        side_stats_entry(**st, side).note_side_transport_full(raw_len, raw_len);
        return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
    }
    // "dictionary frames are extracted"
    const side_transport::SideFrameParts parts = *extracted;
    const side_transport::SideHeaderTemplateView& tmpl = parts.template_;
    const DataType _ty = parts.ty;
    const uint64_t timestamp = parts.timestamp;

    if (memory_admission::supports_work_kinds()) {
        bool cached = false;
        if (auto it = (*st)->side_transport.find(side); it != (*st)->side_transport.end()) {
            cached = it->second->tx_template_ids.count(tmpl.hash) != 0 && it->second->tx_templates.count(tmpl.hash) != 0;
        }
        if (!cached) {
            // The probe is application code: never call it under the lock.
            st.reset();
            auto probe = memory_admission::check_receive(raw_view);
            if (probe.is_err() && probe.error().is(TelemetryError::Kind::Io, "memory pressure")) {
                // Compression is optional. Retain the canonical shared frame
                // instead of allocating a dictionary entry under pressure.
                // Oversized frames returned through the normal chunker above.
                {
                    auto relocked = state.lock();
                    side_stats_entry(*relocked, side).note_side_transport_full(raw_len, raw_len);
                }
                return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
            }
            st.emplace(state.lock());
        }
    }
    RouterInner& inner = **st;

    // Reliable and frozen-owner packets already returned above.
    // Classify once per encode rather than repeating a schema lookup.
    /* Keep the sender's compact dictionary within the smallest
     * capacity advertised by a live peer on this side. Template
     * IDs otherwise outlive entries on a smaller receiver and
     * later compact values are silently undecodable. */
    size_t effective_template_limit = opts.max_side_transport_templates;
    {
        /* Template ids are small and side-local, so a receiver cannot
         * tell two producers' templates apart. Use templates only once
         * discovery shows exactly one live hop-local peer on the side, or
         * the application declared the side point to point; until then,
         * and on shared buses, frames are self-describing. Discovery
         * still overrides a declaration once it sees a second hop-local
         * peer. Before that, a mistaken declaration (a second producer
         * on the side) is guarded only by the 3-bit template generation,
         * so declare only links that really have one producer. */
        const DiscoverySideState* route = inner.discovery_routes.find(side);
        size_t hop_local_peers = 0;
        if (route != nullptr) {
            for (const auto& [name, sender] : route->announcers) {
                (void)name;
                if (hop_local_peers >= 2) break;
                if (sender->has_live_hop_local_evidence(now_ms)) hop_local_peers += 1;
            }
        }
        if (hop_local_peers > 1 || (hop_local_peers == 0 && !opts.point_to_point)) effective_template_limit = 0;
        if (route != nullptr) {
            size_t active_peers = 0;
            for (const auto& [name, sender] : route->announcers) {
                (void)name;
                if (sat_sub_u64(now_ms, sender->last_seen_ms) <= discovery::DISCOVERY_ROUTE_TTL_MS) active_peers += 1;
            }
            /* Compact template state is intentionally side-local.
             * On a shared bus, independent producers cannot divide
             * a receiver's bounded dictionary between themselves,
             * so their compact frames can evict one another. Keep
             * compression for point-to-point links and
             * automatically use self-describing full frames once
             * discovery proves a side is multi-producer. */
            if (active_peers > 1) {
                effective_template_limit = 0;
            } else {
                for (const auto& [name, sender] : route->announcers) {
                    (void)name;
                    if (!sender->link_capabilities) continue;
                    const discovery::LinkCapabilities& caps = *sender->link_capabilities;
                    if ((caps.flags & discovery::LINK_CAPABILITY_HEADER_TEMPLATES) != 0 &&
                        caps.max_side_transport_templates > 0) {
                        effective_template_limit =
                            std::min(effective_template_limit, static_cast<size_t>(caps.max_side_transport_templates));
                    }
                }
            }
        }
    }
    {
        auto it = inner.side_transport.find(side);
        if (it == inner.side_transport.end()) return Err(TelemetryError::BadArg());
        const size_t trimmed = it->second->trim_tx_templates_to(effective_template_limit);
        for (size_t i = 0; i < trimmed; ++i) side_stats_entry(inner, side).note_side_transport_template_eviction();
    }
    if (effective_template_limit == 0) {
        // No dictionary this side can share: the canonical frame.
        side_stats_entry(inner, side).note_side_transport_full(raw_len, raw_len);
        return SideTransportFrames::single(to_frame_bytes(std::move(raw)));
    }
    auto side_it = inner.side_transport.find(side);
    if (side_it == inner.side_transport.end()) return Err(TelemetryError::BadArg());
    SideTransportState& side_state = *side_it->second;
    uint32_t template_id = 0;
    uint64_t base = 0;
    bool use_compact = false;
    if (auto found = side_state.tx_template_ids.find(tmpl.hash); found != side_state.tx_template_ids.end()) {
        const uint32_t id = found->second;
        /* A full refresh makes compact transport self-healing when
         * the receiver missed the original template frame. */
        constexpr uint8_t FULL_REFRESH_AFTER_COMPACT_FRAMES = 8;
        base = timestamp;
        if (auto ts = side_state.tx_last_timestamps.find(id); ts != side_state.tx_last_timestamps.end()) base = ts->second;
        uint8_t& compact_uses = side_state.tx_compact_uses[id];
        // Discovery must bootstrap even when a receiver lost its dictionary.
        const bool discovery_refresh = discovery::is_discovery_type(_ty);
        // Compact timestamps are deltas from the template's base,
        // which only a FULL frame sets; a delta that no longer fits
        // moves the base, in a new generation, with the next (now
        // forced) FULL frame.
        const bool in_range = side_transport::zigzag(static_cast<int64_t>(timestamp - base)) <=
                              side_transport::SIDE_TRANSPORT_MAX_TS_DELTA;
        use_compact = compact_uses < FULL_REFRESH_AFTER_COMPACT_FRAMES && !discovery_refresh && in_range;
        if (use_compact) {
            compact_uses = compact_uses == UINT8_MAX ? UINT8_MAX : static_cast<uint8_t>(compact_uses + 1);
        } else {
            compact_uses = 0;
            if (!in_range) {
                base = timestamp;
                side_state.tx_last_timestamps.insert_or_assign(id, base);
                uint8_t& generation = side_state.tx_template_gens[id];
                generation = static_cast<uint8_t>(generation + 1) & side_transport::TEMPLATE_GEN_MASK;
            }
        }
        template_id = id;
    } else {
        /* Template ids are small (one ULEB128 byte for up to 15
         * templates): the lowest id this side is not using. A
         * redefined id starts a new generation, so a receiver still
         * holding its previous template drops compact frames until
         * the new FULL frame arrives. A receiver that holds another
         * producer's template under the same id (a shared bus before
         * discovery shows it is shared) cannot be told apart, which
         * is why templates need a single peer (see above). */
        uint32_t candidate = 1;
        for (;; ++candidate) {
            bool used = false;
            for (const auto& [hash, in_use] : side_state.tx_template_ids) {
                (void)hash;
                if (in_use == candidate) {
                    used = true;
                    break;
                }
            }
            if (!used) break;
            // "fewer templates than ids"
            if (candidate == UINT32_MAX) std::abort();
        }
        template_id = candidate;
        auto gen_it = side_state.tx_template_gens.try_emplace(template_id, UINT8_MAX).first;
        gen_it->second = static_cast<uint8_t>(gen_it->second + 1) & side_transport::TEMPLATE_GEN_MASK;
        const bool evicted = side_state.insert_tx_template(tmpl.into_owned(), template_id, effective_template_limit);
        if (evicted) side_stats_entry(inner, side).note_side_transport_template_eviction();
        if (auto again = inner.side_transport.find(side);
            again != inner.side_transport.end() && effective_template_limit > 0) {
            again->second->tx_last_timestamps.insert_or_assign(template_id, timestamp);
        }
        base = timestamp;
        use_compact = false;
    }
    uint8_t generation = 0;
    if (auto it = inner.side_transport.find(side); it != inner.side_transport.end()) {
        if (auto gen = it->second->tx_template_gens.find(template_id); gen != it->second->tx_template_gens.end()) {
            generation = gen->second;
        }
    }

    const std::optional<size_t> compact_payload_len =
        use_compact ? std::optional<size_t>(parts.payload.size()) : std::nullopt;
    SharedBytes frame;
    if (use_compact) {
        const side_transport::SideHeaderBytes head =
            side_transport::compact_frame_head(parts, template_id, generation, base);
        frame = shared_bytes::convert<SharedBytes>(
            side_transport::frame_with_crc_from_parts({head.as_slice(), parts.payload}));
    } else {
        frame = shared_bytes::convert<SharedBytes>(side_transport::encode_full_frame(
            raw_view, template_id, generation, static_cast<int64_t>(base - timestamp)));
    }
    const size_t wrapped_len = frame.len();
    if (opts.max_frame_bytes != 0 && wrapped_len > opts.max_frame_bytes) {
        st.reset();
        return finish_side_transport_frames(side, opts, std::move(frame), raw_len, compact_payload_len);
    }
    // One frame: its statistics are known before it is written.
    note_side_transport_frames_locked(inner, side, opts, raw_len, wrapped_len, 1, compact_payload_len);
    st.reset();
    return SideTransportFrames::single(to_frame_bytes(std::move(frame)));
}

Result<side_transport::SideTransportFrames> Router::finish_side_transport_frames(
    RouterSideId side, const RouterSideOptions& opts, SharedBytes wrapped, size_t raw_len,
    std::optional<size_t> compact_payload_len) const {
    Result<side_transport::SideTransportFrames> split =
        opts.max_frame_bytes != 0 && wrapped.len() > opts.max_frame_bytes
            ? split_side_transport_frame(side, std::move(wrapped), opts.max_frame_bytes)
            : Result<side_transport::SideTransportFrames>(
                  side_transport::SideTransportFrames::single(to_frame_bytes(std::move(wrapped))));
    SEDS_TRY_ASSIGN(side_transport::SideTransportFrames frames, std::move(split));
    auto st = state.lock();
    note_side_transport_frames_locked(*st, side, opts, raw_len, frames.wire_len(), frames.len(), compact_payload_len);
    return frames;
}

void Router::note_side_transport_frames_locked(RouterInner& st, RouterSideId side, const RouterSideOptions& opts,
                                               size_t raw_len, size_t wire_len, size_t frame_count,
                                               std::optional<size_t> compact_payload_len) {
    SideRuntimeStatsInner& stats = side_stats_entry(st, side);
    if (compact_payload_len) {
        const size_t overhead = sat_sub(wire_len, *compact_payload_len);
        stats.note_side_transport_compact(raw_len, wire_len, overhead, false, false);
        if (opts.compact_header_target_bytes != 0 && overhead > opts.compact_header_target_bytes) {
            stats.note_side_transport_compact_target_miss();
        }
    } else {
        stats.note_side_transport_full(raw_len, wire_len);
    }
    if (frame_count > 1) stats.note_side_transport_chunks(frame_count);
}

void Router::expire_side_chunks() const {
    const uint64_t now = clock->now_ms();
    auto st = state.lock();
    expire_side_chunks_locked(*st, now);
}

void Router::expire_side_chunks_locked(RouterInner& st, uint64_t now) {
    for (auto& [id, side] : st.side_transport) {
        (void)id;
        side->payload_codec.expire(now, discovery::DISCOVERY_ROUTE_TTL_MS);
        const uint32_t reclaimed = side_transport::SideChunkAssembly::expire(side->rx_chunks, side->rx_chunk_bytes, now);
        const uint64_t total = uint64_t{side->rx_chunk_reclaims} + reclaimed;
        side->rx_chunk_reclaims = total > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(total);
    }
}

}  // namespace sedsnet::router
