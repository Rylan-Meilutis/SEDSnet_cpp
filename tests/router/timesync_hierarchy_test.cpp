// Port of upstream src/tests/timesync_hierarchy.rs.
//
// Multi-router time sync: UTC quality, hop-by-hop re-serving and loop safety.
//
// Porting note: upstream's `.unwrap()` and `panic!` outside assertions throw
// `std::runtime_error` here (GoogleTest reports an exception thrown in a test
// body as a failure, like a Rust panic).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync/network_time.hpp"
#include "timesync/protocol.hpp"
#include "timesync/tracker.hpp"

namespace {

using sedsnet::DataEndpoint;
using sedsnet::DataType;
using sedsnet::Ok;
using sedsnet::Result;
using sedsnet::packet::Packet;
using sedsnet::router::make_fn_clock;
using sedsnet::router::Router;
using sedsnet::router::RouterConfig;
using sedsnet::router::RouterSideId;
using sedsnet::timesync::build_timesync_announce_with_sender;
using sedsnet::timesync::decode_timesync_quality;
using sedsnet::timesync::encode_timesync_priority;
using sedsnet::timesync::PartialNetworkTime;
using sedsnet::timesync::TIMESYNC_LEGACY_STRATUM;
using sedsnet::timesync::TIMESYNC_UTC_FLOOR_MS;
using sedsnet::timesync::timesync_sender_tag;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncQuality;
using sedsnet::timesync::TimeSyncRole;
using sedsnet::timesync::TimeSyncTracker;

template <class T>
T unwrap(Result<T> r) {
    if (r.is_err()) throw std::runtime_error("called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
    return std::move(r).value();
}
inline void unwrap(Result<void> r) {
    if (r.is_err()) throw std::runtime_error("called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
}
template <class T>
T unwrap(std::optional<T> o) {
    if (!o) throw std::runtime_error("called `Option::unwrap()` on a `None` value");
    return *o;
}

uint64_t abs_diff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

constexpr uint64_t UTC = 1'793'000'000'000ULL;

struct WireState {
    std::mutex m;
    std::vector<Packet> packets;
};
using Wire = std::shared_ptr<WireState>;

struct Frame {
    uint64_t at;
    size_t from;
    size_t to;
    DataType ty;
    std::vector<uint64_t> words;
};

std::string fmt_frame(const Frame& f) {
    std::string w = "[";
    for (size_t i = 0; i < f.words.size(); ++i) w += (i ? ", " : "") + std::to_string(f.words[i]);
    w += "]";
    return "Frame { at: " + std::to_string(f.at) + ", from: " + std::to_string(f.from) + ", to: " +
           std::to_string(f.to) + ", ty: " + std::to_string(f.ty.as_u32()) + ", words: " + w + " }";
}

struct Link {
    size_t a;
    RouterSideId side_a;
    size_t b;
    RouterSideId side_b;
    Wire a_to_b;
    Wire b_to_a;
    bool up;
};

TimeSyncConfig cfg(TimeSyncRole role, uint64_t priority) {
    TimeSyncConfig c;
    c.role = role;
    c.priority = priority;
    c.source_timeout_ms = 5'000;
    c.announce_interval_ms = 1'000;
    c.request_interval_ms = 1'000;
    c.consumer_promotion_enabled = true;
    c.max_slew_ppm = 50'000;
    return c;
}

TimeSyncConfig consumer() { return cfg(TimeSyncRole::Consumer, 100); }

bool is_timesync(DataType ty) {
    return ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
           ty == DataType::TIME_SYNC_RESPONSE;
}

struct NodeSpec {
    const char* name;
    TimeSyncConfig ts;
};

class Net {
public:
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Link> links;
    mutable std::mutex frames_mutex;
    mutable std::vector<Frame> frames;

    explicit Net(std::initializer_list<NodeSpec> specs)
        // Monotonic clocks start at five seconds of uptime, like the bench boards.
        : now(std::make_shared<std::atomic<uint64_t>>(5'000'000)) {
        for (const auto& spec : specs) {
            auto read = now;
            nodes.push_back(Router::new_with_clock(
                RouterConfig().with_sender(spec.name).with_timesync(spec.ts),
                make_fn_clock([read]() -> uint64_t { return read->load(std::memory_order_seq_cst); })));
        }
    }

    size_t link(size_t a, size_t b) {
        Wire a_to_b = std::make_shared<WireState>();
        Wire b_to_a = std::make_shared<WireState>();
        Wire tx = a_to_b;
        RouterSideId side_a = nodes[a]->add_side_packet("to" + std::to_string(b), [tx](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> g(tx->m);
            tx->packets.push_back(pkt);
            return Ok();
        });
        Wire tx2 = b_to_a;
        RouterSideId side_b =
            nodes[b]->add_side_packet("to" + std::to_string(a), [tx2](const Packet& pkt) -> Result<void> {
                std::lock_guard<std::mutex> g(tx2->m);
                tx2->packets.push_back(pkt);
                return Ok();
            });
        links.push_back(Link{a, side_a, b, side_b, a_to_b, b_to_a, true});
        return links.size() - 1;
    }

    void deliver(const Link& link, size_t from, size_t to, RouterSideId side, const Wire& wire) const {
        std::vector<Packet> packets;
        {
            std::lock_guard<std::mutex> g(wire->m);
            packets = std::move(wire->packets);
            wire->packets.clear();
        }
        if (!link.up) {
            return;
        }
        for (const auto& pkt : packets) {
            if (is_timesync(pkt.data_type())) {
                Frame f{now->load(std::memory_order_seq_cst), from, to, pkt.data_type(), unwrap(pkt.data_as_u64())};
                std::lock_guard<std::mutex> g(frames_mutex);
                frames.push_back(std::move(f));
            }
            (void)nodes[to]->rx_from_side(pkt, side);
        }
    }

    void step(uint64_t ms) const {
        for (const auto& node : nodes) {
            unwrap(node->periodic(0));
        }
        for (int i = 0; i < 4; ++i) {
            for (const auto& l : links) {
                deliver(l, l.a, l.b, l.side_b, l.a_to_b);
                deliver(l, l.b, l.a, l.side_a, l.b_to_a);
            }
            for (const auto& node : nodes) {
                unwrap(node->drain_queues_with_timeout(0));
            }
        }
        now->fetch_add(ms, std::memory_order_seq_cst);
    }

    void run(uint64_t total_ms) const {
        for (uint64_t i = 0; i < total_ms / 50; ++i) {
            step(50);
        }
    }

    uint64_t mono() const { return now->load(std::memory_order_seq_cst); }

    uint64_t error_ms(size_t node) const {
        auto t = nodes[node]->network_time_ms();
        return t ? abs_diff(*t, UTC + mono()) : UINT64_MAX;
    }

    void set_utc(size_t node) const {
        nodes[node]->set_local_network_time(PartialNetworkTime::from_unix_ms(UTC + mono()));
    }

    std::vector<Frame> frames_since(uint64_t at) const {
        std::lock_guard<std::mutex> g(frames_mutex);
        std::vector<Frame> out;
        for (const auto& f : frames) {
            if (f.at >= at) out.push_back(f);
        }
        return out;
    }
};

std::vector<std::pair<TimeSyncQuality, uint64_t>> announces(const std::vector<Frame>& frames, size_t from, size_t to) {
    std::vector<std::pair<TimeSyncQuality, uint64_t>> out;
    for (const auto& f : frames) {
        if (f.ty == DataType::TIME_SYNC_ANNOUNCE && f.from == from && f.to == to) {
            out.emplace_back(decode_timesync_quality(f.words[0], f.words[1]), f.words[1]);
        }
    }
    return out;
}

size_t count(const std::vector<Frame>& frames, DataType ty, size_t from, size_t to) {
    return static_cast<size_t>(std::count_if(frames.begin(), frames.end(), [&](const Frame& f) {
        return f.ty == ty && f.from == from && f.to == to;
    }));
}

/// Runs until every listed node reads UTC within `tolerance_ms`, returning the elapsed time.
uint64_t converge(const Net& net, std::initializer_list<size_t> nodes, uint64_t tolerance_ms, uint64_t limit_ms) {
    uint64_t start = net.mono();
    while (net.mono() - start <= limit_ms) {
        if (std::all_of(nodes.begin(), nodes.end(), [&](size_t n) { return net.error_ms(n) <= tolerance_ms; })) {
            return net.mono() - start;
        }
        net.step(50);
    }
    std::string errs = "[";
    bool first = true;
    for (size_t n : nodes) {
        errs += (first ? "" : ", ") + std::to_string(net.error_ms(n));
        first = false;
    }
    errs += "]";
    throw std::runtime_error("no convergence within " + std::to_string(limit_ms) + " ms: errors " + errs);
}

Packet ts_packet(DataType ty, std::string_view sender, uint64_t timestamp, uint64_t w0, uint64_t w1) {
    const DataEndpoint eps[] = {DataEndpoint::TIME_SYNC};
    const uint64_t words[] = {w0, w1};
    return unwrap(Packet::make(ty, eps, sender, timestamp,
                               sedsnet::router::encode_slice_le<uint64_t>(std::span<const uint64_t>(words))));
}

}  // namespace

TEST(TimesyncHierarchy, consumer_behind_relay_steps_from_uptime_to_utc) {
    Net net({
        {"GS", cfg(TimeSyncRole::Source, 50)},
        {"GATEWAY", consumer()},
        {"ACTUATOR", consumer()},
    });
    size_t umbilical = net.link(0, 1);
    net.link(1, 2);
    // The ground station has no NTP fix yet, so every board anchors to uptime.
    net.run(3'000);
    ASSERT_EQ(net.nodes[0]->network_time_ms(), std::nullopt);
    for (size_t i = 1; i < 3; ++i) {
        ASSERT_TRUE(unwrap(net.nodes[i]->network_time_ms()) < TIMESYNC_UTC_FLOOR_MS);
    }
    uint64_t fixed = net.mono();
    net.set_utc(0);
    // A 5% slew would need years; only steps can close a 1.79e12 ms gap this quickly.
    ASSERT_TRUE(converge(net, {0, 1, 2}, 2, 3'000) <= 2'000);
    net.run(5'000);
    for (size_t node = 0; node < 3; ++node) {
        ASSERT_TRUE(net.error_ms(node) <= 2) << "node " << node << " drifted: " << net.error_ms(node);
    }
    auto frames = net.frames_since(fixed);
    // Point-to-point: the actuator exchanges with the gateway, never across it.
    ASSERT_TRUE(count(frames, DataType::TIME_SYNC_REQUEST, 2, 1) > 0);
    ASSERT_TRUE(count(frames, DataType::TIME_SYNC_RESPONSE, 1, 2) > 0);
    const Link& link = net.links[umbilical];
    ASSERT_EQ(std::make_pair(link.a, link.b), std::make_pair(size_t{0}, size_t{1}));
    for (const auto& f : frames) {
        if (f.from == 1 && f.to == 0) {
            ASSERT_EQ(f.ty, DataType::TIME_SYNC_REQUEST) << "gateway only requests upstream";
        }
    }
    auto downstream = announces(frames, 1, 2);
    ASSERT_FALSE(downstream.empty()) << "called `Option::unwrap()` on a `None` value";
    TimeSyncQuality last = downstream.back().first;
    ASSERT_TRUE(last.anchored);
    ASSERT_EQ(last.stratum, 1);
    ASSERT_EQ(last.priority, 50u);
    ASSERT_EQ(last.upstream, timesync_sender_tag("GS"));
    ASSERT_TRUE(announces(frames, 2, 1).empty()) << "leaf boards never announce";
}

TEST(TimesyncHierarchy, utc_propagates_through_two_relays) {
    Net net({
        {"GS", cfg(TimeSyncRole::Source, 50)},
        {"GATEWAY", consumer()},
        {"BRIDGE", consumer()},
        {"VALVE", consumer()},
    });
    net.link(0, 1);
    net.link(1, 2);
    net.link(2, 3);
    net.run(3'000);
    ASSERT_TRUE(unwrap(net.nodes[3]->network_time_ms()) < TIMESYNC_UTC_FLOOR_MS);
    uint64_t fixed = net.mono();
    net.set_utc(0);
    ASSERT_TRUE(converge(net, {1, 2, 3}, 2, 4'000) <= 3'000);
    net.run(3'000);
    ASSERT_TRUE(net.error_ms(3) <= 2);
    auto frames = net.frames_since(fixed + 2'000);
    auto deep_list = announces(frames, 2, 3);
    ASSERT_FALSE(deep_list.empty()) << "called `Option::unwrap()` on a `None` value";
    TimeSyncQuality deep = deep_list.back().first;
    ASSERT_TRUE(deep.anchored && deep.stratum == 2 && deep.priority == 50);
    ASSERT_EQ(deep.upstream, timesync_sender_tag("GATEWAY"));
    ASSERT_TRUE(std::all_of(frames.begin(), frames.end(),
                            [](const Frame& f) { return (f.from > f.to ? f.from - f.to : f.to - f.from) == 1; }));
    ASSERT_TRUE(count(frames, DataType::TIME_SYNC_RESPONSE, 2, 3) > 0);
}

TEST(TimesyncHierarchy, utc_source_beats_earlier_uptime_source) {
    Net net({
        {"GS", cfg(TimeSyncRole::Source, 50)},
        {"RF", cfg(TimeSyncRole::Source, 1)},
        {"FC", consumer()},
    });
    size_t radio = net.link(0, 1);
    net.link(1, 2);
    net.set_utc(0);
    net.links[radio].up = false;
    // RF has no GPS fix: it leads the vehicle with uptime first.
    net.run(3'000);
    ASSERT_TRUE(unwrap(net.nodes[2]->network_time_ms()) < TIMESYNC_UTC_FLOOR_MS);
    net.links[radio].up = true;
    uint64_t joined = net.mono();
    converge(net, {0, 1, 2}, 2, 3'000);
    net.run(5'000);
    ASSERT_EQ(net.error_ms(0), 0u) << "an uptime source must not drag the UTC source";
    ASSERT_TRUE(net.error_ms(2) <= 2);
    auto frames = net.frames_since(joined + 3'000);
    // RF still has the better configured priority but follows the anchored GS.
    ASSERT_TRUE(announces(frames, 1, 0).empty());
    auto vehicle_list = announces(frames, 1, 2);
    ASSERT_FALSE(vehicle_list.empty()) << "called `Option::unwrap()` on a `None` value";
    TimeSyncQuality vehicle = vehicle_list.back().first;
    ASSERT_TRUE(vehicle.anchored && vehicle.stratum == 1);
    ASSERT_TRUE(count(frames, DataType::TIME_SYNC_REQUEST, 1, 0) > 0);

    // The standalone tracker applies the same order regardless of arrival order.
    TimeSyncTracker tracker = TimeSyncTracker::make(cfg(TimeSyncRole::Consumer, 100));
    Packet uptime = unwrap(build_timesync_announce_with_sender("RF", 1, 5'000'000));
    Packet utc = unwrap(build_timesync_announce_with_sender("GS", 50, UTC));
    (void)unwrap(tracker.handle_announce(uptime, 0));
    ASSERT_NE(tracker.current_source(), nullptr);
    ASSERT_EQ(tracker.current_source()->sender, "RF");
    (void)unwrap(tracker.handle_announce(utc, 10));
    ASSERT_NE(tracker.current_source(), nullptr);
    ASSERT_EQ(tracker.current_source()->sender, "GS");
    TimeSyncTracker source = TimeSyncTracker::make(cfg(TimeSyncRole::Source, 1));
    (void)unwrap(source.handle_announce(utc, 10));
    ASSERT_TRUE(!source.should_announce(10, true)) << "unanchored local time yields to UTC";
    source.set_local_time_anchored(true);
    ASSERT_TRUE(source.should_announce(10, true));
}

TEST(TimesyncHierarchy, relays_time_out_to_unanchored_without_a_loop) {
    Net net({
        {"GS", cfg(TimeSyncRole::Source, 50)},
        {"R1", consumer()},
        {"R2", consumer()},
    });
    size_t a = net.link(0, 1);
    size_t b = net.link(0, 2);
    net.link(1, 2);
    net.set_utc(0);
    converge(net, {1, 2}, 2, 3'000);
    net.run(3'000);
    uint64_t lost = net.mono();
    net.links[a].up = false;
    net.links[b].up = false;
    net.run(20'000);
    auto frames = net.frames_since(lost);
    for (const auto& f : frames) {
        if (f.ty != DataType::TIME_SYNC_ANNOUNCE) continue;
        TimeSyncQuality quality = decode_timesync_quality(f.words[0], f.words[1]);
        ASSERT_TRUE(quality.stratum <= 2) << "stratum counted up: " << fmt_frame(f);
        if (f.at > lost + 5'000 + 2'000 && quality.anchored) {
            // Held UTC (holdover within the lock bound) may lead, but only
            // one relay leads at stratum 0; the other follows it.
            ASSERT_TRUE(quality.stratum == 0 || quality.upstream != 0)
                << "relays kept each other alive as UTC: " << fmt_frame(f);
        }
    }
    // Both relays still agree on a common (holdover) time after the source is gone.
    uint64_t r1 = unwrap(net.nodes[1]->network_time_ms());
    uint64_t r2 = unwrap(net.nodes[2]->network_time_ms());
    ASSERT_TRUE(abs_diff(r1, r2) <= 50) << "relays diverged: " << r1 << " " << r2;

    // The source returns and both relays step back onto its UTC.
    net.links[a].up = true;
    net.links[b].up = true;
    converge(net, {1, 2}, 2, 3'000);
}

TEST(TimesyncHierarchy, downstream_announce_naming_this_node_is_never_selected) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto read = now;
    auto router = Router::new_with_clock(
        RouterConfig().with_sender("RELAY").with_timesync(consumer()),
        make_fn_clock([read]() -> uint64_t { return read->load(std::memory_order_seq_cst); }));
    auto requests = std::make_shared<std::atomic<uint64_t>>(0);
    auto seen = requests;
    RouterSideId side = router->add_side_packet("bus", [seen](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::TIME_SYNC_REQUEST) {
            seen->fetch_add(1, std::memory_order_seq_cst);
        }
        return Ok();
    });
    auto announce = [](const char* sender, std::string_view upstream) {
        TimeSyncQuality q;
        q.anchored = true;
        q.stratum = 1;
        q.priority = 1;
        q.upstream = timesync_sender_tag(upstream);
        uint64_t word = encode_timesync_priority(q);
        return ts_packet(DataType::TIME_SYNC_ANNOUNCE, sender, UTC, word, UTC);
    };
    unwrap(router->rx_from_side(announce("DOWNSTREAM", "RELAY"), side));
    unwrap(router->process_all_queues_with_timeout(0));
    ASSERT_EQ(requests->load(std::memory_order_seq_cst), 0u) << "followed its own follower";
    now->store(10, std::memory_order_seq_cst);
    unwrap(router->rx_from_side(announce("PEER", "GS"), side));
    unwrap(router->process_all_queues_with_timeout(0));
    ASSERT_EQ(requests->load(std::memory_order_seq_cst), 1u);
}

TEST(TimesyncHierarchy, qualified_priority_word_orders_like_its_quality_and_reads_legacy_conservatively) {
    auto word = [](bool anchored, uint8_t stratum, uint64_t priority) {
        TimeSyncQuality q;
        q.anchored = anchored;
        q.stratum = stratum;
        q.priority = priority;
        q.upstream = 7;
        return encode_timesync_priority(q);
    };
    TimeSyncQuality q;
    q.anchored = true;
    q.stratum = 3;
    q.priority = 50;
    q.upstream = 7;
    ASSERT_EQ(decode_timesync_quality(encode_timesync_priority(q), UTC), q);
    // Numeric order seen by older decoders: UTC, then priority, then stratum.
    ASSERT_TRUE(word(true, 9, 99) < word(false, 0, 1));
    ASSERT_TRUE(word(true, 9, 1) < word(true, 0, 2));
    ASSERT_TRUE(word(true, 0, 1) < word(true, 1, 1));
    // An anchored flag never survives a time below the plausibility floor.
    ASSERT_TRUE(!decode_timesync_quality(word(true, 0, 1), 5'000'000).anchored);
    TimeSyncQuality legacy_uptime = decode_timesync_quality(50, 5'000'000);
    ASSERT_TRUE(!legacy_uptime.anchored && legacy_uptime.stratum == 0 && legacy_uptime.priority == 50);
    TimeSyncQuality legacy_utc = decode_timesync_quality(50, UTC);
    ASSERT_TRUE(legacy_utc.anchored && legacy_utc.stratum == TIMESYNC_LEGACY_STRATUM);
    ASSERT_EQ(legacy_utc.upstream, 0u);
    TimeSyncQuality clamped = decode_timesync_quality(word(true, 0, UINT64_MAX), UTC);
    ASSERT_EQ(clamped.priority, (uint64_t{1} << 26) - 1);
}

TEST(TimesyncHierarchy, legacy_source_is_followed_and_re_served_at_the_next_stratum) {
    Net net({{"GATEWAY", consumer()}, {"VALVE", consumer()}});
    RouterSideId side = net.nodes[0]->add_side_packet("legacy-gs", [](const Packet&) -> Result<void> { return Ok(); });
    net.link(0, 1);
    for (int i = 0; i < 60; ++i) {
        Packet legacy = unwrap(build_timesync_announce_with_sender("GS", 50, UTC + net.mono()));
        unwrap(net.nodes[0]->rx_from_side(legacy, side));
        net.run(100);
    }
    ASSERT_TRUE(net.error_ms(1) <= 2);
    auto list = announces(net.frames_since(0), 0, 1);
    ASSERT_FALSE(list.empty()) << "called `Option::unwrap()` on a `None` value";
    TimeSyncQuality re_served = list.back().first;
    ASSERT_TRUE(re_served.anchored);
    ASSERT_EQ(re_served.stratum, TIMESYNC_LEGACY_STRATUM + 1);
}

TEST(TimesyncHierarchy, targeted_requests_are_answered_only_by_their_target) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto read = now;
    auto router = Router::new_with_clock(
        RouterConfig().with_sender("SERVER").with_timesync(cfg(TimeSyncRole::Source, 10)),
        make_fn_clock([read]() -> uint64_t { return read->load(std::memory_order_seq_cst); }));
    router->set_local_network_time(PartialNetworkTime::from_unix_ms(UTC));
    auto responses = std::make_shared<std::pair<std::mutex, std::vector<uint64_t>>>();
    auto seen = responses;
    RouterSideId side = router->add_side_packet("bus", [seen](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::TIME_SYNC_RESPONSE) {
            auto words = pkt.data_as_u64();
            if (words.is_err()) return sedsnet::Err(std::move(words).error());
            std::lock_guard<std::mutex> g(seen->first);
            seen->second.push_back(words.value()[0]);
        }
        return Ok();
    });
    uint64_t mine = uint64_t{timesync_sender_tag("SERVER")} << 32;
    uint64_t other = uint64_t{timesync_sender_tag("OTHER")} << 32;
    for (uint64_t seq : {other | 1, mine | 2, uint64_t{3}}) {
        Packet req = ts_packet(DataType::TIME_SYNC_REQUEST, "CLIENT", 0, seq, 0);
        unwrap(router->rx_from_side(req, side));
        unwrap(router->process_all_queues_with_timeout(0));
    }
    std::lock_guard<std::mutex> g(responses->first);
    ASSERT_EQ(responses->second, (std::vector<uint64_t>{mine | 2, 3}));
}

TEST(TimesyncHierarchy, hop_by_hop_sync_does_not_add_traffic_to_the_upstream_link) {
    Net net({
        {"GS", cfg(TimeSyncRole::Source, 50)},
        {"RF", consumer()},
        {"FC", consumer()},
        {"PB", consumer()},
    });
    size_t radio = net.link(0, 1);
    net.link(1, 2);
    net.link(1, 3);
    net.set_utc(0);
    converge(net, {1, 2, 3}, 2, 3'000);
    uint64_t start = net.mono();
    net.run(10'000);
    auto frames = net.frames_since(start);
    const Link& link = net.links[radio];
    size_t up = static_cast<size_t>(std::count_if(frames.begin(), frames.end(), [&](const Frame& f) {
        return (f.from == link.a && f.to == link.b) || (f.from == link.b && f.to == link.a);
    }));
    // One announce, one request and one response per interval, whatever sits behind RF.
    ASSERT_TRUE(up <= 3 * 11) << "radio carried " << up << " time sync frames";
    ASSERT_EQ(count(frames, DataType::TIME_SYNC_ANNOUNCE, 1, 0), 0u);
    ASSERT_TRUE(count(frames, DataType::TIME_SYNC_REQUEST, 1, 0) <= 11);
    for (size_t leaf : {size_t{2}, size_t{3}}) {
        ASSERT_EQ(count(frames, DataType::TIME_SYNC_ANNOUNCE, leaf, 1), 0u);
    }
}
