// Port of src/router/targeted_packet.rs.
#include "router.hpp"

#include <algorithm>
#include <vector>

namespace sedsnet::router {

std::string_view FrozenRecipient::hostname() const { return hostname_.view(); }
uint64_t FrozenRecipient::wire_target_symbol() const { return wire_target_symbol_; }
std::optional<uint32_t> FrozenRecipient::assigned_address() const { return assigned_address_; }
std::optional<uint64_t> FrozenRecipient::birth_ms() const { return birth_ms_; }
std::optional<uint64_t> FrozenRecipient::owner_hash() const { return owner_hash_; }

const Packet& FrozenTargetPacket::packet() const { return packet_; }
std::span<const FrozenRecipient> FrozenTargetPacket::recipients() const { return recipients_.span(); }
std::pair<Packet, SharedSlice<FrozenRecipient>> FrozenTargetPacket::into_parts() && {
    return {std::move(packet_), std::move(recipients_)};
}
Packet FrozenTargetPacket::into_packet() && { return std::move(packet_); }

PrepareTargetedPacketErrorKind PrepareTargetedPacketError::reason() const { return kind_; }
Packet PrepareTargetedPacketError::into_packet() && { return std::move(packet_); }

Expected<FrozenTargetPacket, PrepareTargetedPacketError> Router::prepare_targeted_packet(
    Packet packet, std::span<const std::string_view> original_hostnames) const {
    using Kind = PrepareTargetedPacketErrorKind;
    using Out = Expected<FrozenTargetPacket, PrepareTargetedPacketError>;
    auto fail = [&](Kind kind) { return Out::err(PrepareTargetedPacketError(kind, std::move(packet))); };
    if (original_hostnames.empty()) {
        return fail(Kind::InvalidRecipients);
    }
    if (original_hostnames.size() > MAX_PREPARED_TARGET_RECIPIENTS ||
        original_hostnames.size() > SIZE_MAX / rust_size::FROZEN_RECIPIENT) {
        return fail(Kind::TooManyRecipients);
    }
    if (ensure_application_origin_allowed().is_err() || is_internal_control_type(packet.data_type())) {
        return fail(Kind::OriginNotAllowed);
    }
    // `try_reserve_exact` (the C++ allocation cannot report failure without
    // exceptions; `Capacity` is not produced here).
    std::vector<FrozenRecipient> recipients;
    std::vector<std::pair<uint64_t, size_t>> symbols;
    recipients.reserve(original_hostnames.size());
    symbols.reserve(original_hostnames.size());
    for (size_t index = 0; index < original_hostnames.size(); ++index) {
        const std::string_view name = original_hostnames[index];
        if (name.empty() || name.substr(0, 6) == "@addr:") {
            return fail(Kind::InvalidRecipients);
        }
        const uint64_t symbol = sender_hash(name);
        symbols.emplace_back(symbol, index);
        recipients.emplace_back(SharedStr(name), symbol, std::nullopt, std::nullopt, std::nullopt);
    }
    std::sort(symbols.begin(), symbols.end());
    for (size_t i = 1; i < symbols.size(); ++i) {
        if (symbols[i - 1].first == symbols[i].first) {
            return fail(Kind::DuplicateRecipient);
        }
    }
    // Capture recipient existence and collisions from exactly one immutable
    // state guard. Do not use resolve_hostname: it reads time and prunes.
    {
        auto state = this->state.lock();
        std::vector<bool> found(recipients.size(), false);
        bool ambiguous = false;
        auto consider = [&](std::string_view candidate) {
            const uint64_t symbol = sender_hash(candidate);
            auto it = std::lower_bound(symbols.begin(), symbols.end(), symbol,
                                       [](const std::pair<uint64_t, size_t>& pair, uint64_t key) { return pair.first < key; });
            if (it != symbols.end() && it->first == symbol) {
                const size_t index = it->second;
                if (candidate == recipients[index].hostname()) {
                    found[index] = true;
                } else {
                    ambiguous = true;
                }
            }
        };
        for (const auto& [name, entry] : state->address_book) {
            (void)name;
            consider(entry->hostname.view());
        }
        for (const auto& [side, route] : state->discovery_routes.get()) {
            (void)side;
            for (const auto& [announcer, remote] : route.announcers) {
                consider(announcer);
                if (remote->topology_boards) {
                    for (const discovery::TopologyBoardNode& board : *remote->topology_boards) {
                        consider(board.sender_id);
                        for (const std::string& connection : board.connections) {
                            consider(connection);
                        }
                    }
                }
            }
        }
        if (ambiguous) {
            return fail(Kind::AmbiguousRecipient);
        }
        for (bool hit : found) {
            if (!hit) {
                return fail(Kind::UnknownRecipient);
            }
        }
        for (FrozenRecipient& recipient : recipients) {
            auto it = state->address_book.find(recipient.hostname());
            if (it != state->address_book.end()) {
                const AddressBookEntry& entry = *it->second;
                if (entry.hostname.view() != recipient.hostname()) {
                    return fail(Kind::AmbiguousRecipient);
                }
                recipient = FrozenRecipient(SharedStr(recipient.hostname()), recipient.wire_target_symbol(),
                                            entry.address, entry.birth_ms, entry.owner_hash);
            }
        }
    }
    const std::span<const uint64_t> original_targets = packet.wire_target_senders();
    auto contract_shape = [&]() -> std::optional<MessageElement> {
        if (auto shape = packet.wire_shape()) {
            return shape;
        }
        if (auto meta = config::try_get_message_meta(packet.data_type())) {
            return meta->element;
        }
        return std::nullopt;
    };
    if (!original_targets.empty()) {
        if (original_targets.size() != symbols.size()) {
            return fail(Kind::ConflictingContract);
        }
        std::vector<uint64_t> original_sorted(original_targets.begin(), original_targets.end());
        std::sort(original_sorted.begin(), original_sorted.end());
        for (size_t i = 0; i < original_sorted.size(); ++i) {
            if (original_sorted[i] != symbols[i].first) {
                return fail(Kind::ConflictingContract);
            }
        }
        // Validate even an idempotent contract, preserving its original shape.
        const std::optional<MessageElement> shape = contract_shape();
        if (!shape.has_value()) {
            return fail(Kind::InvalidPacket);
        }
        if (packet.validate_target_contract_shape(*shape).is_err()) {
            return fail(Kind::InvalidPacket);
        }
    } else {
        const std::optional<MessageElement> shape = contract_shape();
        if (!shape.has_value()) {
            return fail(Kind::InvalidPacket);
        }
        if (packet.validate_target_contract_shape(*shape).is_err()) {
            return fail(Kind::InvalidPacket);
        }
        // Freeze sorted wire symbols; no pack/cache/provider operation.
        std::vector<uint64_t> targets;
        targets.reserve(symbols.size());
        for (const auto& pair : symbols) targets.push_back(pair.first);
        packet.set_prepared_target_contract(*shape, SharedSlice<uint64_t>::from_vector(std::move(targets)));
    }
    return Out::ok(FrozenTargetPacket(std::move(packet),
                                      SharedSlice<FrozenRecipient>::from_vector(std::move(recipients))));
}

}  // namespace sedsnet::router
