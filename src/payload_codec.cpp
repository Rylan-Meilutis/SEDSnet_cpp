// Port of src/payload_codec.rs.
#include "payload_codec.hpp"

#include <algorithm>

#include "discovery.hpp"
#include "memory_admission.hpp"

namespace sedsnet::payload_codec {

namespace {
uint64_t sat_add(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }
size_t sat_add_sz(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }
size_t sat_mul_sz(size_t a, size_t b) { return (a != 0 && b > SIZE_MAX / a) ? SIZE_MAX : a * b; }
}  // namespace

size_t Ledger::heap_bytes_saturated() const { return sat_add_sz(sat_mul_sz(peers_capacity_, PEER_BYTES), names_bytes_); }

size_t Ledger::name_bytes(std::string_view name) {
    size_t n = sat_add_sz(name.size(), 2 * sizeof(size_t));
    size_t w = sizeof(size_t);
    return (n + w - 1) / w * w;
}

void Ledger::clear_peers() {
    peers_.clear();
    peers_.shrink_to_fit();
    peers_capacity_ = 0;
}

void Ledger::pending(uint32_t address, uint64_t now, uint64_t ttl) {
    uint64_t until = sat_add(now, ttl);
    auto existing = std::find_if(pending_.begin(), pending_.end(),
                                 [&](const Pending& p) { return p.until != 0 && p.address == address; });
    if (existing != pending_.end()) {
        existing->until = until;
    } else {
        auto free_slot = std::find_if(pending_.begin(), pending_.end(),
                                      [&](const Pending& p) { return p.until < now || p.until == 0; });
        if (free_slot != pending_.end()) {
            *free_slot = Pending{address, until};
            changed();
        } else {
            bool newly_blocked = overflow_until_ == 0 || overflow_until_ < now;
            overflow_until_ = std::max(overflow_until_, until);
            if (newly_blocked) changed();
        }
    }
    if (allowed_) changed();
    allowed_ = false;
    next_expiry_ = std::min(next_expiry_, until);
}

std::optional<size_t> Ledger::unique_address(uint32_t address, uint64_t now, uint64_t ttl) const {
    std::optional<size_t> found;
    for (size_t index = 0; index < peers_.size(); ++index) {
        const Peer& peer = peers_[index];
        if ((peer.address == address || peer.alias == address) && sat_sub(now, peer.last_seen) <= ttl) {
            if (found) return std::nullopt;
            found = index;
        }
    }
    return found;
}

void Ledger::observe(uint32_t address, uint64_t now, uint64_t ttl) {
    auto index = unique_address(address, now, ttl);
    if (!index) {
        pending(address, now, ttl);
        return;
    }
    peers_[*index].last_seen = now;
    if (now >= next_expiry_) recompute(now, ttl);
}

void Ledger::revoke_if_unsupported(uint32_t address, bool supported, uint64_t now, uint64_t ttl) {
    observe(address, now, ttl);
    if (supported) return;
    if (auto index = unique_address(address, now, ttl)) {
        if (peers_[*index].supported) {
            peers_[*index].supported = false;
            changed();
        }
        recompute(now, ttl);
    }
}

Result<void> Ledger::learn(uint32_t address, std::string_view sender, uint64_t owner, uint64_t birth, bool supported,
                           uint64_t now, uint64_t ttl) {
    uint32_t alias = packet::sender_address_u32(sender);
    if (sender.empty()) {
        pending(address, now, ttl);
        return Ok();
    }
    auto it = std::lower_bound(peers_.begin(), peers_.end(), sender,
                               [](const Peer& p, std::string_view s) { return p.sender.view() < s; });
    bool found = it != peers_.end() && it->sender.view() == sender;
    bool is_changed;
    if (found) {
        Peer& peer = *it;
        bool same = peer.owner == owner && peer.birth == birth;
        bool support = (same && peer.confirmed) ? (peer.supported && supported) : supported;
        is_changed = !same || !peer.confirmed || support != peer.supported || peer.address != address;
        recheck_collisions_ = recheck_collisions_ || peer.address != address;
        peer.address = address;
        peer.alias = alias;
        peer.owner = owner;
        peer.birth = birth;
        peer.supported = support;
        peer.confirmed = true;
        peer.last_seen = now;
    } else {
        size_t index = static_cast<size_t>(it - peers_.begin());
        bool grow = peers_.size() == peers_capacity_;
        size_t want = sat_add_sz(peers_.size(), 1);
        size_t target = 1;
        while (target < want) {
            if (target > SIZE_MAX / 2) return Err(TelemetryError::Io("memory pressure"));
            target *= 2;
        }
        target = std::max<size_t>(target, 4);
        size_t vector = grow ? sat_mul_sz(target, PEER_BYTES) : 0;
        size_t nb = name_bytes(sender);
        size_t largest = sat_add_sz(std::max(vector, nb), 32);
        auto admitted = memory_admission::check(sat_add_sz(sat_add_sz(vector, nb), 32), largest);
        if (admitted.is_err()) {
            pending(address, now, ttl);
            return admitted;
        }
        if (grow) {
            peers_.reserve(target);
            peers_capacity_ = target;
        }
        for (const Peer& peer : peers_) {
            if (peer.address == address || peer.alias == address || peer.address == alias || peer.alias == alias) {
                ambiguous_ = true;
                break;
            }
        }
        Peer peer;
        peer.sender = SharedStr(sender);
        peer.address = address;
        peer.alias = alias;
        peer.owner = owner;
        peer.birth = birth;
        peer.last_seen = now;
        peer.supported = supported;
        peer.confirmed = true;
        peers_.insert(peers_.begin() + static_cast<std::ptrdiff_t>(index), std::move(peer));
        names_bytes_ = sat_add_sz(names_bytes_, nb);
        is_changed = true;
    }
    for (Pending& p : pending_) {
        if (p.until != 0 && (p.address == address || p.address == alias)) {
            p = Pending{};
            is_changed = true;
        }
    }
    if (is_changed) changed();
    if (is_changed || now >= next_expiry_) recompute(now, ttl);
    return Ok();
}

void Ledger::hint_address(uint32_t address, std::string_view sender, uint64_t owner, uint64_t birth, bool supported,
                          uint64_t now, uint64_t ttl) {
    uint32_t alias = packet::sender_address_u32(sender);
    auto it = std::lower_bound(peers_.begin(), peers_.end(), sender,
                               [](const Peer& p, std::string_view s) { return p.sender.view() < s; });
    if (it == peers_.end() || it->sender.view() != sender) {
        pending(address, now, ttl);
        pending(alias, now, ttl);
        return;
    }
    Peer& peer = *it;
    bool different = peer.owner != owner || peer.birth != birth || peer.address != address;
    if ((different && peer.confirmed) || (!supported && peer.supported)) {
        peer.supported = false;
        if (different) peer.confirmed = false;
        allowed_ = false;
        changed();
    }
}

Result<void> Ledger::address_payload(std::span<const uint8_t> payload, bool accepted, uint64_t now, uint64_t ttl) {
    SEDS_TRY_ASSIGN(discovery::AddressView ad, discovery::decode_address_view(payload));
    bool supported = (ad.link_capabilities.flags & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION) != 0;
    if (accepted) return learn(ad.address, ad.hostname, ad.owner_hash, ad.birth_ms, supported, now, ttl);
    hint_address(ad.address, ad.hostname, ad.owner_hash, ad.birth_ms, supported, now, ttl);
    return Ok();
}

Result<void> Ledger::discovery_packet(const Packet& pkt, bool accepted, uint64_t now, uint64_t ttl) {
    DataType ty = pkt.data_type();
    if (ty == DataType::DISCOVERY_ADDRESS) return address_payload(pkt.payload(), accepted, now, ttl);
    if (ty == DataType::DISCOVERY_LINK_CAPABILITIES) {
        SEDS_TRY_ASSIGN(auto caps, discovery::decode_discovery_link_capabilities(pkt));
        revoke_if_unsupported(packet::sender_address_u32(pkt.sender()),
                              (caps.flags & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION) != 0, now, ttl);
        return Ok();
    }
    if (ty == DataType::DISCOVERY_LEAVE && accepted) {
        remove_address(packet::sender_address_u32(pkt.sender()), now, ttl);
    }
    return Ok();
}

void Ledger::remove_address(uint32_t address, uint64_t now, uint64_t ttl) {
    if (auto index = unique_address(address, now, ttl)) {
        Peer peer = std::move(peers_[*index]);
        peers_.erase(peers_.begin() + static_cast<std::ptrdiff_t>(*index));
        recheck_collisions_ = true;
        size_t nb = name_bytes(peer.sender.view());
        names_bytes_ = names_bytes_ > nb ? names_bytes_ - nb : 0;
        changed();
    }
    for (Pending& p : pending_) {
        if (p.address == address) p = Pending{};
    }
    recompute(now, ttl);
}

bool Ledger::evict_for_budget(uint64_t ttl) {
    if (heap_bytes() == 0) return false;
    uint64_t until = overflow_until_;
    for (const Peer& peer : peers_) until = std::max(until, sat_add(peer.last_seen, ttl));
    for (const Pending& p : pending_) until = std::max(until, p.until);
    clear_peers();
    names_bytes_ = 0;
    allowed_ = false;
    ambiguous_ = false;
    recheck_collisions_ = false;
    overflow_until_ = until;
    next_expiry_ = until;
    changed();
    return true;
}

void Ledger::evict(uint64_t now, uint64_t ttl) {
    clear_peers();
    names_bytes_ = 0;
    allowed_ = false;
    ambiguous_ = false;
    recheck_collisions_ = false;
    overflow_until_ = sat_add(now, ttl);
    next_expiry_ = overflow_until_;
    changed();
}

void Ledger::expire(uint64_t now, uint64_t ttl) {
    if (now > next_expiry_) recompute(now, ttl);
}

void Ledger::recompute(uint64_t now, uint64_t ttl) {
    size_t before = peers_.size();
    size_t removed = 0;
    peers_.erase(std::remove_if(peers_.begin(), peers_.end(),
                                [&](const Peer& p) {
                                    bool keep = sat_sub(now, p.last_seen) <= ttl;
                                    if (!keep) removed += name_bytes(p.sender.view());
                                    return !keep;
                                }),
                 peers_.end());
    names_bytes_ = names_bytes_ > removed ? names_bytes_ - removed : 0;
    if (peers_.empty()) clear_peers();
    for (Pending& p : pending_) {
        if (p.until < now) p = Pending{};
    }
    bool allowed = !peers_.empty() && (overflow_until_ == 0 || overflow_until_ < now);
    uint64_t expiry = UINT64_MAX;
    if (before != peers_.size() || recheck_collisions_) {
        bool ambiguous = false;
        for (size_t index = 0; index < peers_.size() && !ambiguous; ++index) {
            const Peer& peer = peers_[index];
            for (size_t j = 0; j < index; ++j) {
                const Peer& other = peers_[j];
                if (peer.address == other.address || peer.address == other.alias || peer.alias == other.address ||
                    peer.alias == other.alias) {
                    ambiguous = true;
                    break;
                }
            }
        }
        ambiguous_ = ambiguous;
        recheck_collisions_ = false;
    }
    allowed = allowed && !ambiguous_;
    for (const Peer& peer : peers_) {
        allowed = allowed && peer.confirmed && peer.supported && peer.address != 0;
        expiry = std::min(expiry, sat_add(peer.last_seen, ttl));
    }
    for (const Pending& p : pending_) {
        if (p.until != 0) {
            allowed = false;
            expiry = std::min(expiry, p.until);
        }
    }
    if (overflow_until_ >= now && overflow_until_ != 0) {
        allowed = false;
        expiry = std::min(expiry, overflow_until_);
    }
    if (allowed != allowed_ || before != peers_.size()) changed();
    allowed_ = allowed;
    next_expiry_ = expiry;
}

}  // namespace sedsnet::payload_codec
