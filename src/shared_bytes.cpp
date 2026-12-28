// Port of src/shared_bytes.rs.
#include "shared_bytes.hpp"

#include "error.hpp"

namespace sedsnet {

Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right) {
    if (same_owner(left, right)) return true;
    if (left.size() != right.size()) return false;
    // Default (non-arena) builds read both slices directly in 32-byte steps.
    size_t offset = 0;
    while (offset < left.size()) {
        size_t count = std::min<size_t>(left.size() - offset, 32);
        if (std::memcmp(left.data() + offset, right.data() + offset, count) != 0) return false;
        offset += count;
    }
    return true;
}

}  // namespace sedsnet
