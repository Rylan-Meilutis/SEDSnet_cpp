// Port of src/varint.rs.
#include "varint.hpp"

namespace sedsnet::varint {

namespace {

Result<uint64_t> read_u64_64(std::span<const uint8_t> buf, size_t& off) {
    uint64_t value = 0;
    uint32_t shift = 0;
    for (int i = 0; i < 10; ++i) {
        if (off >= buf.size()) return Err(TelemetryError::Unpack("short read"));
        uint8_t byte = buf[off];
        off += 1;
        value |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) {
            if (shift == 63 && byte > 1) return Err(TelemetryError::Unpack("uleb128 too long"));
            return value;
        }
        shift += 7;
    }
    return Err(TelemetryError::Unpack("uleb128 too long"));
}

}  // namespace

Result<uint64_t> read_u64(std::span<const uint8_t> buf, size_t& off) {
    if constexpr (sizeof(void*) == 4) {
        return read_u64_32(buf, off);
    } else {
        return read_u64_64(buf, off);
    }
}

Result<uint64_t> read_u64_32(std::span<const uint8_t> buf, size_t& off) {
    if (off < buf.size() && buf[off] < 0x80) {
        uint8_t byte = buf[off];
        off += 1;
        return static_cast<uint64_t>(byte);
    }
    uint32_t low = 0;
    uint32_t high = 0;
    auto join = [&]() { return (static_cast<uint64_t>(high) << 32) | static_cast<uint64_t>(low); };
    // Each step: read one byte (short read on exhaustion), fold it in, stop
    // on a clear continuation bit.
    for (int step = 0; step < 9; ++step) {
        if (off >= buf.size()) return Err(TelemetryError::Unpack("short read"));
        uint8_t b = buf[off];
        off += 1;
        uint32_t v = static_cast<uint32_t>(b & 0x7f);
        switch (step) {
            case 0: low = v; break;
            case 1: low |= v << 7; break;
            case 2: low |= v << 14; break;
            case 3: low |= v << 21; break;
            case 4:
                low |= v << 28;
                high = v >> 4;
                break;
            case 5: high |= v << 3; break;
            case 6: high |= v << 10; break;
            case 7: high |= v << 17; break;
            case 8: high |= v << 24; break;
            default: break;
        }
        if ((b & 0x80) == 0) return join();
    }
    if (off >= buf.size()) return Err(TelemetryError::Unpack("short read"));
    uint8_t last = buf[off];
    off += 1;
    if (last > 1) return Err(TelemetryError::Unpack("uleb128 too long"));
    high |= static_cast<uint32_t>(last) << 31;
    return join();
}

}  // namespace sedsnet::varint
