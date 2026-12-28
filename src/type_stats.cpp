// Port of src/type_stats.rs.
#include "type_stats.hpp"

namespace sedsnet::type_stats {

namespace {
uint64_t sat_add(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
}  // namespace

std::array<uint64_t, 6>& TypeRuntimeStatsInner::extra_mut() {
    if (!extra_) extra_ = std::make_unique<std::array<uint64_t, 6>>();
    return *extra_;
}

Counters TypeRuntimeStatsInner::counters() const {
    static const std::array<uint64_t, 6> zero{};
    const uint64_t* extra = extra_ ? extra_->data() : zero.data();
    const uint64_t* tx = direction_ == Direction::Tx ? values_.data() : extra;
    const uint64_t* rx = direction_ == Direction::Tx ? extra : values_.data();
    Counters c;
    c.tx_packets = tx[0];
    c.tx_bytes = tx[1];
    c.rx_packets = rx[0];
    c.rx_bytes = rx[1];
    c.relayed_tx_packets = tx[2];
    c.relayed_tx_bytes = tx[3];
    c.relayed_rx_packets = rx[2];
    c.relayed_rx_bytes = rx[3];
    c.tx_retries = extra[4];
    c.handler_failures = extra[5];
    return c;
}

void TypeRuntimeStatsInner::note(uint64_t* values, uint64_t bytes, bool relayed) {
    values[0] = sat_add(values[0], 1);
    values[1] = sat_add(values[1], bytes);
    if (relayed) {
        values[2] = sat_add(values[2], 1);
        values[3] = sat_add(values[3], bytes);
    }
}

void TypeRuntimeStatsInner::tx(uint64_t bytes, bool relayed, uint64_t retries) {
    if (direction_ == Direction::Empty) direction_ = Direction::Tx;
    if (direction_ == Direction::Tx) {
        note(values_.data(), bytes, relayed);
    } else {
        note(extra_mut().data(), bytes, relayed);
    }
    if (retries != 0) {
        auto& extra = extra_mut();
        extra[4] = sat_add(extra[4], retries);
    }
}

void TypeRuntimeStatsInner::rx(uint64_t bytes, bool relayed) {
    if (direction_ == Direction::Empty) direction_ = Direction::Rx;
    if (direction_ == Direction::Rx) {
        note(values_.data(), bytes, relayed);
    } else {
        note(extra_mut().data(), bytes, relayed);
    }
}

void TypeRuntimeStatsInner::failure(uint64_t retries) {
    auto& extra = extra_mut();
    extra[5] = sat_add(extra[5], 1);
    extra[4] = sat_add(extra[4], retries);
}

}  // namespace sedsnet::type_stats
