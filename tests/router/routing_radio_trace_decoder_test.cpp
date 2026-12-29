// Port of upstream src/tests/radio_trace_decoder.rs: an offline diagnostic
// that reuses the actual side codec (templates and chunk assembly) to decode
// UART radio captures; it never adds an alternate production parser.
//
// Upstream builds serde_json rows and decodes capture files named by a JSON
// manifest. This port keeps the decoder (UART candidate scan, relay envelope,
// side codec, packet rows) with plain structs and decodes the self-contained
// fixture in memory. Not ported: the external-capture branch of
// decode_capture (SEDSNET_RADIO_TRACE_MANIFEST / _OUTPUT set), an offline
// diagnostic that decodes capture files named by a run-time manifest and
// writes JSON rows; its assertions check that manifest's contents, not
// library behaviour, and no capture ships with upstream.
#include "routing_support.hpp"

#include "crc32.hpp"
#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#if SEDSNET_FEATURE_TIMESYNC
#include "timesync/protocol.hpp"
#endif
#if SEDSNET_FEATURE_COMPACT_BUNDLE
#include "wire_bundle.hpp"
#endif

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

constexpr size_t MAX_TRACE_BYTES = 4 * 1024 * 1024;

struct Decoder {
    std::shared_ptr<Router> router;
    RouterSideId side;
    ManualClock now;
};

Decoder decoder() {
    Decoder d;
    d.router = Router::new_with_clock(RouterConfig{}.with_sender("TRACE_DECODER"), d.now.boxed());
    RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(192).with_point_to_point();
    options.max_side_transport_templates = 64;
    d.side = d.router->add_side_packed_with_options(
        "trace", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options);
    return d;
}

struct TimesyncAnnounceRow {
    uint64_t priority;
    uint64_t time_ms;
    friend bool operator==(const TimesyncAnnounceRow&, const TimesyncAnnounceRow&) = default;
};

/// One decoded packet (upstream's JSON packet row).
struct PacketRow {
    uint64_t at_us = 0;
    size_t uart_offset = 0;
    uint64_t packet_id = 0;
    std::string type;
    uint32_t type_id = 0;
    std::string sender;
    uint32_t source_address = 0;
    uint64_t timestamp_ms = 0;
    std::vector<uint64_t> targets;
    size_t payload_len = 0;
    std::optional<std::vector<uint8_t>> managed_value;
    std::optional<TimesyncAnnounceRow> timesync_announce;
    std::optional<uint64_t> ack_for;
    std::optional<uint64_t> ack_owner;
    std::optional<wire_format::ReliableHeader> reliable;
    std::optional<uint8_t> relay_kind;
    std::optional<uint64_t> outer_uart_frame_accepted_us;
    std::optional<size_t> bundle_record_len;
};

Result<PacketRow> packet_row(std::span<const uint8_t> bytes, uint64_t at_us, size_t offset) {
    SEDS_TRY_ASSIGN(const wire_format::TelemetryFrameInfo info, wire_format::peek_frame_info(bytes));
    SEDS_TRY_ASSIGN(const Packet packet, wire_format::unpack_packet(bytes));
    PacketRow row;
    if (Router::is_end_to_end_ack_packet(packet)) {
        SEDS_TRY_ASSIGN(row.ack_for, Router::decode_end_to_end_reliable_ack(packet.payload()));
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (packet.data_type() == DataType::TIME_SYNC_ANNOUNCE) {
        SEDS_TRY_ASSIGN(const auto announce, timesync::decode_timesync_announce(packet));
        row.timesync_announce = TimesyncAnnounceRow{announce.priority, announce.time_ms};
    }
#endif
    row.type = info.envelope.ty.debug_string();
    if (row.type == "FLIGHT_STATE" || row.type == "FLIGHT_BUZZER" || row.type == "AV_BAY_UNDERGLOW") {
        row.managed_value = to_vec(packet.payload());
    }
    row.at_us = at_us;
    row.uart_offset = offset;
    SEDS_TRY_ASSIGN(row.packet_id, wire_format::packet_id_from_wire(bytes));
    row.type_id = info.envelope.ty.as_u32();
    row.sender = std::string(info.envelope.sender.view());
    row.source_address = info.envelope.source_address;
    row.timestamp_ms = info.envelope.timestamp_ms;
    row.targets = info.envelope.target_senders.to_vec();
    row.payload_len = packet.payload().size();
    row.ack_owner = Router::end_to_end_ack_sender_hash(packet);
    row.reliable = info.reliable;
    return row;
}

uint64_t advance_codec_clock(std::atomic<uint64_t>& now, uint64_t at_us) {
    // Preserve all raw timestamps and byte order. Only the decoder's
    // millisecond maintenance clock uses a running max for explicitly bounded
    // context jitter.
    const uint64_t next = std::max(at_us / 1000, now.load());
    now.store(next);
    return next;
}

// RR v2 is an application envelope, not an SDK wire protocol. One marker
// byte in 0xE0..=0xFF (never the first byte of a SEDSnet frame): the CRC form
// `[0xE0 + kind] payload CRC32-LE(marker + payload)` for kinds 0..=16, or the
// self-checked form `[S(kind)] payload` for kinds 1..=6 whose payload (a
// SEDSnet frame) ends in the CRC32 of its own other bytes.
constexpr std::array<uint8_t, 6> RR_SELF_CHECKED{0xF3, 0xF5, 0xF6, 0xF9, 0xFA, 0xFC};

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t le64(const uint8_t* p) {
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}

bool self_verifying(std::span<const uint8_t> payload) {
    if (payload.size() < 5) return false;
    const size_t n = payload.size() - 4;
    return crc32::crc32(payload.first(n)) == le32(payload.data() + n);
}

std::optional<std::pair<uint8_t, std::span<const uint8_t>>> relay_envelope(std::span<const uint8_t> bytes) {
    if (bytes.empty()) return std::nullopt;
    const uint8_t marker = bytes[0];
    if (bytes.size() > 4080 + 5) return std::nullopt;
    for (size_t index = 0; index < RR_SELF_CHECKED.size(); ++index) {
        if (RR_SELF_CHECKED[index] == marker) {
            const auto payload = bytes.subspan(1);
            if (!self_verifying(payload)) return std::nullopt;
            return std::make_pair(static_cast<uint8_t>(index + 1), payload);
        }
    }
    if (!(marker >= 0xE0 && marker <= 0xE0 + 16) || bytes.size() < 5) return std::nullopt;
    const size_t end = bytes.size() - 4;
    if (crc32::crc32(bytes.first(end)) != le32(bytes.data() + end)) return std::nullopt;
    return std::make_pair(static_cast<uint8_t>(marker - 0xE0), bytes.subspan(1, end - 1));
}

struct FrameRow {
    uint64_t at_us = 0;
    size_t uart_offset = 0;
    size_t length = 0;
    std::string kind;
    bool opaque = false;
    std::optional<uint8_t> relay_kind;
    bool relay_crc_verified = false;
    size_t preceding_gap_bytes = 0;
    std::optional<size_t> relay_payload_len;
    std::optional<uint32_t> relay_sequence;
    std::optional<bool> relay_health_direct;
    std::optional<size_t> inner_length;
    std::optional<uint8_t> side_kind;
    std::optional<uint64_t> codec_clock_ms;
    std::optional<size_t> packet_index;
    bool codec_no_packet = false;
    std::optional<size_t> bundle_records;
    std::vector<size_t> packet_indices;
};

struct ErrorRow {
    uint64_t at_us;
    size_t uart_offset;
    std::string stage;
    std::string error;
};

struct StreamRow {
    uint32_t station = 0;
    uint32_t direction = 0;
    size_t raw_bytes = 0;
    size_t backward_timestamp_count = 0;
    bool fully_monotonic = true;
    uint64_t max_clock_backstep_us = 0;
    std::vector<FrameRow> frames;
    std::vector<PacketRow> packets;
    std::vector<ErrorRow> errors;
    size_t trailing_bytes = 0;
};

/// `decode_stream` over the capture's bytes and its status record
/// (`finished`, `capped`, `records`).
StreamRow decode_stream(const std::vector<uint8_t>& bytes, bool finished, bool capped, uint64_t records,
                        uint64_t max_clock_backstep_us) {
    StreamRow out;
    EXPECT_LE(bytes.size(), MAX_TRACE_BYTES) << "diagnostic input exceeds bound";
    EXPECT_TRUE(bytes.size() >= 32 && std::equal(bytes.begin(), bytes.begin() + 8, "SEDSRBT1"));
    EXPECT_EQ(le32(bytes.data() + 8), 1u);
    EXPECT_EQ(le32(bytes.data() + 12), 9u);
    EXPECT_EQ((bytes.size() - 32) % 9, 0u);
    EXPECT_TRUE(finished) << "trace is incomplete";
    EXPECT_FALSE(capped) << "trace is capped";
    EXPECT_EQ(records, (bytes.size() - 32) / 9);
    std::vector<uint8_t> raw;
    std::vector<uint64_t> times;
    for (size_t at = 32; at + 9 <= bytes.size(); at += 9) {
        times.push_back(le64(bytes.data() + at));
        raw.push_back(bytes[at + 8]);
    }
    std::vector<uint64_t> backwards;
    for (size_t i = 1; i < times.size(); ++i) {
        if (times[i - 1] > times[i]) backwards.push_back(times[i - 1] - times[i]);
    }
    EXPECT_LE(max_clock_backstep_us, 100u);
    for (uint64_t value : backwards) EXPECT_LE(value, max_clock_backstep_us);
    Decoder d = decoder();
    size_t offset = 0;
    size_t last_end = 0;
    // Diagnostic candidate scan: a CRC-valid following frame is recorded even
    // behind damaged/truncated framing. This is deliberately NOT proof that a
    // production UART decoder accepted it immediately or at all.
    while (offset + 4 <= raw.size()) {
        std::string kind;
        if (raw[offset] == 0xa5 && raw[offset + 1] == 0x5a) {
            kind = "data";
        } else if (raw[offset] == 0xa6 && raw[offset + 1] == 0x5b) {
            kind = "command";
        } else {
            offset += 1;
            continue;
        }
        const size_t length = static_cast<size_t>(raw[offset + 2]) | (static_cast<size_t>(raw[offset + 3]) << 8);
        if (length == 0 || length > 4096 || offset + 4 + length > raw.size()) {
            offset += 1;
            continue;
        }
        const size_t end = offset + 4 + length;
        std::span<const uint8_t> body(raw.data() + offset + 4, length);
        const auto relay = relay_envelope(body);
        if (!body.empty() && body[0] >= 0xE0 && !relay) {
            offset += 1;
            continue;
        }
        std::optional<uint8_t> relay_kind;
        if (relay) relay_kind = relay->first;
        const bool data_relay = relay_kind && (*relay_kind == 1 || *relay_kind == 2 || *relay_kind == 5);
        if (kind == "command" && !data_relay) {
            FrameRow frame;
            frame.at_us = times[end - 1];
            frame.uart_offset = offset;
            frame.length = length;
            frame.kind = kind;
            frame.opaque = true;
            frame.relay_kind = relay_kind;
            frame.relay_crc_verified = relay.has_value();
            frame.preceding_gap_bytes = offset - last_end;
            if (relay) {
                const auto [rk, data] = *relay;
                frame.relay_payload_len = data.size();
                // Actual GS Mesh::tick emits HEALTH(sessionu32,sequenceu32,directu8)
                // and READY(sessionu32,sequenceu32). Never expose settings/voice.
                if ((rk == 0 && data.size() == 9) || (rk == 7 && data.size() == 8)) {
                    frame.relay_sequence = le32(data.data() + 4);
                    if (rk == 0) frame.relay_health_direct = data[8] != 0;
                }
            }
            out.frames.push_back(frame);
            offset = end;
            last_end = end;
            continue;
        }
        if (data_relay) body = relay->second;
#if SEDSNET_FEATURE_COMPACT_BUNDLE
        if (wire_bundle::is_bundle(body)) {
            auto records_r = wire_bundle::unpack_bundle_frames(body);
            if (records_r.is_err()) {
                offset += 1;
                continue;
            }
            const auto& recs = records_r.value();
            const uint64_t at = times[end - 1];
            const uint64_t codec_ms = advance_codec_clock(*d.now.now, at);
            const size_t first = out.packets.size();
            for (const auto& record : recs) {
                // Records are canonical frames: run them through the same side
                // codec so discovery/side state matches a production receiver.
                auto decoded = d.router->decode_side_transport_frame(d.side, record);
                if (decoded.is_err()) {
                    out.errors.push_back(ErrorRow{at, offset, "bundle_record", decoded.error().to_string()});
                } else if (decoded.value()) {
                    auto row = packet_row(*decoded.value(), at, offset);
                    if (row.is_ok()) {
                        PacketRow r = std::move(row).value();
                        r.relay_kind = relay_kind;
                        r.outer_uart_frame_accepted_us = at;
                        r.bundle_record_len = record.size();
                        out.packets.push_back(std::move(r));
                    } else {
                        out.errors.push_back(ErrorRow{at, offset, "canonical", row.error().to_string()});
                    }
                }
            }
            FrameRow frame;
            frame.at_us = at;
            frame.uart_offset = offset;
            frame.length = length;
            frame.kind = kind;
            frame.relay_kind = relay_kind;
            frame.relay_crc_verified = relay.has_value();
            frame.inner_length = body.size();
            frame.bundle_records = recs.size();
            frame.packet_index = first;
            for (size_t i = first; i < out.packets.size(); ++i) frame.packet_indices.push_back(i);
            frame.preceding_gap_bytes = offset - last_end;
            frame.codec_clock_ms = codec_ms;
            out.frames.push_back(frame);
            offset = end;
            last_end = end;
            continue;
        }
#endif
        auto wrapper = side_transport::parse_side_transport_wrapper(body);
        if (wrapper.is_err()) {
            offset += 1;
            continue;
        }
        if (!wrapper.value() && wire_format::peek_frame_info(body).is_err()) {
            offset += 1;
            continue;
        }
        const uint64_t at = times[end - 1];
        const uint64_t codec_ms = advance_codec_clock(*d.now.now, at);
        FrameRow frame;
        frame.at_us = at;
        frame.uart_offset = offset;
        frame.length = length;
        frame.kind = kind;
        frame.relay_kind = relay_kind;
        frame.relay_crc_verified = relay.has_value();
        frame.inner_length = body.size();
        if (wrapper.value()) frame.side_kind = wrapper.value()->first;
        frame.preceding_gap_bytes = offset - last_end;
        frame.codec_clock_ms = codec_ms;
        auto decoded = d.router->decode_side_transport_frame(d.side, body);
        if (decoded.is_err()) {
            out.errors.push_back(ErrorRow{at, offset, "side_codec", decoded.error().to_string()});
        } else if (decoded.value()) {
            auto row = packet_row(*decoded.value(), at, offset);
            if (row.is_ok()) {
                PacketRow r = std::move(row).value();
                r.relay_kind = relay_kind;
                r.outer_uart_frame_accepted_us = at;
                frame.packet_index = out.packets.size();
                out.packets.push_back(std::move(r));
            } else {
                out.errors.push_back(ErrorRow{at, offset, "canonical", row.error().to_string()});
            }
        } else {
            frame.codec_no_packet = true;
        }
        out.frames.push_back(frame);
        offset = end;
        last_end = end;
    }
    out.station = le32(bytes.data() + 16);
    out.direction = le32(bytes.data() + 20);
    out.raw_bytes = raw.size();
    out.backward_timestamp_count = backwards.size();
    out.fully_monotonic = backwards.empty();
    out.max_clock_backstep_us = backwards.empty() ? 0 : *std::max_element(backwards.begin(), backwards.end());
    out.trailing_bytes = raw.size() - last_end;
    return out;
}

using CapturePaths = std::optional<std::pair<std::string, std::string>>;

/// `capture_paths`: `Err` (nullopt outer) unless both are absent or both are
/// nonempty.
std::optional<CapturePaths> capture_paths(const char* input, const char* output) {
    if (input == nullptr && output == nullptr) return CapturePaths{};
    if (input != nullptr && output != nullptr && *input != '\0' && *output != '\0') {
        return CapturePaths{std::make_pair(std::string(input), std::string(output))};
    }
    return std::nullopt;  // "capture manifest and output must both be explicitly provided and nonempty"
}

RouterSideOptions fixture_options() {
    return RouterSideOptions{}.with_small_packet_transport(64).with_point_to_point();
}

Packet telemetry_error_packet() {
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    return Packet::make(DataType::TELEMETRY_ERROR, std::span<const DataEndpoint>(&radio, 1), "TRACE_SOURCE", 41,
                        sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(400, 'x')))
        .value();
}

void append_uart(std::vector<uint8_t>& uart, std::span<const uint8_t> frame) {
    uart.push_back(0xa5);
    uart.push_back(0x5a);
    uart.push_back(static_cast<uint8_t>(frame.size()));
    uart.push_back(static_cast<uint8_t>(frame.size() >> 8));
    uart.insert(uart.end(), frame.begin(), frame.end());
}

void self_contained_trace_fixture() {
    ensure_common_test_schema();
    auto tx = Router::new_with_clock(RouterConfig{}, router::make_fn_clock([] { return uint64_t{0}; }));
    const RouterSideOptions options = fixture_options();
    const RouterSideId side =
        tx->add_side_packed_with_options("fixture", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options);
    const Packet packet = telemetry_error_packet();
    const auto canonical = wire_format::pack_packet(packet);
    std::vector<uint8_t> uart;
    std::vector<uint8_t> kinds;
    for (int i = 0; i < 2; ++i) {
        auto frames =
            tx->encode_side_transport_frames(side, options, shared_bytes::convert<router::SharedBytes>(canonical)).value();
        ASSERT_TRUE(tx->send_side_frames_resumable_with_service(side, std::move(frames), router::EgressService{},
                                                               [&](std::span<const uint8_t> frame) -> Result<void> {
                                                                   kinds.push_back(frame[0]);
                                                                   append_uart(uart, frame);
                                                                   return Ok();
                                                               })
                        .is_ok());
    }
#if SEDSNET_FEATURE_TIMESYNC
    const uint64_t utc_ms = 1'767'225'601'234ull;
    const Packet announce = timesync::build_timesync_announce_with_sender("CLOCK_SOURCE", 50, utc_ms).value();
    {
        auto frames = tx->encode_side_transport_frames(
                            side, options, shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(announce)))
                          .value();
        ASSERT_TRUE(tx->send_side_frames_resumable_with_service(side, std::move(frames), router::EgressService{},
                                                               [&](std::span<const uint8_t> frame) -> Result<void> {
                                                                   append_uart(uart, frame);
                                                                   return Ok();
                                                               })
                        .is_ok());
    }
#endif
    EXPECT_NE(std::find(kinds.begin(), kinds.end(), side_transport::SIDE_TRANSPORT_KIND_CHUNK), kinds.end());
    // The 400-byte compact follow-up is itself chunked at this 64-byte cap;
    // outer UART frames therefore expose CHUNK rather than COMPACT kinds.
    std::vector<uint8_t> bytes{'S', 'E', 'D', 'S', 'R', 'B', 'T', '1'};
    auto push_le = [&](uint64_t v, size_t n) {
        for (size_t i = 0; i < n; ++i) bytes.push_back(static_cast<uint8_t>(v >> (8 * i)));
    };
    for (uint32_t word : {1u, 9u, 0u, 1u}) push_le(word, 4);
    push_le((static_cast<uint64_t>(uart.size()) + 1) * 100, 8);
    const size_t records = uart.size();
    for (size_t index = 0; index < uart.size(); ++index) {
        push_le(static_cast<uint64_t>(index) * 100, 8);
        bytes.push_back(uart[index]);
    }
    const StreamRow stream = decode_stream(bytes, true, false, records, 0);
    EXPECT_TRUE(stream.errors.empty());
    const auto& packets = stream.packets;
#if SEDSNET_FEATURE_TIMESYNC
    ASSERT_EQ(packets.size(), 3u);
#else
    ASSERT_EQ(packets.size(), 2u);
#endif
    for (size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(packets[i].packet_id, packet.packet_id());
        EXPECT_EQ(packets[i].payload_len, 400u);
    }
#if SEDSNET_FEATURE_TIMESYNC
    EXPECT_EQ(packets[2].timesync_announce, (TimesyncAnnounceRow{50, utc_ms}));
    EXPECT_EQ(packets[2].packet_id, announce.packet_id());
#endif
    EXPECT_EQ(stream.trailing_bytes, 0u);
    std::printf("RADIO_TRACE_SELF_CONTAINED_FULL_CAMPAIGN_PASS\n");
}

// Upstream `#[ignore]`: offline capture diagnostic; without capture
// arguments it validates its self-contained actual-codec fixture.
TEST(RoutingRadioTraceDecoder, DISABLED_DecodeCapture) {
    const auto paths =
        capture_paths(std::getenv("SEDSNET_RADIO_TRACE_MANIFEST"), std::getenv("SEDSNET_RADIO_TRACE_OUTPUT"));
    ASSERT_TRUE(paths.has_value()) << "invalid capture arguments";
    if (paths->has_value()) GTEST_SKIP() << "Not ported: decoding external capture manifests";
    self_contained_trace_fixture();
}

TEST(RoutingRadioTraceDecoder, CaptureArgumentPairSelectsFixtureOnlyWhenBothAreAbsent) {
    ASSERT_TRUE(capture_paths(nullptr, nullptr).has_value());
    EXPECT_FALSE(capture_paths(nullptr, nullptr)->has_value());
    EXPECT_FALSE(capture_paths("manifest", nullptr).has_value());
    EXPECT_FALSE(capture_paths(nullptr, "output").has_value());
    EXPECT_FALSE(capture_paths("", "output").has_value());
    EXPECT_FALSE(capture_paths("manifest", "").has_value());
    const auto both = capture_paths("manifest", "output");
    ASSERT_TRUE(both.has_value() && both->has_value());
    EXPECT_EQ(both->value(), std::make_pair(std::string("manifest"), std::string("output")));
}

TEST(RoutingRadioTraceDecoder, ExactSideCodecReconstructsBootstrapChunksAndCompactFollowup) {
    ensure_common_test_schema();
    auto tx = Router::new_with_clock(RouterConfig{}, router::make_fn_clock([] { return uint64_t{0}; }));
    const RouterSideOptions opts = fixture_options();
    const RouterSideId a =
        tx->add_side_packed_with_options("wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    Decoder rx = decoder();
    const Packet packet = telemetry_error_packet();
    const auto raw = wire_format::pack_packet(packet);
    std::vector<uint8_t> kinds;
    for (int i = 0; i < 2; ++i) {
        auto frames = tx->encode_side_transport_frames(a, opts, shared_bytes::convert<router::SharedBytes>(raw)).value();
        std::optional<router::SharedBytes> decoded;
        ASSERT_TRUE(tx->send_side_frames_resumable_with_service(a, std::move(frames), router::EgressService{},
                                                               [&](std::span<const uint8_t> wire) -> Result<void> {
                                                                   kinds.push_back(wire[0]);
                                                                   SEDS_TRY_ASSIGN(auto value,
                                                                                   rx.router->decode_side_transport_frame(
                                                                                       rx.side, wire));
                                                                   if (value) decoded = std::move(*value);
                                                                   return Ok();
                                                               })
                        .is_ok());
        ASSERT_TRUE(decoded.has_value());
        const Packet reconstructed = wire_format::unpack_packet(*decoded).value();
        EXPECT_EQ(to_vec(reconstructed.payload()), to_vec(packet.payload()));
        EXPECT_EQ(reconstructed.packet_id(), packet.packet_id());
    }
    EXPECT_NE(std::find(kinds.begin(), kinds.end(), side_transport::SIDE_TRANSPORT_KIND_CHUNK), kinds.end());
    const PacketRow row = packet_row(raw, 123, 0).value();
    EXPECT_EQ(row.packet_id, packet.packet_id());
    EXPECT_EQ(row.payload_len, 400u);
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(RoutingRadioTraceDecoder, TimesyncMetadataUsesActualPacketBuilderAndPayloadDecoder) {
    ensure_common_test_schema();
    const uint64_t utc_ms = 1'767'225'601'234ull;
    const Packet announce = timesync::build_timesync_announce_with_sender("CLOCK_SOURCE", 50, utc_ms).value();
    const auto wire = wire_format::pack_packet(announce);
    const PacketRow row = packet_row(wire, 1'500'000, 0).value();
    EXPECT_EQ(row.timesync_announce, (TimesyncAnnounceRow{50, utc_ms}));
    EXPECT_EQ(row.timestamp_ms, utc_ms);
    EXPECT_EQ(row.packet_id, announce.packet_id());
}
#endif

TEST(RoutingRadioTraceDecoder, CodecReplayClockNeverReversesOrReordersRawCaptureTimes) {
    std::atomic<uint64_t> now{0};
    const std::array<uint64_t, 3> raw{1005, 995, 1110};
    std::vector<uint64_t> ticks;
    for (uint64_t at : raw) ticks.push_back(advance_codec_clock(now, at));
    EXPECT_EQ(ticks, (std::vector<uint64_t>{1, 1, 1}));
    EXPECT_EQ(raw, (std::array<uint64_t, 3>{1005, 995, 1110}));
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
