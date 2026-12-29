// Port of upstream tests/p2p_stream_radio_overhead.rs: bytes on air for
// bulk P2P stream messages over a constrained radio path.
//
// Models a leaf node (`LEAF`) behind a two-sided bridge (`BRIDGE`) that
// forwards over a 192-byte-frame radio to a station (`STATION`):
//
//   LEAF --(packed, ipv6_like, 64 B frames)--> BRIDGE --(packed, ipv6_like, 192 B frames)--> STATION
//
// The station opens a P2P stream to the leaf; the leaf then sends N stream
// messages back to back. Every radio frame is charged a 4-byte link header
// (a typical UART framing). The test prints the table and asserts budgets
// so regressions fail.
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "router.hpp"
#include "wire_format.hpp"

namespace p2p_stream_radio_overhead {

using namespace sedsnet;
using router::P2pStreamEvent;
using router::P2pStreamEventKind;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;
using router::SideTransportProfile;

constexpr size_t LINK_HEADER = 4;
constexpr size_t RADIO_FRAME = 192;
constexpr size_t CAN_FRAME = 64;
constexpr uint16_t PORT = 4000;
constexpr uint16_t CLIENT_PORT = 49152;

struct Tally {
    size_t frames = 0;
    size_t bytes = 0;
    size_t chunk_frames = 0;
    size_t chunk_header_bytes = 0;
    /// Reassembled or single canonical frames, by type.
    std::vector<std::tuple<std::optional<DataType>, size_t, size_t>> canonical;
};

struct Link {
    size_t to;
    RouterSideId side;
    const char* radio;
};

struct FrameQueue {
    std::mutex lock;
    std::deque<std::vector<uint8_t>> frames;
};

struct Tap {
    std::mutex lock;
    std::vector<std::vector<uint8_t>> frames;
};

static RouterSideOptions side_opts(size_t max_frame) {
    // seds_router_add_side_packed_profile_with_priority(.., false,
    // SEDS_SIDE_TRANSPORT_PROFILE_IPV6_LIKE, max_frame, 0, 16)
    RouterSideOptions o{};
    o.reliable_enabled = false;
    o.link_local_enabled = false;
    o.max_side_transport_templates = 16;
    o.side_transport_profile = SideTransportProfile::Ipv6Like;
    return o.with_small_packet_transport(max_frame);
}

struct Net {
    std::shared_ptr<std::atomic<uint64_t>> clock;
    std::vector<std::shared_ptr<Router>> routers;
    std::vector<std::shared_ptr<FrameQueue>> queues;
    std::vector<Link> links;
    std::map<std::string, std::shared_ptr<Tap>> taps;

    Net() : clock(std::make_shared<std::atomic<uint64_t>>(1'000)) {
        for (const char* name : {"LEAF", "BRIDGE", "STATION"}) {
            auto tick = clock;
            routers.push_back(
                Router::new_with_clock(RouterConfig::make({}).with_sender(name),
                                       router::make_fn_clock([tick] { return tick->load(std::memory_order_relaxed); })));
        }
        // (from, to, options, radio tap)
        RouterSideOptions station{};
        station.reliable_enabled = false;
#if SEDSNET_FEATURE_COMPACT_BUNDLE
        station.compact_bundle = true;
#endif
        station = station.with_small_packet_transport(RADIO_FRAME);
        const std::tuple<size_t, size_t, RouterSideOptions, const char*> plan[4] = {
            {0, 1, side_opts(CAN_FRAME), nullptr},
            {1, 0, side_opts(CAN_FRAME), nullptr},
            {1, 2, side_opts(RADIO_FRAME), "down"},
            {2, 1, station, "up"},
        };
        std::vector<RouterSideId> sides;
        for (const auto& [from, to, opts, radio] : plan) {
            (void)to;
            auto queue = std::make_shared<FrameQueue>();
            std::shared_ptr<Tap> tap;
            if (radio != nullptr) {
                auto& slot = taps[radio];
                if (!slot) slot = std::make_shared<Tap>();
                tap = slot;
            }
            auto side = routers[from]->add_side_packed_with_priority_and_options(
                "link",
                [queue, tap](std::span<const uint8_t> bytes, uint8_t) -> Result<void> {
                    if (tap) {
                        std::lock_guard<std::mutex> g(tap->lock);
                        tap->frames.emplace_back(bytes.begin(), bytes.end());
                    }
                    std::lock_guard<std::mutex> g(queue->lock);
                    queue->frames.emplace_back(bytes.begin(), bytes.end());
                    return Ok();
                },
                opts);
            sides.push_back(side);
            queues.push_back(queue);
        }
        // A frame queued on link i arrives on the peer's side for the reverse link.
        for (size_t i = 0; i < 4; ++i) {
            const auto& [from_i, to_i, opts_i, radio_i] = plan[i];
            (void)opts_i;
            size_t reverse = 4;
            for (size_t j = 0; j < 4; ++j) {
                if (std::get<0>(plan[j]) == to_i && std::get<1>(plan[j]) == from_i) {
                    reverse = j;
                    break;
                }
            }
            EXPECT_LT(reverse, 4u);
            links.push_back(Link{to_i, sides[reverse], radio_i});
        }
    }

    /// Deliver every queued frame and run every router until quiet.
    void pump(uint64_t max_ms) const {
        size_t quiet = 0;
        for (uint64_t ms = 0; ms < max_ms; ++ms) {
            clock->fetch_add(1, std::memory_order_relaxed);
            bool delivered = false;
            for (size_t i = 0; i < links.size(); ++i) {
                const auto& link = links[i];
                for (;;) {
                    std::optional<std::vector<uint8_t>> frame;
                    {
                        std::lock_guard<std::mutex> g(queues[i]->lock);
                        if (!queues[i]->frames.empty()) {
                            frame = std::move(queues[i]->frames.front());
                            queues[i]->frames.pop_front();
                        }
                    }
                    if (!frame) break;
                    (void)link.radio;
                    ASSERT_TRUE(routers[link.to]->rx_packed_from_side(*frame, link.side).is_ok());
                    delivered = true;
                }
            }
            for (const auto& r : routers) {
                ASSERT_TRUE(r->poll_discovery().is_ok());
                ASSERT_TRUE(r->process_all_queues().is_ok());
            }
            bool pending = false;
            for (const auto& q : queues) {
                std::lock_guard<std::mutex> g(q->lock);
                pending |= !q->frames.empty();
            }
            if (!delivered && !pending) {
                quiet += 1;
                if (quiet > 20) return;
            } else {
                quiet = 0;
            }
        }
    }

    std::vector<std::vector<uint8_t>> take(const std::string& tap) const {
        const auto& t = taps.at(tap);
        std::lock_guard<std::mutex> g(t->lock);
        std::vector<std::vector<uint8_t>> out;
        out.swap(t->frames);
        return out;
    }
};

static uint64_t uleb(std::span<const uint8_t> buf, size_t& off) {
    uint64_t value = 0;
    unsigned shift = 0;
    for (;;) {
        const uint8_t byte = buf[off];
        off += 1;
        value |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) return value;
        shift += 7;
    }
}

struct Chunk {
    uint32_t transfer;
    size_t index;
    size_t total;
    size_t header;
    std::span<const uint8_t> body;
};

/// Parse one side-transport chunk (kind 0x61, CRC32 trailer):
/// (transfer, index, total, header bytes, body).
static std::optional<Chunk> parse_chunk(std::span<const uint8_t> frame) {
    if (frame.empty() || frame[0] != 0x61) return std::nullopt;
    const auto body = frame.subspan(1, frame.size() - 1 - 4);
    // Transfer id u16 LE, then one ULEB128 position naming index and total:
    // total * (total - 1) / 2 + index.
    const uint32_t transfer = static_cast<uint32_t>(body[0]) | (static_cast<uint32_t>(body[1]) << 8);
    size_t off = 2;
    const size_t position = static_cast<size_t>(uleb(body, off));
    size_t total = 1;
    while (total * (total + 1) / 2 <= position) total += 1;
    const size_t index = position - total * (total - 1) / 2;
    return Chunk{transfer, index, total, 1 + off + 4, body.subspan(off)};
}

static Tally tally(const std::vector<std::vector<uint8_t>>& frames) {
    Tally t;
    std::unordered_map<uint32_t, std::vector<std::optional<std::vector<uint8_t>>>> parts;
    for (const auto& frame : frames) {
        t.frames += 1;
        t.bytes += frame.size() + LINK_HEADER;
        if (auto chunk = parse_chunk(frame)) {
            t.chunk_frames += 1;
            t.chunk_header_bytes += chunk->header;
            auto it = parts.find(chunk->transfer);
            if (it == parts.end()) {
                it = parts.emplace(chunk->transfer, std::vector<std::optional<std::vector<uint8_t>>>(chunk->total)).first;
            }
            auto& slots = it->second;
            slots[chunk->index] = std::vector<uint8_t>(chunk->body.begin(), chunk->body.end());
            bool all = true;
            for (const auto& s : slots) all &= s.has_value();
            if (all) {
                std::vector<uint8_t> whole;
                for (const auto& s : slots) whole.insert(whole.end(), s->begin(), s->end());
                parts.erase(it);
                auto packet = wire_format::unpack_packet(whole);
                EXPECT_TRUE(packet.is_ok());
                if (packet.is_ok()) {
                    t.canonical.emplace_back(packet.value().data_type(), whole.size(), packet.value().payload().size());
                }
            }
        } else if (auto packet = wire_format::unpack_packet(frame); packet.is_ok()) {
            t.canonical.emplace_back(packet.value().data_type(), frame.size(), packet.value().payload().size());
        } else {
            t.canonical.emplace_back(std::nullopt, frame.size(), 0);
        }
    }
    return t;
}

struct Row {
    size_t body;
    size_t count;
    Tally down;
    Tally up;
};

static void run(size_t body, size_t count, Row& row) {
    Net net;
    for (const auto& r : net.routers) ASSERT_TRUE(r->announce_discovery().is_ok());
    ASSERT_NO_FATAL_FAILURE(net.pump(5'000));
    auto leaf = net.routers[0];
    auto station = net.routers[2];
    ASSERT_TRUE(station->resolve_hostname("LEAF").has_value()) << "discovery";

    auto accepted = std::make_shared<std::pair<std::mutex, std::optional<router::P2pStreamId>>>();
    ASSERT_TRUE(leaf->bind_p2p_stream_port(PORT,
                                           [accepted](P2pStreamEvent event) -> Result<void> {
                                               if (event.kind == P2pStreamEventKind::Accepted) {
                                                   std::lock_guard<std::mutex> g(accepted->first);
                                                   accepted->second = event.stream_id;
                                               }
                                               return Ok();
                                           })
                    .is_ok());
    auto received = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    ASSERT_TRUE(station
                    ->bind_p2p_stream_port(CLIENT_PORT,
                                           [received](P2pStreamEvent event) -> Result<void> {
                                               if (event.kind == P2pStreamEventKind::Data) {
                                                   std::lock_guard<std::mutex> g(received->first);
                                                   received->second.emplace_back(event.payload.begin(),
                                                                                 event.payload.end());
                                               }
                                               return Ok();
                                           })
                    .is_ok());
    ASSERT_TRUE(station->open_p2p_stream_to_hostname("LEAF", PORT, CLIENT_PORT).is_ok());
    ASSERT_NO_FATAL_FAILURE(net.pump(5'000));
    std::optional<router::P2pStreamId> stream;
    {
        std::lock_guard<std::mutex> g(accepted->first);
        stream = accepted->second;
    }
    ASSERT_TRUE(stream.has_value()) << "stream accepted";
    (void)net.take("down");
    (void)net.take("up");

    // Incompressible payloads (the application compresses its own data).
    uint64_t seed = 0x9E37'79B9'7F4A'7C15ull;
    std::vector<std::vector<uint8_t>> messages;
    for (size_t m = 0; m < count; ++m) {
        std::vector<uint8_t> message(body);
        for (auto& b : message) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            b = static_cast<uint8_t>(seed);
        }
        ASSERT_TRUE(leaf->send_p2p_stream(*stream, message).is_ok());
        messages.push_back(std::move(message));
    }
    ASSERT_NO_FATAL_FAILURE(net.pump(20'000));
    {
        std::lock_guard<std::mutex> g(received->first);
        ASSERT_EQ(received->second, messages) << "stream delivery";
    }
    row = Row{body, count, tally(net.take("down")), tally(net.take("up"))};
}

static double per(size_t n, size_t count) { return static_cast<double>(n) / static_cast<double>(count); }

static void report(const Row& row) {
    const size_t n = row.count;
    const Tally& d = row.down;
    const Tally& u = row.up;
    size_t p2p = 0;
    size_t canonical = 0;
    size_t payload = 0;
    for (const auto& [ty, len, pl] : d.canonical) {
        if (ty == std::optional<DataType>(DataType::P2P_MESSAGE)) {
            p2p += 1;
            canonical += len;
            payload += pl;
        }
    }
    ASSERT_EQ(p2p, n) << "one canonical P2P frame per message";
    const size_t envelope = canonical - payload;
    const size_t p2p_headers = payload - n * row.body;
    size_t acks = 0;
    size_t ack_bytes = 0;
    for (const auto& [ty, len, pl] : u.canonical) {
        (void)pl;
        if (ty == std::optional<DataType>(DataType::RELIABLE_ACK)) {
            acks += 1;
            ack_bytes += len + LINK_HEADER;
        }
    }
    std::printf("--- %zu x %zu B stream messages ---\n", n, row.body);
    std::printf("down: %.1f B on air / msg (%.1f frames), efficiency %.1f%%\n", per(d.bytes, n), per(d.frames, n),
                100.0 * static_cast<double>(n * row.body) / static_cast<double>(d.bytes));
    const double chunk_header = d.chunk_frames == 0 ? 0.0 : per(d.chunk_header_bytes, d.chunk_frames);
    std::printf(
        "  canonical envelope+CRC %.1f B | P2P message+stream headers %.1f B | SDT chunk headers %.1f B (%.1f/chunk) | "
        "link headers %.1f B\n",
        per(envelope, n), per(p2p_headers, n), per(d.chunk_header_bytes, n), chunk_header,
        per(d.frames * LINK_HEADER, n));
    // Largest body that fits k radio frames with this per-message overhead.
    const double fixed = per(envelope + p2p_headers, n);
    std::string fits;
    for (int k = 2; k <= 7; ++k) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%s%d:%.0f", k == 2 ? "" : " ", k,
                      k * (static_cast<double>(RADIO_FRAME) - chunk_header) - fixed);
        fits += buf;
    }
    std::printf("  largest body per k radio frames: %s\n", fits.c_str());
    std::printf("up:   %.1f B on air / msg (%.1f frames); end-to-end ACKs %zu frames, %.1f B each on air\n",
                per(u.bytes, n), per(u.frames, n), acks, acks == 0 ? 0.0 : per(ack_bytes, acks));
}

TEST(P2pStreamRadioOverhead, BulkP2pStreamBytesOnAir) {
    std::vector<Row> rows;
    for (const auto& [body, count] : {std::pair<size_t, size_t>{512, 16}, {1000, 16}, {2000, 4}}) {
        Row row{};
        ASSERT_NO_FATAL_FAILURE(run(body, count, row));
        rows.push_back(std::move(row));
    }
    for (const auto& row : rows) ASSERT_NO_FATAL_FAILURE(report(row));
    // Budgets (bytes on air per message, both directions).
    for (const auto& row : rows) {
        const size_t n = row.count;
        const double overhead = per(row.down.bytes, n) - static_cast<double>(row.body);
        // Measured: 108.7, 138.8 and 229.0 bytes (666.7/1214.8/2315.0 B on
        // air before the compact P2P and chunk formats).
        const double budget = row.body == 512 ? 112.0 : row.body == 1000 ? 142.0 : 235.0;
        EXPECT_LE(overhead, budget) << row.body << " B: " << overhead << " B of overhead per message exceeds "
                                    << budget;
        EXPECT_LE(per(row.up.bytes, n), 52.0) << row.body << " B: " << per(row.up.bytes, n) << " B up per message";
    }
}

}  // namespace p2p_stream_radio_overhead

#endif  // SEDSNET_FEATURE_STD
