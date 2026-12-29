// Port of src/router/p2p_api.rs: address book, P2P port/stream API and
// address assignment.
#include <cstdlib>
#include "platform.hpp"

#include "router.hpp"

namespace sedsnet::router {

namespace {

LocalServicesState& services_of(RouterInner& st) {
    if (!st.local_services) SEDSNET_PANIC("local services enabled");  // expect("local services enabled")
    return *st.local_services;
}

// `value.parse::<u32>()` for an all-ASCII-digit, nonempty `value`.
std::optional<uint32_t> parse_u32_digits(std::string_view value) {
    uint64_t out = 0;
    for (char c : value) {
        out = out * 10 + static_cast<uint64_t>(c - '0');
        if (out > UINT32_MAX) return std::nullopt;
    }
    return static_cast<uint32_t>(out);
}

// The shared numeric-alias prefix check of `sender_matches_hostname` and
// `sender_matches_station`. Returns:
// - `{false, nullopt}` when the match fails closed,
// - `{true, nullopt}` when `sender` is a literal name (compare exactly),
// - `{true, address}` for a well-formed `@addr:<u32>` alias.
struct AliasCheck {
    bool ok;
    std::optional<uint32_t> address;
};
AliasCheck check_sender_alias(std::string_view sender, std::string_view expected) {
    constexpr std::string_view PREFIX = "@addr:";
    if (sender.empty() || expected.empty() || sender.find('\0') != std::string_view::npos ||
        expected.find('\0') != std::string_view::npos || expected.starts_with(PREFIX)) {
        return {false, std::nullopt};
    }
    if (!sender.starts_with(PREFIX)) return {true, std::nullopt};
    const std::string_view value = sender.substr(PREFIX.size());
    if (value.empty()) return {false, std::nullopt};
    for (char c : value) {
        if (c < '0' || c > '9') return {false, std::nullopt};
    }
    auto address = parse_u32_digits(value);
    if (!address.has_value()) return {false, std::nullopt};
    return {true, address};
}

}  // namespace

SharedStr Router::sender_arc() const { return *sender_.lock(); }

SharedStr Router::sender() const { return sender_arc(); }

NodeAddress Router::current_address() const { return state.lock()->local_address.address; }

SharedStr Router::hostname() const { return sender_arc(); }

/// Change the preferred discovery master at runtime.
///
/// Passing `None` or an empty hostname restores topology-based election.
/// This does not alter time-sync leadership or source priority.
void Router::set_preferred_discovery_master(std::optional<std::string_view> hostname) const {
    std::optional<SharedStr> preferred;
    if (hostname.has_value() && !hostname->empty()) preferred = SharedStr(*hostname);
    auto st = state.lock();
    if (st->preferred_discovery_master != preferred) {
        st->preferred_discovery_master = std::move(preferred);
        note_discovery_topology_change_locked(*st, clock->now_ms());
    }
}

/// Return the currently configured preferred discovery master.
std::optional<SharedStr> Router::preferred_discovery_master() const {
    return state.lock()->preferred_discovery_master;
}

/// Match a packet sender to an expected literal hostname without allocating.
///
/// Literal names compare exactly. Numeric `@addr:<u32>` aliases must resolve
/// through retained assigned-address or collision-aware compact identity
/// metadata; unknown or ambiguous aliases never match by hash alone.
/// Empty names, malformed aliases and embedded NULs fail closed. This is
/// routing identity attribution, not packet authentication.
bool Router::sender_matches_hostname(std::string_view sender, std::string_view expected_hostname) const {
    const AliasCheck alias = check_sender_alias(sender, expected_hostname);
    if (!alias.ok) return false;
    if (!alias.address.has_value()) return sender == expected_hostname;
    auto st = state.lock();
    return hostname_for_address_borrowed_locked(*st, *alias.address) == expected_hostname;
}

/// Like `sender_matches_hostname`, for a fixed station name a receiver checks
/// by its literal name, with one narrow addition: a compact sender equal to
/// the station name's deterministic identity (`packet::sender_address_u32`)
/// matches when the receiver knows no other identity for that address.
///
/// An address assigned to any name still decides alone, and if any other name
/// the receiver knows (address book or discovery) has the same compact
/// identity the match fails closed. Identification, not authentication. Does
/// not allocate.
bool Router::sender_matches_station(std::string_view sender, std::string_view station) const {
    const AliasCheck alias = check_sender_alias(sender, station);
    if (!alias.ok) return false;
    if (!alias.address.has_value()) return sender == station;
    const uint32_t address = *alias.address;
    auto st = state.lock();
    auto it = st->address_by_value.find(address);
    if (it != st->address_by_value.end()) return it->second == station;
    return packet::sender_address_u32(station) == address && !other_name_has_address_locked(*st, address, station);
}

/// Whether a name other than `station` that this router knows (address book
/// or discovery, the names `hostname_for_address_borrowed_locked` considers)
/// has the compact identity `address`.
bool Router::other_name_has_address_locked(const RouterInner& st, NodeAddress address, std::string_view station) {
    auto other = [&](std::string_view candidate) {
        return candidate != station && packet::sender_address_u32(candidate) == address;
    };
    for (const auto& [side, route] : st.discovery_routes.get()) {
        (void)side;
        for (const auto& [announcer, sender_state] : route.announcers) {
            if (other(announcer)) return true;
            for (const auto& board : *sender_state->topology_boards) {
                if (other(board.sender_id)) return true;
                for (const auto& peer : board.connections) {
                    if (other(peer)) return true;
                }
            }
        }
    }
    for (const auto& [name, entry] : st.address_book) {
        (void)name;
        if (other(entry->hostname.view())) return true;
    }
    return false;
}

std::vector<AddressBookEntry> Router::address_book() const {
    auto st = state.lock();
    std::vector<AddressBookEntry> out;
    out.reserve(st->address_book.size());
    for (const auto& [name, entry] : st->address_book) {
        (void)name;
        out.push_back(*entry);
    }
    return out;
}

std::optional<AddressBookEntry> Router::resolve_hostname(std::string_view hostname) const {
    const uint64_t now_ms = clock->now_ms();
    auto st = state.lock();
    if (prune_discovery_routes_locked(*st, now_ms)) note_discovery_topology_change_locked(*st, now_ms);
    auto it = st->address_book.find(hostname);
    if (it != st->address_book.end()) return *it->second;
    // Address advertisements are link-local, but topology names cross
    // routers. Mirror resolve_address's topology-only identity support so
    // named P2P messages/OTA streams can reach those downstream devices.
    // Never invent a target merely because an application requested it; the
    // retained topology must resolve its compact identity uniquely.
    const NodeAddress address = packet::sender_address_u32(hostname);
    const std::optional<std::string> resolved = hostname_for_address_locked(*st, address);
    if (!resolved.has_value() || *resolved != hostname) return std::nullopt;
    AddressBookEntry out;
    out.hostname = SharedStr(hostname);
    out.address = address;
    out.requested_address = 0;
    out.mode = AddressAssignmentMode::Dynamic();
    out.birth_ms = 0;
    out.owner_hash = sender_hash(hostname);
    out.last_seen_ms = now_ms;
    return out;
}

std::optional<AddressBookEntry> Router::resolve_address(NodeAddress address) const {
    auto st = state.lock();
    auto by_value = st->address_by_value.find(address);
    if (by_value != st->address_by_value.end()) {
        auto it = st->address_book.find(by_value->second);
        if (it != st->address_book.end()) return *it->second;
    }

    std::optional<std::string> hostname = hostname_for_address_locked(*st, address);
    if (!hostname.has_value()) return std::nullopt;
    auto it = st->address_book.find(*hostname);
    if (it != st->address_book.end()) return *it->second;

    // A topology-only remote has no DHCP-style address record on this link.
    // Return a compact-address identity entry; callers that need to route to
    // it still use discovery, while telemetry consumers can use the stable
    // hostname immediately.
    SharedStr shared(*hostname);
    AddressBookEntry out;
    out.hostname = shared;
    out.address = address;
    out.requested_address = 0;
    out.mode = AddressAssignmentMode::Dynamic();
    out.birth_ms = 0;
    out.owner_hash = sender_hash(shared.view());
    out.last_seen_ms = clock->now_ms();
    return out;
}

Result<void> Router::bind_p2p_port(P2pPort port, ArcFn<Result<void>(P2pMessage)> f) const {
    if (port == 0) return Err(TelemetryError::BadArg());
    auto st = state.lock();
    services_of(*st).p2p_port_handlers[port].push_back(P2pPortHandler{std::move(f)});
    return Ok();
}

void Router::clear_p2p_port(P2pPort port) const { services_of(*state.lock()).p2p_port_handlers.erase(port); }

Result<void> Router::bind_p2p_stream_port(P2pPort port, ArcFn<Result<void>(P2pStreamEvent)> f) const {
    if (port == 0) return Err(TelemetryError::BadArg());
    auto st = state.lock();
    services_of(*st).p2p_stream_handlers[port].push_back(P2pStreamHandler{std::move(f)});
    return Ok();
}

void Router::clear_p2p_stream_port(P2pPort port) const {
    services_of(*state.lock()).p2p_stream_handlers.erase(port);
}

Result<void> Router::send_p2p_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port,
                                       std::span<const uint8_t> payload) const {
    return send_p2p_message_to_entry(std::move(dst), dst_port, src_port, payload, false);
}

/// Send a stream section from `encode_p2p_stream_payload`.
Result<void> Router::send_p2p_stream_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port,
                                              std::span<const uint8_t> section) const {
    return send_p2p_message_to_entry(std::move(dst), dst_port, src_port, section, true);
}

#if SEDSNET_TEST_HOOKS
/// Send a raw stream section to a hostname (tests forge stream frames;
/// `#[cfg(test)]` upstream).
Result<void> Router::send_p2p_stream_to_hostname(std::string_view hostname, P2pPort dst_port, P2pPort src_port,
                                                 std::span<const uint8_t> section) const {
    auto dst = resolve_hostname(hostname);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return send_p2p_stream_to_entry(std::move(*dst), dst_port, src_port, section);
}
#endif

Result<void> Router::send_p2p_message_to_entry(AddressBookEntry dst, P2pPort dst_port, P2pPort src_port,
                                               std::span<const uint8_t> payload, bool stream_section) const {
    if (dst_port == 0) return Err(TelemetryError::BadArg());
    const AddressBookEntry local = state.lock()->local_address;
    SEDS_TRY_ASSIGN(SharedBytes encoded, encode_p2p_message(local.hostname.view(), local.address, src_port, dst_port,
                                                            payload, stream_section));
    const DataEndpoint endpoints[] = {DataEndpoint::DISCOVERY};
    SEDS_TRY_ASSIGN(Packet pkt, Packet::make(DataType::P2P_MESSAGE, endpoints, local.hostname.view(),
                                             packet_timestamp_ms(),
                                             shared_bytes::convert<sedsnet::SharedSlice<uint8_t>>(std::move(encoded))));
    const uint64_t target = sender_hash(dst.hostname.view());
    SEDS_TRY_ASSIGN(RouterItem item,
                    attach_wire_contract_to_item(RouterItem::from_packet(pkt), std::span<const uint64_t>(&target, 1)));
    if (target == sender_hash(sender_arc().view())) {
        SEDS_TRY(dispatch_p2p_packet(pkt));
        return Ok();
    }
    return tx_item_impl(RouterTxItem(RouterTxItem::Broadcast{std::move(item)}), true, false);
}

Result<void> Router::send_p2p_to_hostname(std::string_view hostname, P2pPort dst_port, P2pPort src_port,
                                          std::span<const uint8_t> payload) const {
    auto dst = resolve_hostname(hostname);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return send_p2p_to_entry(std::move(*dst), dst_port, src_port, payload);
}

Result<void> Router::send_p2p_to_address(NodeAddress address, P2pPort dst_port, P2pPort src_port,
                                         std::span<const uint8_t> payload) const {
    auto dst = resolve_address(address);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return send_p2p_to_entry(std::move(*dst), dst_port, src_port, payload);
}

Result<P2pStreamId> Router::open_p2p_stream_to_entry(AddressBookEntry dst, P2pPort dst_port,
                                                     P2pPort src_port) const {
    if (dst_port == 0 || src_port == 0) return Err(TelemetryError::BadArg());
    P2pStreamId stream_id = 0;
    {
        auto st = state.lock();
        const std::optional<bool> peer_address_bound = p2p_target_address_bound_locked(*st, dst);
        if (!peer_address_bound.has_value()) return Err(TelemetryError::Io("p2p target identity changed"));
        stream_id = allocate_p2p_stream_id_locked(*st);
        if (stream_id == 0) return Err(TelemetryError::Io("p2p stream id exhausted"));
        services_of(*st).p2p_stream_sessions.insert_or_assign(
            stream_id,
            P2pStreamSession{dst.hostname, dst.address, src_port, dst_port, 0, 1, false, *peer_address_bound});
    }
    SEDS_TRY_ASSIGN(SharedBytes payload, encode_p2p_stream_payload(P2P_STREAM_SYN, stream_id, 0, 0, {}));
    SEDS_TRY(send_p2p_stream_to_entry(std::move(dst), dst_port, src_port, payload.span()));
    return stream_id;
}

Result<P2pStreamId> Router::open_p2p_stream_to_hostname(std::string_view hostname, P2pPort dst_port,
                                                        P2pPort src_port) const {
    auto dst = resolve_hostname(hostname);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return open_p2p_stream_to_entry(std::move(*dst), dst_port, src_port);
}

Result<P2pStreamId> Router::open_p2p_stream_to_address(NodeAddress address, P2pPort dst_port,
                                                       P2pPort src_port) const {
    auto dst = resolve_address(address);
    if (!dst.has_value()) return Err(TelemetryError::BadArg());
    return open_p2p_stream_to_entry(std::move(*dst), dst_port, src_port);
}

Result<void> Router::send_p2p_stream_control(P2pStreamId stream_id, uint8_t flags,
                                             std::span<const uint8_t> payload) const {
    AddressBookEntry dst;
    P2pPort dst_port = 0;
    P2pPort src_port = 0;
    P2pStreamId peer_stream_id = 0;
    uint32_t seq = 0;
    bool refresh_syn = false;
    {
        auto st = state.lock();
#if SEDSNET_FEATURE_STD
        st->invalidate_prepared_p2p();
#endif
        auto& sessions = services_of(*st).p2p_stream_sessions;
        auto it = sessions.find(stream_id);
        if (it == sessions.end()) return Err(TelemetryError::BadArg());
        P2pStreamSession& session = it->second;
        SharedStr peer_hostname = session.peer_hostname;
        const NodeAddress peer_address = session.peer_address;
        const P2pPort peer_port = session.peer_port;
        const P2pPort local_port = session.local_port;
        peer_stream_id = session.peer_stream_id;
        refresh_syn = peer_stream_id == 0 && (flags & P2P_STREAM_SYN) == 0;
        seq = session.next_sequence;
        session.next_sequence = std::max<uint32_t>(session.next_sequence + 1, 1);
        // `unwrap_or` evaluates its default eagerly (two clock reads).
        AddressBookEntry fallback;
        fallback.hostname = peer_hostname;
        fallback.address = peer_address;
        fallback.requested_address = peer_address;
        fallback.mode = AddressAssignmentMode::Dynamic();
        fallback.birth_ms = clock->now_ms();
        fallback.owner_hash = sender_hash(peer_hostname.view());
        fallback.last_seen_ms = clock->now_ms();
        auto known = st->address_book.find(peer_hostname.view());
        dst = known != st->address_book.end() ? *known->second : std::move(fallback);
        dst_port = peer_port;
        src_port = local_port;
    }
    if (refresh_syn) {
        SEDS_TRY_ASSIGN(SharedBytes syn_payload, encode_p2p_stream_payload(P2P_STREAM_SYN, stream_id, 0, 0, {}));
        SEDS_TRY(send_p2p_stream_to_entry(dst, dst_port, src_port, syn_payload.span()));
    }
    SEDS_TRY_ASSIGN(SharedBytes stream_payload,
                    encode_p2p_stream_payload(flags, stream_id, peer_stream_id, seq, payload));
    SEDS_TRY(send_p2p_stream_to_entry(std::move(dst), dst_port, src_port, stream_payload.span()));
    if ((flags & (P2P_STREAM_FIN | P2P_STREAM_RST)) != 0) {
        auto st = state.lock();
#if SEDSNET_FEATURE_STD
        st->invalidate_prepared_p2p();
#endif
        services_of(*st).p2p_stream_sessions.erase(stream_id);
    }
    return Ok();
}

Result<void> Router::send_p2p_stream(P2pStreamId stream_id, std::span<const uint8_t> payload) const {
    return send_p2p_stream_control(stream_id, P2P_STREAM_DATA, payload);
}

Result<void> Router::close_p2p_stream(P2pStreamId stream_id) const {
    return send_p2p_stream_control(stream_id, P2P_STREAM_FIN, {});
}

Result<void> Router::reset_p2p_stream(P2pStreamId stream_id) const {
    return send_p2p_stream_control(stream_id, P2P_STREAM_RST, {});
}

void Router::set_sender(std::string_view sender) const {
    SharedStr hostname(sender);
    if (!routing_config::local_services(cfg.role)) {
        // A transparent relay renames its protocol sender without claiming a
        // local application address or changing accepted wire owners.
        {
            auto st = state.lock();
            st->local_sender_hash = sender_hash(hostname.view());
            st->own_source = packet::sender_address_u32(hostname.view());
        }
        *sender_.lock() = hostname;
        return;
    }
    std::optional<AddressChange> change;
    {
        auto st = state.lock();
        AddressBookEntry local = st->local_address;
        local.hostname = hostname;
        local.owner_hash = sender_hash(hostname.view());
        if (local.mode.kind == AddressAssignmentMode::Kind::Dynamic) {
            local.address = fallback_address_for_hostname(hostname.view());
            local.requested_address = 0;
        }
        auto updated = update_local_identity_locked(*st, std::move(local), AddressChangeReason::Configured, nullptr);
        if (updated.is_err()) return;
        change = std::move(updated).value();
    }
    (void)notify_address_change(std::move(*change));
}

Result<AddressChange> Router::set_address_assignment(AddressAssignmentMode mode) const {
    AddressChange change;
    {
        auto st = state.lock();
        AddressBookEntry local = st->local_address;
        local.mode = mode;
        local.requested_address = mode.requested_address();
        switch (mode.kind) {
            case AddressAssignmentMode::Kind::Dynamic:
                local.address = fallback_address_for_hostname(local.hostname.view());
                break;
            case AddressAssignmentMode::Kind::Requested:
            case AddressAssignmentMode::Kind::Static:
                local.address = mode.address == 0 ? 1 : mode.address;
                break;
        }
        std::unique_ptr<AddressBookEntry> spare;
        if (st->address_book.find(st->local_address.hostname.view()) == st->address_book.end()) {
            SEDS_TRY_ASSIGN(spare, peer_record::try_box(st->local_address));
        }
        SEDS_TRY_ASSIGN(change, update_local_identity_locked(*st, std::move(local), AddressChangeReason::Configured,
                                                             std::move(spare)));
    }
    SEDS_TRY(notify_address_change(change));
    return change;
}

}  // namespace sedsnet::router
