// Port of upstream src/tests/crc_once.rs (included by src/router.rs as
// `crc_once_tests`).
//
// A frame's CRC is verified once, where it enters the router. Queued and
// retained items are only re-parsed, never re-hashed, on later polls. The
// counters are upstream's test instrumentation, ported as
// `wire_format::crc_verification_count` (src/wire_format/codec.cpp) and
// `crc32::counters::snapshot` (src/crc32.cpp).
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "routing_support.hpp"
#include "side_transport/frame.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle.hpp"
#include "wire_format.hpp"

namespace sedsnet::routing_test {
namespace {

using router::DiscoverySenderState;
using router::EndpointHandler;
using Bytes = std::vector<uint8_t>;

constexpr uint64_t POLLS = 25;

struct Node {
    std::shared_ptr<Router> node;
    RouterSideId ingress = 0;
    ManualClock time;
    std::shared_ptr<std::atomic<size_t>> egress_attempts;
    FrameLog egress_frames;
    std::shared_ptr<std::atomic<size_t>> local_hits;
};

size_t battery_frames(const Node& n) {
    const std::optional<DataType> ty = DataType::try_named("BATTERY_STATUS");
    size_t count = 0;
    for (const auto& bytes : n.egress_frames.snapshot()) {
        if (wire_format::scheduling_type(bytes) == ty) ++count;
    }
    return count;
}

DataEndpoint sd() { return *DataEndpoint::try_named("SD_CARD"); }
DataEndpoint radio() { return *DataEndpoint::try_named("RADIO"); }

/// A bridge with an ingress side, an egress side behind which `sink` owns
/// SD_CARD, and optionally a local RADIO handler.
Node bridge(bool egress_busy, bool local_handler) {
    ensure_common_test_schema();
    ManualClock time;
    time.set(1000);
    auto local_hits = std::make_shared<std::atomic<size_t>>(0);
    std::vector<EndpointHandler> handlers;
    if (local_handler) {
        handlers.push_back(EndpointHandler::new_packet_handler(radio(), [local_hits](const Packet&) -> Result<void> {
            local_hits->fetch_add(1, std::memory_order_relaxed);
            return Ok();
        }));
    }
    auto node = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("bridge-under-test"),
                                       time.boxed());
    auto egress_attempts = std::make_shared<std::atomic<size_t>>(0);
    FrameLog egress_frames;
    const RouterSideId ingress =
        node->add_side_packed("ingress", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto frames = egress_frames;
    const RouterSideId egress = node->add_side_packed(
        "egress", [egress_attempts, frames, egress_busy](std::span<const uint8_t> bytes) -> Result<void> {
            egress_attempts->fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(*frames.mu);
                frames.frames->emplace_back(bytes.begin(), bytes.end());
            }
            if (egress_busy) return Err(TelemetryError::Io("side tx busy"));
            return Ok();
        });
    node->clear_queues();
    {
        auto st = node->state.lock();
        auto& route = st->discovery_routes.get_mut()[egress];
        auto sender = std::make_unique<DiscoverySenderState>();
        sender->last_seen_ms = 1000;
        sender->advertised_address = packet::sender_address_u32("sink");
        sender->reachable = {sd()};
        sender->advertised_reachable = {sd()};
        sender->topology_boards = std::make_shared<std::vector<discovery::TopologyBoardNode>>(
            std::vector<discovery::TopologyBoardNode>{discovery::TopologyBoardNode{"sink", {sd()}, {}, {}}});
        sender->has_full_topology = true;
        sender->has_schema = true;
        route.announcers.insert_or_assign("sink", std::move(sender));
        Router::recompute_discovery_side_state(route);
    }
    return Node{node, ingress, time, egress_attempts, egress_frames, local_hits};
}

SharedSlice<uint8_t> frame(std::string_view ty_name, std::string_view sender, uint64_t timestamp) {
    const DataType ty = *DataType::try_named(ty_name);
    const size_t len = get_needed_message_size(ty);
    const DataEndpoint eps[] = {sd(), radio()};
    const Bytes payload(len, 0x5A);
    auto packet = Packet::make(ty, eps, sender, timestamp, SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
    if (packet.is_err()) std::abort();
    return wire_format::pack_packet(packet.value());
}

void poll(const Node& n, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        n.time.advance(1);
        (void)n.node->periodic(0);
    }
}

size_t verifications() { return wire_format::crc_verification_count(); }

TEST(RxCrcOnce, QueuedRelayFramesAreCrcCheckedOnceAcrossPolls) {
    constexpr size_t FRAMES = 4;
    const Node n = bridge(true, false);
    const size_t before = verifications();
    for (size_t i = 0; i < FRAMES; ++i) {
        ASSERT_TRUE(n.node->rx_packed_queue_from_side(frame("BATTERY_STATUS", "VB", 2000 + i), n.ingress).is_ok());
    }
    const size_t at_ingress = verifications() - before;
    poll(n, POLLS);
    EXPECT_GT(battery_frames(n), FRAMES) << "the busy egress keeps the frames queued and retried ("
                                         << n.egress_attempts->load() << " attempts, " << battery_frames(n)
                                         << " of them frames)";
    EXPECT_EQ(std::make_pair(at_ingress, verifications() - before), std::make_pair(FRAMES, FRAMES))
        << "(after ingress, after " << POLLS << " polls): one verification per frame";
}

TEST(RxCrcOnce, RetainedReliableFramesAreNotRehashedWhileAwaitingReceipts) {
    const Node n = bridge(false, false);
    const DataType ty = *DataType::try_named("GPS_DATA");
    const size_t calls_before = crc32::counters::snapshot().calls;
    const size_t before = verifications();
    for (uint64_t i = 0; i < 3; ++i) {
        const float data[] = {1.0f, 2.0f, static_cast<float>(i)};
        ASSERT_TRUE(n.node->log_ts<float>(ty, 2000 + i, data).is_ok());
    }
    // Let every new frame go out once.
    for (int i = 0; i < 4; ++i) {
        n.time.advance(1);
        (void)n.node->process_all_queues();
    }
    const size_t built = crc32::counters::snapshot().calls - calls_before;
    const size_t sent = n.egress_frames.len();
    EXPECT_GE(sent, 3u) << "frames were sent";
    EXPECT_FALSE(n.node->state.lock()->end_to_end_reliable_tx.empty()) << "unacknowledged frames are retained";
    // Stay inside the retransmit interval: nothing new is sent, so nothing
    // needs a CRC; the retained frames are only inspected.
    const size_t calls_mid = crc32::counters::snapshot().calls;
    for (uint64_t i = 0; i < POLLS; ++i) {
        n.time.advance(1);
        (void)n.node->process_all_queues();
    }
    EXPECT_EQ(n.egress_frames.len(), sent) << "no retransmission yet";
    EXPECT_EQ(std::make_pair(verifications() - before, crc32::counters::snapshot().calls - calls_mid),
              std::make_pair(size_t{0}, size_t{0}))
        << "(verifications, CRCs while polling): locally built frames (" << built
        << " CRCs to build and send) are never re-verified or re-hashed";
}

TEST(RxCrcOnce, DeliveredAndForwardedFrameIsCrcCheckedExactlyOnce) {
    for (bool queued : {false, true}) {
        const Node n = bridge(false, true);
        const auto bytes = frame("BATTERY_STATUS", "VB", 3000 + (queued ? 1 : 0));
        const size_t hits = n.local_hits->load();
        const size_t sent = battery_frames(n);
        const size_t before = verifications();
        if (queued) {
            ASSERT_TRUE(n.node->rx_packed_queue_from_side(bytes, n.ingress).is_ok());
        } else {
            ASSERT_TRUE(n.node->rx_packed_from_side(bytes, n.ingress).is_ok());
        }
        poll(n, POLLS);
        EXPECT_EQ(n.local_hits->load(), hits + 1) << "delivered locally";
        EXPECT_GT(battery_frames(n), sent) << "forwarded, queued=" << queued;
        EXPECT_EQ(verifications() - before, 1u) << "queued=" << queued;
    }
}

Bytes corrupt(std::span<const uint8_t> frame) {
    Bytes bad(frame.begin(), frame.end());
    const size_t mid = bad.size() / 2;
    bad[mid] ^= 0x04;
    return bad;
}

/// Nothing from a corrupted frame may be delivered, forwarded or retained.
void assert_nothing_admitted(const Node& n, const std::string& path) {
    poll(n, 5);
    EXPECT_EQ(n.local_hits->load(), 0u) << path << ": delivered";
    EXPECT_EQ(battery_frames(n), 0u) << path << ": forwarded";
    auto st = n.node->state.lock();
    EXPECT_EQ(st->received_queue.len(), 0u) << path << ": queued";
    bool isr_empty = true;
    if (n.node->isr_rx_queue) {
        auto guard = n.node->isr_rx_queue->try_lock();
        isr_empty = guard.is_ok() && guard.value()->is_empty();
    }
    EXPECT_TRUE(isr_empty) << path << ": ISR queued";
}

/// The second chunk is looked up by content rather than captured
/// (upstream's `CHUNK_TAIL` thread-local).
thread_local Bytes CHUNK_TAIL;
Bytes corrupt_chunk_tail(std::span<const uint8_t> /*first*/) { return CHUNK_TAIL; }

TEST(RxCrcOnce, CorruptedFramesAreRejectedAtEveryIngress) {
    ensure_common_test_schema();
    const auto good = frame("BATTERY_STATUS", "VB", 4000);
    const Bytes bad = corrupt(good);
    EXPECT_TRUE(wire_format::peek_frame_info(bad).is_err());
    // A FULL frame whose canonical part is damaged in transit (its CRC32
    // covers the whole frame; a sender only wraps admitted frames).
    const Bytes full = [&] {
        Bytes out = side_transport::encode_full_frame(good, 1, 0, 0).to_vec();
        out[5] ^= 0x40;
        return out;
    }();
    // A corrupted frame split across two valid chunk wrappers.
    std::vector<Bytes> chunks;
    {
        const size_t half = bad.size() / 2;
        const std::span<const uint8_t> parts[] = {std::span<const uint8_t>(bad).first(half),
                                                  std::span<const uint8_t>(bad).subspan(half)};
        for (uint16_t index = 0; index < 2; ++index) {
            chunks.push_back(test::test_chunk_frame(0x0BAD'F00D, index, 2, parts[index]));
        }
    }
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    const Bytes bundle = [&] {
        const std::span<const uint8_t> frames[] = {good, good};
        auto packed = wire_bundle::pack_bundle(frames);
        if (packed.is_err()) std::abort();
        return corrupt(packed.value());
    }();
#endif
    const Bytes wrapper = corrupt(side_transport::encode_full_frame(good, 1, 0, 0));

    using Ingress = std::function<Result<void>(const Node&, std::span<const uint8_t>)>;
    struct Path {
        std::string name;
        const Bytes* bytes;
        Ingress ingress;
    };
    std::vector<Path> paths = {
        {"rx_packed", &bad, [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed(b); }},
        {"rx_packed_queue", &bad, [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_queue(b); }},
        {"rx_packed_queue_isr", &bad,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_queue_isr(b); }},
        {"rx_packed_from_side", &bad,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_from_side(b, n.ingress); }},
        {"rx_packed_queue_from_side", &bad,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_queue_from_side(b, n.ingress); }},
        {"rx_packed_queue_from_side_isr", &bad,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_queue_from_side_isr(b, n.ingress); }},
        {"side FULL", &full,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_from_side(b, n.ingress); }},
        {"side FULL queued", &full,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_queue_from_side(b, n.ingress); }},
        {"side wrapper", &wrapper,
         [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_from_side(b, n.ingress); }},
        {"chunks", &chunks[0],
         [](const Node& n, std::span<const uint8_t> b) -> Result<void> {
             SEDS_TRY(n.node->rx_packed_from_side(b, n.ingress));
             return n.node->rx_packed_from_side(corrupt_chunk_tail(b), n.ingress);
         }},
        {"chunks queued", &chunks[0],
         [](const Node& n, std::span<const uint8_t> b) -> Result<void> {
             SEDS_TRY(n.node->rx_packed_queue_from_side(b, n.ingress));
             return n.node->rx_packed_queue_from_side(corrupt_chunk_tail(b), n.ingress);
         }},
        {"tx_packed", &bad,
         [](const Node& n, std::span<const uint8_t> b) {
             return n.node->tx_packed(SharedSlice<uint8_t>::copy_from(b));
         }},
        {"tx_packed_queue", &bad,
         [](const Node& n, std::span<const uint8_t> b) {
             return n.node->tx_packed_queue(SharedSlice<uint8_t>::copy_from(b));
         }},
    };
    // Compact bundles exist only with that feature.
#if SEDSNET_FEATURE_COMPACT_BUNDLE
    paths.push_back(
        {"bundle", &bundle, [](const Node& n, std::span<const uint8_t> b) { return n.node->rx_packed_from_side(b, n.ingress); }});
    paths.push_back({"bundle queued", &bundle, [](const Node& n, std::span<const uint8_t> b) {
                         return n.node->rx_packed_queue_from_side(b, n.ingress);
                     }});
#endif
    // The second chunk is looked up by content rather than captured.
    CHUNK_TAIL = chunks[1];
    for (const auto& [path, bytes, ingress] : paths) {
        SCOPED_TRACE(path);
        {
            const Node n = bridge(false, true);
            const Result<void> result = ingress(n, *bytes);
            EXPECT_TRUE(result.is_err()) << path << ": accepted";
            assert_nothing_admitted(n, path);
        }
        // The same path still admits the intact frame.
        const Node n = bridge(false, true);
        Bytes intact;
        if (path == "side FULL" || path == "side FULL queued" || path == "side wrapper") {
            intact = side_transport::encode_full_frame(good, 1, 0, 0).to_vec();
#if SEDSNET_FEATURE_COMPACT_BUNDLE
        } else if (path == "bundle" || path == "bundle queued") {
            const std::span<const uint8_t> frames[] = {good};
            auto packed = wire_bundle::pack_bundle(frames);
            ASSERT_TRUE(packed.is_ok());
            intact = packed.value();
#endif
        } else if (path.rfind("chunks", 0) == 0) {
            continue;
        } else {
            intact = good.to_vec();
        }
        ASSERT_TRUE(ingress(n, intact).is_ok()) << path << ": intact frame refused";
        poll(n, 5);
        EXPECT_TRUE(n.local_hits->load() == 1 && battery_frames(n) == 1) << path << ": intact frame went nowhere";
    }
    // Relay ingress goes through the same side decode.
    relay::Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    const relay::RelaySideId a = relay.add_side_packed("a", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto out = std::make_shared<std::atomic<size_t>>(0);
    const std::optional<DataType> battery = DataType::try_named("BATTERY_STATUS");
    relay.add_side_packed("b", [out, battery](std::span<const uint8_t> bytes) -> Result<void> {
        if (wire_format::scheduling_type(bytes) == battery) out->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    EXPECT_TRUE(relay.rx_packed_from_side(a, bad).is_err());
    (void)relay.process_all_queues();
    EXPECT_EQ(out->load(), 0u) << "relay forwarded a corrupted frame";
    ASSERT_TRUE(relay.rx_packed_from_side(a, good).is_ok());
    (void)relay.process_all_queues();
    EXPECT_GT(out->load(), 0u) << "relay forwards the intact frame";
}

}  // namespace
}  // namespace sedsnet::routing_test
