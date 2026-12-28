// Port of src/wide_div.rs.
#include "wide_div.hpp"

namespace sedsnet::wide_div {

std::optional<std::pair<uint64_t, uint64_t>> div_wide(uint64_t hi, uint64_t lo, uint64_t d) {
    if (hi >= d) return std::nullopt;
    uint64_t rem = hi;
    uint64_t q = 0;
    for (int i = 0; i < 64; ++i) {
        // rem < d, so 2 * rem + bit < 2d: one subtraction restores rem < d,
        // wrapping when the doubled value carried out of 64 bits.
        bool carry = (rem >> 63) != 0;
        rem = (rem << 1) | (lo >> 63);
        lo <<= 1;
        q <<= 1;
        if (carry || rem >= d) {
            rem -= d;
            q |= 1;
        }
    }
    return std::make_pair(q, rem);
}

}  // namespace sedsnet::wide_div
