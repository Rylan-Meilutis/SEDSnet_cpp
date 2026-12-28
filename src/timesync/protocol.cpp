// Port of src/timesync/protocol.rs.
//
// TODO(router): `send_timesync_announce`, `send_timesync_request` and
// `send_timesync_response` queue through `Router::log_ts(ty, ts, &[u64])`;
// they are router-facing and are ported with the router.
#if SEDSNET_FEATURE_TIMESYNC

#include <vector>

#include "macros.hpp"
#include "message_meta.hpp"
#include "timesync.hpp"

namespace sedsnet::timesync {

namespace {

constexpr uint32_t UTC_REPORT_OFFSET_BITS = 41;
constexpr uint64_t V2_TIME_MASK = (1ULL << 56) - 1;

/// `router::encode_slice_le` for `u64` words.
SharedBytes encode_u64_words_le(std::span<const uint64_t> words) {
    std::vector<uint8_t> buf(words.size() * 8);
    for (size_t i = 0; i < words.size(); ++i) write_le<uint64_t>(words[i], buf.data() + i * 8);
    return SharedBytes::from_vector(std::move(buf));
}

Result<std::vector<uint64_t>> decode_u64_payload(const Packet& pkt, DataType expected_ty, size_t expected_words) {
    if (pkt.data_type() != expected_ty) return Err(TelemetryError::InvalidType());
    SEDS_TRY_ASSIGN(auto vals, pkt.data_as_u64());
    if (vals.size() != expected_words) {
        return Err(TelemetryError::SizeMismatch(expected_words * sizeof(uint64_t), vals.size() * sizeof(uint64_t)));
    }
    return vals;
}

}  // namespace

std::optional<uint64_t> encode_utc_report_word(int64_t offset_us, uint8_t error_code, uint16_t cookie) {
    const int64_t limit = int64_t{1} << (UTC_REPORT_OFFSET_BITS - 1);
    if (offset_us <= -limit || offset_us >= limit) return std::nullopt;
    uint64_t offset = static_cast<uint64_t>(offset_us) & ((uint64_t{1} << UTC_REPORT_OFFSET_BITS) - 1);
    return offset | (static_cast<uint64_t>(error_code & 0x7F) << UTC_REPORT_OFFSET_BITS) |
           (static_cast<uint64_t>(cookie) << 48);
}

std::pair<int64_t, uint8_t> decode_utc_report_word(uint64_t word) {
    uint64_t raw = word & ((uint64_t{1} << UTC_REPORT_OFFSET_BITS) - 1);
    constexpr uint32_t shift = 64 - UTC_REPORT_OFFSET_BITS;
    // Arithmetic right shift of a two's-complement value (defined in C++20).
    int64_t offset = static_cast<int64_t>(raw << shift) >> shift;
    return {offset, static_cast<uint8_t>((word >> UTC_REPORT_OFFSET_BITS) & 0x7F)};
}

uint64_t encode_v2_receive_word(uint64_t t2_unix_us, bool synced, uint8_t error_code) {
    return (t2_unix_us & V2_TIME_MASK) | (static_cast<uint64_t>(error_code & 0x7F) << 56) |
           (synced ? (uint64_t{1} << 63) : 0);
}

std::tuple<uint64_t, bool, uint8_t> decode_v2_receive_word(uint64_t word) {
    return {word & V2_TIME_MASK, (word >> 63) == 1, static_cast<uint8_t>((word >> 56) & 0x7F)};
}

uint64_t encode_v2_transmit_word(uint64_t prev_counter, uint64_t t3_unix_us) {
    return (t3_unix_us & V2_TIME_MASK) | ((prev_counter & 0xFF) << 56);
}

std::optional<std::pair<uint8_t, uint64_t>> decode_v2_transmit_word(uint64_t word) {
    if (word == 0) return std::nullopt;
    return std::make_pair(static_cast<uint8_t>(word >> 56), word & V2_TIME_MASK);
}

TimeSyncSample compute_offset_delay(uint64_t t1_ms, uint64_t t2_ms, uint64_t t3_ms, uint64_t t4_ms) {
    const i128 t1 = i128_from_u64(t1_ms);
    const i128 t2 = i128_from_u64(t2_ms);
    const i128 t3 = i128_from_u64(t3_ms);
    const i128 t4 = i128_from_u64(t4_ms);

    const i128 offset = i128_div_small((t2 - t1) + (t3 - t4), 2);
    const i128 delay = (t4 - t1) - (t3 - t2);
    const uint64_t delay_ms = i128_is_negative(delay) ? 0 : i128_as_u64(delay);

    return TimeSyncSample{i128_as_i64(offset), delay_ms};
}

std::pair<uint64_t, uint64_t> compute_network_time_sample(uint64_t t1_monotonic_ms, uint64_t t2_network_ms,
                                                          uint64_t t3_network_ms, uint64_t t4_monotonic_ms) {
    auto sat_sub = [](uint64_t a, uint64_t b) { return a > b ? a - b : 0; };
    const uint64_t round_trip = sat_sub(t4_monotonic_ms, t1_monotonic_ms);
    const uint64_t server_processing = sat_sub(t3_network_ms, t2_network_ms);
    const uint64_t one_way_delay = sat_sub(round_trip, server_processing) / 2;
    const uint64_t estimated_network_ms =
        t3_network_ms > UINT64_MAX - one_way_delay ? UINT64_MAX : t3_network_ms + one_way_delay;
    return {estimated_network_ms, one_way_delay};
}

Result<Packet> build_timesync_announce(uint64_t priority, uint64_t time_ms) {
    auto meta = message_meta(DataType::TIME_SYNC_ANNOUNCE);
    const uint64_t words[2] = {priority, time_ms};
    return Packet::from_u64_slice(DataType::TIME_SYNC_ANNOUNCE, words, meta.endpoints_ref(), time_ms);
}

Result<Packet> build_timesync_announce_with_sender(std::string_view sender, uint64_t priority, uint64_t time_ms) {
    const uint64_t words[2] = {priority, time_ms};
    SharedBytes payload = encode_u64_words_le(words);
    const DataEndpoint endpoints[1] = {DataEndpoint::TIME_SYNC};
    return Packet::make(DataType::TIME_SYNC_ANNOUNCE, endpoints, sender, time_ms, std::move(payload));
}

Result<Packet> build_timesync_request(uint64_t seq, uint64_t t1_ms) {
    auto meta = message_meta(DataType::TIME_SYNC_REQUEST);
    const uint64_t words[2] = {seq, t1_ms};
    return Packet::from_u64_slice(DataType::TIME_SYNC_REQUEST, words, meta.endpoints_ref(), t1_ms);
}

Result<Packet> build_timesync_response(uint64_t seq, uint64_t t1_ms, uint64_t t2_ms, uint64_t t3_ms) {
    auto meta = message_meta(DataType::TIME_SYNC_RESPONSE);
    const uint64_t words[4] = {seq, t1_ms, t2_ms, t3_ms};
    return Packet::from_u64_slice(DataType::TIME_SYNC_RESPONSE, words, meta.endpoints_ref(), t3_ms);
}

Result<TimeSyncAnnounceFields> decode_timesync_announce(const Packet& pkt) {
    SEDS_TRY_ASSIGN(auto vals, decode_u64_payload(pkt, DataType::TIME_SYNC_ANNOUNCE, TIMESYNC_ANNOUNCE_WORDS));
    return TimeSyncAnnounceFields{vals[0], vals[1]};
}

Result<TimeSyncRequestFields> decode_timesync_request(const Packet& pkt) {
    SEDS_TRY_ASSIGN(auto vals, decode_u64_payload(pkt, DataType::TIME_SYNC_REQUEST, TIMESYNC_REQUEST_WORDS));
    return TimeSyncRequestFields{vals[0], vals[1]};
}

Result<TimeSyncResponseFields> decode_timesync_response(const Packet& pkt) {
    SEDS_TRY_ASSIGN(auto vals, decode_u64_payload(pkt, DataType::TIME_SYNC_RESPONSE, TIMESYNC_RESPONSE_WORDS));
    return TimeSyncResponseFields{vals[0], vals[1], vals[2], vals[3]};
}

}  // namespace sedsnet::timesync

#endif  // SEDSNET_FEATURE_TIMESYNC
