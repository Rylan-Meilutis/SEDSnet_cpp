// Port of src/crc32.rs: frame CRC-32 with an optional application-provided
// implementation. Upstream's software default is the `crc32fast` crate
// (IEEE 802.3 CRC-32, reflected 0xEDB88320, init/xorout 0xFFFFFFFF); the
// C++ default is an equivalent table-driven implementation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace sedsnet::crc32 {

/// `Crc32Fn`: zlib-compatible incremental CRC-32 (see sedsnet.h).
using Crc32Fn = uint32_t (*)(uint32_t crc, const uint8_t* data, size_t len);

/// `set_crc32_fn`: install a process-wide implementation, or `nullptr` for
/// the software default.
void set_crc32_fn(Crc32Fn f);

/// `crc32_fn`: the installed implementation, if any (`nullptr` otherwise).
Crc32Fn crc32_fn();

/// zlib `crc32(crc, data, len)` continuation in software (the algorithm of
/// `crc32fast::Hasher` resumed from `crc`).
uint32_t crc32_software_update(uint32_t crc, const uint8_t* data, size_t len);

/// `crc32_software`: software CRC-32 of `data`.
inline uint32_t crc32_software(std::span<const uint8_t> data) {
    return crc32_software_update(0, data.data(), data.size());
}

/// `crc32`: CRC-32 of `data` using the installed implementation.
uint32_t crc32(std::span<const uint8_t> data);

/// `Crc32`: incremental CRC-32 over several slices, using the
/// implementation installed when it was created.
class Crc32 {
public:
    Crc32();
    void update(std::span<const uint8_t> data);
    uint32_t finalize() const { return crc_; }

private:
    Crc32Fn hook_;
    uint32_t crc_ = 0;
};

#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
/// Per-thread CRC work counters (upstream `#[cfg(all(test, feature =
/// "std"))] counters`).
namespace counters {
struct Snapshot {
    size_t calls;
    size_t bytes;
};
/// (CRC computations started, bytes hashed) on this thread so far.
Snapshot snapshot();
}  // namespace counters
#endif

}  // namespace sedsnet::crc32
