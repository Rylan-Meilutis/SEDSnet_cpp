// Port of src/router/prepared_p2p.rs: hosted two-phase P2P admission.
// Preparation may block/allocate; admission never waits for SDK mutexes and
// never calls a clock/provider/transport/user handler. Allocator/deallocator
// latency (notably opening a map session) is not bounded: this is neither a
// realtime nor a lock-free API.
// Upstream module gate: `#[cfg(feature = "std")]`.

#include <cstdlib>
#include "platform.hpp"

#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_STD

size_t RouterInner::prepared_shared_queue_bytes_used(const config::PreparedSchemaGuard& schema) const {
    return queued_packet_budget_used(schema);
}

void RouterInner::invalidate_prepared_p2p() { p2p_revision = sat_add_u64(p2p_revision, 1); }

std::optional<AddressBookEntry> Router::prepared_p2p_target(const RouterInner& st, P2pTarget target) {
    if (const auto* name_ptr = std::get_if<0>(&target.v)) {
        const std::string_view name = *name_ptr;
        auto it = st.address_book.find(name);
        if (it != st.address_book.end()) return *it->second;
        const NodeAddress address = packet::sender_address_u32(name);
        const std::optional<std::string> resolved = hostname_for_address_locked(st, address);
        if (!resolved.has_value() || *resolved != name) return std::nullopt;
        AddressBookEntry out;
        out.hostname = SharedStr(name);
        out.address = address;
        out.requested_address = 0;
        out.mode = AddressAssignmentMode::Dynamic();
        out.birth_ms = 0;
        out.owner_hash = sender_hash(name);
        out.last_seen_ms = 0;
        return out;
    }
    const NodeAddress address = std::get<1>(target.v);
    auto by_value = st.address_by_value.find(address);
    if (by_value != st.address_by_value.end()) {
        auto it = st.address_book.find(by_value->second);
        if (it != st.address_book.end()) return *it->second;
    }
    const std::optional<std::string> name = hostname_for_address_locked(st, address);
    if (!name.has_value()) return std::nullopt;
    return prepared_p2p_target(st, P2pTarget::Hostname(*name));
}

// Build only from the captured schema, including encryption policy. A
// concurrent schema ABA cannot make packing silently use another policy.
Result<RouterItem> Router::prepared_p2p_frame(const AddressBookEntry& local, const AddressBookEntry& peer,
                                              const MessageMeta& meta, std::pair<P2pPort, P2pPort> ports,
                                              uint64_t timestamp, SharedBytes stream, size_t budget) const {
    SEDS_TRY_ASSIGN(SharedBytes outer, encode_p2p_stream_message(local.hostname.view(), local.address, ports.first,
                                                                 ports.second, stream.span()));
    const uint64_t target = sender_hash(peer.hostname.view());
    SEDS_TRY_ASSIGN(Packet packet,
                    Packet::new_with_owned_wire_contract(
                        DataType::P2P_MESSAGE, SharedSlice<DataEndpoint>::copy_from({DataEndpoint::DISCOVERY}),
                        local.hostname, timestamp, packet::next_packet_nonce_for(timestamp),
                        config::StandardSmallPayload::from_arc(
                            shared_bytes::convert<sedsnet::SharedSlice<uint8_t>>(std::move(outer))),
                        meta.element, SharedSlice<uint64_t>::copy_from({target})));
    stamp_reliable_origin(packet);
    std::optional<wire_format::ReliableHeader> reliable;
    if (meta.reliable != ReliableMode::None) {
        reliable = wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0};
    }
    bool require_crypto = false;
    switch (cfg.e2e_encryption()) {
        case RouterE2eEncryptionMode::Disabled:
        case RouterE2eEncryptionMode::RequiredOnly:
            require_crypto = meta.e2e_encryption == E2eEncryptionPolicy::RequireOn;
            break;
        case RouterE2eEncryptionMode::Preferred:
            require_crypto = meta.e2e_encryption == E2eEncryptionPolicy::PreferOn ||
                             meta.e2e_encryption == E2eEncryptionPolicy::RequireOn;
            break;
        case RouterE2eEncryptionMode::ForceAll:
            require_crypto = true;
            break;
    }
    if (require_crypto && !e2e_crypto_supported()) return Err(TelemetryError::BadArg());
    std::optional<wire_format::E2eSealConfig> seal;
    if (require_crypto) seal = wire_format::E2eSealConfig{cfg.e2e_key_id()};
    SEDS_TRY_ASSIGN(sedsnet::SharedSlice<uint8_t> packed,
                    wire_format::pack_routed_packet(packet, reliable, meta.element,
                                                    std::span<const uint64_t>(&target, 1), seal));
    SharedBytes bytes = shared_bytes::convert<SharedBytes>(std::move(packed));
    SEDS_TRY_ASSIGN(std::optional<sedsnet::SharedSlice<uint8_t>> raw,
                    wire_format::payload_encoding_for_retention(bytes.span(), budget));
    if (raw.has_value()) bytes = shared_bytes::convert<SharedBytes>(std::move(*raw));
    RouterItem item = RouterItem::from_packed(std::move(bytes));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    SEDS_TRY(item.park_for_queue());
#endif
    return item;
}

// Captured protocol/identity inputs remain explicit through preparation.
Result<PreparedP2p> Router::finish_p2p_preparation(AddressBookEntry local, AddressBookEntry peer, MessageMeta meta,
                                                   uint64_t revision, uint32_t stream_id, uint32_t sequence,
                                                   Action action, std::pair<uint16_t, uint16_t> ports,
                                                   std::array<std::optional<SharedBytes>, 2> payloads,
                                                   uint64_t timestamp, size_t budget) const {
    const bool local_delivery = local.hostname == peer.hostname;
    const uint8_t priority = std::min<uint8_t>(meta.priority, 253);
    std::array<std::optional<RouterItem>, 2> frames{};
    std::array<size_t, 2> costs{0, 0};
    size_t count = 0;
    for (auto& payload : payloads) {
        if (!payload.has_value()) continue;
        SEDS_TRY_ASSIGN(RouterItem frame,
                        prepared_p2p_frame(local, peer, meta, ports, timestamp, std::move(*payload), budget));
        if (local_delivery) {
            costs[count] = RouterRxItem{std::nullopt, frame, priority}.byte_cost();
        } else {
            TxQueued queued;
            queued.disposable = 0;
            queued.item = RouterTxItem(RouterTxItem::Broadcast{frame});
            queued.ignore_local = true;
            queued.priority = priority;
            queued.delivery_state = QueuedDelivery::Untracked;
            queued.accepted_type = DataType::P2P_MESSAGE.as_u32();
            queued.deferred_since_ms = 0;
            queued.retry_after_ms = 0;
            costs[count] = queued.byte_cost();
        }
        frames[count] = std::move(frame);
        count += 1;
    }
    PreparedP2p out;
    out.router = this;
    out.local = std::move(local);
    out.peer = std::move(peer);
    out.meta = std::move(meta);
    out.revision = revision;
    out.stream_id = stream_id;
    out.sequence = sequence;
    out.action = std::move(action);
    out.frames = std::move(frames);
    out.costs = costs;
    out.count = count;
    out.local_delivery = local_delivery;
    out.admitted = false;
    out.retired = std::nullopt;
    return out;
}

/// Preparation may wait, allocate and call a clock/crypto provider. It does
/// not open an active session or publish anything. Explicit timestamps,
/// including zero, are frozen exactly; no timestamp is sampled on admission.
Result<PreparedP2p> Router::prepare_p2p_stream_open(P2pTarget target, uint16_t peer_port, uint16_t local_port,
                                                    std::optional<uint64_t> timestamp) const {
    SEDS_TRY(ensure_application_origin_allowed());
    if (peer_port == 0 || local_port == 0) return Err(TelemetryError::BadArg());
    const uint64_t ts = timestamp.has_value() ? *timestamp : packet_timestamp_ms();
    MessageMeta meta = message_meta(DataType::P2P_MESSAGE);
    AddressBookEntry local;
    AddressBookEntry peer;
    uint64_t revision = 0;
    P2pStreamId id = 0;
    size_t budget = 0;
    bool peer_address_bound = false;
    {
        auto st = state.lock();
        if (st->p2p_revision == UINT64_MAX) return Err(TelemetryError::Io("p2p revision exhausted"));
        std::optional<AddressBookEntry> found = prepared_p2p_target(*st, target);
        if (!found.has_value()) return Err(TelemetryError::BadArg());
        peer = std::move(*found);
        const std::optional<bool> bound = p2p_target_address_bound_locked(*st, peer);
        if (!bound.has_value()) return Err(TelemetryError::Io("p2p target identity changed"));
        peer_address_bound = *bound;
        if (!st->local_services) return Err(TelemetryError::PermissionDenied());
        const LocalServicesState& services = *st->local_services;
        id = std::max<P2pStreamId>(services.next_p2p_stream_id, 1);
        const P2pStreamId first = id;
        while (services.p2p_stream_sessions.count(id) != 0) {
            id = std::max<P2pStreamId>(id + 1, 1);
            if (id == first) return Err(TelemetryError::Io("p2p stream id exhausted"));
        }
        local = st->local_address;
        revision = st->p2p_revision;
        budget = st->memory.max_queue_budget;
    }
    P2pStreamSession session{peer.hostname, peer.address, local_port, peer_port, 0, 1, false, peer_address_bound};
    SEDS_TRY_ASSIGN(SharedBytes syn, encode_p2p_stream_payload(P2P_STREAM_SYN, id, 0, 0, {}));
    return finish_p2p_preparation(std::move(local), std::move(peer), std::move(meta), revision, id, 0,
                                  Action{Action::Open{std::move(session)}}, {local_port, peer_port},
                                  {std::optional<SharedBytes>(std::move(syn)), std::nullopt}, ts, budget);
}

/// Prepare DATA/FIN/RST. A required refresh SYN and control/data frame form
/// one atomic local admission batch; network delivery remains asynchronous.
Result<PreparedP2p> Router::prepare_p2p_stream_control(uint32_t id, P2pStreamOperation operation,
                                                       std::optional<uint64_t> timestamp) const {
    SEDS_TRY(ensure_application_origin_allowed());
    const uint64_t ts = timestamp.has_value() ? *timestamp : packet_timestamp_ms();
    MessageMeta meta = message_meta(DataType::P2P_MESSAGE);
    AddressBookEntry local;
    AddressBookEntry peer;
    P2pStreamSession session;
    uint64_t revision = 0;
    size_t budget = 0;
    {
        auto st = state.lock();
        if (st->p2p_revision == UINT64_MAX) return Err(TelemetryError::Io("p2p revision exhausted"));
        if (!st->local_services) return Err(TelemetryError::BadArg());
        auto it = st->local_services->p2p_stream_sessions.find(id);
        if (it == st->local_services->p2p_stream_sessions.end()) return Err(TelemetryError::BadArg());
        session = it->second;
        std::optional<AddressBookEntry> found =
            prepared_p2p_target(*st, P2pTarget::Hostname(session.peer_hostname.view()));
        if (!found.has_value()) return Err(TelemetryError::BadArg());
        peer = std::move(*found);
        // Topology-only routing entries carry a compact hostname hash, not
        // the assigned source address learned from the handshake.
        if (session.peer_address_bound) {
            auto assigned = st->address_book.find(session.peer_hostname.view());
            if (assigned != st->address_book.end() && assigned->second->address != session.peer_address) {
                return Err(TelemetryError::Io("p2p peer identity changed"));
            }
        }
        local = st->local_address;
        revision = st->p2p_revision;
        budget = st->memory.max_queue_budget;
    }
    uint8_t flags = P2P_STREAM_FIN;
    std::span<const uint8_t> payload;
    switch (operation.kind) {
        case P2pStreamOperation::Kind::Data:
            flags = P2P_STREAM_DATA;
            payload = operation.data;
            break;
        case P2pStreamOperation::Kind::Close:
            flags = P2P_STREAM_FIN;
            break;
        case P2pStreamOperation::Kind::Reset:
            flags = P2P_STREAM_RST;
            break;
    }
    SEDS_TRY_ASSIGN(SharedBytes frame,
                    encode_p2p_stream_payload(flags, id, session.peer_stream_id, session.next_sequence, payload));
    std::optional<SharedBytes> syn;
    if (session.peer_stream_id == 0) {
        SEDS_TRY_ASSIGN(syn, encode_p2p_stream_payload(P2P_STREAM_SYN, id, 0, 0, {}));
    }
    std::array<std::optional<SharedBytes>, 2> payloads;
    if (syn.has_value()) {
        payloads = {std::move(syn), std::optional<SharedBytes>(std::move(frame))};
    } else {
        payloads = {std::optional<SharedBytes>(std::move(frame)), std::nullopt};
    }
    return finish_p2p_preparation(std::move(local), std::move(peer), std::move(meta), revision, id,
                                  session.next_sequence, Action{Action::Control{flags, session.next_sequence}},
                                  {session.local_port, session.peer_port}, std::move(payloads), ts, budget);
}

/// No SDK mutex wait or callback/clock/provider. Busy/Stale/Capacity have
/// zero protocol effects and keep caller buffers. Successful queue ownership
/// is not peer delivery/completion. Map allocation may occur on open;
/// allocator latency is NOT bounded. Drop preparation outside caller guards.
Expected<P2pAdmission, TryP2pError> Router::try_queue_prepared_p2p(PreparedP2p& prepared) const {
    using Out = Expected<P2pAdmission, TryP2pError>;
    if (prepared.admitted) return Out::err(TryP2pError::AlreadyAdmitted);
    if (this != prepared.router || !routing_config::local_services(cfg.role)) return Out::err(TryP2pError::Stale);
    auto guard = state.try_lock();
    if (!guard.has_value()) return Out::err(TryP2pError::Busy);
    RouterInner& st = **guard;
    auto schema = config::try_prepared_schema_guard();
    if (!schema.has_value()) return Out::err(TryP2pError::Busy);
    if (st.p2p_revision == UINT64_MAX || st.p2p_revision != prepared.revision || st.local_address != prepared.local ||
        !schema->matches(DataType::P2P_MESSAGE, prepared.meta)) {
        return Out::err(TryP2pError::Stale);
    }
    // The revision covers address ingests; compare direct identity without
    // invoking resolution, allocating a hostname or sampling a clock here.
    {
        auto peer = st.address_book.find(prepared.peer.hostname.view());
        if (peer != st.address_book.end() && !(*peer->second == prepared.peer)) return Out::err(TryP2pError::Stale);
    }
    if (!st.local_services) return Out::err(TryP2pError::Stale);
    {
        const LocalServicesState& services = *st.local_services;
        if (const auto* open = std::get_if<Action::Open>(&prepared.action.v)) {
            if (!open->session.has_value() || services.p2p_stream_sessions.count(prepared.stream_id) != 0) {
                return Out::err(TryP2pError::Stale);
            }
        } else {
            const auto& control = std::get<Action::Control>(prepared.action.v);
            auto it = services.p2p_stream_sessions.find(prepared.stream_id);
            if (it == services.p2p_stream_sessions.end() || it->second.next_sequence != control.expected_sequence) {
                return Out::err(TryP2pError::Stale);
            }
        }
    }
    const std::span<const size_t> costs(prepared.costs.data(), prepared.count);
    size_t total = 0;
    for (size_t c : costs) {
        if (c > SIZE_MAX - total) return Out::err(TryP2pError::Capacity);
        total += c;
    }
    const size_t used = st.prepared_shared_queue_bytes_used(*schema);
    const bool fits = prepared.local_delivery ? st.received_queue.fits_prepared_batch(costs)
                                              : st.transmit_queue.fits_prepared_batch(costs);
    if (total > SIZE_MAX - used || used + total > st.memory.max_queue_budget || !fits) {
        return Out::err(TryP2pError::Capacity);
    }
    uint8_t priority = std::min<uint8_t>(prepared.meta.priority, 253);
    QueuedDelivery delivery = QueuedDelivery::Untracked;
    switch (prepared.meta.reliable) {
        case ReliableMode::Ordered:
            delivery = QueuedDelivery::Ordered;
            break;
        case ReliableMode::Unordered:
            delivery = QueuedDelivery::Unordered;
            break;
        case ReliableMode::None:
            delivery = QueuedDelivery::Untracked;
            break;
    }
    if (!prepared.local_delivery && delivery == QueuedDelivery::Ordered) {
        for (const TxQueued& q : st.transmit_queue.iter()) {
            if (RouterInner::ordered_original_type(q) == std::optional<DataType>(DataType::P2P_MESSAGE)) {
                priority = q.priority;
                delivery = QueuedDelivery::OrderedTail;
                break;
            }
        }
    }
    // All fallible checks end above. Same core+schema guards span map,
    // sequence/cursor and complete queue batch commit. No eviction/growth.
    LocalServicesState& services = *st.local_services;
    if (auto* open = std::get_if<Action::Open>(&prepared.action.v)) {
        if (!open->session.has_value()) SEDSNET_PANIC("unadmitted open");  // expect("unadmitted open")
        services.p2p_stream_sessions.insert_or_assign(prepared.stream_id, std::move(*open->session));
        open->session.reset();
        services.next_p2p_stream_id = std::max<P2pStreamId>(prepared.stream_id + 1, 1);
    } else {
        const auto& control = std::get<Action::Control>(prepared.action.v);
        if ((control.flags & (P2P_STREAM_FIN | P2P_STREAM_RST)) != 0) {
            auto it = services.p2p_stream_sessions.find(prepared.stream_id);
            if (it != services.p2p_stream_sessions.end()) {
                prepared.retired = std::move(it->second);
                services.p2p_stream_sessions.erase(it);
            } else {
                prepared.retired = std::nullopt;
            }
        } else {
            auto it = services.p2p_stream_sessions.find(prepared.stream_id);
            if (it == services.p2p_stream_sessions.end()) SEDSNET_PANIC("validated session");  // expect("validated session")
            it->second.next_sequence = std::max<uint32_t>(it->second.next_sequence + 1, 1);
        }
    }
    for (size_t n = 0; n < prepared.count; ++n) {
        if (!prepared.frames[n].has_value()) SEDSNET_PANIC("prepared frame");  // expect("prepared frame")
        RouterItem data = std::move(*prepared.frames[n]);
        prepared.frames[n].reset();
        if (prepared.local_delivery) {
            st.received_queue.push_prepared_batch_item(RouterRxItem{std::nullopt, std::move(data), priority},
                                                       prepared.costs[n], priority,
                                                       [](const RouterRxItem& q) { return q.priority; });
        } else {
            TxQueued queued;
            queued.disposable = delivery == QueuedDelivery::Untracked ? TX_DISPOSABLE : 0;
            queued.item = RouterTxItem(RouterTxItem::Broadcast{std::move(data)});
            queued.ignore_local = true;
            queued.priority = priority;
            queued.delivery_state = delivery;
            queued.accepted_type = DataType::P2P_MESSAGE.as_u32();
            queued.deferred_since_ms = 0;
            queued.retry_after_ms = 0;
            st.transmit_queue.push_prepared_batch_item(std::move(queued), prepared.costs[n], priority,
                                                       [](const TxQueued& q) { return q.priority; });
        }
    }
    st.invalidate_prepared_p2p();
    prepared.admitted = true;
    return Out::ok(P2pAdmission{prepared.stream_id, prepared.sequence, static_cast<uint8_t>(prepared.count)});
}

#endif  // SEDSNET_FEATURE_STD

}  // namespace sedsnet::router
