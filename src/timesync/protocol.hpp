// Port of src/timesync/protocol.rs: time sync exchange wire words, packet
// builders/decoders and sample math. Included by timesync.hpp.
//
// Time sync exchange (SEDSnet 5 wire format; 4.x nodes do not interoperate).
//
// Request  [seq, t1]: seq bits 0..29 are the counter, bit 29 flags a UTC
//          report in t1, bits 32..64 the target tag. Otherwise t1 is the
//          requester's monotonic millisecond cookie; the precise transmit
//          instant is kept locally.
// Response [seq, t1, t2, t3] (NTP interleaved mode):
//          t2 = bits 0..56 responder network time in microseconds when the
//               request was received; bit 63 = responder synced; bits 56..63
//               = responder error bound code (timesync_discipline).
//          t3 = bits 0..56 network microseconds at which the responder's
//               PREVIOUS response to this requester actually left; bits
//               56..64 = low byte of that previous request's counter. 0 when
//               no earlier response is known.
// Responder queueing becomes turnaround, not path delay. No frame grew.
//
// The `send_timesync_*` helpers take a router and queue through
// `Router::log_ts` (bodies in timesync/protocol_router.cpp).
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

#include "error.hpp"
#include "packet.hpp"

namespace sedsnet::router {
class Router;
}  // namespace sedsnet::router

namespace sedsnet::timesync {

/// Request seq flag: the t1 word carries an absolute-time (UTC) report.
inline constexpr uint64_t TIMESYNC_UTC_REPORT = 1ULL << 29;
/// Request counter bits of the seq word.
inline constexpr uint64_t TIMESYNC_SEQ_COUNTER_MASK = (1ULL << 29) - 1;

/// Packs a UTC report into a request's t1 word: bits 0..41 signed offset in
/// microseconds (reference UTC minus the requester's network time, +-12 days),
/// bits 41..48 error code, bits 48..64 a cookie that keeps the word unique.
/// Returns `None` when the offset does not fit (the report is then not sent;
/// it is never wrapped).
std::optional<uint64_t> encode_utc_report_word(int64_t offset_us, uint8_t error_code, uint16_t cookie);

/// Unpacks [`encode_utc_report_word`]: (offset microseconds, error code).
std::pair<int64_t, uint8_t> decode_utc_report_word(uint64_t word);

/// An absolute-time report a follower sent with its request: the follower's
/// own UTC reference (e.g. GPS) minus network time, as the follower measured
/// it. Followers are synced to this node, so it measures this node's
/// network-time error against that reference.
struct UtcReferenceReport {
    /// [`timesync_sender_tag`] of the reporting follower.
    uint32_t sender_tag = 0;
    /// Reference UTC minus network time, ns.
    int64_t offset_ns = 0;
    /// Error bound of the report (reference error plus the follower's sync error), ns.
    uint64_t error_ns = 0;
    /// Local monotonic receive instant, ns.
    uint64_t received_mono_ns = 0;

    bool operator==(const UtcReferenceReport&) const = default;
};

/// Packs a v2 response t2 word.
uint64_t encode_v2_receive_word(uint64_t t2_unix_us, bool synced, uint8_t error_code);

/// Unpacks a v2 response t2 word: (unix microseconds, synced, error code).
std::tuple<uint64_t, bool, uint8_t> decode_v2_receive_word(uint64_t word);

/// Packs a v2 response t3 word for the previous exchange.
uint64_t encode_v2_transmit_word(uint64_t prev_counter, uint64_t t3_unix_us);

/// Unpacks a v2 response t3 word: (previous counter low byte, unix microseconds).
/// `None` when the responder had no earlier transmit stamp.
std::optional<std::pair<uint8_t, uint64_t>> decode_v2_transmit_word(uint64_t word);

/// Computes clock offset and round-trip delay from the standard four timestamps.
TimeSyncSample compute_offset_delay(uint64_t t1_ms, uint64_t t2_ms, uint64_t t3_ms, uint64_t t4_ms);

/// Estimates current network time and one-way delay from a request/response exchange.
/// Returns (estimated network ms, one-way delay ms).
std::pair<uint64_t, uint64_t> compute_network_time_sample(uint64_t t1_monotonic_ms, uint64_t t2_network_ms,
                                                          uint64_t t3_network_ms, uint64_t t4_monotonic_ms);

/// Builds a time sync announce packet using the schema-configured sender metadata.
Result<Packet> build_timesync_announce(uint64_t priority, uint64_t time_ms);

/// Builds a time sync announce packet with an explicit sender identifier.
Result<Packet> build_timesync_announce_with_sender(std::string_view sender, uint64_t priority, uint64_t time_ms);

/// Queues a time sync announce message through the router telemetry path.
Result<void> send_timesync_announce(const router::Router& router, uint64_t priority, uint64_t time_ms);

/// Builds a time sync request packet.
Result<Packet> build_timesync_request(uint64_t seq, uint64_t t1_ms);

/// Queues a time sync request message through the router telemetry path.
Result<void> send_timesync_request(const router::Router& router, uint64_t seq, uint64_t t1_ms);

/// Builds a time sync response packet.
Result<Packet> build_timesync_response(uint64_t seq, uint64_t t1_ms, uint64_t t2_ms, uint64_t t3_ms);

/// Queues a time sync response message through the router telemetry path.
Result<void> send_timesync_response(const router::Router& router, uint64_t seq, uint64_t t1_ms, uint64_t t2_ms,
                                    uint64_t t3_ms);

/// Decodes a time sync announce packet into strongly typed fields.
Result<TimeSyncAnnounceFields> decode_timesync_announce(const Packet& pkt);

/// Decodes a time sync request packet into strongly typed fields.
Result<TimeSyncRequestFields> decode_timesync_request(const Packet& pkt);

/// Decodes a time sync response packet into strongly typed fields.
Result<TimeSyncResponseFields> decode_timesync_response(const Packet& pkt);

}  // namespace sedsnet::timesync
