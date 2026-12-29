// Port of src/router/bound_control.rs.
#include "router.hpp"
#include "platform.hpp"

#include <bit>
#include <charconv>
#include <cstdlib>

#include "memory_admission.hpp"

namespace sedsnet::router {

namespace {

std::span<const uint8_t> bytes_span(const SharedBytes& bytes) { return static_cast<std::span<const uint8_t>>(bytes); }

/// `str::parse::<u32>()`: an optional leading `+`, then ASCII digits only.
std::optional<uint32_t> parse_u32(std::string_view text) {
    if (!text.empty() && text.front() == '+') {
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    uint32_t value = 0;
    const auto* first = text.data();
    const auto* last = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(first, last, value, 10);
    if (ec != std::errc() || ptr != last) {
        return std::nullopt;
    }
    return value;
}

bool control_row_matches(const RouterInner& state, RouterSideId side, DataType ty, uint64_t token) {
    auto it = state.reliable_rx.find(Router::reliable_key(side, ty));
    return it != state.reliable_rx.end() && it->second.control_token == token &&
           it->second.control_mode != ControlRxMode::HopWindow;
}

}  // namespace

bool Router::same_control_side_owner(const RouterTxHandlerFn& left, const RouterTxHandlerFn& right) {
    if (left.v.index() != right.v.index()) {
        return false;
    }
    if (const auto* a = left.as_packed()) return a->ptr_eq(*right.as_packed());
    if (const auto* a = left.as_packed_with_priority()) return a->ptr_eq(*right.as_packed_with_priority());
    if (const auto* a = left.as_packet()) return a->ptr_eq(*right.as_packet());
    return false;
}

uint64_t Router::bound_schema_publisher_hash(std::string_view sender) const {
    std::optional<uint32_t> numeric;
    constexpr std::string_view prefix = "@addr:";
    if (sender.substr(0, prefix.size()) == prefix) {
        numeric = parse_u32(sender.substr(prefix.size()));
    }
    if (numeric.has_value()) {
        const uint32_t address = *numeric;
        auto state = this->state.lock();
        auto host = hostname_for_address_borrowed_locked(*state, address);
        return host.has_value() ? sender_hash(*host) : static_cast<uint64_t>(address);
    }
    return sender_hash(sender);
}

Result<uint64_t> Router::reserve_bound_control_mode(RouterSideId side, DataType ty,
                                                    const RouterTxHandlerFn& binding) const {
    const size_t limit = std::max<size_t>(config::runtime_reliable_max_pending(), 1);
    if (!is_bound_network_control(ty)) {
        return TelemetryError::InvalidType();
    }
    const auto key = reliable_key(side, ty);
    bool cold = false;
    size_t rows = 0;
    {
        auto state = this->state.lock();
        SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*state, side));
        if (!same_control_side_owner(side_entry->tx_handler, binding)) {
            return TelemetryError::Io("network control receipt owner changed");
        }
        auto it = state->reliable_rx.find(key);
        if (it != state->reliable_rx.end() && it->second.control_mode != ControlRxMode::HopWindow) {
            return it->second.control_token;
        }
        cold = it == state->reliable_rx.end();
        rows = state->reliable_rx.size();
    }
    if (cold) {
        // Conservatively allow split propagation through a balanced tree;
        // probe outside Core, without changing any allocator/provider.
        const size_t node = sat_add(sat_mul(rust_size::RELIABLE_RX_ENTRY, 11), sat_mul(rust_size::USIZE, 24));
        // `usize::BITS - rows.saturating_add(1).leading_zeros()`: the bit
        // length of `rows + 1`.
        const uint64_t next = static_cast<uint64_t>(sat_add(rows, 1));
        const size_t levels = static_cast<size_t>(64 - std::countl_zero(next)) + 2;
        SEDS_TRY(memory_admission::check(sat_mul(node, levels), node));
    }
    auto state = this->state.lock();
    SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*state, side));
    if (!same_control_side_owner(side_entry->tx_handler, binding)) {
        return TelemetryError::Io("network control receipt owner changed");
    }
    {
        auto it = state->reliable_rx.find(key);
        if (it != state->reliable_rx.end() && it->second.control_mode != ControlRxMode::HopWindow) {
            return it->second.control_token;
        }
    }
    size_t reserved = 0;
    for (const auto& [row_key, row] : state->reliable_rx) {
        if (is_bound_network_control(DataType{row_key.second}) && row.control_mode != ControlRxMode::HopWindow) {
            reserved += 1;
        }
    }
    size_t live = 0;
    for (const auto& entry : state->sides.get()) {
        if (entry.has_value()) live += 1;
    }
    if (reserved >= std::min(limit, sat_mul(live, 2))) {
        return TelemetryError::Io("network control receipt state full");
    }
    const bool cold_now = state->reliable_rx.find(key) == state->reliable_rx.end();
    const size_t cost =
        sat_add(CONTROL_RX_ROW_LOGICAL_BYTES, sat_mul(cold_now ? 1 : 0, CONTROL_RX_TAG_LOGICAL_BYTES));
    if (sat_add(state->shared_queue_bytes_used(), cost) > state->memory.max_queue_budget) {
        return TelemetryError::Io("memory pressure");
    }
    if (state->local_admission_sequence == UINT64_MAX) {
        return TelemetryError::Io("local admission sequence exhausted");
    }
    const uint64_t token = state->local_admission_sequence + 1;
    state->local_admission_sequence = token;
    ReliableRxState& row = reliable_rx_state_mut(*state, side, ty);
    row.control_mode = ControlRxMode::Reserved;
    row.control_token = token;
    return token;
}

Result<void> Router::receive_bound_control(RouterSideId side, DataType ty, const SharedBytes& bytes,
                                           bool called_from_queue, const RouterTxHandlerFn& binding) const {
    SEDS_TRY_ASSIGN(const uint64_t token, reserve_bound_control_mode(side, ty, binding));
    SEDS_TRY_ASSIGN(auto packet_id_result, shared_bytes::with_slice(bytes, [](std::span<const uint8_t> wire) {
                        return wire_format::packet_id_from_wire(wire);
                    }));
    SEDS_TRY_ASSIGN(const uint64_t packet_id, std::move(packet_id_result));
    SEDS_TRY_ASSIGN(Packet packet, unpack_packet_for_role(bytes_span(bytes)));
    SEDS_TRY(packet.validate());
    // The full real Schema parser/merge runs on every replay. Invalid data
    // cannot receive a receipt merely because another Schema succeeded.
    if (packet.data_type() != ty || !is_bound_network_control(ty)) {
        return TelemetryError::InvalidType();
    }
    if (ty == DataType::DISCOVERY_SCHEMA &&
        packet::sender_address_u32(packet.sender()) == packet::sender_address_u32(sender_arc().view())) {
        // A valid self-echo is normally ignored by learn. Validate the
        // payload first so that shortcut cannot receipt malformed Schema.
#if SEDSNET_FEATURE_STD
        SEDS_TRY(discovery::decode_discovery_schema(packet));
#else
        SEDS_TRY(discovery::decode_schema_changes(packet.payload()));
#endif
    }
    if (ty == DataType::MANAGED_VARIABLE_REQUEST) {
        // Validate before learn's self-sender fast path; a malformed GET
        // cannot acquire a processing receipt through that shortcut.
        SEDS_TRY(discovery::decode_managed_variable_request(packet));
    }
    bool get_admitted = false;
    SEDS_TRY_ASSIGN(const bool handled,
                    learn_discovery_packet_with_get_admission(packet, side, called_from_queue, get_admitted));
    if (!handled && ty != DataType::MANAGED_VARIABLE_REQUEST) {
        return TelemetryError::InvalidType();
    }
    {
        auto state = this->state.lock();
        SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*state, side));
        if (!same_control_side_owner(side_entry->tx_handler, binding) ||
            !control_row_matches(*state, side, ty, token)) {
            return TelemetryError::Io("network control receipt owner changed");
        }
    }
    const bool duplicate = this->state.lock()->recent_rx.contains(packet_id);
    bool record_processed = true;
    if (!duplicate) {
        RouterItem data = RouterItem::from_packet(packet);
        SEDS_TRY_ASSIGN(const bool forwards, should_route_remote(data, side));
        if (!handled && !forwards) {
            // The exact receipt acknowledges ONLY successful network GET
            // subscription admission, never a value or application action.
            if (!get_admitted) {
                return {};
            }
            // Do not suppress this original if a real writer route appears
            // before a lost-receipt retry; subscription cooldown stays intact.
            record_processed = false;
        }
        if (forwards) {
            SEDS_TRY(relay_send(std::move(data), side, called_from_queue));
        }
    }
    if (record_processed) {
        SEDS_TRY(is_duplicate_packet_id(packet_id));
    }
    const uint64_t publisher = bound_schema_publisher_hash(packet.sender());
    SEDS_TRY_ASSIGN(RouterItem ack, build_end_to_end_ack_data(packet_id, publisher));
    SEDS_TRY_ASSIGN(const uint8_t priority, router_item_priority(ack));
    return commit_bound_control_receipt(side, ty, token, binding, std::move(ack), priority);
}

Result<void> Router::commit_bound_control_receipt(RouterSideId side, DataType ty, uint64_t token,
                                                  const RouterTxHandlerFn& binding, RouterItem ack,
                                                  uint8_t priority) const {
    auto state = this->state.lock();
    SEDS_TRY_ASSIGN(const RouterSide* side_entry, side_ref(*state, side));
    if (!same_control_side_owner(side_entry->tx_handler, binding) || !control_row_matches(*state, side, ty, token)) {
        return TelemetryError::Io("network control receipt owner changed");
    }
    auto it = state->reliable_rx.find(reliable_key(side, ty));
    if (it == state->reliable_rx.end()) SEDSNET_PANIC("checked row");  // expect("checked row")
    ReliableRxState& row = it->second;
    if (row.control_mode != ControlRxMode::BoundReceipt) {
        // Only this unACKed network-control buffering retires at this
        // explicit mode transition. Numeric expected_seq and all application
        // rows stay intact.
        row.buffered.clear();
        row.control_mode = ControlRxMode::BoundReceipt;
    }
    // Exact token validation and queue ownership publication are atomic.
    // Successful queue admission is not a remote delivery claim.
    TxQueued queued;
    queued.disposable = TX_DISPOSABLE;
    queued.item = RouterTxItem::ToSide{std::nullopt, side, std::move(ack)};
    queued.ignore_local = true;
    queued.priority = priority;
    queued.delivery_state = QueuedDelivery::Untracked;
    queued.accepted_type = 0;
    queued.deferred_since_ms = 0;
    queued.retry_after_ms = 0;
    return state->push_transmit(std::move(queued));
}

Result<bool> Router::retire_bound_control_hop_receipt(RouterSideId side, const Packet& receipt,
                                                      uint64_t packet_id) const {
    if (receipt.data_type() != DataType::RELIABLE_ACK || receipt.payload().size() != 8 ||
        receipt.wire_target_senders().size() != 2) {
        return false;
    }
    const uint64_t publisher = receipt.wire_target_senders()[1];
    for (DataType ty : {DataType::DISCOVERY_SCHEMA, DataType::MANAGED_VARIABLE_REQUEST}) {
        SEDS_TRY_ASSIGN(const bool retired, retire_bound_control_hop_type(side, ty, publisher, packet_id));
        if (retired) {
            return true;
        }
    }
    return false;
}

Result<bool> Router::retire_bound_control_hop_type(RouterSideId side, DataType ty, uint64_t publisher,
                                                   uint64_t packet_id) const {
    const auto key = reliable_key(side, ty);
    std::optional<uint32_t> cursor;
    for (;;) {
        std::optional<std::pair<uint32_t, SharedBytes>> next;
        {
            auto state = this->state.lock();
            auto stream = state->reliable_tx.find(key);
            if (stream != state->reliable_tx.end()) {
                // BTree keys are unique and ascending: the first eligible
                // owner is exactly the former minimum eligible sequence.
                for (const auto& [seq, row] : stream->second.sent) {
                    if ((!cursor.has_value() || seq > *cursor) &&
                        (!first_hop_offer_pending(row.first_offer) || first_hop_offer_active(row.first_offer))) {
                        next = std::make_pair(seq, row.bytes);
                        break;
                    }
                }
            }
        }
        if (!next.has_value()) {
            return false;
        }
        const uint32_t seq = next->first;
        const SharedBytes bytes = std::move(next->second);
        cursor = seq;
        // CRC/identity/parser and optional arena inspection are OUTSIDE Core.
        SEDS_TRY_ASSIGN(auto candidate_result,
                        shared_bytes::with_slice(bytes, [&](std::span<const uint8_t> wire) -> Result<std::optional<SharedStr>> {
                            SEDS_TRY_ASSIGN(wire_format::TelemetryEnvelope envelope,
                                            wire_format::peek_envelope_unchecked(wire));
                            if (envelope.ty != ty) {
                                return std::optional<SharedStr>();
                            }
                            SEDS_TRY_ASSIGN(const uint64_t id, wire_format::packet_id_from_wire_unchecked(wire));
                            if (id != packet_id) {
                                return std::optional<SharedStr>();
                            }
                            return std::optional<SharedStr>(envelope.sender);
                        }));
        SEDS_TRY_ASSIGN(std::optional<SharedStr> candidate, std::move(candidate_result));
        if (!candidate.has_value()) {
            continue;
        }
        if (bound_schema_publisher_hash(candidate->view()) != publisher) {
            continue;
        }
        auto state = this->state.lock();
        auto stream_it = state->reliable_tx.find(key);
        if (stream_it == state->reliable_tx.end()) {
            return false;
        }
        ReliableTxState& stream = stream_it->second;
        auto row_it = stream.sent.find(seq);
        if (row_it == stream.sent.end()) {
            return false;
        }
        ReliableSent& row = row_it->second;
        if (!shared_bytes::same_owner(row.bytes, bytes)) {
            return false;
        }
        if (first_hop_offer_pending(row.first_offer)) {
            if (!first_hop_offer_active(row.first_offer)) {
                return false;
            }
            row.first_offer = FirstHopOffer::AckedActive;
            return true;
        }
        stream.sent.erase(row_it);
        {
            VecDeque<uint32_t> kept;
            kept.try_reserve_exact(stream.sent_order.len());
            for (uint32_t entry : stream.sent_order) {
                if (entry != seq) kept.push_back(entry);
            }
            stream.sent_order = std::move(kept);
        }
        if (stream.resync.has_value() && stream.sent.empty()) {
            // The receiver confirmed the probe by receipt; it does not
            // track hop sequences, so the stream resumes where it was.
            stream.resync.reset();
        }
        return true;
    }
}

}  // namespace sedsnet::router
