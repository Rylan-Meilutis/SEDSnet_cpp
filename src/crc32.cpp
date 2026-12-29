// Port of src/crc32.rs.
#include "crc32.hpp"
#include "platform.hpp"

#include <array>
#include <atomic>

#include "sedsnet.h"

namespace sedsnet::crc32 {

namespace {

std::atomic<Crc32Fn> g_hook{nullptr};

// Table-driven CRC-32 (reflected IEEE polynomial), as crc32fast computes it.
// Hosted builds slice by 8 (8 KiB of tables); embedded no-std builds use
// the single 1 KiB table, trading speed for 7 KiB of flash. Both give the
// same values; a board that needs the speed can install its hardware CRC
// with seds_set_crc32_fn.
#if SEDSNET_FEATURE_EMBEDDED && !SEDSNET_FEATURE_STD
constexpr int kSlices = 1;
#else
constexpr int kSlices = 8;
#endif
struct Tables {
    uint32_t t[kSlices][256];
    constexpr Tables() : t{} {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; ++i) {
            for (int s = 1; s < kSlices; ++s) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
        }
    }
};
constexpr Tables kTables{};

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
// `#[cfg(all(test, feature = "std"))] counters`.
thread_local size_t t_calls = 0;
thread_local size_t t_bytes = 0;
inline void note(size_t len) {
    ++t_calls;
    t_bytes += len;
}
inline void note_bytes(size_t len) { t_bytes += len; }
#else
inline void note(size_t) {}
inline void note_bytes(size_t) {}
#endif

}  // namespace

void set_crc32_fn(Crc32Fn f) { g_hook.store(f, std::memory_order_release); }

Crc32Fn crc32_fn() { return g_hook.load(std::memory_order_acquire); }

uint32_t crc32_software_update(uint32_t crc, const uint8_t* data, size_t len) {
    uint32_t c = ~crc;
    const auto& t = kTables.t;
#if !(SEDSNET_FEATURE_EMBEDDED && !SEDSNET_FEATURE_STD)
    while (len >= 8) {
        uint32_t a = c ^ (uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 |
                          uint32_t(data[3]) << 24);
        c = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^ t[4][a >> 24] ^
            t[3][data[4]] ^ t[2][data[5]] ^ t[1][data[6]] ^ t[0][data[7]];
        data += 8;
        len -= 8;
    }
#endif
    while (len-- > 0) c = (c >> 8) ^ t[0][(c ^ *data++) & 0xFF];
    return ~c;
}

uint32_t crc32(std::span<const uint8_t> data) {
    note(data.size());
    Crc32Fn f = crc32_fn();
    if (f != nullptr) return f(0, data.data(), data.size());
    return crc32_software(data);
}

Crc32::Crc32() : hook_(crc32_fn()) { note(0); }

void Crc32::update(std::span<const uint8_t> data) {
    note_bytes(data.size());
    if (hook_ != nullptr) {
        crc_ = hook_(crc_, data.data(), data.size());
    } else {
        crc_ = crc32_software_update(crc_, data.data(), data.size());
    }
}

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
namespace counters {
Snapshot snapshot() { return Snapshot{t_calls, t_bytes}; }
}  // namespace counters
#endif

}  // namespace sedsnet::crc32

/// C ABI for `set_crc32_fn`. NULL restores the software default.
extern "C" SEDSNET_EXPORT void seds_set_crc32_fn(SedsCrc32Fn fn) { sedsnet::crc32::set_crc32_fn(fn); }
