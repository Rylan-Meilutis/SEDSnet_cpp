// Port of the non-generic items of src/queue.rs.
#include "queue.hpp"

#include <bit>
#include <cmath>

namespace sedsnet::queue {

std::pair<size_t, size_t> float_to_ratio(double mult) {
    constexpr size_t DEN = 1024;
    // Multiplication by 1024 changes only the binary exponent. Decode the
    // bounded positive range directly instead of linking software f64 math
    // on Cortex-M. Preserve the former clamp/truncation and NaN behavior.
    if (std::isnan(mult)) return {DEN + 1, DEN};
    const uint64_t bits = std::bit_cast<uint64_t>(mult);
    size_t num = 0;
    if ((bits >> 63) != 0 || bits < std::bit_cast<uint64_t>(1.01)) {
        num = 1034;
    } else if (bits >= std::bit_cast<uint64_t>(16.0)) {
        num = 16 * DEN;
    } else {
        const uint32_t exponent = static_cast<uint32_t>((bits >> 52) & 0x7ff) - 1023;
        const uint64_t significand = (bits & ((uint64_t{1} << 52) - 1)) | (uint64_t{1} << 52);
        num = static_cast<size_t>(significand >> (42 - exponent));
    }
    return {num, DEN};
}

size_t admitted_initial_capacity(size_t capacity, size_t item_bytes) {
    while (capacity != 0) {
        // The constructor bounds capacity by max_bytes / item_bytes;
        // retry only halves it, so multiplication cannot overflow.
        const size_t product = capacity * item_bytes;
        const size_t bytes = product > SIZE_MAX - 64 ? SIZE_MAX : product + 64;
        if (memory_admission::check(bytes, bytes).is_ok()) return capacity;
        capacity /= 2;
    }
    return 0;
}

}  // namespace sedsnet::queue
