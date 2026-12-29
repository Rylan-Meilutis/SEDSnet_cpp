// Port of the router-free upstream tests for compact bundles
// (src/tests/compact_bundle.rs), delta batches (src/tests/batch_delta.rs)
// and lz-lite (src/wire_bundle/lz_lite.rs). The router tests of those files
// are in tests/router/sidefx_compact_bundle_test.cpp
// (a_bundle_side_hands_its_writer_canonical_frames,
// routers_deliver_every_packet_through_bundles,
// a_canonical_abort_decodes_with_no_prior_state) and
// tests/router/sidefx_batch_delta_test.cpp
// (router_receives_every_frame_of_a_batch,
// router_ingress_refuses_group_check_batches); src/tests/batch_router.rs is
// tests/router/sidefx_batch_router_test.cpp.
//
// Not ported: batch_delta_report (src/tests/batch_delta_report.rs) -- an
// `#[ignore]`d benchmark that only measures encode sizes / CPU time and
// prints (or writes) a report; it asserts nothing.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>

#include "crc32.hpp"
#include "routing_config.hpp"
#include "side_transport/frame.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle.hpp"
#if SEDSNET_FEATURE_BATCH_DELTA
#include "wire_bundle/batch.hpp"
#include "wire_bundle/lz_lite.hpp"
#endif

namespace {

using namespace sedsnet;
using sedsnet::test::Bytes;
using sedsnet::test::f32_payload;
using sedsnet::test::fix_crc;
using sedsnet::test::radio_packet;
using sedsnet::test::radio_type;
using sedsnet::test::spans;

struct NodeTableReset {
    NodeTableReset() { wire_bundle::set_node_table({}); }
    ~NodeTableReset() { wire_bundle::set_node_table({}); }
};

Bytes vec(const SharedSlice<uint8_t>& b) { return b.to_vec(); }

// ------------------------------------------------------------ compact bundles

DataType cb_imu() { return radio_type("CB_TEST_IMU", test::f32s(6), ReliableMode::None); }
DataType cb_battery() { return radio_type("CB_TEST_BATTERY", test::f32s(1), ReliableMode::Ordered); }
DataType cb_blob() { return radio_type("CB_TEST_BLOB", test::binary_element(), ReliableMode::None); }

/// A realistic mix: telemetry, reliable headers, frozen contracts with
/// targets, ACK-only frames, discovery, explicit endpoint lists, compressed
/// payloads, several sources and backwards timestamps.
std::vector<Bytes> mixed_frames() {
    std::vector<Bytes> out;
    const uint64_t ts0 = 1767225607518ull;
    for (uint64_t i = 0; i < 3; ++i)
        out.push_back(vec(wire_format::pack_packet(radio_packet(cb_imu(), "FC", ts0 + i * 20, Bytes(24, uint8_t(i))))));
    out.push_back(vec(wire_format::pack_packet_with_reliable(radio_packet(cb_battery(), "PB", ts0 + 5, {1, 2, 3, 4}),
                                                             {0, 77, 3})));
    const uint64_t targets[] = {0x1122334455667788ull, 0x99AABBCCDDEEFF00ull};
    out.push_back(vec(wire_format::pack_packet_with_wire_contract(radio_packet(cb_battery(), "PB", ts0 - 40, {9, 9, 9, 9}),
                                                                  wire_format::ReliableHeader{0, 78, 0}, std::nullopt,
                                                                  targets)
                          .value()));
    out.push_back(vec(wire_format::pack_packet_with_wire_contract(radio_packet(cb_battery(), "PB", ts0 - 39, {8, 8, 8, 8}),
                                                                  wire_format::ReliableHeader{0, 79, 0}, std::nullopt,
                                                                  targets)
                          .value()));
    out.push_back(vec(wire_format::pack_reliable_ack("GS", cb_battery(), ts0 + 1, 77)));
    // `build_discovery_announce("RF", ts0, &[RADIO])`.
    uint32_t radio = DataEndpoint::named("RADIO").as_u32();
    Bytes words = {uint8_t(radio), uint8_t(radio >> 8), uint8_t(radio >> 16), uint8_t(radio >> 24)};
    auto announce = Packet::make(DataType::DISCOVERY_ANNOUNCE, std::span<const DataEndpoint>(&DataEndpoint::DISCOVERY, 1),
                                 "RF", ts0, test::shared(words));
    out.push_back(vec(wire_format::pack_packet(announce.value())));
    // Explicit endpoint list (not the schema default) and a large compressible payload.
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
    auto multi = Packet::make(cb_blob(), eps, "RF", ts0 + 1000000, test::shared(Bytes(600, 'A')));
    out.push_back(vec(wire_format::pack_packet(multi.value())));
    out.push_back(vec(wire_format::pack_packet(radio_packet(cb_blob(), "RF", 0, {}))));
    return out;
}

TEST(CompactBundle, RoundTripRebuildsEveryCanonicalFrameByteForByte) {
    NodeTableReset reset;
    auto frames = mixed_frames();
    EXPECT_TRUE(std::any_of(frames.begin(), frames.end(), [](const Bytes& f) { return (f[0] & 0x01) != 0; }))
        << "fixture needs a compressed frame";
    EXPECT_TRUE(std::any_of(frames.begin(), frames.end(), [](const Bytes& f) { return (f[0] & 0x60) == 0x40; }))
        << "fixture needs an endpoint list";
    for (const auto& f : frames) EXPECT_TRUE(wire_bundle::frame_bundleable(f));
    // Every prefix and every single frame, so first/elided paths are both hit.
    for (size_t n = 1; n <= frames.size(); ++n) {
        auto bundle = wire_bundle::pack_bundle(spans(frames, n)).value();
        EXPECT_TRUE(wire_bundle::is_bundle(bundle));
        EXPECT_EQ(wire_bundle::unpack_bundle_frames(bundle).value(),
                  std::vector<Bytes>(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(n)));
    }
    for (const auto& f : frames) {
        std::span<const uint8_t> one[] = {f};
        auto bundle = wire_bundle::pack_bundle(one).value();
        auto back = wire_bundle::unpack_bundle_frames(bundle).value();
        EXPECT_EQ(back, std::vector<Bytes>{f});
        EXPECT_EQ(wire_format::unpack_packet(back[0]).is_ok(), wire_format::unpack_packet(f).is_ok());
    }
}

TEST(CompactBundle, BundlingShrinksATelemetryTrain) {
    NodeTableReset reset;
    const uint64_t ts0 = 1767225607518ull;
    std::vector<Bytes> frames;
    for (uint64_t i = 0; i < 4; ++i)
        frames.push_back(vec(wire_format::pack_packet(radio_packet(cb_imu(), "FC", ts0 + i * 20, Bytes(24, uint8_t(i))))));
    size_t legacy = 0;
    for (const auto& f : frames) legacy += f.size() + 4;  // + UART header each
    size_t bundled = wire_bundle::pack_bundle(spans(frames)).value().size() + 4;
    EXPECT_LT(bundled * 4, legacy * 3) << "bundle " << bundled << " vs legacy " << legacy;
    size_t one = wire_bundle::pack_bundle(spans(frames, 1)).value().size();
    size_t two = wire_bundle::pack_bundle(spans(frames, 2)).value().size();
    EXPECT_LE(two - one, 24u + 8) << "second record costs " << (two - one) << " B";
}

TEST(CompactBundle, SideWrappedSealedAndDamagedFramesStayStandalone) {
    NodeTableReset reset;
    Bytes frame = vec(wire_format::pack_packet(radio_packet(cb_imu(), "FC", 5, Bytes(24, 0))));
    Bytes damaged = frame;
    damaged[4] ^= 0x40;
    EXPECT_FALSE(wire_bundle::frame_bundleable(damaged));
    std::span<const uint8_t> one[] = {damaged};
    EXPECT_TRUE(wire_bundle::pack_bundle(one).is_err());
    auto sdt = side_transport::encode_full_frame(frame, 1, 0, 0);
    EXPECT_FALSE(wire_bundle::frame_bundleable(sdt.span()));
    Bytes sealed = frame;
    sealed[0] |= 0x10;
    sealed = fix_crc(sealed);
    EXPECT_FALSE(wire_bundle::frame_bundleable(sealed));
    EXPECT_TRUE(wire_bundle::pack_bundle({}).is_err());
}

TEST(CompactBundle, EverySingleByteCorruptionIsRejectedWhole) {
    NodeTableReset reset;
    auto frames = mixed_frames();
    auto bundle = wire_bundle::pack_bundle(spans(frames)).value();
    for (size_t i = 0; i < bundle.size(); ++i) {
        for (uint8_t bit : {0x01, 0x80}) {
            Bytes bad = bundle;
            bad[i] ^= bit;
            EXPECT_TRUE(wire_bundle::unpack_bundle_frames(bad).is_err()) << "flip at " << i << " accepted";
        }
    }
    for (size_t cut = 0; cut < bundle.size(); ++cut)
        EXPECT_TRUE(wire_bundle::unpack_bundle_frames(std::span<const uint8_t>(bundle.data(), cut)).is_err());
}

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};

/// The CRC stops random damage, so fuzz behind a valid CRC: mutations of
/// real bundles and random bodies must never crash, never return more than
/// the record bound, and anything accepted must carry valid CRCs.
TEST(CompactBundle, FuzzDecoderBehindAValidCrc) {
    NodeTableReset reset;
    auto frames = mixed_frames();
    auto good = wire_bundle::pack_bundle(spans(frames)).value();
    Bytes body(good.begin(), good.end() - 4);
    Rng rng{0x9E3779B97F4A7C15ull};
    size_t accepted = 0;
    for (uint32_t round = 0; round < 200000; ++round) {
        Bytes b;
        switch (round % 4) {
            case 0: {
                b = body;
                uint64_t times = 1 + rng.next() % 4;
                for (uint64_t t = 0; t < times; ++t) {
                    size_t i = static_cast<size_t>(rng.next()) % b.size();
                    b[i] = static_cast<uint8_t>(rng.next());
                }
                break;
            }
            case 1: {
                b = body;
                size_t i = 1 + static_cast<size_t>(rng.next()) % (b.size() - 1);
                size_t n = static_cast<size_t>(rng.next()) % 8;
                if ((rng.next() & 1) == 0) {
                    b.erase(b.begin() + static_cast<std::ptrdiff_t>(i),
                            b.begin() + static_cast<std::ptrdiff_t>(std::min(i + n, b.size())));
                } else {
                    for (size_t j = 0; j < n; ++j) b.insert(b.begin() + static_cast<std::ptrdiff_t>(i), static_cast<uint8_t>(rng.next()));
                }
                break;
            }
            default: {
                size_t len = static_cast<size_t>(rng.next()) % 96;
                b.push_back(wire_bundle::BUNDLE_MARKER);
                for (size_t j = 0; j < len; ++j) b.push_back(static_cast<uint8_t>(rng.next()));
            }
        }
        b.insert(b.end(), {0, 0, 0, 0});
        b = fix_crc(b);
        auto out = wire_bundle::unpack_bundle_frames(b);
        if (out.is_ok()) {
            accepted += 1;
            ASSERT_TRUE(!out.value().empty() && out.value().size() <= wire_bundle::MAX_BUNDLE_RECORDS);
            for (const auto& frame : out.value()) {
                EXPECT_EQ(fix_crc(frame), frame);
                (void)wire_format::unpack_packet(frame);
            }
        }
    }
    EXPECT_GT(accepted, 0u) << "fuzz never reached the record parser's accept path";
}

// ---------------------------------------------------------------- node table

/// The node table every SEDS build shares (order matters).
constexpr std::string_view NODES[] = {"GS", "RRLS", "RF", "FC", "PB", "AB", "VB", "GB", "DAQ"};

uint64_t sender_hash(std::string_view s) {
    return packet::hash_bytes_u64(0x517CC1B727220A95ull,
                                  std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

std::vector<Bytes> ack_and_battery_frames() {
    test::ensure_common_test_schema();
    const uint64_t ts0 = 1767225607518ull;
    uint64_t gs = sender_hash("GS");
    uint64_t pb = sender_hash("PB");
    std::vector<Bytes> out;
    for (uint64_t i = 0; i < 3; ++i) {
        uint64_t v = 1000 + i;
        Bytes payload;
        for (int b = 0; b < 8; ++b) payload.push_back(static_cast<uint8_t>(v >> (8 * b)));
        DataEndpoint ep = DataEndpoint::named("RADIO");
        auto ack = Packet::make(DataType::RELIABLE_ACK, std::span<const DataEndpoint>(&ep, 1), "E2EACK:GS", ts0 + i,
                                test::shared(payload));
        const uint64_t targets[] = {gs, i == 1 ? 0x55AAull : pb};
        out.push_back(vec(wire_format::pack_packet_with_wire_contract(ack.value(), std::nullopt, std::nullopt, targets).value()));
    }
    out.push_back(vec(wire_format::pack_packet(radio_packet(cb_imu(), "PB", ts0 + 9, Bytes(24, 3)))));
    return out;
}

/// With the shared table, sources and frozen targets travel as 1-byte node
/// indices, unknown ones in full, and every frame rebuilds byte for byte.
TEST(CompactBundle, NodeTableIndicesRoundTripAndShrinkAcks) {
    NodeTableReset reset;
    wire_bundle::set_node_table(NODES);
    auto frames = ack_and_battery_frames();
    auto bundle = wire_bundle::pack_bundle(spans(frames)).value();
    EXPECT_EQ(bundle[0], wire_bundle::BUNDLE_MARKER_TABLE);
    EXPECT_EQ(wire_bundle::unpack_bundle_frames(bundle).value(), frames);
    // Each indexed ACK record: no 16-byte target list, no 5-byte source.
    size_t one = wire_bundle::pack_bundle(spans(frames, 1)).value().size();
    size_t legacy = frames[0].size() + 4;
    EXPECT_LE(one + 16, legacy) << "indexed ACK bundle " << one << " B vs " << legacy << " B";
}

/// A receiver whose node table differs drops the bundle; it never guesses.
TEST(CompactBundle, ADifferentNodeTableDropsTheBundle) {
    NodeTableReset reset;
    wire_bundle::set_node_table(NODES);
    auto frames = ack_and_battery_frames();
    auto bundle = wire_bundle::pack_bundle(spans(frames)).value();
    bundle[1] ^= 0x5A;  // as packed by a node with another table
    bundle = fix_crc(bundle);
    EXPECT_TRUE(wire_bundle::unpack_bundle_frames(bundle).is_err());
    // Index bits inside a bundle that carries no table check are refused too.
    auto plain = wire_bundle::pack_bundle(spans(frames)).value();
    plain.erase(plain.begin() + 1);
    plain[0] = wire_bundle::BUNDLE_MARKER;
    plain = fix_crc(plain);
    EXPECT_TRUE(wire_bundle::unpack_bundle_frames(plain).is_err());
}

TEST(CompactBundle, RecordChecksDeliverIntactRecordsOfADamagedBundle) {
    NodeTableReset reset;
    auto frames = mixed_frames();
    auto w = wire_bundle::BundleWriter::make(SIZE_MAX, true);
    for (const auto& f : frames) ASSERT_TRUE(w.try_push(f).value());
    auto bundle = *std::move(w).finish();
    EXPECT_EQ(bundle[0], wire_bundle::BUNDLE_MARKER | wire_bundle::BUNDLE_MARKER_RECORD_CRC);
    EXPECT_EQ(wire_bundle::unpack_bundle_frames(bundle).value(), frames);
    // Damage the last record's payload: the others still arrive.
    Bytes bad = bundle;
    bad[bad.size() - 9] ^= 0x01;
    auto got = wire_bundle::unpack_bundle_frames(bad).value();
    EXPECT_EQ(got.size(), frames.size() - 1);
    for (const auto& f : got) EXPECT_NE(std::find(frames.begin(), frames.end(), f), frames.end());
}

TEST(CompactBundle, WriterBudgetRefusesWithoutChange) {
    NodeTableReset reset;
    auto frames = mixed_frames();
    auto w = wire_bundle::BundleWriter::make(80, false);
    EXPECT_TRUE(w.is_empty());
    EXPECT_FALSE(std::move(wire_bundle::BundleWriter::make(80, false)).finish());
    size_t pushed = 0;
    for (const auto& f : frames) {
        size_t before = w.len();
        auto cost = w.cost(f).value();
        if (!w.try_push(f).value()) {
            EXPECT_EQ(w.len(), before);
            break;
        }
        EXPECT_EQ(w.len(), before + cost);
        pushed += 1;
    }
    EXPECT_EQ(w.count(), pushed);
    auto bundle = *std::move(w).finish();
    EXPECT_LE(bundle.size(), 80u);
    EXPECT_EQ(wire_bundle::unpack_bundle_frames(bundle).value().size(), pushed);
}

// ------------------------------------------------------------ delta batches

#if SEDSNET_FEATURE_BATCH_DELTA
using namespace sedsnet::wire_bundle::batch;
namespace lz_lite = sedsnet::wire_bundle::lz_lite;

DataType bd_imu() { return radio_type("BD_TEST_IMU", test::f32s(6), ReliableMode::None); }
DataType bd_baro() { return radio_type("BD_TEST_BARO", test::f32s(3), ReliableMode::None); }
DataType bd_gps() { return radio_type("BD_TEST_GPS", test::f32s(3), ReliableMode::Ordered); }
DataType bd_blob() { return radio_type("BD_TEST_BLOB", test::binary_element(), ReliableMode::None); }

Bytes frame(DataType t, std::string_view src, uint64_t ts, const Bytes& payload, uint16_t origin,
            std::optional<uint32_t> rel) {
    Packet p = radio_packet(t, src, ts, payload);
    if (origin != 0) p.set_reliable_origin(wire_format::ReliableOrigin{0x1234, origin});
    if (rel) return vec(wire_format::pack_packet_with_reliable(p, {0, *rel, 0}));
    return vec(wire_format::pack_packet(p));
}

/// Interleaved streams, reliable headers, origins (stamped and not), an
/// ACK, equal and backwards timestamps, payload repeats and length changes.
std::vector<Bytes> mixed() {
    const uint64_t ts0 = 1767225607518ull;
    std::vector<Bytes> out;
    for (uint64_t i = 0; i < 6; ++i) {
        float v = static_cast<float>(i) * 0.01f;
        out.push_back(frame(bd_imu(), "FC", ts0 + i * 10, f32_payload({v, 1.0f, 9.81f, 0.0f, v, 0.5f}),
                            static_cast<uint16_t>(100 + i), std::nullopt));
        if (i % 2 == 0)
            out.push_back(frame(bd_baro(), "FC", ts0 + i * 10, f32_payload({101325.0f + v, 21.5f, 3.0f}),
                                static_cast<uint16_t>(200 + i), std::nullopt));
        if (i % 3 == 0)
            out.push_back(frame(bd_gps(), "FC", ts0 + i * 10, f32_payload({42.9f, -78.8f, 180.0f + v}),
                                static_cast<uint16_t>(300 + i), static_cast<uint32_t>(7 + i)));
    }
    // Same millisecond twice (a nonce), an older stamp, an unstamped origin.
    out.push_back(frame(bd_imu(), "FC", ts0 + 60, f32_payload({0, 0, 0, 0, 0, 0}), 0, std::nullopt));
    out.push_back(frame(bd_imu(), "FC", ts0 + 60, f32_payload({0, 0, 0, 0, 0, 0}), 0, std::nullopt));
    out.push_back(frame(bd_imu(), "FC", ts0 + 5, f32_payload({1, 1, 1, 1, 1, 1}), 999, std::nullopt));
    // Another source, a dynamic payload that changes length, an empty one.
    out.push_back(frame(bd_blob(), "VB", ts0 + 1, {'o', 'p', 'e', 'n'}, 1, std::nullopt));
    out.push_back(frame(bd_blob(), "VB", ts0 + 2, {'c', 'l', 'o', 's', 'e', 'd'}, 2, std::nullopt));
    out.push_back(frame(bd_blob(), "VB", ts0 + 3, {}, 3, std::nullopt));
    out.push_back(vec(wire_format::pack_reliable_ack("GS", bd_gps(), ts0 + 1, 77)));
    out.push_back(vec(wire_format::pack_reliable_ack("GS", bd_gps(), ts0 + 2, 78)));
    // Origin wrap.
    out.push_back(frame(bd_baro(), "PB", ts0, f32_payload({1, 2, 3}), UINT16_MAX, std::nullopt));
    out.push_back(frame(bd_baro(), "PB", ts0 + 20, f32_payload({1, 2, 3}), 1, std::nullopt));
    return out;
}

/// The batch must rebuild every frame, grouped by stream, each stream in order.
void assert_same_streams(const std::vector<Bytes>& input, const std::vector<Bytes>& output) {
    ASSERT_EQ(input.size(), output.size());
    auto a = input;
    auto b = output;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    ASSERT_EQ(a, b) << "same multiset of frames";
    auto key = [](const Bytes& f) {
        auto info = wire_format::peek_frame_info(f).value();
        return std::make_pair(info.envelope.ty.as_u32(), info.envelope.source_address);
    };
    for (const auto& f : input) {
        auto k = key(f);
        std::vector<Bytes> x, y;
        for (const auto& g : input)
            if (key(g) == k) x.push_back(g);
        for (const auto& g : output)
            if (key(g) == k) y.push_back(g);
        ASSERT_EQ(x, y) << "stream order kept";
    }
}

std::vector<BatchOptions> all_opts() {
    std::vector<BatchOptions> v;
    for (auto codec : {OuterCodec::None, OuterCodec::LzLite, OuterCodec::Zstd}) {
        for (bool gc : {false, true}) {
            BatchOptions o;
            o.codec = codec;
            o.group_crc = gc;
            v.push_back(o);
        }
    }
    return v;
}

TEST(BatchDelta, RoundTripEveryPrefixAndOption) {
    NodeTableReset reset;
    auto frames = mixed();
    for (const auto& opts : all_opts()) {
        for (size_t n = 1; n <= frames.size(); ++n) {
            auto batch = pack_batch(spans(frames, n), opts).value();
            EXPECT_TRUE(is_batch(batch));
            auto out = unpack_batch_frames(batch).value();
            assert_same_streams(std::vector<Bytes>(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(n)), out);
            for (const auto& f : out) {
                (void)wire_format::unpack_packet(f);
                (void)wire_format::packet_id_from_wire(f);
            }
        }
    }
}

TEST(BatchDelta, SameStreamItemsAreSmall) {
    NodeTableReset reset;
    const uint64_t ts0 = 1767225607518ull;
    std::vector<Bytes> frames;
    for (uint64_t i = 0; i < 16; ++i) {
        float v = 9.81f + static_cast<float>(i % 3) * 0.001f;
        frames.push_back(frame(bd_imu(), "FC", ts0 + i * 10, f32_payload({0.01f, -0.02f, v, 0.1f, 0.0f, 0.0f}),
                               static_cast<uint16_t>(50 + i), std::nullopt));
    }
    size_t canonical = 0;
    for (const auto& f : frames) canonical += f.size();
    auto batch = pack_batch(spans(frames), BatchOptions{}).value();
    auto bundle = wire_bundle::pack_bundle(spans(frames)).value();
    EXPECT_LT(batch.size(), bundle.size());
    EXPECT_LT(batch.size() * 3, canonical) << batch.size() << " vs " << canonical;
    EXPECT_EQ(unpack_batch_frames(batch).value(), frames);
}

TEST(BatchDelta, ReliableSequencesAndAcksSurvive) {
    NodeTableReset reset;
    const uint64_t ts0 = 1767225607518ull;
    std::vector<Bytes> frames;
    for (uint32_t i = 0; i < 5; ++i)
        frames.push_back(frame(bd_gps(), "FC", ts0 + uint64_t(i) * 100, f32_payload({42.9f, -78.8f, float(i)}),
                               static_cast<uint16_t>(10 + i), 40 + i));
    // A sequence gap and a repeat (retransmit) must not be "derived".
    frames.push_back(frame(bd_gps(), "FC", ts0 + 600, f32_payload({0, 0, 0}), 20, 50));
    frames.push_back(frame(bd_gps(), "FC", ts0 + 600, f32_payload({0, 0, 0}), 20, 50));
    for (const auto& opts : all_opts()) EXPECT_EQ(unpack_batch_frames(pack_batch(spans(frames), opts).value()).value(), frames);
}

TEST(BatchDelta, HopSequencesOfOneTypeStayInOrderAcrossSources) {
    NodeTableReset reset;
    const uint64_t ts0 = 1767225607518ull;
    std::vector<Bytes> frames;
    for (uint32_t i = 0; i < 6; ++i) {
        const char* src = i % 2 == 0 ? "FC" : "VB";
        float f = float(i);
        frames.push_back(frame(bd_gps(), src, ts0 + i, f32_payload({f, f, f}), static_cast<uint16_t>(1 + i), 1 + i));
        frames.push_back(frame(bd_imu(), "FC", ts0 + i, f32_payload({0, 0, 0, 0, 0, 0}), static_cast<uint16_t>(100 + i),
                               std::nullopt));
    }
    auto out = unpack_batch_frames(pack_batch(spans(frames), BatchOptions{}).value()).value();
    assert_same_streams(frames, out);
    std::vector<uint32_t> seqs;
    for (const auto& f : out) {
        auto info = wire_format::peek_frame_info(f).value();
        if (info.reliable) seqs.push_back(info.reliable->seq);
    }
    EXPECT_EQ(seqs, (std::vector<uint32_t>{1, 2, 3, 4, 5, 6}));
}

TEST(BatchDelta, BudgetAndItemLimitRefuseWithoutChange) {
    NodeTableReset reset;
    auto frames = mixed();
    BatchOptions o;
    o.max_raw_bytes = 120;
    auto w = BatchWriter::make(o);
    std::vector<Bytes> pushed;
    for (const auto& f : frames) {
        if (w.try_push(f).value()) pushed.push_back(f);
        EXPECT_LE(w.raw_len(), 120u);
    }
    EXPECT_TRUE(!pushed.empty() && pushed.size() < frames.size());
    auto batch = *w.finish();
    EXPECT_LE(batch.size(), 120u);
    assert_same_streams(pushed, unpack_batch_frames(batch).value());

    const Bytes& f = frames[0];
    auto w2 = BatchWriter::make(BatchOptions{});
    for (size_t i = 0; i < MAX_BATCH_ITEMS; ++i) ASSERT_TRUE(w2.try_push(f).value());
    EXPECT_FALSE(w2.try_push(f).value());
    EXPECT_EQ(unpack_batch_frames(*w2.finish()).value().size(), MAX_BATCH_ITEMS);
}

TEST(BatchDelta, RejectsSideFramesAndDamage) {
    NodeTableReset reset;
    auto frames = mixed();
    auto bundle = wire_bundle::pack_bundle(spans(frames, 3)).value();
    EXPECT_TRUE(BatchWriter::make(BatchOptions{}).try_push(bundle).is_err());
    Bytes bad = frames[0];
    bad[3] ^= 1;
    EXPECT_TRUE(BatchWriter::make(BatchOptions{}).try_push(bad).is_err());
    for (const auto& opts : all_opts()) {
        auto batch = pack_batch(spans(frames), opts).value();
        for (size_t i = 0; i < batch.size(); ++i) {
            Bytes b = batch;
            b[i] ^= 0x20;
            std::vector<Bytes> got;
            auto r = unpack_batch(b, [&](std::span<const uint8_t> f) -> Result<void> {
                got.emplace_back(f.begin(), f.end());
                return Ok();
            });
            if ((b[1] & BATCH_GROUP_CRC) == 0 || b[0] != BATCH_MARKER) {
                EXPECT_TRUE(r.is_err()) << "damaged batch must deliver nothing";
                EXPECT_TRUE(got.empty());
            }
            // With group checks, whatever is delivered is genuine.
            for (const auto& f : got)
                EXPECT_NE(std::find(frames.begin(), frames.end(), f), frames.end()) << "delivered a frame never sent";
        }
    }
}

TEST(BatchDelta, GroupChecksDeliverIntactGroupsOfADamagedBatch) {
    NodeTableReset reset;
    auto frames = mixed();
    BatchOptions o;
    o.group_crc = true;
    auto batch = pack_batch(spans(frames), o).value();
    // Damage the last group's bytes (before the batch CRC).
    batch[batch.size() - 6] ^= 0x01;
    size_t got = 0;
    ASSERT_TRUE(unpack_batch(batch, [&](std::span<const uint8_t> f) -> Result<void> {
                    EXPECT_NE(std::find(frames.begin(), frames.end(), Bytes(f.begin(), f.end())), frames.end());
                    got += 1;
                    return Ok();
                }).is_ok());
    EXPECT_TRUE(got > 0 && got < frames.size()) << got;
}

TEST(BatchDelta, FuzzNeverPanics) {
    NodeTableReset reset;
    auto frames = mixed();
    uint32_t seed = 0x9E3779B9u;
    auto rnd = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
    };
    for (const auto& opts : all_opts()) {
        auto batch = pack_batch(spans(frames), opts).value();
        for (int k = 0; k < 3000; ++k) {
            Bytes b = batch;
            uint32_t times = rnd() % 4 + 1;
            for (uint32_t t = 0; t < times; ++t) {
                size_t i = rnd() % b.size();
                b[i] = static_cast<uint8_t>(rnd());
            }
            if (rnd() % 5 == 0) b.resize(rnd() % b.size());
            // Fix the batch CRC half the time so the body parser is reached.
            if (rnd() % 2 == 0 && b.size() > 4) b = fix_crc(b);
            (void)unpack_batch_frames(b);
        }
    }
}

TEST(BatchDelta, HonestCapabilityBits) {
    routing_config::SideOptions opts;
    bool was = routing_config::zstd_decode_capable();
#if SEDSNET_FEATURE_STD
    EXPECT_TRUE(was) << "hosted builds can decode zstd";
#endif
    routing_config::set_zstd_decode_capable(true);
    uint32_t caps = opts.link_capabilities().flags;
    EXPECT_NE(caps & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION, 0u);
    EXPECT_NE(caps & discovery::LINK_CAPABILITY_BATCH_DELTA, 0u);
    EXPECT_NE(caps & discovery::LINK_CAPABILITY_BATCH_LZ, 0u);
#if SEDSNET_FEATURE_BATCH_ZSTD
    constexpr bool batch_zstd = true;
#else
    constexpr bool batch_zstd = false;
#endif
    EXPECT_EQ((caps & discovery::LINK_CAPABILITY_BATCH_ZSTD) != 0, batch_zstd);
    routing_config::set_zstd_decode_capable(false);
    caps = opts.link_capabilities().flags;
    routing_config::set_zstd_decode_capable(was);
    EXPECT_EQ(caps & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION, 0u);
    EXPECT_EQ(caps & discovery::LINK_CAPABILITY_BATCH_ZSTD, 0u);
    EXPECT_NE(caps & discovery::LINK_CAPABILITY_BATCH_DELTA, 0u);
    EXPECT_NE(caps & discovery::LINK_CAPABILITY_BATCH_LZ, 0u);
}

/// Large frames with one incompressible payload and a steady step.
std::vector<Bytes> large_repeats(size_t n, size_t size) {
    const uint64_t ts0 = 1767225607518ull;
    uint32_t x = 0x2545F491u;
    Bytes payload;
    for (size_t i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        payload.push_back(static_cast<uint8_t>(x));
    }
    std::vector<Bytes> out;
    for (uint64_t i = 0; i < n; ++i) out.push_back(frame(bd_blob(), "FC", ts0 + i * 10, payload, 0, std::nullopt));
    return out;
}

TEST(BatchDelta, TheWriterBoundsThePayloadABatchRebuilds) {
    NodeTableReset reset;
    auto frames = large_repeats(5, 2000);
    BatchOptions o;
    o.node_table = false;
    auto w = BatchWriter::make(o);
    size_t pushed = 0;
    for (const auto& f : frames) {
        if (!w.try_push(f).value()) break;
        pushed += 1;
    }
    EXPECT_EQ(pushed, MAX_BATCH_PAYLOAD / 2000);
    auto batch = *w.finish();
    EXPECT_LT(batch.size(), 2200u) << "repeats cost almost nothing";
    EXPECT_EQ(unpack_batch_frames(batch).value(),
              std::vector<Bytes>(frames.begin(), frames.begin() + static_cast<std::ptrdiff_t>(pushed)));
}

TEST(BatchDelta, ABatchRebuildingTooMuchPayloadIsRefused) {
    NodeTableReset reset;
    auto frames = large_repeats(MAX_BATCH_ITEMS, 2000);
    BatchOptions o;
    o.node_table = false;
    auto w = BatchWriter::make(o).unbounded();
    for (const auto& f : frames) ASSERT_TRUE(w.try_push(f).value()) << "fits the 4 KiB raw budget";
    auto bomb = *w.finish();
    EXPECT_LE(bomb.size(), MAX_BATCH_RAW);
    size_t rebuilt = 0;
    auto result = unpack_batch(bomb, [&](std::span<const uint8_t> f) -> Result<void> {
        rebuilt += f.size();
        return Ok();
    });
    EXPECT_TRUE(result.is_err()) << "refused";
    EXPECT_EQ(rebuilt, 0u) << "nothing delivered";
}

TEST(BatchDelta, AWriterRefusingReliableFramesRefusesThem) {
    NodeTableReset reset;
    const uint64_t ts = 1767225607518ull;
    Bytes reliable = frame(bd_gps(), "FC", ts, f32_payload({1, 2, 3}), 0, 7);
    Bytes plain = frame(bd_imu(), "FC", ts, f32_payload({0, 0, 0, 0, 0, 0}), 0, std::nullopt);
    BatchOptions o;
    o.refuse_reliable = true;
    auto w = BatchWriter::make(o);
    auto r = w.try_push(reliable);
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), RELIABLE_REFUSED());
    EXPECT_TRUE(w.is_empty());
    EXPECT_TRUE(w.try_push(plain).value());
    EXPECT_EQ(w.try_push(reliable).error(), RELIABLE_REFUSED());
    EXPECT_EQ(w.count(), 1u);
    auto open = BatchWriter::make(BatchOptions{});
    EXPECT_TRUE(open.try_push(reliable).value());
}

// ------------------------------------------------------------------ lz-lite

size_t lz_round(const Bytes& input) {
    Bytes c;
    lz_lite::compress(input, c);
    Bytes d;
    EXPECT_TRUE(lz_lite::decompress(c, input.size(), d));
    EXPECT_EQ(d, input);
    return c.size();
}

TEST(LzLite, RoundTrips) {
    EXPECT_EQ(lz_round({}), 0u);
    lz_round({1});
    lz_round({1, 2});
    lz_round({'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c', 'a', 'b', 'c'});
    EXPECT_LT(lz_round(Bytes(300, 7)), 10u);
    uint32_t x = 0x12345678u;
    Bytes noise;
    for (int i = 0; i < 1000; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        noise.push_back(static_cast<uint8_t>(x));
    }
    lz_round(noise);
    Bytes mixed(noise.begin(), noise.begin() + 64);
    mixed.insert(mixed.end(), noise.begin(), noise.begin() + 64);
    EXPECT_LT(lz_round(mixed), 100u);
}

TEST(LzLite, RejectsMalformedWithoutPanicking) {
    Bytes d;
    Bytes c;
    const char* text = "hello hello hello hello";
    lz_lite::compress(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text), 23), c);
    for (size_t cut = 0; cut < c.size(); ++cut) (void)lz_lite::decompress(std::span<const uint8_t>(c.data(), cut), 23, d);
    uint32_t x = 99;
    for (int k = 0; k < 2000; ++k) {
        Bytes junk;
        uint32_t len = x % 40;
        for (uint32_t j = 0; j < len; ++j) {
            x = x * 1103515245u + 12345u;
            junk.push_back(static_cast<uint8_t>(x >> 16));
        }
        (void)lz_lite::decompress(junk, x % 200, d);
    }
    // Offset past the start of the output.
    EXPECT_FALSE(lz_lite::decompress(Bytes{0x10, 'a', 5}, 5, d));
    // Trailing bytes.
    EXPECT_FALSE(lz_lite::decompress(Bytes{0x10, 'a', 0}, 1, d));
}

void uleb(uint64_t v, Bytes& out) {
    for (;;) {
        uint8_t b = static_cast<uint8_t>(v & 0x7F);
        v >>= 7;
        if (v == 0) {
            out.push_back(b);
            return;
        }
        out.push_back(b | 0x80);
    }
}

TEST(LzLite, HugeLengthsAreRefusedWithoutOverflow) {
    const uint64_t MIN_MATCH = 3;
    // One literal and a 100-byte match grow the output past the input
    // offset; then a literal length near usize::MAX, and a match length near it.
    Bytes lit = {0x1F, 'a', 0};
    uleb(100 - MIN_MATCH - 15, lit);
    Bytes mat = lit;
    lit.push_back(0xF0);
    uleb(uint64_t(SIZE_MAX) - 50 - 15, lit);
    Bytes d;
    EXPECT_FALSE(lz_lite::decompress(lit, 1000, d));
    mat.push_back(0x0F);
    mat.push_back(0);
    uleb(uint64_t(SIZE_MAX) - MIN_MATCH - 15 - 50, mat);
    EXPECT_FALSE(lz_lite::decompress(mat, 1000, d));
}
#endif

}  // namespace
