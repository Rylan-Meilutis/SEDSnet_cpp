// Plain types of src/wire_format.rs (ReliableHeader, ReliableOrigin /
// FrameOrigin), split out so packet.hpp can use them without including the
// whole wire format.
#pragma once

#include <cstdint>
#include <functional>

namespace sedsnet::wire_format {

/// `ReliableHeader`.
struct ReliableHeader {
    uint8_t flags = 0;
    uint32_t seq = 0;
    uint32_t ack = 0;
    friend bool operator==(const ReliableHeader&, const ReliableHeader&) = default;
};

/// `ReliableOrigin`: an application frame's originating router boot epoch
/// and that router's origin sequence (both nonzero).
struct ReliableOrigin {
    uint16_t epoch = 0;
    uint16_t seq = 0;
    friend bool operator==(const ReliableOrigin&, const ReliableOrigin&) = default;
};

/// `FrameOrigin` (the same type).
using FrameOrigin = ReliableOrigin;

}  // namespace sedsnet::wire_format

template <>
struct std::hash<sedsnet::wire_format::ReliableOrigin> {
    size_t operator()(const sedsnet::wire_format::ReliableOrigin& o) const noexcept {
        return std::hash<uint32_t>()((static_cast<uint32_t>(o.epoch) << 16) | o.seq);
    }
};
