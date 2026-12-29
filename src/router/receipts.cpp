// Port of src/router/receipts.rs: proxy edge receipts, reliable return
// routes and local reliable admission.
#include <algorithm>
#include "platform.hpp"
#include <cstring>

#include "router.hpp"

namespace sedsnet::router {

namespace {

bool payload_is_id(std::span<const uint8_t> payload, uint64_t packet_id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(packet_id >> (8 * i))) return false;
    }
    return true;
}

}  // namespace

// Close a duplicate edge of a segment proxy. While it owns the downstream
// subtree any edge is answered, the parent's too once its segment receipt was
// sent (a retry there means that receipt was lost). After the subtree
// completed, a non-parent edge (a cycle's back edge) is still answered; the
// parent's retry is answered by the completed-contract path.
Result<void> Router::queue_duplicate_proxy_edge_receipt(const RouterRxItem& item, uint64_t packet_id) const {
    if (!item.src) return Ok();
    const RouterSideId src = *item.src;
    auto eligible = [&](const RouterInner& st) { return proxy_edge_receipt_state(st, packet_id, src); };
    std::optional<bool> pending;
    {
        auto st = state.lock();
        pending = eligible(st.get());
    }
    if (!pending) return Ok();
    if (!*pending) return queue_completed_proxy_edge_receipt(item, src, packet_id);
    SharedStr local_sender = sender_arc();
    uint64_t local_hash = sender_hash(local_sender.view());
    uint32_t source_address;
    if (const Packet* packet = item.data.as_packet()) {
        SEDS_TRY(packet->validate());
        std::span<const uint64_t> targets = packet->wire_target_senders();
        if (std::find(targets.begin(), targets.end(), local_hash) == targets.end()) return Ok();
        source_address = packet::sender_address_u32(packet->sender());
    } else {
        auto outer = shared_bytes::with_slice(*item.data.as_packed(), [&](std::span<const uint8_t> view)
                                                                          -> Result<std::optional<uint32_t>> {
            SEDS_TRY_ASSIGN(wire_format::RoutingFrameInfo frame, wire_format::peek_routing_frame_info_unchecked(view));
            for (uint64_t target : frame.envelope.target_senders()) {
                if (target == local_hash) return std::optional<uint32_t>(frame.envelope.source_address);
            }
            return std::optional<uint32_t>();
        });
        SEDS_TRY_ASSIGN(Result<std::optional<uint32_t>> inner, std::move(outer));
        SEDS_TRY_ASSIGN(std::optional<uint32_t> address, std::move(inner));
        if (!address) return Ok();
        source_address = *address;
    }
    // Bind to the original retained observation, not a mutable discovery alias
    // or a newly decompressed payload. Its logical ID and source address are
    // unchanged across the proxy's frozen child contracts.
    uint64_t publisher_hash;
    {
        auto st = state.lock();
        if (eligible(st.get()) != std::optional<bool>(true)) return Ok();
        auto owner = st->end_to_end_reliable_tx.find(packet_id);
        if (owner == st->end_to_end_reliable_tx.end()) SEDSNET_PANIC("eligible owner");  // expect("eligible owner")
        const RouterItem& retained = owner->second->data;
        uint32_t retained_address;
        if (const Packet* packet = retained.as_packet()) {
            retained_address = packet::sender_address_u32(packet->sender());
        } else {
            auto outer = shared_bytes::with_slice(*retained.as_packed(), [](std::span<const uint8_t> view) -> Result<uint32_t> {
                SEDS_TRY_ASSIGN(wire_format::RoutingEnvelope envelope, wire_format::peek_routing_envelope_unchecked(view));
                return envelope.source_address;
            });
            SEDS_TRY_ASSIGN(Result<uint32_t> inner, std::move(outer));
            SEDS_TRY_ASSIGN(retained_address, std::move(inner));
        }
        if (retained_address != source_address) return Ok();
        auto route = st->reliable_return_routes.find(packet_id);
        if (route == st->reliable_return_routes.end() || !route->second.upstream_contract) return Ok();
        auto [original_id, publisher] = *route->second.upstream_contract;
        if (original_id != packet_id) return Ok();
        publisher_hash = publisher;
    }
    return push_proxy_edge_receipt(src, packet_id, local_hash, publisher_hash, true);
}

// A receipt for `packet_id` already queued toward `side`.
bool Router::receipt_queued_locked(const RouterInner& state, RouterSideId side, uint64_t packet_id) {
    for (const TxQueued& queued : state.transmit_queue.iter()) {
        const auto* to_side = queued.item.as_to_side();
        if (to_side == nullptr || to_side->dst != side) continue;
        bool hit;
        if (const Packet* packet = to_side->data.as_packet()) {
            hit = packet->data_type() == DataType::RELIABLE_ACK && payload_is_id(packet->payload(), packet_id);
        } else {
            auto r = shared_bytes::with_slice(*to_side->data.as_packed(), [&](std::span<const uint8_t> view) {
                if (wire_format::scheduling_type(view) != std::optional<DataType>(DataType::RELIABLE_ACK)) return false;
                auto packet = wire_format::unpack_packet(view);
                return packet.is_ok() && payload_is_id(packet.value().payload(), packet_id);
            });
            hit = r.is_ok() && r.value();
        }
        if (hit) return true;
    }
    return false;
}

// Some(true): the proxy's downstream contract is pending; Some(false): it
// completed. None: no receipt is owed on `src`.
std::optional<bool> Router::proxy_edge_receipt_state(const RouterInner& state, uint64_t packet_id, RouterSideId src) {
    auto it = state.reliable_return_routes.find(packet_id);
    if (it == state.reliable_return_routes.end()) return std::nullopt;
    const ReliableReturnRouteState& route = it->second;
    if (!route.local_admission_completed || route.admission_cancelled || !route.upstream_contract ||
        route.upstream_contract->first != packet_id) {
        return std::nullopt;
    }
    if (state.end_to_end_reliable_tx.count(packet_id) != 0) {
        if ((route.side != src || route.delivery_completed) && route.local_admission_token == 0) return true;
        return std::nullopt;
    }
    if (route.delivery_completed && route.side != src) return false;
    return std::nullopt;
}

// No retained frame binds a completed proxy's duplicate: bind it to the
// completed contract's publisher by the frame's own sender instead.
Result<void> Router::queue_completed_proxy_edge_receipt(const RouterRxItem& item, RouterSideId src,
                                                        uint64_t packet_id) const {
    uint64_t local_hash = sender_hash(sender_arc().view());
    std::optional<Packet> decoded;
    if (const Packet* p = item.data.as_packet()) {
        decoded = *p;
    } else {
        SEDS_TRY_ASSIGN(Packet p2, unpack_packet_for_role(item.data.as_packed()->span()));
        decoded = std::move(p2);
    }
    const Packet& packet = *decoded;
    SEDS_TRY(packet.validate());
    std::span<const uint64_t> targets = packet.wire_target_senders();
    if (std::find(targets.begin(), targets.end(), local_hash) == targets.end()) return Ok();
    uint64_t publisher_hash;
    {
        auto st = state.lock();
        uint64_t sender = sender_hash(canonical_sender_locked(st.get(), packet.sender()));
        auto route = st->reliable_return_routes.find(packet_id);
        if (route == st->reliable_return_routes.end() || !route->second.upstream_contract) return Ok();
        auto [id, publisher] = *route->second.upstream_contract;
        if (!(id == packet_id && publisher == sender)) return Ok();
        publisher_hash = publisher;
    }
    return push_proxy_edge_receipt(src, packet_id, local_hash, publisher_hash, false);
}

Result<void> Router::push_proxy_edge_receipt(RouterSideId src, uint64_t packet_id, uint64_t local_hash,
                                             uint64_t publisher_hash, bool pending) const {
    uint8_t id_bytes[8];
    for (size_t i = 0; i < 8; ++i) id_bytes[i] = static_cast<uint8_t>(packet_id >> (8 * i));
    SEDS_TRY_ASSIGN(Packet ack_packet,
                    Packet::new_local(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_owned(),
                                      SharedStr(encode_end_to_end_ack_sender()), packet_timestamp_ms(),
                                      config::StandardSmallPayload::make(std::span<const uint8_t>(id_bytes, 8))));
    const uint64_t contract[2] = {local_hash, publisher_hash};
    SEDS_TRY_ASSIGN(RouterItem ack, attach_wire_contract_to_item(RouterItem::from_packet(std::move(ack_packet)),
                                                                 std::span<const uint64_t>(contract, 2)));
    SEDS_TRY_ASSIGN(uint8_t priority, item_service_priority(ack));
    auto st = state.lock();
    bool egress = false;
    {
        auto side = side_ref(st.get(), src);
        egress = side.is_ok() && side.value()->opts.egress_enabled;
    }
    std::optional<std::pair<uint64_t, uint64_t>> contract_now;
    {
        auto route = st->reliable_return_routes.find(packet_id);
        if (route != st->reliable_return_routes.end()) contract_now = route->second.upstream_contract;
    }
    if (proxy_edge_receipt_state(st.get(), packet_id, src) != std::optional<bool>(pending) || !egress ||
        contract_now != std::optional<std::pair<uint64_t, uint64_t>>(std::make_pair(packet_id, publisher_hash))) {
        return Ok();
    }
    if (!receipt_queued_locked(st.get(), src, packet_id)) {
        TxQueued queued;
        queued.disposable = TX_DISPOSABLE;
        queued.item = RouterTxItem::ToSide{std::nullopt, src, std::move(ack)};
        queued.ignore_local = true;
        queued.priority = priority;
        queued.delivery_state = QueuedDelivery::Untracked;
        queued.accepted_type = DataType::RELIABLE_ACK.as_u32();
        queued.deferred_since_ms = 0;
        queued.retry_after_ms = 0;
        SEDS_TRY(st->push_transmit(std::move(queued)));
    }
    return Ok();
}

Result<std::optional<ReliableLocalAdmissionGuard>> Router::begin_reliable_local_admission(RouterSideId side,
                                                                                         uint64_t packet_id) const {
    return begin_reliable_local_admission_with_parent(side, packet_id, nullptr);
}

Result<std::optional<ReliableLocalAdmissionGuard>> Router::begin_reliable_local_admission_with_parent(
    RouterSideId side, uint64_t packet_id, const ReliableLocalAdmissionGuard* parent) const {
    using Out = std::optional<ReliableLocalAdmissionGuard>;
    auto st = state.lock();
    if (parent != nullptr) SEDS_TRY(parent->check_locked(st.get()));

    {
        SEDS_TRY_ASSIGN(const RouterSide* side_ptr, side_ref(st.get(), side));
        if (!side_ptr->opts.ingress_enabled) {
            return Err(TelemetryError::HandlerError("router: ingress disabled for side id"));
        }
    }

    auto route_of = [&](uint64_t id) -> const ReliableReturnRouteState* {
        auto it = st->reliable_return_routes.find(id);
        return it == st->reliable_return_routes.end() ? nullptr : &it->second;
    };
    if (const ReliableReturnRouteState* route = route_of(packet_id); route && route->local_admission_token != 0) {
        return Err(TelemetryError::Io("rx packet busy"));
    }
    // The retained proxy record owns retries until its child cohort
    // completes. Neither CAN reflections nor repeated upstream copies may
    // replace its return route or reapply the managed value meanwhile.
    if (st->end_to_end_reliable_tx.count(packet_id) != 0) {
        const ReliableReturnRouteState* route = route_of(packet_id);
        if (route && route->upstream_contract) return Out();
    }
    // A retry can remain in RX dedupe after its smaller return-path cache entry
    // was evicted. Relearning that path must not restart the replay delay on
    // every retry, or sustained cache churn suppresses it forever.
    uint64_t now = clock->now_ms();
    uint64_t retry_ms = config::runtime_reliable_retransmit_ms();
    bool duplicate = st->recent_rx.contains(packet_id);
    if (!duplicate) {
        const ReliableReturnRouteState* route = route_of(packet_id);
        duplicate = route && route->delivery_completed;
    }
    uint64_t last_replay_ms = duplicate ? sat_sub_u64(now, retry_ms) : now;
    // A reflected copy is not evidence that the original publisher moved. Keep
    // the first live ingress during the current retry window, otherwise an
    // echo can redirect an already queued ACK into the downstream bus. A
    // retry-window expiry or disabled/removed side still permits
    // alternate-path recovery without explicit operator action.
    bool replace_side = !duplicate;
    if (!replace_side) {
        const ReliableReturnRouteState* route = route_of(packet_id);
        if (route == nullptr) {
            replace_side = true;
        } else {
            auto route_side = side_ref(st.get(), route->side);
            replace_side = sat_sub_u64(now, route->last_replay_ms) >= retry_ms ||
                           !(route_side.is_ok() && route_side.value()->opts.egress_enabled);
        }
    }
    if (!can_admit_reliable_return_route_growth_locked(st.get(), packet_id)) {
        return Err(TelemetryError::Io("memory pressure"));
    }
    bool created_route = st->reliable_return_routes.count(packet_id) == 0;
    std::optional<RouterSideId> cross_side;
    {
        const ReliableReturnRouteState* route = route_of(packet_id);
        if (route && duplicate && !replace_side && route->side != side) cross_side = side;
    }
    if (st->local_admission_sequence == UINT64_MAX) {
        return Err(TelemetryError::Io("local admission sequence exhausted"));
    }
    uint64_t token = st->local_admission_sequence + 1;
    if (!remember_reliable_return_route_locked(st.get(), packet_id)) {
        return Err(TelemetryError::Io("reliable return route window full"));
    }
    st->local_admission_sequence = token;
    auto it = st->reliable_return_routes.find(packet_id);
    if (it != st->reliable_return_routes.end()) {
        if (replace_side) it->second.side = side;
    } else {
        ReliableReturnRouteState route;
        route.side = side;
        route.delivery_completed = false;
        route.local_admission_completed = false;
        route.local_admission_token = 0;
        route.admission_cancelled = false;
        route.admission_committing = false;
        route.last_replay_ms = last_replay_ms;
        route.upstream_contract = std::nullopt;
        it = st->reliable_return_routes.emplace(packet_id, route).first;
    }
    it->second.local_admission_token = token;
    return Out(std::in_place, this, packet_id, token, cross_side, created_route);
}

// Ensure `packet_id` is retained in the bounded reliable return-route cache.
// Existing entries are refreshed to the back of the order list. When the cache
// is full, evict the oldest route not pinned by active delivery. Refuse a new
// entry if every retained route is still active.
bool Router::can_admit_reliable_return_route_growth_locked(const RouterInner& st, uint64_t packet_id) {
    size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
    if (st.reliable_return_routes.count(packet_id) != 0 || st.reliable_return_routes.size() >= cap) {
        // Reusing a live row or evicting one bounded row adds no logical record
        // charge. The eventual window/pin checks remain unchanged.
        return true;
    }
    size_t used = st.shared_queue_bytes_used();
    return used <= SIZE_MAX - RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES &&
           used + RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES <= st.memory.max_queue_budget;
}

bool Router::remember_reliable_return_route_locked(RouterInner& st, uint64_t packet_id) {
    if (!can_admit_reliable_return_route_growth_locked(st, packet_id)) return false;
    size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
    VecDeque<uint64_t>& order = st.reliable_return_route_order;
    {
        size_t i = 0;
        while (i < order.len()) {
            uint64_t id = order[i];
            if (st.reliable_return_routes.count(id) != 0 && id != packet_id) {
                ++i;
            } else {
                (void)order.remove(i);
            }
        }
    }
    while (order.len() >= cap) {
        std::optional<size_t> index;
        for (size_t i = 0; i < order.len(); ++i) {
            uint64_t id = order[i];
            if (st.end_to_end_reliable_tx.count(id) != 0) continue;
            auto route = st.reliable_return_routes.find(id);
            if (route != st.reliable_return_routes.end() && route->second.local_admission_token != 0) continue;
            index = i;
            break;
        }
        if (!index) return false;
        if (std::optional<uint64_t> oldest = order.remove(*index)) st.reliable_return_routes.erase(*oldest);
    }
    order.push_back(packet_id);
    return true;
}

}  // namespace sedsnet::router
