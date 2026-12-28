// Port of src/type_stats.rs: compact directional type counters.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace sedsnet::type_stats {

/// `Counters`.
struct Counters {
    uint64_t tx_packets = 0;
    uint64_t tx_bytes = 0;
    uint64_t rx_packets = 0;
    uint64_t rx_bytes = 0;
    uint64_t relayed_tx_packets = 0;
    uint64_t relayed_tx_bytes = 0;
    uint64_t relayed_rx_packets = 0;
    uint64_t relayed_rx_bytes = 0;
    uint64_t tx_retries = 0;
    uint64_t handler_failures = 0;
    friend bool operator==(const Counters&, const Counters&) = default;
};

/// `TypeRuntimeStatsInner`: the first observed direction stays inline; the
/// opposite direction and retries/failures live in a lazily boxed array.
class TypeRuntimeStatsInner {
public:
    enum class Direction : uint8_t { Empty, Tx, Rx };

    TypeRuntimeStatsInner() = default;
    TypeRuntimeStatsInner(const TypeRuntimeStatsInner& o)
        : values_(o.values_), extra_(o.extra_ ? std::make_unique<std::array<uint64_t, 6>>(*o.extra_) : nullptr),
          direction_(o.direction_) {}
    TypeRuntimeStatsInner& operator=(const TypeRuntimeStatsInner& o) {
        if (this != &o) {
            values_ = o.values_;
            extra_ = o.extra_ ? std::make_unique<std::array<uint64_t, 6>>(*o.extra_) : nullptr;
            direction_ = o.direction_;
        }
        return *this;
    }
    TypeRuntimeStatsInner(TypeRuntimeStatsInner&&) = default;
    TypeRuntimeStatsInner& operator=(TypeRuntimeStatsInner&&) = default;

    /// `heap_bytes`.
    size_t heap_bytes() const { return extra_ ? sizeof(std::array<uint64_t, 6>) : 0; }
    Counters counters() const;
    void tx(uint64_t bytes, bool relayed, uint64_t retries);
    void rx(uint64_t bytes, bool relayed);
    void failure(uint64_t retries);

    Direction direction() const { return direction_; }
    const std::array<uint64_t, 6>* extra() const { return extra_.get(); }

private:
    std::array<uint64_t, 6>& extra_mut();
    static void note(uint64_t* values, uint64_t bytes, bool relayed);

    std::array<uint64_t, 4> values_{};
    std::unique_ptr<std::array<uint64_t, 6>> extra_;
    Direction direction_ = Direction::Empty;
};

}  // namespace sedsnet::type_stats
