// Port of upstream src/router/hop_timeout_causal_tests.rs.
//
// Actual two-Router wire loss. Only wire delivery and the public clock are
// modeled. No forced reliable headers, routes, metadata, retry state or
// counters.
//
// Upstream records every wire frame as serde_json and writes a report (to
// `HOP_TIMEOUT_TRACE_DIR` or stderr) for diagnosis; the report carries no
// assertions besides its size bound, so here the trace keeps only what the
// bounds check (its length) and the report is a short stderr summary.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

/// `HOP_FAILURE_FIXTURE_LOCK`: both actual-wire regression modules share
/// their schema/fixture admission.
std::mutex FIXTURE;
constexpr const char* ORDERED = "HOP_TIMEOUT_CAUSAL_ORDERED";
constexpr const char* UNORDERED = "HOP_TIMEOUT_CAUSAL_UNORDERED";
constexpr size_t MAX_WIRE = 256;
constexpr size_t MAX_TRACE = 4096;

struct Loss {
    bool armed = false;
    bool once = false;
    std::optional<uint64_t> first_id;
    std::optional<uint32_t> first_seq;
    size_t dropped = 0;
};

struct Wire {
    std::deque<std::pair<bool, std::vector<uint8_t>>> pending;
    size_t trace = 0;
    Loss loss;

    Result<void> emit(bool forward, std::span<const uint8_t> bytes, uint64_t now) {
        (void)now;
        SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo frame, wire_format::peek_frame_info(bytes));
        SEDS_TRY_ASSIGN(uint64_t id, wire_format::packet_id_from_wire(bytes));
        const bool data = forward && frame.envelope.ty == DataType::named(ORDERED) && frame.reliable.has_value() &&
                          (frame.reliable->flags & wire_format::RELIABLE_FLAG_ACK_ONLY) == 0;
        const bool drop = data && loss.armed && (!loss.first_id.has_value() || loss.first_id == id) &&
                          (!loss.once || loss.dropped == 0);
        if (drop) {
            if (!loss.first_id) loss.first_id = id;
            if (!loss.first_seq) loss.first_seq = frame.reliable->seq;
            loss.dropped += 1;
        }
        if (trace >= MAX_TRACE) std::abort();  // assert!(.., "bounded trace capacity exceeded")
        trace += 1;
        if (!drop) {
            if (pending.size() >= MAX_WIRE) std::abort();  // assert!(.., "bounded wire FIFO exceeded")
            pending.emplace_back(forward, std::vector<uint8_t>(bytes.begin(), bytes.end()));
        }
        return Ok();
    }
};

/// (packet id, timestamp, type, payload).
struct DeliveredPacket {
    uint64_t id;
    uint64_t timestamp;
    uint32_t ty;
    std::vector<uint8_t> payload;
};

void schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        sedsnet::test::ensure_common_test_schema();
        const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
        for (const auto& [name, mode] :
             {std::pair{ORDERED, ReliableMode::Ordered}, std::pair{UNORDERED, ReliableMode::Unordered}}) {
            if (config::register_data_type_with_description(
                    name, "actual hop exhaustion scene",
                    MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, mode, 1)
                    .is_err())
                std::abort();
        }
    });
}

struct Scene {
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    RouterSideId a_side = 0;
    RouterSideId b_side = 0;
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::shared_ptr<std::mutex> wire_mutex;
    std::shared_ptr<Wire> wire;
    std::shared_ptr<std::pair<std::mutex, std::vector<DeliveredPacket>>> delivered;
    std::vector<std::string> errors;

    Scene() {
        schema();
        now = std::make_shared<std::atomic<uint64_t>>(10000);
        wire_mutex = std::make_shared<std::mutex>();
        wire = std::make_shared<Wire>();
        delivered = std::make_shared<std::pair<std::mutex, std::vector<DeliveredPacket>>>();
        auto sink = delivered;
        a = Router::new_with_clock(RouterConfig::make({}).with_sender("HOP_TIMEOUT_A").with_reliable_enabled(true),
                                   sedsnet::test::reliable::manual_clock(now));
        b = Router::new_with_clock(
            RouterConfig::make({EndpointHandler::new_packet_handler(
                                   DataEndpoint::named("SD_CARD"),
                                   [sink](const Packet& p) -> Result<void> {
                                       if (p.data_type() == DataType::named(ORDERED) ||
                                           p.data_type() == DataType::named(UNORDERED)) {
                                           std::lock_guard<std::mutex> g(sink->first);
                                           sink->second.push_back(DeliveredPacket{
                                               p.packet_id(), p.timestamp(), p.data_type().as_u32(),
                                               std::vector<uint8_t>(p.payload().begin(), p.payload().end())});
                                       }
                                       return Ok();
                                   })})
                .with_sender("HOP_TIMEOUT_B")
                .with_reliable_enabled(true),
            sedsnet::test::reliable::manual_clock(now));
        RouterSideOptions opts;
        opts.reliable_enabled = true;
        auto w = wire;
        auto m = wire_mutex;
        auto clock = now;
        a_side = a->add_side_packed_with_options(
            "TO_B",
            [w, m, clock](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(*m);
                return w->emit(true, bytes, clock->load(std::memory_order_relaxed));
            },
            opts);
        b_side = b->add_side_packed_with_options(
            "TO_A",
            [w, m, clock](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(*m);
                return w->emit(false, bytes, clock->load(std::memory_order_relaxed));
            },
            opts);
    }

    void pump() {
        for (int round = 0; round < 32; ++round) {
            if (auto r = a->process_all_queues_with_timeout(0); r.is_err()) errors.push_back("A:" + r.error().to_string());
            if (auto r = b->process_all_queues_with_timeout(0); r.is_err()) errors.push_back("B:" + r.error().to_string());
            size_t moved = 0;
            for (;;) {
                std::optional<std::pair<bool, std::vector<uint8_t>>> next;
                {
                    std::lock_guard<std::mutex> g(*wire_mutex);
                    if (!wire->pending.empty()) {
                        next = std::move(wire->pending.front());
                        wire->pending.pop_front();
                    }
                }
                if (!next) break;
                moved += 1;
                if (moved > MAX_WIRE) std::abort();  // assert!(.., "wire circulation exceeded phase cap")
                const auto& [forward, bytes] = *next;
                const Result<void> result =
                    forward ? b->rx_packed_from_side(bytes, b_side) : a->rx_packed_from_side(bytes, a_side);
                if (result.is_err()) {
                    errors.push_back(std::string("RX(") + (forward ? "true" : "false") + "):" + result.error().to_string());
                }
            }
            if (moved == 0) break;
        }
    }

    void tick() {
        now->fetch_add(config::runtime_reliable_retransmit_ms() + 1, std::memory_order_relaxed);
        pump();
    }

    std::pair<uint64_t, uint64_t> send(uint32_t serial, bool ordered) {
        const uint64_t stamp = now->load(std::memory_order_relaxed);
        const DataType ty = DataType::named(ordered ? ORDERED : UNORDERED);
        std::vector<uint8_t> bytes;
        for (float v : {static_cast<float>(serial), static_cast<float>(serial) + 0.5f, 0.0f}) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof bits);
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(bits >> (8 * i)));
        }
        const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
        auto made = Packet::make(ty, eps, "HOP_TIMEOUT_A", stamp, SharedSlice<uint8_t>::from_vector(std::move(bytes)));
        if (made.is_err() || serial > UINT16_MAX) std::abort();
        Packet packet = std::move(made).value().with_nonce(static_cast<uint16_t>(serial));
        const uint64_t id = packet.packet_id();
        const Result<void> result = a->tx(std::move(packet));
        std::fprintf(stderr, "ACTUAL_INTENT serial=%u id=%llu UTC=%llu result=%s\n", serial,
                     static_cast<unsigned long long>(id), static_cast<unsigned long long>(stamp),
                     result.is_ok() ? "Ok(())" : result.error().to_string().c_str());
        if (result.is_err()) std::abort();  // result.unwrap()
        pump();
        return {id, stamp};
    }

    std::vector<uint64_t> ids() const {
        std::vector<uint64_t> out;
        std::lock_guard<std::mutex> g(delivered->first);
        for (const auto& v : delivered->second) {
            if (v.ty == DataType::named(ORDERED).as_u32()) out.push_back(v.id);
        }
        return out;
    }

    bool history_has(uint64_t id) const {
        auto st = a->state.lock();
        if (st->end_to_end_reliable_tx.contains(id)) return true;
        auto it = st->reliable_tx.find({a_side, DataType::named(ORDERED).as_u32()});
        if (it == st->reliable_tx.end()) return false;
        const ReliableTxState& v = it->second;
        for (const auto& [seq, s] : v.sent) {
            // A resynchronising stream's probe reuses the first given-up
            // frame's bytes under a lower sequence; it asks the receiver
            // where it stands and is not that frame's retention.
            if (v.resync.has_value() && v.resync->probe == seq) continue;
            auto wire_id = shared_bytes::with_slice(
                s.bytes, [](std::span<const uint8_t> raw) { return wire_format::packet_id_from_wire(raw); });
            if (wire_id.is_ok() && wire_id.value().is_ok() && wire_id.value().value() == id) return true;
        }
        return false;
    }

    void report(const std::string& c) const {
        std::lock_guard<std::mutex> g(*wire_mutex);
        std::fprintf(stderr, "case=%s dropped=%zu frames=%zu delivered=%zu errors=%zu retry_interval=%llu retry_max=%u\n",
                     c.c_str(), wire->loss.dropped, wire->trace, ids().size(), errors.size(),
                     static_cast<unsigned long long>(config::runtime_reliable_retransmit_ms()),
                     config::runtime_reliable_max_retries());
    }
};

void scene(const std::string& c) {
    std::lock_guard<std::mutex> serialized(FIXTURE);
    Scene s;
    const uint32_t max = config::runtime_reliable_max_retries();
    ASSERT_LE(max, 16u) << "bounded scene requires recorded baseline config";
    std::vector<uint64_t> expected;
    if (c == "healthy") {
        for (uint32_t serial = 1; serial <= 3; ++serial) expected.push_back(s.send(serial, true).first);
        s.report(c);
        EXPECT_EQ(s.ids(), expected);
        return;
    }
    if (c == "warm_exhaustion") {
        expected.push_back(s.send(1, true).first);
        ASSERT_EQ(s.ids(), expected);
    }
    {
        std::lock_guard<std::mutex> g(*s.wire_mutex);
        s.wire->loss.armed = true;
        s.wire->loss.once = c == "recoverable";
    }
    const auto lost = s.send(10, true);
    if (c == "recoverable") {
        s.tick();
        expected.push_back(lost.first);
        expected.push_back(s.send(11, true).first);
        s.report(c);
        EXPECT_EQ(s.ids(), expected);
        return;
    }
    for (uint32_t i = 0; i < (max + 2) * (max + 2); ++i) {
        s.tick();
        if (!s.history_has(lost.first)) break;
    }
    const bool still_retained = s.history_has(lost.first);
    s.report(c + "-before-restore");
    ASSERT_FALSE(still_retained) << "premise failed: original has not naturally retired in bounded retry scene";
    {
        std::lock_guard<std::mutex> g(*s.wire_mutex);
        ASSERT_GT(s.wire->loss.dropped, 1u);
        ASSERT_EQ(s.wire->loss.first_id, std::optional<uint64_t>(lost.first));
        s.wire->loss.armed = false;
    }
    const auto b = s.send(20, true);
    const auto cc = s.send(21, true);
    const auto control = s.send(90, false);
    for (uint32_t i = 0; i < (max + 2) * (max + 2); ++i) s.tick();
    s.report(c);
    bool control_alive = false;
    {
        std::lock_guard<std::mutex> g(s.delivered->first);
        for (const auto& v : s.delivered->second) control_alive = control_alive || v.id == control.first;
    }
    EXPECT_TRUE(control_alive) << "premise failed: restored normal wire/control not alive";
    // The first owner may already have an explicit E2E error. This assertion
    // checks NEW actually accepted intents after restoration, not revival of A.
    const std::vector<uint64_t> delivered = s.ids();
    const auto has = [&](uint64_t id) { return std::find(delivered.begin(), delivered.end(), id) != delivered.end(); };
    EXPECT_TRUE(has(b.first) && has(cc.first))
        << "accepted later Ordered intents stalled after natural retry retirement and real link restoration";
}

TEST(ReliableHopTimeoutCausal, ActualOrderedHopHealthy) { scene("healthy"); }

TEST(ReliableHopTimeoutCausal, ActualOrderedHopRecoverableLoss) { scene("recoverable"); }

TEST(ReliableHopTimeoutCausal, ActualOrderedHopColdExhaustion) { scene("cold_exhaustion"); }

TEST(ReliableHopTimeoutCausal, ActualOrderedHopWarmExhaustion) { scene("warm_exhaustion"); }

}  // namespace

#endif  // SEDSNET_FEATURE_STD
