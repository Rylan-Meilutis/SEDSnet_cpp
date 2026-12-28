// Port of src/side_transport/tx_progress.rs: transmit cursors for resumable
// chunked sends.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>

#include "dyn_fn.hpp"
#include "error.hpp"
#include "side_transport.hpp"

namespace sedsnet::packet {
class Packet;
}
namespace sedsnet {
using packet::Packet;
}

namespace sedsnet::side_transport {

/// `SideTxCursor` (private upstream).
struct SideTxCursor {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    bool history_dependent = false;
    bool latest_owner = false;
#endif
    uint64_t key = 0;
    size_t next = 0;
    uint64_t last_progress_ms = 0;
};

/// `SideTxProgress`: four resumable transmit cursors.
class SideTxProgress {
public:
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    /// `clear_latest_owner`.
    void clear_latest_owner();
    /// `has_live_latest_owner`.
    bool has_live_latest_owner(uint64_t now) const;
    /// `has_available_slot`.
    bool has_available_slot(uint64_t now) const;
    /// `available_slots`.
    size_t available_slots(uint64_t now) const;
    /// `has_live_key`.
    bool has_live_key(uint64_t key, uint64_t now) const;
    /// `is_idle` (test-only upstream).
    bool is_idle() const;
    /// `blocks_latest`.
    bool blocks_latest() const;
#endif

    /// `begin`: upstream builds it without `latest-value-egress` and in
    /// tests; the C++ tests are a separate program, so it is always built.
    Result<size_t> begin(uint64_t key, uint64_t now, bool history_dependent) {
        return begin_classified(key, now, history_dependent, false);
    }

    /// `begin_classified`.
    Result<size_t> begin_classified(uint64_t key, uint64_t now, bool history_dependent, bool latest_owner);

    /// `finish`.
    template <class T>
    void finish(uint64_t key, size_t next, uint64_t now, const Result<T>& result) {
        bool clear = result.is_ok() || next == 0 || !result.error().is(TelemetryError::Kind::Io);
        finish_impl(key, next, now, clear);
    }

    const std::array<std::optional<SideTxCursor>, 4>& slots() const { return slots_; }

private:
    void finish_impl(uint64_t key, size_t next, uint64_t now, bool clear);

    std::array<std::optional<SideTxCursor>, 4> slots_{};
};

/// `send_packet_chunks`: send a large plaintext packet as canonical chunks
/// without assembling an additional full wire frame. Callback errors stop
/// transmission immediately. Returns `(frame len, wire len, chunk count)`.
Result<std::tuple<size_t, size_t, size_t>> send_packet_chunks(
    const Packet& packet, size_t max_frame_bytes, std::span<const uint8_t> sender, size_t& next_chunk,
    DynFnMut<Result<void>(std::span<const uint8_t>)> send);

}  // namespace sedsnet::side_transport
