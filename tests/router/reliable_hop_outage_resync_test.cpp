// Port of upstream src/tests/hop_outage_resync.rs: an Ordered hop stream
// across an outage longer than its retry window.
//
// Two routers joined by one hop-reliable link. The link goes down for longer
// than the hop retry window, so the sender gives up on the frames in flight
// ("ordered hop delivery exhausted retries", reported once). Once the link is
// back, the stream finds where the receiver stands and resumes: in order,
// without duplicates, and without an error per frame.
//
// Time is a manual clock; the wire is a FIFO. "Replies" outages lose only the
// receiver's ACKs; "Held" outages keep those ACKs and deliver them late.
#include <gtest/gtest.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

constexpr const char* TYPE = "HOP_OUTAGE_RESYNC_ORDERED";
constexpr const char* ENDPOINT = "HOP_OUTAGE_RESYNC_EP";

DataType ordered_type() {
    test::ensure_common_test_schema();
    std::optional<DataEndpoint> endpoint = DataEndpoint::try_named(ENDPOINT);
    if (!endpoint) endpoint = config::register_endpoint(ENDPOINT, false).value();
    if (auto ty = DataType::try_named(TYPE)) return *ty;
    const DataEndpoint eps[1] = {*endpoint};
    return config::register_data_type_with_description(
               TYPE, "hop outage resync", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), eps,
               ReliableMode::Ordered, 50)
        .value();
}

/// Which directions of the link are down.
enum class Down {
    Up,
    /// Everything is lost both ways.
    Both,
    /// Only the receiver's replies are lost: frames still arrive.
    Replies,
    /// The receiver's replies are held and delivered when the link returns.
    Held,
};

struct Wire {
    std::mutex mu;
    /// (toward the receiver B, bytes)
    std::deque<std::pair<bool, std::vector<uint8_t>>> pending;
    /// Replies held through a `Held` outage.
    std::deque<std::vector<uint8_t>> held;
    Down down = Down::Up;
};

std::vector<uint8_t> le_u32(uint32_t v) {
    return {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
            static_cast<uint8_t>(v >> 24)};
}

struct Scene {
    std::shared_ptr<Router> a;
    std::shared_ptr<Router> b;
    RouterSideId a_side = 0;
    RouterSideId b_side = 0;
    std::shared_ptr<std::atomic<uint64_t>> now = std::make_shared<std::atomic<uint64_t>>(10'000);
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    std::shared_ptr<std::pair<std::mutex, std::vector<uint32_t>>> delivered =
        std::make_shared<std::pair<std::mutex, std::vector<uint32_t>>>();
    std::vector<std::string> errors;
    DataType ty;

    Scene() {
        ty = ordered_type();
        a = Router::new_with_clock(RouterConfig::make({}).with_sender("HOP_OUTAGE_A").with_reliable_enabled(true),
                                   manual_clock(now));
        auto sink = delivered;
        DataType t = ty;
        std::vector<EndpointHandler> handlers;
        handlers.push_back(EndpointHandler::new_packet_handler(
            DataEndpoint::named(ENDPOINT), [sink, t](const Packet& p) -> Result<void> {
                if (p.data_type() == t) {
                    SEDS_TRY_ASSIGN(std::vector<uint32_t> values, p.data_as_u32());
                    std::lock_guard<std::mutex> g(sink->first);
                    sink->second.push_back(values[0]);
                }
                return Ok();
            }));
        b = Router::new_with_clock(
            RouterConfig::make(std::move(handlers)).with_sender("HOP_OUTAGE_B").with_reliable_enabled(true),
            manual_clock(now));
        RouterSideOptions opts;
        opts.reliable_enabled = true;
        auto w = wire;
        a_side = a->add_side_packed_with_options(
            "TO_B",
            [w](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(w->mu);
                if (w->down != Down::Both) w->pending.emplace_back(true, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                return Ok();
            },
            opts);
        b_side = b->add_side_packed_with_options(
            "TO_A",
            [w](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(w->mu);
                switch (w->down) {
                    case Down::Up:
                        w->pending.emplace_back(false, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                        break;
                    case Down::Held:
                        w->held.emplace_back(bytes.begin(), bytes.end());
                        break;
                    case Down::Both:
                    case Down::Replies:
                        break;
                }
                return Ok();
            },
            opts);
    }

    void set_down(Down down) {
        std::lock_guard<std::mutex> g(wire->mu);
        wire->down = down;
        if (down == Down::Up) {
            while (!wire->held.empty()) {
                wire->pending.emplace_back(false, std::move(wire->held.front()));
                wire->held.pop_front();
            }
        }
    }

    void pump() {
        for (int i = 0; i < 64; ++i) {
            if (auto r = a->process_all_queues_with_timeout(0); r.is_err()) errors.push_back("A:" + r.error().to_string());
            if (auto r = b->process_all_queues_with_timeout(0); r.is_err()) errors.push_back("B:" + r.error().to_string());
            std::deque<std::pair<bool, std::vector<uint8_t>>> frames;
            {
                std::lock_guard<std::mutex> g(wire->mu);
                frames.swap(wire->pending);
            }
            if (frames.empty()) break;
            for (auto& [forward, bytes] : frames) {
                Result<void> result = forward ? b->rx_packed_from_side(bytes, b_side) : a->rx_packed_from_side(bytes, a_side);
                if (result.is_err()) {
                    errors.push_back(std::string("RX(") + (forward ? "true" : "false") + "):" + result.error().to_string());
                }
            }
        }
    }

    /// One retransmit interval passes.
    void tick() {
        now->fetch_add(config::runtime_reliable_retransmit_ms() + 1);
        pump();
    }

    void ticks(uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) tick();
    }

    /// Longer than the whole retry window.
    static uint32_t outage_ticks() { return config::runtime_reliable_max_retries() * 2 + 4; }

    void send(uint32_t value) {
        const DataEndpoint eps[1] = {DataEndpoint::named(ENDPOINT)};
        auto v = le_u32(value);
        Packet packet = Packet::make(ty, eps, "HOP_OUTAGE_A", now->load(), bytes_of(v)).value();
        if (auto r = a->tx(packet); r.is_err()) errors.push_back("TX(" + std::to_string(value) + "):" + r.error().to_string());
        pump();
    }

    size_t count(std::string_view needle) const {
        size_t n = 0;
        for (const auto& e : errors) n += e.find(needle) != std::string::npos;
        return n;
    }

    /// Errors other than the one-time exhaustion reports.
    std::vector<std::string> other_errors() const {
        std::vector<std::string> out;
        for (const auto& e : errors) {
            if (e.find("delivery exhausted retries") == std::string::npos) out.push_back(e);
        }
        return out;
    }

    std::vector<uint32_t> delivered_values() const {
        std::lock_guard<std::mutex> g(delivered->first);
        return delivered->second;
    }
};

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += s + "; ";
    return out;
}

// ---------------------------------------------------------------------------
// SEDSnet's own Ordered control stream (Schema): B's Schema to A exhausts
// while A's link back is down, and must flow again afterwards.
// ---------------------------------------------------------------------------

struct SchemaState {
    uint32_t next;
    size_t history;
    bool resyncing;
    uint32_t expected;
};

SchemaState schema_state(const Scene& s) {
    uint32_t ty = DataType::DISCOVERY_SCHEMA.as_u32();
    SchemaState out{};
    {
        auto bst = s.b->state.lock();
        auto it = bst->reliable_tx.find({s.b_side, ty});
        if (it == bst->reliable_tx.end()) std::abort();  // expect("B has a Schema hop stream")
        out.next = it->second.next_seq;
        out.history = it->second.sent.size();
        out.resyncing = it->second.resync.has_value();
    }
    auto ast = s.a->state.lock();
    auto rx = ast->reliable_rx.find({s.a_side, ty});
    out.expected = rx == ast->reliable_rx.end() ? 1 : rx->second.expected_seq;
    return out;
}

void run_schema(Down down) {
    Scene s;
    s.send(1);
    s.ticks(2);
    s.set_down(down);
    // A asks for B's Schema while its replies cannot get through.
    ASSERT_TRUE(s.a->request_schema().is_ok());
    s.send(2);
    s.ticks(Scene::outage_ticks());
    ASSERT_EQ(s.count("ordered hop delivery exhausted retries"), 1u) << join(s.errors);
    // Still down: requests for B's Schema wait instead of failing.
    ASSERT_TRUE(s.a->request_schema().is_ok());
    s.ticks(4);
    ASSERT_TRUE(s.other_errors().empty()) << "no error per frame while down: " << join(s.errors);

    s.set_down(Down::Up);
    s.ticks(12);
    SchemaState st = schema_state(s);
    ASSERT_TRUE(st.next != 0 && !st.resyncing) << "Schema stream resumed: next=" << st.next;
    ASSERT_EQ(st.history, 0u) << "Schema stream drained";

    // And keeps working: two more Schema rounds reach A in order.
    uint32_t before = schema_state(s).expected;
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(s.a->request_schema().is_ok());
        s.ticks(4);
    }
    st = schema_state(s);
    ASSERT_GT(st.expected, before) << "A received B's Schema again";
    ASSERT_EQ(st.expected, st.next) << "A expects exactly B's next sequence: no gap, no repeat";
    ASSERT_TRUE(!st.resyncing && st.history == 0);
    ASSERT_TRUE(s.other_errors().empty()) << "no error after the exhaustion: " << join(s.other_errors());
}

TEST(ReliableHopOutageResync, SchemaStreamResumesAfterRepliesWereLostLongerThanItsRetries) { run_schema(Down::Replies); }

TEST(ReliableHopOutageResync, SchemaStreamResumesAfterRepliesWereHeldLongerThanItsRetries) { run_schema(Down::Held); }

// ---------------------------------------------------------------------------
// An application Ordered type on the hop alone. The frames go straight to the
// hop layer (no end-to-end receipt above it); a frame the hop refuses waits
// in the sender's own FIFO, as the router's queue holds it.
// ---------------------------------------------------------------------------

struct Hop {
    Scene s;
    std::deque<uint32_t> backlog;
    uint64_t stamp = 1;

    void flush() {
        while (!backlog.empty()) {
            uint32_t value = backlog.front();
            stamp += 1;
            const DataEndpoint eps[1] = {DataEndpoint::named(ENDPOINT)};
            auto v = le_u32(value);
            Packet packet = Packet::make(s.ty, eps, "HOP_OUTAGE_A", stamp, bytes_of(v)).value();
            Result<void> r = send_reliable_to_side(*s.a, s.a_side, RouterItem::from_packet(packet), false);
            if (r.is_ok()) {
                backlog.pop_front();
            } else if (Router::is_transient_tx_error(r.error())) {
                break;
            } else {
                s.errors.push_back("HOP(" + std::to_string(value) + "):" + r.error().to_string());
                backlog.pop_front();
            }
        }
    }

    void send(uint32_t value) {
        backlog.push_back(value);
        flush();
        s.pump();
    }

    void ticks(uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            flush();
            s.tick();
        }
    }
};

void run_app(Hop& h, Down down) {
    h.send(1);
    h.ticks(1);
    ASSERT_EQ(h.s.delivered_values(), std::vector<uint32_t>{1});

    h.s.set_down(down);
    h.send(2);
    h.send(3);
    h.ticks(Scene::outage_ticks());
    // A gives up on 2 and 3 once (B's own Schema stream to A may give up too
    // while A's replies are down; it resumes the same way).
    ASSERT_EQ(h.s.count("A:HandlerError(\"ordered hop delivery exhausted retries"), 1u) << join(h.s.errors);

    // Frames sent while still down wait (here in the backlog); nothing is sent
    // into a gap and no error is reported per frame.
    h.send(4);
    h.send(5);
    h.ticks(8);
    ASSERT_EQ(h.backlog.size(), 2u) << "frames wait while the stream resynchronises";

    h.s.set_down(Down::Up);
    h.ticks(12);
    h.send(6);
    h.ticks(6);
    ASSERT_TRUE(h.backlog.empty());
}

void assert_resumed(const Hop& h, std::vector<uint32_t> lost) {
    std::vector<uint32_t> expected;
    for (uint32_t v = 1; v <= 6; ++v) {
        if (std::find(lost.begin(), lost.end(), v) == lost.end()) expected.push_back(v);
    }
    ASSERT_TRUE(h.s.other_errors().empty()) << "no error after the exhaustion: " << join(h.s.other_errors());
    ASSERT_EQ(h.s.delivered_values(), expected) << "in order, no duplicates";
    auto st = h.s.a->state.lock();
    auto it = st->reliable_tx.find({h.s.a_side, h.s.ty.as_u32()});
    ASSERT_NE(it, st->reliable_tx.end());
    ASSERT_TRUE(!it->second.resync && it->second.sent.empty() && it->second.next_seq != 0);
}

TEST(ReliableHopOutageResync, ApplicationHopStreamResumesAfterAnOutageLongerThanItsRetries) {
    Hop h;
    ASSERT_NO_FATAL_FAILURE(run_app(h, Down::Both));
    // 2 and 3 were in flight when the sender gave up and never arrived.
    assert_resumed(h, {2, 3});
}

TEST(ReliableHopOutageResync, ApplicationHopStreamResumesWhenOnlyTheAcksWereLost) {
    Hop h;
    ASSERT_NO_FATAL_FAILURE(run_app(h, Down::Replies));
    // 2 and 3 arrived (only their ACKs were lost): nothing repeats.
    assert_resumed(h, {});
}

TEST(ReliableHopOutageResync, ApplicationHopStreamResumesWhenTheAcksArriveLate) {
    Hop h;
    ASSERT_NO_FATAL_FAILURE(run_app(h, Down::Held));
    assert_resumed(h, {});
}

}  // namespace
