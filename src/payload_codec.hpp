// Port of src/payload_codec.rs: local transport leases for the negotiated
// payload codec.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "error.hpp"
#include "lock.hpp"
#include "packet.hpp"
#include "shared_bytes.hpp"

namespace sedsnet::payload_codec {

/// `Ledger`.
class Ledger {
public:
    /// Upstream `size_of::<Peer>()`: 56 on aarch64-apple-darwin, 48 on
    /// thumbv7em-none-eabihf and arm-linux-androideabi (measured with rustc 1.99.1 on upstream 6b8f12a).
    static constexpr size_t PEER_BYTES = sizeof(void*) == 8 ? 56 : 48;

    struct Peer {
        SharedStr sender;
        uint32_t address = 0;
        uint32_t alias = 0;
        uint64_t owner = 0;
        uint64_t birth = 0;
        uint64_t last_seen = 0;
        bool supported = false;
        bool confirmed = false;
    };
    struct Pending {
        uint32_t address = 0;
        uint64_t until = 0;
    };

    bool allowed(uint64_t now) const { return allowed_ && now <= next_expiry_; }
    bool retention_can_stay_compressed() const { return allowed_; }
    uint64_t generation() const { return generation_; }
    size_t heap_bytes_saturated() const;
    size_t heap_bytes() const { return peers_capacity_ * PEER_BYTES + names_bytes_; }
    void observe(uint32_t address, uint64_t now, uint64_t ttl);
    void revoke_if_unsupported(uint32_t address, bool supported, uint64_t now, uint64_t ttl);
    Result<void> learn(uint32_t address, std::string_view sender, uint64_t owner, uint64_t birth, bool supported,
                       uint64_t now, uint64_t ttl);
    void hint_address(uint32_t address, std::string_view sender, uint64_t owner, uint64_t birth, bool supported,
                      uint64_t now, uint64_t ttl);
    Result<void> address_payload(std::span<const uint8_t> payload, bool accepted, uint64_t now, uint64_t ttl);
    Result<void> discovery_packet(const Packet& pkt, bool accepted, uint64_t now, uint64_t ttl);
    void remove_address(uint32_t address, uint64_t now, uint64_t ttl);
    bool evict_for_budget(uint64_t ttl);
    void evict(uint64_t now, uint64_t ttl);
    void expire(uint64_t now, uint64_t ttl);

    const std::vector<Peer>& peers() const { return peers_; }

private:
    static size_t name_bytes(std::string_view name);
    void changed() { generation_ += 1; }
    void pending(uint32_t address, uint64_t now, uint64_t ttl);
    std::optional<size_t> unique_address(uint32_t address, uint64_t now, uint64_t ttl) const;
    void recompute(uint64_t now, uint64_t ttl);
    void clear_peers();

    // `Vec<Peer>` with its capacity tracked explicitly: upstream's heap
    // accounting (and growth policy) depends on the capacity.
    std::vector<Peer> peers_;
    size_t peers_capacity_ = 0;
    size_t names_bytes_ = 0;
    std::array<Pending, 4> pending_{};
    uint64_t overflow_until_ = 0;
    bool allowed_ = false;
    bool ambiguous_ = false;
    bool recheck_collisions_ = false;
    uint64_t next_expiry_ = 0;
    uint64_t generation_ = 0;
};

/// `QueueBudget`: queue credit held while an expanded item is outside its
/// queue. `T` provides `size_t& codec_reserved()`, `codec_used()`, `codec_limit()`.
template <class T>
class QueueReservation {
public:
    static Result<QueueReservation> acquire(const lock::RouterMutex<T>& state, size_t bytes) {
        auto locked = state.lock();
        size_t used = locked->codec_used();
        if (bytes > SIZE_MAX - used || used + bytes > locked->codec_limit()) {
            return Err(TelemetryError::Io("memory pressure"));
        }
        locked->codec_reserved() += bytes;
        return QueueReservation(&state, bytes);
    }
    QueueReservation(QueueReservation&& o) noexcept : state_(o.state_), bytes_(std::exchange(o.bytes_, 0)) {}
    QueueReservation(const QueueReservation&) = delete;
    QueueReservation& operator=(const QueueReservation&) = delete;
    QueueReservation& operator=(QueueReservation&&) = delete;
    /// `release_locked`.
    void release_locked(T& state) {
        size_t& reserved = state.codec_reserved();
        reserved = reserved > bytes_ ? reserved - bytes_ : 0;
        bytes_ = 0;
    }
    ~QueueReservation() {
        if (bytes_ != 0) {
            auto state = state_->lock();
            release_locked(*state);
        }
    }

private:
    QueueReservation(const lock::RouterMutex<T>* state, size_t bytes) : state_(state), bytes_(bytes) {}
    const lock::RouterMutex<T>* state_;
    size_t bytes_;
};

}  // namespace sedsnet::payload_codec
