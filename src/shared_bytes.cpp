// Port of src/shared_bytes.rs.
#include "shared_bytes.hpp"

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

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
namespace shared_bytes {

bool same_owner(const SharedBytes& left, const SharedBytes& right) {
    if (left.kind() == SharedBytes::Kind::Heap && right.kind() == SharedBytes::Kind::Heap) {
        return left.heap()->ptr_eq(*right.heap());
    }
    if (left.kind() == SharedBytes::Kind::Managed && right.kind() == SharedBytes::Kind::Managed) {
        return left.managed_payload()->same_owner(*right.managed_payload());
    }
    return false;
}

Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right) {
    if (same_owner(left, right)) return true;
    if (left.len() != right.len()) return false;
    size_t offset = 0;
    uint8_t a[32];
    uint8_t b[32];
    while (offset < left.len()) {
        const size_t count = std::min<size_t>(left.len() - offset, sizeof(a));
        SEDS_TRY(left.read_range(offset, std::span<uint8_t>(a, count)));
        SEDS_TRY(right.read_range(offset, std::span<uint8_t>(b, count)));
        if (std::memcmp(a, b, count) != 0) return false;
        offset += count;
    }
    return true;
}

}  // namespace shared_bytes
#endif

}  // namespace sedsnet
