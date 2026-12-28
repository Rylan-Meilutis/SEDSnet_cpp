// Port of the out-of-line items of src/discovery.rs.
#include "discovery.hpp"

#include <algorithm>

#include "macros.hpp"

namespace sedsnet::discovery {

void DiscoveryCadenceState::on_announce_sent(uint64_t now_ms) {
    next_announce_ms = now_ms > UINT64_MAX - current_interval_ms ? UINT64_MAX : now_ms + current_interval_ms;
    uint64_t doubled = current_interval_ms > UINT64_MAX / 2 ? UINT64_MAX : current_interval_ms * 2;
    current_interval_ms = std::min(doubled, DISCOVERY_SLOW_INTERVAL_MS);
}

namespace detail {
std::vector<uint8_t> encode_u32_slice_le(std::span<const uint32_t> words) {
    std::vector<uint8_t> out;
    out.reserve(words.size() * 4);
    for (uint32_t w : words) push_le<uint32_t>(out, w);
    return out;
}
}  // namespace detail

}  // namespace sedsnet::discovery
