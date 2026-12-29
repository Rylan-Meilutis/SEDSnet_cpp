// Port of src/router/addressing.rs: hostname/address resolution, address
// advertisements and E2E ACK sender encoding.
#include "router.hpp"
#include "platform.hpp"

#include <charconv>

#include "diag_text.hpp"

namespace sedsnet::router {

namespace {

// Rust `str::parse::<u32>`: optional '+', decimal digits, no overflow.
std::optional<uint32_t> parse_u32(std::string_view digits) {
    if (!digits.empty() && digits[0] == '+') digits.remove_prefix(1);
    if (digits.empty()) return std::nullopt;
    uint32_t value = 0;
    auto res = std::from_chars(digits.data(), digits.data() + digits.size(), value, 10);
    if (res.ec != std::errc() || res.ptr != digits.data() + digits.size()) return std::nullopt;
    return value;
}

// `sender.strip_prefix("@addr:").and_then(|v| v.parse::<u32>().ok())`.
std::optional<uint32_t> compact_sender_address(std::string_view sender) {
    constexpr std::string_view prefix = "@addr:";
    if (sender.substr(0, prefix.size()) != prefix) return std::nullopt;
    return parse_u32(sender.substr(prefix.size()));
}

// `AddressBookEntry { hostname: Arc::from(ad.hostname), .. }` of an
// advertisement.
AddressBookEntry remote_entry(const discovery::AddressAdvertisement& ad, uint64_t now_ms) {
    AddressBookEntry remote;
    remote.hostname = SharedStr(ad.hostname);
    remote.address = ad.address;
    remote.requested_address = ad.requested_address;
    remote.mode = Router::address_mode_from_code(ad.mode, ad.requested_address);
    remote.birth_ms = ad.birth_ms;
    remote.owner_hash = ad.owner_hash;
    remote.last_seen_ms = now_ms;
    return remote;
}

}  // namespace

Result<uint64_t> Router::decode_end_to_end_reliable_ack(std::span<const uint8_t> payload) {
    if (payload.size() != 8) return Err(TelemetryError::Unpack("bad reliable e2e ack payload"));
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) value |= static_cast<uint64_t>(payload[i]) << (8 * i);
    return value;
}

uint64_t Router::sender_hash(std::string_view sender) {
    if (const auto address = compact_sender_address(sender)) return static_cast<uint64_t>(*address);
    return packet::hash_bytes_u64(0x517C'C1B7'2722'0A95ull,
                                  std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(sender.data()), sender.size()));
}

NodeAddress Router::fallback_address_for_hostname(std::string_view hostname) {
    const uint64_t hash = sender_hash(hostname);
    uint32_t address = static_cast<uint32_t>(hash) ^ static_cast<uint32_t>(hash >> 32);
    if (address == 0) address = 1;
    return address;
}

// Resolve the compact wire header's numeric source back to the stable
// hostname learned by address discovery. The DHCP-style assigned address and
// the wire address intentionally occupy separate namespaces, so both forms
// must be considered here.
std::string Router::canonical_sender_locked(const RouterInner& st, std::string_view sender) {
    const auto address = compact_sender_address(sender);
    if (!address) return std::string(sender);
    if (auto hostname = hostname_for_address_locked(st, *address)) return std::move(*hostname);
    return std::string(sender);
}

// Resolve both assigned node addresses and stable compact wire hashes.
//
// Remote boards behind a router appear in incremental topology summaries, but
// do not send their link-local address advertisement across that router.
// Include those retained topology names so application packets can still be
// attributed at the far edge of a multi-hop network.
std::optional<std::string> Router::hostname_for_address_locked(const RouterInner& st, NodeAddress address) {
    if (auto hostname = hostname_for_address_borrowed_locked(st, address)) return std::string(*hostname);
    return std::nullopt;
}

std::optional<std::string_view> Router::hostname_for_address_borrowed_locked(const RouterInner& st,
                                                                            NodeAddress address) {
    if (auto it = st.address_by_value.find(address); it != st.address_by_value.end()) {
        return std::string_view(it->second);
    }

    std::optional<std::string_view> found;
    bool collision = false;
    auto consider = [&](std::string_view candidate) {
        if (packet::sender_address_u32(candidate) != address) return;
        if (!found) {
            found = candidate;
        } else if (*found == candidate) {
        } else {
            // Do not guess if two discovered names have the same compact
            // 32-bit wire address. Address discovery must resolve that
            // conflict before callers can safely attribute the packet.
            collision = true;
        }
    };

    for (const auto& [name, entry] : st.address_book) {
        (void)name;
        consider(entry->hostname.view());
    }
    for (const auto& [side, route] : st.discovery_routes.get()) {
        (void)side;
        for (const auto& [announcer, peer] : route.announcers) {
            consider(announcer);
            for (const discovery::TopologyBoardNode& board : *peer->topology_boards) {
                consider(board.sender_id);
                // A constrained bridge can retain a remote only as a named
                // connection on its own topology node. That name is still
                // authoritative discovery identity and is sufficient to
                // resolve the deterministic compact sender address used by
                // application and ACK packets.
                for (const std::string& connection : board.connections) consider(connection);
            }
        }
    }
    if (collision) return std::nullopt;
    return found;
}

AddressAssignmentMode Router::address_mode_from_code(uint8_t mode, NodeAddress requested) {
    switch (mode) {
        case 2:
            return AddressAssignmentMode::Static(requested == 0 ? 1 : requested);
        case 1:
            return AddressAssignmentMode::Requested(requested == 0 ? 1 : requested);
        default:
            return AddressAssignmentMode::Dynamic();
    }
}

// `(rank, Reverse(birth_ms), u64::MAX - owner_hash)`: `Reverse(b)` is
// `u64::MAX - b`, which orders identically.
std::tuple<uint8_t, uint64_t, uint64_t> Router::address_winner_pref(const AddressBookEntry& entry) {
    uint8_t rank = 0;
    switch (entry.mode.kind) {
        case AddressAssignmentMode::Kind::Static:
            rank = 2;
            break;
        case AddressAssignmentMode::Kind::Requested:
            rank = 1;
            break;
        case AddressAssignmentMode::Kind::Dynamic:
            rank = 0;
            break;
    }
    return std::make_tuple(rank, UINT64_MAX - entry.birth_ms, UINT64_MAX - entry.owner_hash);
}

// `(Reverse(birth_ms), u64::MAX - owner_hash)`.
std::pair<uint64_t, uint64_t> Router::identity_winner_pref(const AddressBookEntry& entry) {
    return std::make_pair(UINT64_MAX - entry.birth_ms, UINT64_MAX - entry.owner_hash);
}

NodeAddress Router::allocate_free_address_locked(const RouterInner& st, NodeAddress seed) {
    NodeAddress candidate = seed == 0 ? 1 : seed;
    for (uint32_t i = 0; i < UINT32_MAX; ++i) {
        if (candidate != 0 && st.address_by_value.find(candidate) == st.address_by_value.end()) return candidate;
        candidate += 1;
        if (candidate == 0) candidate = 1;
    }
    return 1;
}

std::string Router::unique_hostname_locked(const RouterInner& st, std::string_view base, uint64_t owner_hash) {
    if (st.address_book.find(base) == st.address_book.end() && st.local_address.hostname.view() != base) {
        return std::string(base);
    }
    const std::string_view stem = base.empty() ? std::string_view("node") : base;
    std::string candidate(stem);
    candidate.push_back('-');
    diag_text::push_hex(candidate, owner_hash, 8);
    const size_t base_len = candidate.size();
    uint32_t suffix = 1;
    while (st.address_book.find(candidate) != st.address_book.end() ||
           st.local_address.hostname.view() == candidate) {
        candidate.resize(base_len);
        candidate.push_back('-');
        diag_text::push_dec(candidate, static_cast<uint64_t>(suffix));
        if (suffix < UINT32_MAX) suffix += 1;
    }
    return candidate;
}

Result<AddressChange> Router::update_local_identity_locked(RouterInner& st, AddressBookEntry local,
                                                           AddressChangeReason reason,
                                                           std::unique_ptr<AddressBookEntry> spare) const {
#if SEDSNET_FEATURE_STD
    st.invalidate_prepared_p2p();
#endif
    const AddressBookEntry old = st.local_address;
    // Relays have no application identity record until explicitly configured
    // or moved by a conflict. Reserve that storage before changing identity.
    std::unique_ptr<AddressBookEntry> record;
    if (auto it = st.address_book.find(old.hostname.view()); it != st.address_book.end()) {
        record = std::move(it->second);
        st.address_book.erase(it);
    } else if (spare) {
        record = std::move(spare);
    } else {
        return Err(TelemetryError::Io("local identity changed"));
    }
    st.address_by_value.erase(old.address);
    local.last_seen_ms = clock->now_ms();
    st.address_by_value.insert_or_assign(local.address, std::string(local.hostname.view()));
    *record = local;
    st.address_book.insert_or_assign(std::string(local.hostname.view()), std::move(record));
    st.local_address = local;
    *sender_.lock() = local.hostname;
    {
        st.local_sender_hash = sender_hash(local.hostname.view());
        st.own_source = packet::sender_address_u32(local.hostname.view());
    }
    note_discovery_topology_change_locked(st, clock->now_ms());
    AddressChange change;
    change.old_hostname = old.hostname;
    change.new_hostname = local.hostname;
    change.old_address = old.address;
    change.new_address = local.address;
    change.reason = reason;
    return change;
}

Result<void> Router::notify_address_change(AddressChange change) const {
    for (const AddressChangeHandler& handler : cfg.address_change_handlers()) {
        SEDS_TRY(handler.handler(change));
    }
    return Ok();
}

discovery::AddressAdvertisement Router::local_address_advertisement(
    std::vector<DataEndpoint> reachable_endpoints, std::vector<DataType> reachable_network_variables,
    std::vector<std::string> reachable_timesync_sources, discovery::LinkCapabilities link_capabilities,
    uint8_t state_code) const {
    auto st = state.lock();
    discovery::AddressAdvertisement ad;
    ad.hostname = std::string(st->local_address.hostname.view());
    ad.address = st->local_address.address;
    ad.requested_address = st->local_address.requested_address;
    ad.mode = st->local_address.mode.mode_code();
    ad.state = state_code;
    ad.birth_ms = st->local_address.birth_ms;
    ad.owner_hash = st->local_address.owner_hash;
    ad.reachable_endpoints = std::move(reachable_endpoints);
    ad.reachable_network_variables = std::move(reachable_network_variables);
    ad.reachable_timesync_sources = std::move(reachable_timesync_sources);
    ad.link_capabilities = link_capabilities;
    return ad;
}

Result<PreparedAddressRecords> Router::prepare_address_record(const RouterInner& st,
                                                              const discovery::AddressAdvertisement& ad,
                                                              uint64_t now_ms) {
    const AddressBookEntry remote = remote_entry(ad, now_ms);
    PreparedAddressRecords prepared;
    {
        auto it = st.address_book.find(ad.hostname);
        if (!(it != st.address_book.end() && it->second->owner_hash == ad.owner_hash)) {
            SEDS_TRY_ASSIGN(prepared.peer, peer_record::try_box(remote));
        }
    }
    const AddressBookEntry& local = st.local_address;
    const bool moves_local =
        remote.owner_hash != local.owner_hash &&
        ((remote.hostname.view() == local.hostname.view() && identity_winner_pref(remote) > identity_winner_pref(local)) ||
         (remote.address == local.address && address_winner_pref(remote) > address_winner_pref(local)));
    if (moves_local && st.address_book.find(local.hostname.view()) == st.address_book.end()) {
        SEDS_TRY_ASSIGN(prepared.local, peer_record::try_box(local));
    }
    return prepared;
}

#if (SEDSNET_FEATURE_TIMESYNC && SEDSNET_TEST_HOOKS)
Result<bool> Router::ingest_address_advertisement(discovery::AddressAdvertisement ad) const {
    std::optional<PreparedAddressRecords> prepared;
    {
        auto st = state.lock();
        SEDS_TRY_ASSIGN(prepared, prepare_address_record(*st, ad, clock->now_ms()));
    }
    return ingest_prepared_address(std::move(ad), std::move(*prepared));
}
#endif

Result<bool> Router::ingest_prepared_address(discovery::AddressAdvertisement ad,
                                             PreparedAddressRecords prepared) const {
    std::unique_ptr<AddressBookEntry> fresh_peer = std::move(prepared.peer);
    std::unique_ptr<AddressBookEntry> local_spare = std::move(prepared.local);
    const uint64_t now_ms = clock->now_ms();
    AddressBookEntry remote = fresh_peer ? *fresh_peer : remote_entry(ad, now_ms);
    remote.last_seen_ms = now_ms;
    std::optional<AddressChange> change;
    bool changed = false;
    {
        auto st = state.lock();
#if SEDSNET_FEATURE_STD
        st->invalidate_prepared_p2p();
#endif
        const AddressBookEntry local = st->local_address;
        // Cold storage was reserved before publishing this packet's route. A
        // concurrent identity change must retry instead of allocating after
        // route commit or reusing another owner's identity record.
        if (!fresh_peer) {
            auto it = st->address_book.find(remote.hostname.view());
            if (!(it != st->address_book.end() && it->second->owner_hash == remote.owner_hash)) {
                return Err(TelemetryError::Io("peer identity changed"));
            }
        }
        const bool hostname_conflict =
            remote.hostname.view() == local.hostname.view() && remote.owner_hash != local.owner_hash;
        const bool address_conflict = remote.address == local.address && remote.owner_hash != local.owner_hash;

        if (hostname_conflict && identity_winner_pref(remote) > identity_winner_pref(local)) {
            AddressBookEntry next = local;
            next.hostname = SharedStr(unique_hostname_locked(*st, local.hostname.view(), local.owner_hash));
            SEDS_TRY_ASSIGN(change, update_local_identity_locked(*st, std::move(next),
                                                                 AddressChangeReason::HostnameConflict,
                                                                 std::move(local_spare)));
            changed = true;
        } else if (address_conflict && address_winner_pref(remote) > address_winner_pref(local)) {
            AddressBookEntry next = local;
            const NodeAddress seed = std::max(next.requested_address, fallback_address_for_hostname(next.hostname.view()));
            next.address = allocate_free_address_locked(*st, seed);
            AddressChangeReason reason = AddressChangeReason::DynamicConflict;
            switch (next.mode.kind) {
                case AddressAssignmentMode::Kind::Static:
                    reason = AddressChangeReason::StaticConflict;
                    break;
                case AddressAssignmentMode::Kind::Requested:
                    reason = AddressChangeReason::RequestedConflict;
                    break;
                case AddressAssignmentMode::Kind::Dynamic:
                    reason = AddressChangeReason::DynamicConflict;
                    break;
            }
            SEDS_TRY_ASSIGN(change, update_local_identity_locked(*st, std::move(next), reason, std::move(local_spare)));
            changed = true;
        } else if (hostname_conflict) {
            remote.hostname = SharedStr(unique_hostname_locked(*st, remote.hostname.view(), remote.owner_hash));
            changed = true;
        } else if (address_conflict) {
            const NodeAddress seed =
                std::max(remote.requested_address, fallback_address_for_hostname(remote.hostname.view()));
            remote.address = allocate_free_address_locked(*st, seed);
            changed = true;
        }

        std::unique_ptr<AddressBookEntry> record = std::move(fresh_peer);
        if (!record) {
            auto it = st->address_book.find(ad.hostname);
            if (it == st->address_book.end()) SEDSNET_PANIC("known peer remains present");  // "known peer remains present"
            record = std::move(it->second);
            st->address_book.erase(it);
        }
        *record = remote;
        st->address_by_value.erase(remote.address);
        st->address_by_value.insert_or_assign(remote.address, std::string(remote.hostname.view()));
        st->address_book.insert_or_assign(std::string(remote.hostname.view()), std::move(record));
    }
    if (change) SEDS_TRY(notify_address_change(std::move(*change)));
    return changed;
}

bool Router::is_end_to_end_ack_sender(std::string_view sender) {
    return sender == END_TO_END_ACK_SENDER || sender.substr(0, END_TO_END_ACK_PREFIX.size()) == END_TO_END_ACK_PREFIX;
}

std::optional<uint64_t> Router::decode_end_to_end_ack_sender_hash(std::string_view sender) {
    if (sender.substr(0, END_TO_END_ACK_PREFIX.size()) == END_TO_END_ACK_PREFIX) {
        const std::string_view ack_sender = sender.substr(END_TO_END_ACK_PREFIX.size());
        if (!ack_sender.empty()) return sender_hash(ack_sender);
    }
    return std::nullopt;
}

// Return the stable destination key carried by an end-to-end ACK.
//
// Compact embedded headers encode senders as numeric addresses, so the legacy
// `E2EACK:<hostname>` marker cannot survive a firmware hop. New ACKs carry the
// acknowledging owner's hash in their frozen target contract; marker decoding
// remains for older peers.
std::optional<uint64_t> Router::end_to_end_ack_sender_hash(const Packet& pkt) {
    if (pkt.data_type() != DataType::RELIABLE_ACK) return std::nullopt;
    const std::span<const uint64_t> targets = pkt.wire_target_senders();
    if (!targets.empty()) return targets.front();
    return decode_end_to_end_ack_sender_hash(pkt.sender());
}

bool Router::is_end_to_end_ack_packet(const Packet& pkt) {
    return end_to_end_ack_sender_hash(pkt).has_value() && decode_end_to_end_reliable_ack(pkt.payload()).is_ok();
}

std::string Router::encode_end_to_end_ack_sender() const {
    const SharedStr sender = sender_arc();
    const std::array<std::string_view, 2> parts{END_TO_END_ACK_PREFIX, sender.view()};
    return diag_text::concat(parts);
}

bool Router::is_end_to_end_destination_sender(std::string_view sender) const {
    return sender != sender_arc().view() && !is_end_to_end_ack_sender(sender);
}

}  // namespace sedsnet::router
