// Port of upstream tests/wire_overhead_report.rs.
//
// Bytes on the wire per packet kind and per link frame. Prints the table
// behind the wire-format overhead figures in the changelog and asserts
// budgets so a regression fails.
//
// Packets use generic names with schema-hashed IDs (the normal case for
// application types and endpoints), a network-time timestamp and time-base
// epoch 1 (any node that has stepped its clock once).
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_bundle.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using packet::Packet;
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
using Bytes = std::vector<uint8_t>;

template <class T>
T unwrap(Result<T> r) {
    if (r.is_err()) throw std::runtime_error("called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
    return std::move(r).value();
}
inline void unwrap(Result<void> r) {
    if (r.is_err()) throw std::runtime_error("called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
}

/// A network-time timestamp (late 2026, Unix milliseconds).
constexpr uint64_t NOW_MS = 1'795'000'000'000ULL;
/// Radio budget per turn.
constexpr size_t RADIO_TURN_BYTES = 691;
constexpr size_t RADIO_FRAME = 192;

struct Schema {
    DataType vector;
    DataEndpoint sink;
    DataType command;
    DataEndpoint actuator;
};

const Schema& schema() {
    static const Schema SCHEMA = [] {
        Schema s{};
        s.sink = unwrap(config::register_endpoint("OVERHEAD_TELEMETRY_SINK", false));
        s.actuator = unwrap(config::register_endpoint("OVERHEAD_COMMAND_SINK", false));
        const DataEndpoint sink[] = {s.sink};
        const DataEndpoint actuator[] = {s.actuator};
        s.vector = unwrap(config::register_data_type(
            "OVERHEAD_VECTOR_F32X3", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), sink,
            ReliableMode::None, 0));
        s.command = unwrap(config::register_data_type(
            "OVERHEAD_COMMAND_U8X2", MessageElement::Static(2, MessageDataType::UInt8, MessageClass::Data), actuator,
            ReliableMode::Ordered, 0));
        return s;
    }();
    return SCHEMA;
}

Bytes vector_payload() {
    Bytes payload;
    for (float v : {1.5f, -2.25f, 9.80665f}) {
        uint8_t b[4];
        write_le<float>(v, b);
        payload.insert(payload.end(), b, b + 4);
    }
    return payload;
}

Packet vector_packet(uint64_t ts) {
    const Schema& s = schema();
    const DataEndpoint sink[] = {s.sink};
    // A fresh (newest) timestamp needs no packet nonce, as for periodic
    // telemetry; SEDSnet 6 always carried a pseudo-random one (3 bytes).
    return unwrap(Packet::make(s.vector, sink, "NODE_A", ts, SharedSlice<uint8_t>::from_vector(vector_payload())))
        .with_nonce(0)
        .with_time_epoch(1);
}

SharedSlice<uint8_t> words(std::initializer_list<uint64_t> values) {
    Bytes out;
    for (uint64_t v : values) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
    return SharedSlice<uint8_t>::from_vector(std::move(out));
}

Packet timesync_packet(DataType ty, SharedSlice<uint8_t> payload) {
    const DataEndpoint ts[] = {DataEndpoint::TIME_SYNC};
    return unwrap(Packet::make(ty, ts, "NODE_A", NOW_MS, std::move(payload))).with_nonce(200).with_time_epoch(1);
}

struct Row {
    const char* name;
    size_t len;
    size_t payload;
};

/// Canonical frame sizes (what a shared CAN bus carries; no dictionary).
std::vector<Row> canonical_rows() {
    const Schema& s = schema();
    std::vector<Row> rows;
    Packet v = vector_packet(NOW_MS);
    rows.push_back({"telemetry f32x3", pack_packet(v).size(), v.payload().size()});
    const DataEndpoint actuator[] = {s.actuator};
    Packet cmd = unwrap(Packet::make(s.command, actuator, "NODE_B", NOW_MS, SharedSlice<uint8_t>::copy_from({1, 0})))
                     .with_nonce(0)
                     .with_time_epoch(1);
    ReliableHeader rel{};
    rel.flags = 0;
    rel.seq = 42;
    rel.ack = 0;
    rows.push_back({"reliable command u8x2 (hop seq 42)", pack_packet_with_reliable(cmd, rel).size(), 2});
    rows.push_back({"reliable command u8x2 (e2e, unsequenced)", pack_packet(cmd).size(), 2});
    rows.push_back({"hop ACK", pack_reliable_ack("NODE_A", s.command, NOW_MS, 42).size(), 0});
    Packet announce = timesync_packet(DataType::TIME_SYNC_ANNOUNCE, words({0x8000'0000'0001'0203ULL, NOW_MS}));
    rows.push_back({"time sync announce", pack_packet(announce).size(), 16});
    Packet request = timesync_packet(DataType::TIME_SYNC_REQUEST, words({17, 123'456}));
    rows.push_back({"time sync request", pack_packet(request).size(), 16});
    Packet response = timesync_packet(
        DataType::TIME_SYNC_RESPONSE,
        words({17, 123'456, (1ULL << 63) | (NOW_MS * 1000 - 3), (5ULL << 56) | (NOW_MS * 1000 - 900)}));
    rows.push_back({"time sync response", pack_packet(response).size(), 32});
    return rows;
}

struct Queue {
    std::mutex m;
    std::deque<Bytes> frames;
    std::optional<Bytes> pop_front() {
        std::lock_guard<std::mutex> lock(m);
        if (frames.empty()) return std::nullopt;
        Bytes f = std::move(frames.front());
        frames.pop_front();
        return f;
    }
};

struct Tap {
    std::mutex m;
    std::vector<Bytes> frames;
};

struct Pair {
    std::shared_ptr<std::atomic<uint64_t>> clock;
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    std::shared_ptr<Queue> a_out;
    std::shared_ptr<Queue> b_out;
    std::shared_ptr<Tap> a_tap;
    RouterSideId a_side = 0;
    RouterSideId b_side = 0;

    void pump(uint64_t ms, bool discovery) const {
        for (uint64_t i = 0; i < ms; ++i) {
            clock->fetch_add(1, std::memory_order_relaxed);
            while (auto frame = a_out->pop_front()) (void)b->rx_packed_from_side(*frame, b_side);
            while (auto frame = b_out->pop_front()) (void)a->rx_packed_from_side(*frame, a_side);
            for (const auto& r : {a, b}) {
                if (discovery) unwrap(r->poll_discovery());
                unwrap(r->process_all_queues());
            }
        }
    }
};

Pair pair(const RouterSideOptions& opts) {
    auto clock = std::make_shared<std::atomic<uint64_t>>(NOW_MS);
    DataEndpoint sink = schema().sink;
    auto mk = [&](const char* name) {
        auto tick = clock;
        std::vector<EndpointHandler> handlers;
        if (std::string(name) == "NODE_B") {
            handlers.push_back(EndpointHandler::new_packet_handler(sink, [](const Packet&) -> Result<void> { return Ok(); }));
        }
        return Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(name),
                                      router::make_fn_clock([tick]() -> uint64_t {
                                          return tick->load(std::memory_order_relaxed);
                                      }));
    };
    Pair p;
    p.clock = clock;
    p.a = mk("NODE_A");
    p.b = mk("NODE_B");
    p.a_out = std::make_shared<Queue>();
    p.b_out = std::make_shared<Queue>();
    p.a_tap = std::make_shared<Tap>();
    auto q = p.a_out;
    auto tap = p.a_tap;
    p.a_side = p.a->add_side_packed_with_priority_and_options(
        "link",
        [q, tap](std::span<const uint8_t> bytes, uint8_t) -> Result<void> {
            {
                std::lock_guard<std::mutex> lock(tap->m);
                tap->frames.emplace_back(bytes.begin(), bytes.end());
            }
            std::lock_guard<std::mutex> lock(q->m);
            q->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    auto qb = p.b_out;
    p.b_side = p.b->add_side_packed_with_priority_and_options(
        "link",
        [qb](std::span<const uint8_t> bytes, uint8_t) -> Result<void> {
            std::lock_guard<std::mutex> lock(qb->m);
            qb->frames.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    return p;
}

/// Mean bytes per telemetry packet on a point-to-point templated link, over
/// `count` packets at 10 Hz (template refreshes included).
std::tuple<double, size_t, size_t> templated_bytes_per_packet(size_t count) {
    const Schema& s = schema();
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.max_side_transport_templates = 16;
    opts.side_transport_profile = SideTransportProfile::Ipv6Like;
    opts = opts.with_small_packet_transport(RADIO_FRAME);
    Pair p = pair(opts);
    for (const auto& r : {p.a, p.b}) unwrap(r->announce_discovery());
    p.pump(3'000, true);
    {
        std::lock_guard<std::mutex> lock(p.a_tap->m);
        p.a_tap->frames.clear();
    }
    const Bytes payload = vector_payload();
    const DataEndpoint sink[] = {s.sink};
    size_t sent = 0;
    for (size_t i = 0; i < count; ++i) {
        Packet pkt = unwrap(Packet::make(s.vector, sink, "NODE_A", p.clock->load(std::memory_order_relaxed),
                                         SharedSlice<uint8_t>::from_vector(payload)));
        unwrap(p.a->tx(pkt));
        sent += 1;
        p.pump(100, false);
    }
    std::lock_guard<std::mutex> lock(p.a_tap->m);
    size_t bytes = 0;
    size_t largest = 0;
    for (const auto& f : p.a_tap->frames) {
        bytes += f.size();
        largest = std::max(largest, f.size());
    }
    return {static_cast<double>(bytes) / static_cast<double>(sent), p.a_tap->frames.size(), largest};
}

std::vector<std::pair<size_t, size_t>> bundle_sizes() {
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t n = 1; n <= 24; ++n) {
        std::vector<Bytes> frames;
        for (size_t i = 0; i < n; ++i) frames.push_back(pack_packet(vector_packet(NOW_MS + 20 * i)).to_vec());
        std::vector<std::span<const uint8_t>> refs(frames.begin(), frames.end());
        out.emplace_back(n, unwrap(wire_bundle::pack_bundle(refs)).size());
    }
    return out;
}

struct DiscoveryRow {
    std::string name;
    size_t count;
    double mean;
};

/// Discovery frames on a canonical point-to-point link: (type name, count, mean bytes).
std::vector<DiscoveryRow> discovery_rows() {
    Pair p = pair(RouterSideOptions());
    for (const auto& r : {p.a, p.b}) unwrap(r->announce_discovery());
    p.pump(3'000, true);
    std::map<std::string, std::pair<size_t, size_t>> by_type;
    std::lock_guard<std::mutex> lock(p.a_tap->m);
    for (const auto& frame : p.a_tap->frames) {
        auto pkt = wire_format::unpack_packet(frame);
        std::string name = pkt.is_ok() ? "DataType(" + std::to_string(pkt.value().data_type().as_u32()) + ")"
                                       : std::string("control/other");
        auto& e = by_type[name];
        e.first += 1;
        e.second += frame.size();
    }
    std::vector<DiscoveryRow> rows;
    for (const auto& [k, nb] : by_type) {
        rows.push_back({k, nb.first, static_cast<double>(nb.second) / static_cast<double>(nb.first)});
    }
    return rows;
}

TEST(WireOverheadReport, WireOverheadTable) {
    std::printf("--- discovery frames, first 3 s (canonical link) ---\n");
    for (const auto& row : discovery_rows()) {
        std::printf("%-44s %3zu frames, mean %6.1f B\n", row.name.c_str(), row.count, row.mean);
    }
    std::printf("--- canonical frames (shared CAN bus) ---\n");
    for (const auto& row : canonical_rows()) {
        std::printf("%-44s %4zu B  (payload %3zu, overhead %3zu)\n", row.name, row.len, row.payload,
                    row.len - row.payload);
    }
    auto [templated, frames, largest] = templated_bytes_per_packet(90);
    std::printf("--- point-to-point templated link (UART / radio frames) ---\n");
    std::printf(
        "telemetry f32x3: %.2f B per packet (%zu frames for 90 packets, largest %zu B), overhead %.2f B\n",
        templated, frames, largest, templated - 12.0);
    std::printf("--- compact bundles ---\n");
    auto bundles = bundle_sizes();
    for (const auto& [n, len] : bundles) {
        if (n == 1 || n == 2 || n == 4 || n == 8 || n == 16 || n == 24) {
            double per = static_cast<double>(len) / static_cast<double>(n);
            std::printf("%2zu x telemetry f32x3: %4zu B, %.2f B per packet (%.2f overhead)\n", n, len, per,
                        per - 12.0);
        }
    }
    double per_record = static_cast<double>(bundles[23].second - bundles[15].second) / 8.0;
    double single = std::floor(static_cast<double>(RADIO_TURN_BYTES) / templated);
    // One bundle per turn, filled by the budgeted writer.
    auto fill = [](bool record_crc) {
        auto writer = wire_bundle::BundleWriter::make(RADIO_TURN_BYTES, record_crc);
        uint64_t i = 0;
        while (unwrap(writer.try_push(pack_packet(vector_packet(NOW_MS + 20 * i))))) i += 1;
        return std::make_pair(writer.count(), writer.len());
    };
    auto [bundled, bundle_len] = fill(false);
    auto [bundled_crc, bundle_crc_len] = fill(true);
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
    auto rows = canonical_rows();
    EXPECT_LE(rows[0].len, 39u) << "telemetry canonical frame grew: " << rows[0].len;
    EXPECT_LE(templated, 27.0) << "templated telemetry grew: " << templated << " B";
    EXPECT_LE(per_record, 15.5) << "bundle record grew: " << per_record << " B";
    EXPECT_GE(bundled, 42u) << "radio turn holds only " << bundled << " bundled packets";
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE
