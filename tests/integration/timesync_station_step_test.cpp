// Port of upstream tests/timesync_station_step.rs.
//
// Regression for the 2026-11-16 field fault, written against the public API
// that SEDSnet 5.0.0 already had, so the same file shows the failure there:
//
// - a station corrects a clock 3 h 49 min off: 5.0.0 slewed it at 5%
//   (76 h) and followers behind a relay fell seconds behind;
// - after a 4 h step back, the managed FLIGHT_STATE refused every write made
//   after the step (stamped "older"), and a late copy of the pre-step Launch
//   re-applied over a newer state.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync/network_time.hpp"
#include "wire_format.hpp"

namespace timesync_station_step {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::timesync::PartialNetworkTime;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncRole;

constexpr uint64_t UTC = 1'793'000'000'000;
constexpr uint64_t HOUR = 3'600'000;
constexpr uint64_t FIELD_OFFSET = 3 * HOUR + 49 * 60'000;

/// Rust `panic!`: unwinds out of the test body, which gtest reports as a failure.
[[noreturn]] static void panic(const std::string& msg) { throw std::runtime_error(msg); }

template <class T>
static T unwrap(Result<T> r, const char* what) {
    if (r.is_err()) panic(std::string(what) + ": " + r.error().to_string());
    return std::move(r).value();
}
static void unwrap(Result<void> r, const char* what) {
    if (r.is_err()) panic(std::string(what) + ": " + r.error().to_string());
}

static uint64_t abs_diff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

struct WireBuf {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    std::vector<std::vector<uint8_t>> take() {
        std::lock_guard<std::mutex> g(m);
        std::vector<std::vector<uint8_t>> out;
        out.swap(frames);
        return out;
    }
};
using Wire = std::shared_ptr<WireBuf>;

struct Link {
    size_t a;
    size_t b;
    RouterSideId side_a;
    RouterSideId side_b;
    Wire a_out;
    Wire b_out;
    uint64_t delay_ms;
    /// Frames lost per 1000.
    uint64_t loss_permille;
};

struct InFlight {
    uint64_t at;
    size_t link;
    bool toward_b;
    std::vector<uint8_t> bytes;
};

struct Net {
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Link> links;
    std::vector<InFlight> flight;
    uint64_t rng = 0;

    /// GS --Wi-Fi-- GATEWAY --CAN-- ACTUATOR; GS --radio (25% loss)-- RF --CAN-- FC.
    static Net field() {
        Net net;
        net.now = std::make_shared<std::atomic<uint64_t>>(60'000);
        TimeSyncConfig source;
        source.role = TimeSyncRole::Source;
        source.priority = 50;
        const std::pair<const char*, TimeSyncConfig> boards[] = {
            {"GS", source}, {"GATEWAY", TimeSyncConfig{}}, {"ACTUATOR", TimeSyncConfig{}},
            {"RF", TimeSyncConfig{}}, {"FC", TimeSyncConfig{}},
        };
        for (const auto& [name, cfg] : boards) {
            auto read = net.now;
            net.nodes.push_back(Router::new_with_clock(
                RouterConfig().with_sender(name).with_timesync(cfg),
                make_fn_clock([read] { return read->load(std::memory_order_seq_cst); })));
        }
        net.rng = 0x5eed;
        net.link(0, 1, 3, 0);
        net.link(1, 2, 1, 0);
        net.link(0, 3, 25, 250);
        net.link(3, 4, 1, 0);
        return net;
    }

    void link(size_t a, size_t b, uint64_t delay_ms, uint64_t loss_permille) {
        auto side = [&](size_t node, const Wire& out) {
            Wire tx = out;
            RouterSideId id = nodes[node]->add_side_packed(
                "to" + std::to_string(node == a ? b : a), [tx](std::span<const uint8_t> bytes) {
                    std::lock_guard<std::mutex> g(tx->m);
                    tx->frames.emplace_back(bytes.begin(), bytes.end());
                    return Ok();
                });
            const uint64_t min_delay = delay_ms == 0 ? 0 : delay_ms - 1;
            nodes[node]->set_side_timesync_min_delay(id, static_cast<uint32_t>(min_delay * 1'000'000));
            return id;
        };
        Wire a_out = std::make_shared<WireBuf>();
        Wire b_out = std::make_shared<WireBuf>();
        RouterSideId side_a = side(a, a_out);
        RouterSideId side_b = side(b, b_out);
        links.push_back(Link{a, b, side_a, side_b, a_out, b_out, delay_ms, loss_permille});
    }

    uint64_t mono() const { return now->load(std::memory_order_seq_cst); }

    void tick() {
        for (const auto& node : nodes) (void)node->periodic(0);
        for (int pass = 0; pass < 3; ++pass) {
            const uint64_t t = mono();
            for (size_t i = 0; i < links.size(); ++i) {
                for (bool toward_b : {true, false}) {
                    const Link& l = links[i];
                    const Wire& out = toward_b ? l.a_out : l.b_out;
                    for (auto& bytes : out->take()) {
                        rng ^= rng << 13;
                        rng ^= rng >> 7;
                        rng ^= rng << 17;
                        if (rng % 1000 < l.loss_permille) continue;
                        flight.push_back(InFlight{t + l.delay_ms, i, toward_b, std::move(bytes)});
                    }
                }
            }
            std::vector<InFlight> due;
            std::vector<InFlight> keep;
            for (auto& f : flight) {
                if (f.at <= t) {
                    due.push_back(std::move(f));
                } else {
                    keep.push_back(std::move(f));
                }
            }
            flight = std::move(keep);
            for (const auto& f : due) {
                const Link& l = links[f.link];
                size_t to = f.toward_b ? l.b : l.a;
                RouterSideId side = f.toward_b ? l.side_b : l.side_a;
                (void)nodes[to]->rx_packed_from_side(f.bytes, side);
            }
            for (const auto& node : nodes) (void)node->drain_queues_with_timeout(0);
        }
        now->fetch_add(1, std::memory_order_seq_cst);
    }

    void run(uint64_t ms) {
        for (uint64_t i = 0; i < ms; ++i) tick();
    }

    uint64_t worst_offset_ms() const {
        auto gs_opt = nodes[0]->network_time_ms();
        if (!gs_opt) panic("station has no network time");
        const uint64_t gs = *gs_opt;
        uint64_t worst = 0;
        for (size_t i = 1; i < nodes.size(); ++i) {
            auto t = nodes[i]->network_time_ms();
            worst = std::max(worst, t ? abs_diff(*t, gs) : std::numeric_limits<uint64_t>::max());
        }
        return worst;
    }

    /// Runs until every board is within `ms` of the station; elapsed ms.
    uint64_t converge(uint64_t ms, uint64_t limit_ms) {
        const uint64_t start = mono();
        while (mono() - start <= limit_ms) {
            if (worst_offset_ms() <= ms) return mono() - start;
            tick();
        }
        panic("boards still " + std::to_string(worst_offset_ms()) + " ms from the station after " +
              std::to_string(limit_ms) + " ms");
    }

    /// A correction reaches every board: within the radio's one-way delay at
    /// once (a coarse step), within 2 ms once exchanges complete.
    void follows_station(const char* label) {
        const uint64_t coarse = converge(50, 2'000);
        const uint64_t fine = converge(2, 15'000);
        std::printf("%s: every board within 50 ms after %llu ms, within 2 ms after %llu ms\n", label,
                    static_cast<unsigned long long>(coarse), static_cast<unsigned long long>(coarse + fine));
    }

    void station_sets(uint64_t unix_ms) const {
        unwrap(nodes[0]->try_set_local_network_time(PartialNetworkTime::from_unix_ms(unix_ms)),
               "try_set_local_network_time");
    }

    /// The station application's explicit step (GroundStation26 steps
    /// corrections above 1 s itself while the flight state allows it).
    void station_steps(uint64_t unix_ms) const {
        if (!nodes[0]->step_local_network_time_ns(static_cast<int64_t>(unix_ms * 1'000'000))) {
            panic("assertion failed: step_local_network_time_ns");
        }
    }

    uint64_t station_time() const {
        auto t = nodes[0]->network_time_ms();
        if (!t) panic("station has no network time");
        return *t;
    }
};

static Net stale_station_net() {
    Net net = Net::field();
    net.station_sets(UTC + net.mono() - FIELD_OFFSET);
    net.converge(5, 30'000);
    net.run(20'000);
    return net;
}

static std::pair<DataType, DataEndpoint> flight_state() {
    DataEndpoint ep = unwrap(config::register_endpoint("TS_STEP_RADIO", false), "register_endpoint");
    DataType ty = unwrap(config::register_data_type("TS_STEP_FLIGHT_STATE",
                                                    MessageElement::Static(1, MessageDataType::UInt8,
                                                                           MessageClass::Data),
                                                    std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 0),
                         "register_data_type");
    return {ty, ep};
}

static std::optional<uint8_t> cached(const Router& router, DataType ty) {
    auto p = router.cached_managed_variable(ty);
    if (!p) return std::nullopt;
    return p->payload()[0];
}

}  // namespace timesync_station_step

/// An operator time set (the SDK decides: step) and an explicit step back.
TEST(TimesyncStationStep, StationCorrectionsOfHoursReachEveryBoardInSeconds) {
    using namespace timesync_station_step;
    Net net = stale_station_net();
    net.station_sets(UTC + net.mono());
    net.follows_station("+3 h 49 min");
    net.run(20'000);
    ASSERT_LE(net.worst_offset_ms(), 5u);
    // The station application steps itself (explicit step).
    net.station_steps(net.station_time() - 4 * HOUR);
    net.follows_station("-4 h");
    net.run(20'000);
    ASSERT_LE(net.worst_offset_ms(), 5u);
}

TEST(TimesyncStationStep, FlightStateWrittenAfterAStepBackSupersedesAndPreStepCopiesNeverReapply) {
    using namespace sedsnet;
    using namespace sedsnet::router;
    using namespace timesync_station_step;
    constexpr uint8_t IDLE = 1;
    constexpr uint8_t LAUNCH = 3;
    auto [ty, ep] = flight_state();
    Net net = stale_station_net();
    ASSERT_TRUE(net.nodes[0]->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    for (size_t i = 1; i < net.nodes.size(); ++i) {
        ASSERT_TRUE(net.nodes[i]->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    }
    net.run(5'000);
    auto write = [ty = ty, ep = ep](const Net& n, uint8_t value) {
        DataEndpoint e = ep;
        auto pkt = unwrap(Packet::make(ty, std::span<const DataEndpoint>(&e, 1), "GS", n.station_time(),
                                       SharedSlice<uint8_t>::copy_from({value})),
                          "Packet::new");
        unwrap(n.nodes[0]->set_network_variable(std::move(pkt)), "set_network_variable");
    };
    write(net, LAUNCH);
    net.run(1'000);
    ASSERT_EQ(cached(*net.nodes[4], ty), std::optional<uint8_t>(LAUNCH));
    // What the station sent (as a board received it), for the late copy below.
    auto launch_opt = net.nodes[4]->cached_managed_variable(ty);
    ASSERT_TRUE(launch_opt.has_value());
    Packet launch = *launch_opt;

    net.station_steps(net.station_time() - 4 * HOUR);
    net.converge(50, 10'000);
    write(net, IDLE);
    net.run(1'000);
    ASSERT_EQ(cached(*net.nodes[0], ty), std::optional<uint8_t>(IDLE)) << "the station refused its own write";
    for (size_t i = 1; i < net.nodes.size(); ++i) {
        ASSERT_EQ(cached(*net.nodes[i], ty), std::optional<uint8_t>(IDLE))
            << "board " << i << " refused the post-step write";
    }

    // A late copy of the pre-step Launch (new nonce: receipt dedupe is not
    // what must stop it) reaches the flight computer.
    const uint16_t nonce = launch.nonce() ^ 0x5a5a;
    Packet late = launch.with_nonce(nonce);
    auto bytes = wire_format::pack_packet(late);
    RouterSideId side = net.links[3].side_b;
    ASSERT_TRUE(net.nodes[4]->rx_packed_from_side(bytes.span(), side).is_ok());
    ASSERT_TRUE(net.nodes[4]->drain_queues_with_timeout(0).is_ok());
    ASSERT_EQ(cached(*net.nodes[4], ty), std::optional<uint8_t>(IDLE)) << "a pre-step Launch re-applied";
}

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
