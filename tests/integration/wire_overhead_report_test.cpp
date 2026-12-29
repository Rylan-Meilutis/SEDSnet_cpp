// Port of upstream tests/wire_overhead_report.rs: bytes on the wire per
// packet kind and per link frame.
//
// Prints the table behind the wire-format overhead figures in the changelog
// and asserts budgets so a regression fails.
//
// Packets use generic names with schema-hashed IDs (the normal case for
// application types and endpoints), a network-time timestamp and time-base
// epoch 1 (any node that has stepped its clock once).
//
// tests/unit/wire_compat_test.cpp additionally pins the exact canonical
// frame bytes upstream produces for these packets.
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "packet.hpp"
#include "router.hpp"
#include "wire_bundle.hpp"
#include "wire_format.hpp"

namespace wire_overhead_report {

using namespace sedsnet;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;
using router::SideTransportProfile;
using wire_format::pack_packet;
using wire_format::pack_packet_with_reliable;
using wire_format::pack_reliable_ack;
using wire_format::ReliableHeader;

/// A network-time timestamp (late 2026, Unix milliseconds).
constexpr uint64_t NOW_MS = 1'795'000'000'000ull;
/// Radio budget per turn.
constexpr size_t RADIO_TURN_BYTES = 691;
constexpr size_t RADIO_FRAME = 192;

struct Schema {
    DataType vector;
    DataEndpoint sink;
    DataType command;
    DataEndpoint actuator;
};

static const Schema& schema() {
    static const Schema s = [] {
        Schema o{};
        o.sink = config::register_endpoint("OVERHEAD_TELEMETRY_SINK", false).value();
        o.actuator = config::register_endpoint("OVERHEAD_COMMAND_SINK", false).value();
        const DataEndpoint sink[] = {o.sink};
        const DataEndpoint act[] = {o.actuator};
        o.vector = config::register_data_type("OVERHEAD_VECTOR_F32X3",
                                              MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                                              sink, ReliableMode::None, 0)
                       .value();
        o.command = config::register_data_type("OVERHEAD_COMMAND_U8X2",
                                               MessageElement::Static(2, MessageDataType::UInt8, MessageClass::Data),
                                               act, ReliableMode::Ordered, 0)
                        .value();
        return o;
    }();
    return s;
}

static std::vector<uint8_t> vector_payload() {
    std::vector<uint8_t> payload;
    for (float f : {1.5f, -2.25f, 9.80665f}) {
        uint8_t b[4];
        write_le<float>(f, b);
        payload.insert(payload.end(), b, b + 4);
    }
    return payload;
}

static Packet vector_packet(uint64_t ts) {
    const auto& s = schema();
    const DataEndpoint sink[] = {s.sink};
    // A fresh (newest) timestamp needs no packet nonce, as for periodic
    // telemetry; SEDSnet 6 always carried a pseudo-random one (3 bytes).
    return Packet::make(s.vector, sink, "NODE_A", ts, SharedSlice<uint8_t>::from_vector(vector_payload()))
        .value()
        .with_nonce(0)
        .with_time_epoch(1);
}

static SharedSlice<uint8_t> words(std::initializer_list<uint64_t> values) {
    std::vector<uint8_t> out;
    for (uint64_t v : values) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    return SharedSlice<uint8_t>::from_vector(std::move(out));
}

static Packet timesync_packet(DataType ty, SharedSlice<uint8_t> payload) {
    const DataEndpoint ts[] = {DataEndpoint::TIME_SYNC};
    return Packet::make(ty, ts, "NODE_A", NOW_MS, std::move(payload)).value().with_nonce(200).with_time_epoch(1);
}

using Row = std::tuple<const char*, size_t, size_t>;

/// Canonical frame sizes (what a shared CAN bus carries; no dictionary).
static std::vector<Row> canonical_rows() {
    const auto& s = schema();
    std::vector<Row> rows;
    auto v = vector_packet(NOW_MS);
    rows.emplace_back("telemetry f32x3", pack_packet(v).size(), v.payload().size());
    const DataEndpoint act[] = {s.actuator};
    auto cmd = Packet::make(s.command, act, "NODE_B", NOW_MS, SharedSlice<uint8_t>::copy_from({1, 0}))
                   .value()
                   .with_nonce(0)
                   .with_time_epoch(1);
    const ReliableHeader rel{0, 42, 0};
    rows.emplace_back("reliable command u8x2 (hop seq 42)", pack_packet_with_reliable(cmd, rel).size(), 2);
    rows.emplace_back("reliable command u8x2 (e2e, unsequenced)", pack_packet(cmd).size(), 2);
    rows.emplace_back("hop ACK", pack_reliable_ack("NODE_A", s.command, NOW_MS, 42).size(), 0);
    auto announce = timesync_packet(DataType::TIME_SYNC_ANNOUNCE, words({0x8000'0000'0001'0203ull, NOW_MS}));
    rows.emplace_back("time sync announce", pack_packet(announce).size(), 16);
    auto request = timesync_packet(DataType::TIME_SYNC_REQUEST, words({17, 123'456}));
    rows.emplace_back("time sync request", pack_packet(request).size(), 16);
    auto response = timesync_packet(
        DataType::TIME_SYNC_RESPONSE,
        words({17, 123'456, (1ull << 63) | (NOW_MS * 1000 - 3), (5ull << 56) | (NOW_MS * 1000 - 900)}));
    rows.emplace_back("time sync response", pack_packet(response).size(), 32);
    return rows;
}

struct FrameQueue {
    std::mutex lock;
    std::deque<std::vector<uint8_t>> frames;
    std::optional<std::vector<uint8_t>> pop_front() {
        std::lock_guard<std::mutex> g(lock);
        if (frames.empty()) return std::nullopt;
        auto f = std::move(frames.front());
        frames.pop_front();
        return f;
    }
};

struct Tap {
    std::mutex lock;
    std::vector<std::vector<uint8_t>> frames;
};

struct Pair {
    std::shared_ptr<std::atomic<uint64_t>> clock;
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    std::shared_ptr<FrameQueue> a_out;
    std::shared_ptr<FrameQueue> b_out;
    std::shared_ptr<Tap> a_tap;
    RouterSideId a_side{};
    RouterSideId b_side{};

    void pump(uint64_t ms, bool discovery) const {
        for (uint64_t i = 0; i < ms; ++i) {
            clock->fetch_add(1, std::memory_order_relaxed);
            while (auto frame = a_out->pop_front()) (void)b->rx_packed_from_side(*frame, b_side);
            while (auto frame = b_out->pop_front()) (void)a->rx_packed_from_side(*frame, a_side);
            for (const auto* r : {&a, &b}) {
                if (discovery) ASSERT_TRUE((*r)->poll_discovery().is_ok());
                ASSERT_TRUE((*r)->process_all_queues().is_ok());
            }
        }
    }
};

static Pair pair(const RouterSideOptions& opts) {
    Pair p;
    p.clock = std::make_shared<std::atomic<uint64_t>>(NOW_MS);
    const DataEndpoint sink = schema().sink;
    auto mk = [&](const std::string& name) {
        auto tick = p.clock;
        std::vector<EndpointHandler> handlers;
        if (name == "NODE_B") {
            handlers.push_back(EndpointHandler::new_packet_handler(sink, [](const Packet&) -> Result<void> { return Ok(); }));
        }
        return Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(name),
                                      router::make_fn_clock([tick] { return tick->load(std::memory_order_relaxed); }));
    };
    p.a = mk("NODE_A");
    p.b = mk("NODE_B");
    p.a_out = std::make_shared<FrameQueue>();
    p.b_out = std::make_shared<FrameQueue>();
    p.a_tap = std::make_shared<Tap>();
    auto q = p.a_out;
    auto tap = p.a_tap;
    p.a_side = p.a->add_side_packed_with_priority_and_options(
        "link",
        [q, tap](std::span<const uint8_t> bytes, uint8_t) -> Result<void> {
            {
                std::lock_guard<std::mutex> g(tap->lock);
                tap->frames.emplace_back(bytes.begin(), bytes.end());
            }
            std::lock_guard<std::mutex> g(q->lock);
            q->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    auto qb = p.b_out;
    p.b_side = p.b->add_side_packed_with_priority_and_options(
        "link",
        [qb](std::span<const uint8_t> bytes, uint8_t) -> Result<void> {
            std::lock_guard<std::mutex> g(qb->lock);
            qb->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    return p;
}

/// Mean bytes per telemetry packet on a point-to-point templated link, over
/// `count` packets at 10 Hz (template refreshes included).
static std::tuple<double, size_t, size_t> templated_bytes_per_packet(size_t count) {
    const auto& s = schema();
    RouterSideOptions base{};
    base.reliable_enabled = false;
    base.max_side_transport_templates = 16;
    base.side_transport_profile = SideTransportProfile::Ipv6Like;
    const RouterSideOptions opts = base.with_small_packet_transport(RADIO_FRAME);
    auto p = pair(opts);
    for (const auto* r : {&p.a, &p.b}) EXPECT_TRUE((*r)->announce_discovery().is_ok());
    p.pump(3'000, true);
    {
        std::lock_guard<std::mutex> g(p.a_tap->lock);
        p.a_tap->frames.clear();
    }
    const auto payload = vector_payload();
    const DataEndpoint sink[] = {s.sink};
    size_t sent = 0;
    for (size_t i = 0; i < count; ++i) {
        auto pkt = Packet::make(s.vector, sink, "NODE_A", p.clock->load(std::memory_order_relaxed),
                                SharedSlice<uint8_t>::copy_from(payload));
        EXPECT_TRUE(pkt.is_ok());
        EXPECT_TRUE(p.a->tx(pkt.value()).is_ok());
        sent += 1;
        p.pump(100, false);
    }
    std::lock_guard<std::mutex> g(p.a_tap->lock);
    size_t bytes = 0;
    size_t largest = 0;
    for (const auto& f : p.a_tap->frames) {
        bytes += f.size();
        largest = std::max(largest, f.size());
    }
    return {static_cast<double>(bytes) / static_cast<double>(sent), p.a_tap->frames.size(), largest};
}

static std::vector<std::pair<size_t, size_t>> bundle_sizes() {
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t n = 1; n <= 24; ++n) {
        std::vector<SharedSlice<uint8_t>> frames;
        for (size_t i = 0; i < n; ++i) frames.push_back(pack_packet(vector_packet(NOW_MS + 20 * i)));
        std::vector<std::span<const uint8_t>> refs;
        for (const auto& f : frames) refs.push_back(f.span());
        out.emplace_back(n, wire_bundle::pack_bundle(refs).value().size());
    }
    return out;
}

/// Discovery frames on a canonical point-to-point link: (type name, count, mean bytes).
static std::vector<std::tuple<std::string, size_t, double>> discovery_rows() {
    auto p = pair(RouterSideOptions{});
    for (const auto* r : {&p.a, &p.b}) EXPECT_TRUE((*r)->announce_discovery().is_ok());
    p.pump(3'000, true);
    std::map<std::string, std::pair<size_t, size_t>> by_type;
    std::lock_guard<std::mutex> g(p.a_tap->lock);
    for (const auto& frame : p.a_tap->frames) {
        auto pkt = wire_format::unpack_packet(frame);
        const std::string name = pkt.is_ok() ? pkt.value().data_type().debug_string() : "control/other";
        auto& e = by_type[name];
        e.first += 1;
        e.second += frame.size();
    }
    std::vector<std::tuple<std::string, size_t, double>> rows;
    for (const auto& [k, nb] : by_type) {
        rows.emplace_back(k, nb.first, static_cast<double>(nb.second) / static_cast<double>(nb.first));
    }
    return rows;
}

TEST(WireOverheadReport, WireOverheadTable) {
    std::printf("--- discovery frames, first 3 s (canonical link) ---\n");
    for (const auto& [name, n, mean] : discovery_rows()) {
        std::printf("%-44s %3zu frames, mean %6.1f B\n", name.c_str(), n, mean);
    }
    std::printf("--- canonical frames (shared CAN bus) ---\n");
    for (const auto& [name, len, payload] : canonical_rows()) {
        std::printf("%-44s %4zu B  (payload %3zu, overhead %3zu)\n", name, len, payload, len - payload);
    }
    const auto [templated, frames, largest] = templated_bytes_per_packet(90);
    std::printf("--- point-to-point templated link (UART / radio frames) ---\n");
    std::printf("telemetry f32x3: %.2f B per packet (%zu frames for 90 packets, largest %zu B), overhead %.2f B\n",
                templated, frames, largest, templated - 12.0);
    std::printf("--- compact bundles ---\n");
    const auto bundles = bundle_sizes();
    for (const auto& [n, len] : bundles) {
        if (n == 1 || n == 2 || n == 4 || n == 8 || n == 16 || n == 24) {
            const double per = static_cast<double>(len) / static_cast<double>(n);
            std::printf("%2zu x telemetry f32x3: %4zu B, %.2f B per packet (%.2f overhead)\n", n, len, per, per - 12.0);
        }
    }
    const double per_record = static_cast<double>(bundles[23].second - bundles[15].second) / 8.0;
    const double single = std::floor(static_cast<double>(RADIO_TURN_BYTES) / templated);
    // One bundle per turn, filled by the budgeted writer.
    auto fill = [](bool record_crc) {
        auto writer = wire_bundle::BundleWriter::make(RADIO_TURN_BYTES, record_crc);
        uint64_t i = 0;
        for (;;) {
            auto pushed = writer.try_push(pack_packet(vector_packet(NOW_MS + 20 * i)).span());
            EXPECT_TRUE(pushed.is_ok());
            if (pushed.is_err() || !pushed.value()) break;
            i += 1;
        }
        return std::pair<size_t, size_t>(writer.count(), writer.len());
    };
    const auto [bundled, bundle_len] = fill(false);
    const auto [bundled_crc, bundle_crc_len] = fill(true);
    std::printf("--- radio turn budget %zu B / 200 ms ---\n", RADIO_TURN_BYTES);
    std::printf("templated frames: %.0f packets per turn (%.0f packets/s); marginal bundle record %.2f B\n", single,
                single * 5.0, per_record);
    std::printf(
        "one bundle per turn: %zu packets (%zu B, %.0f packets/s); per-record CRC: %zu packets (%zu B, %.0f "
        "packets/s)\n",
        bundled, bundle_len, static_cast<double>(bundled) * 5.0, bundled_crc, bundle_crc_len,
        static_cast<double>(bundled_crc) * 5.0);
    // Budgets: fail on a regression. SEDSnet 10 adds the origin field to
    // every application frame (2 bytes unstamped as packed here, 4 stamped
    // by a router; a bundle record carries it as a delta: 0 or 1 byte).
    const auto rows = canonical_rows();
    EXPECT_LE(std::get<1>(rows[0]), 39u) << "telemetry canonical frame grew: " << std::get<1>(rows[0]);
    EXPECT_LE(templated, 27.0) << "templated telemetry grew: " << templated << " B";
    EXPECT_LE(per_record, 15.5) << "bundle record grew: " << per_record << " B";
    EXPECT_GE(bundled, 42u) << "radio turn holds only " << bundled << " bundled packets";
}

}  // namespace wire_overhead_report

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE
