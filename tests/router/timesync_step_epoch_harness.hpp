// Port of upstream src/tests/timesync_step_epoch.rs (the shared harness; the
// tests are in timesync_step_epoch_sources_test.cpp and
// timesync_step_epoch_steps_test.cpp, upstream's submodules
// sources_and_restarts.rs and steps_and_ordering.rs).
//
// Large network time steps: convergence through relays and lossy links, the
// time-base epoch, and ordering of station-time-stamped state across a step.
//
// Field fault (2026-11-16): a station's network clock was 3 h 49 min off.
// The operator's correction was slewed at 5% (76 h to converge), followers
// (3% frequency range) lagged by seconds, and after a step back boards and
// the managed FLIGHT_STATE cache refused every later command because it was
// stamped "older" than the last one applied.
//
// Rust panics (`panic!`, `.unwrap()` on an error) throw std::runtime_error
// (GoogleTest reports the exception as a test failure); `.unwrap()` on an
// Option is `std::optional::value()` (throws std::bad_optional_access).
#pragma once

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "error.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync_discipline.hpp"
#include "wire_format.hpp"

namespace sedsnet::test::timesync_step_epoch {

using config::DataEndpoint;
using config::DataType;
using packet::Packet;
using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using timesync::NetworkStampAge;
using timesync::PartialNetworkTime;
using timesync::TimeSyncConfig;
using timesync::TimeSyncRole;
using timesync::TimeSyncStepReason;
using timesync_discipline::SyncState;

/// Real UTC at the start of the simulation.
inline constexpr uint64_t UTC = 1'793'000'000'000ULL;
inline constexpr uint64_t HOUR = 3'600'000;
/// The station's stale clock in the field: 3 h 49 min behind.
inline constexpr uint64_t FIELD_OFFSET = 3 * HOUR + 49 * 60'000;
/// Simulation tick, ms.
inline constexpr uint64_t TICK = 1;

// ---------------------------------------------------------------------------
// Small Rust-semantics helpers.
// ---------------------------------------------------------------------------

/// Rust `panic!`.
[[noreturn]] inline void panic(const std::string& msg) { throw std::runtime_error(msg); }

/// Rust `Result::unwrap`.
template <class T>
inline T unwrap(Result<T> r, const char* what = "unwrap") {
    if (r.is_err()) panic(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
    return std::move(r).value();
}
inline void unwrap(Result<void> r, const char* what = "unwrap") {
    if (r.is_err()) panic(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " + r.error().to_string());
}

/// `i64::unsigned_abs`.
inline uint64_t unsigned_abs(int64_t v) { return v < 0 ? uint64_t{0} - static_cast<uint64_t>(v) : static_cast<uint64_t>(v); }
/// `i64::abs_diff`.
inline uint64_t abs_diff(int64_t a, int64_t b) {
    return a > b ? static_cast<uint64_t>(a) - static_cast<uint64_t>(b) : static_cast<uint64_t>(b) - static_cast<uint64_t>(a);
}
/// `u64::saturating_add`.
inline uint64_t saturating_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
/// `u64::saturating_sub`.
inline uint64_t saturating_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

/// Rust `Display` for f64 (shortest representation that round-trips).
inline std::string fmt_f64(double v) {
    char buf[64];
    for (int p = 1; p <= 17; ++p) {
        std::snprintf(buf, sizeof buf, "%.*g", p, v);
        if (std::strtod(buf, nullptr) == v) break;
    }
    return buf;
}

template <class T>
inline std::string fmt_opt(const std::optional<T>& v) {
    if (!v) return "None";
    std::ostringstream os;
    os << "Some(" << *v << ")";
    return os.str();
}

template <class T>
inline std::string fmt_vec(const std::vector<T>& v) {
    std::ostringstream os;
    os << "[";
    for (size_t i = 0; i < v.size(); ++i) os << (i ? ", " : "") << +v[i];
    os << "]";
    return os.str();
}

inline const char* fmt_sync_state(SyncState s) {
    switch (s) {
        case SyncState::Unsynced: return "Unsynced";
        case SyncState::Acquiring: return "Acquiring";
        case SyncState::Locked: return "Locked";
        case SyncState::Holdover: return "Holdover";
    }
    return "?";
}

inline const char* fmt_step_reason(TimeSyncStepReason r) {
    switch (r) {
        case TimeSyncStepReason::LocalSource: return "LocalSource";
        case TimeSyncStepReason::Explicit: return "Explicit";
        case TimeSyncStepReason::UtcAnchor: return "UtcAnchor";
        case TimeSyncStepReason::SourceEpoch: return "SourceEpoch";
        case TimeSyncStepReason::Resync: return "Resync";
        case TimeSyncStepReason::Diverged: return "Diverged";
        case TimeSyncStepReason::Renamed: return "Renamed";
        case TimeSyncStepReason::Joined: return "Joined";
        case TimeSyncStepReason::Raised: return "Raised";
    }
    return "?";
}

/// Derived `Debug` of `TimeSyncLastStep`.
inline std::string fmt_step(const timesync::TimeSyncLastStep& s) {
    std::ostringstream os;
    os << "TimeSyncLastStep { delta_ns: " << s.delta_ns << ", reason: " << fmt_step_reason(s.reason)
       << ", from_epoch: " << s.from_epoch << ", to_epoch: " << s.to_epoch << ", age_ms: " << s.age_ms << " }";
    return os.str();
}

/// Derived `Debug` of `TimeSyncStatus`.
inline std::string fmt_status(const timesync::TimeSyncStatus& st) {
    std::ostringstream os;
    os << "TimeSyncStatus { state: " << fmt_sync_state(st.state) << ", stratum: " << +st.stratum
       << ", error_bound_ns: " << st.error_bound_ns << ", offset_ns: " << st.offset_ns << ", rate_ppb: " << st.rate_ppb
       << ", last_sample_age_ms: " << st.last_sample_age_ms << ", is_reference: " << std::boolalpha
       << st.is_reference << ", epoch: " << st.epoch << ", newest_seen_epoch: " << st.newest_seen_epoch
       << ", holding: " << st.holding << ", steps: " << st.steps << ", last_step: "
       << (st.last_step ? "Some(" + fmt_step(*st.last_step) + ")" : std::string("None"))
       << ", steps_allowed: " << st.steps_allowed << " }";
    return os.str();
}

/// Derived `Debug` of `NetworkStampAge`.
inline std::string fmt_age(const NetworkStampAge& a) {
    switch (a.kind) {
        case NetworkStampAge::Kind::Age: return "Age(" + std::to_string(a.age_ms) + ")";
        case NetworkStampAge::Kind::NewerEpoch: return "NewerEpoch { since_ms: " + std::to_string(a.since_ms) + " }";
        case NetworkStampAge::Kind::OlderEpoch: return "OlderEpoch";
        case NetworkStampAge::Kind::NoTime: return "NoTime";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// The harness.
// ---------------------------------------------------------------------------

/// `Arc<Mutex<Vec<Vec<u8>>>>`.
struct WireBuf {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
};
using Wire = std::shared_ptr<WireBuf>;

/// Every frame a node put on a link: (from node, bytes).
struct TapBuf {
    std::mutex m;
    std::vector<std::pair<size_t, std::vector<uint8_t>>> frames;
};
using Tap = std::shared_ptr<TapBuf>;

struct Rng {
    uint64_t s;
    double unit() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<double>(s >> 11) / static_cast<double>(uint64_t{1} << 53);
    }
};

struct LinkSpec {
    uint64_t delay_ms;
    double loss;
};

inline constexpr LinkSpec CAN{1, 0.0};
inline constexpr LinkSpec WIFI{3, 0.0};

struct Link {
    size_t a;
    size_t b;
    RouterSideId side_a;
    RouterSideId side_b;
    Wire a_out;
    Wire b_out;
    LinkSpec spec;
    bool up;
};

/// (deliver at ms, link, toward b, bytes)
using Flight = std::tuple<uint64_t, size_t, bool, std::vector<uint8_t>>;

inline TimeSyncConfig station() {
    TimeSyncConfig cfg;
    cfg.role = TimeSyncRole::Source;
    cfg.priority = 50;
    return cfg;
}

inline TimeSyncConfig board() { return TimeSyncConfig{}; }

inline std::shared_ptr<Router> router(const std::string& name, TimeSyncConfig cfg,
                                      const std::shared_ptr<std::atomic<uint64_t>>& now) {
    auto read = now;
    return Router::new_with_clock(RouterConfig().with_sender(name).with_timesync(cfg),
                                  router::make_fn_clock([read]() -> uint64_t { return read->load(std::memory_order_seq_cst); }));
}

struct Net {
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::vector<std::string> names;
    std::vector<TimeSyncConfig> cfgs;
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Link> links;
    std::vector<Flight> flight;
    Rng rng;
    Tap tapped;

    Net(const std::vector<std::pair<std::string, TimeSyncConfig>>& list, uint64_t seed)
        // Every board has run for a while.
        : now(std::make_shared<std::atomic<uint64_t>>(60'000)), rng{seed | 1}, tapped(std::make_shared<TapBuf>()) {
        for (const auto& [n, c] : list) names.push_back(n);
        for (const auto& [n, c] : list) cfgs.push_back(c);
        for (const auto& [n, c] : list) nodes.push_back(router(n, c, now));
    }

    RouterSideId side(size_t node, size_t peer, const Wire& out) const {
        Wire tx = out;
        Tap tap = tapped;
        return nodes[node]->add_side_packed(
            "to" + std::to_string(peer),
            [tx, tap, node](std::span<const uint8_t> bytes) -> Result<void> {
                {
                    std::lock_guard<std::mutex> g(tx->m);
                    tx->frames.emplace_back(bytes.begin(), bytes.end());
                }
                {
                    std::lock_guard<std::mutex> g(tap->m);
                    tap->frames.emplace_back(node, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                }
                return Ok();
            });
    }

    size_t link(size_t a, size_t b, LinkSpec spec) {
        Wire a_out = std::make_shared<WireBuf>();
        Wire b_out = std::make_shared<WireBuf>();
        RouterSideId side_a = side(a, b, a_out);
        RouterSideId side_b = side(b, a, b_out);
        // Both ends know the link's physical minimum (a true lower bound):
        // exchanges that crossed directly prove a tight bound.
        auto min_ns = static_cast<uint32_t>(saturating_sub(spec.delay_ms, 1) * 1'000'000);
        nodes[a]->set_side_timesync_min_delay(side_a, min_ns);
        nodes[b]->set_side_timesync_min_delay(side_b, min_ns);
        links.push_back(Link{a, b, side_a, side_b, a_out, b_out, spec, true});
        return links.size() - 1;
    }

    /// Replaces a node with a freshly started router (a station restart): no
    /// time, epoch 0, the same links.
    void restart(size_t node) {
        nodes[node] = router(names[node], cfgs[node], now);
        for (size_t i = 0; i < links.size(); ++i) {
            size_t a = links[i].a;
            size_t b = links[i].b;
            auto min_ns = static_cast<uint32_t>(saturating_sub(links[i].spec.delay_ms, 1) * 1'000'000);
            if (a == node) {
                Wire out = links[i].a_out;
                links[i].side_a = side(node, b, out);
                nodes[node]->set_side_timesync_min_delay(links[i].side_a, min_ns);
            } else if (b == node) {
                Wire out = links[i].b_out;
                links[i].side_b = side(node, a, out);
                nodes[node]->set_side_timesync_min_delay(links[i].side_b, min_ns);
            }
        }
    }

    uint64_t mono() const { return now->load(std::memory_order_seq_cst); }

    void collect() {
        uint64_t t = mono();
        for (size_t i = 0; i < links.size(); ++i) {
            for (bool toward_b : {true, false}) {
                const Wire& out = toward_b ? links[i].a_out : links[i].b_out;
                std::vector<std::vector<uint8_t>> frames;
                {
                    std::lock_guard<std::mutex> g(out->m);
                    frames = std::move(out->frames);
                    out->frames.clear();
                }
                LinkSpec spec = links[i].spec;
                for (auto& bytes : frames) {
                    if (!links[i].up || rng.unit() < spec.loss) continue;
                    flight.emplace_back(t + spec.delay_ms, i, toward_b, std::move(bytes));
                }
            }
        }
    }

    void tick() {
        for (const auto& node : nodes) {
            (void)node->periodic(0);
        }
        for (int round = 0; round < 3; ++round) {
            collect();
            uint64_t t = mono();
            std::vector<Flight> due;
            std::vector<Flight> keep;
            for (auto& f : flight) {
                if (std::get<0>(f) <= t) {
                    due.push_back(std::move(f));
                } else {
                    keep.push_back(std::move(f));
                }
            }
            flight = std::move(keep);
            for (auto& [at, link_idx, toward_b, bytes] : due) {
                const Link& l = links[link_idx];
                size_t to = toward_b ? l.b : l.a;
                RouterSideId s = toward_b ? l.side_b : l.side_a;
                (void)nodes[to]->rx_packed_from_side(std::span<const uint8_t>(bytes), s);
            }
            for (const auto& node : nodes) {
                (void)node->drain_queues_with_timeout(0);
            }
        }
        now->fetch_add(TICK, std::memory_order_seq_cst);
    }

    void run(uint64_t ms) {
        for (uint64_t i = 0; i < ms / TICK; ++i) tick();
    }

    /// Network time of `node` minus the station's, ms.
    std::optional<int64_t> offset_ms(size_t node) const {
        auto st = nodes[0]->network_time_ms();
        if (!st) return std::nullopt;
        auto mine = nodes[node]->network_time_ms();
        if (!mine) return std::nullopt;
        return static_cast<int64_t>(*mine) - static_cast<int64_t>(*st);
    }

    bool all_within(std::span<const size_t> list, uint64_t ms) const {
        for (size_t n : list) {
            auto o = offset_ms(n);
            if (!(o && unsigned_abs(*o) <= ms)) return false;
        }
        return true;
    }

    /// Runs until every listed node is within `ms` of the station; elapsed ms.
    uint64_t converge(std::span<const size_t> list, uint64_t ms, uint64_t limit_ms) {
        uint64_t start = mono();
        while (mono() - start <= limit_ms) {
            if (all_within(list, ms)) return mono() - start;
            tick();
        }
        std::ostringstream os;
        os << "no convergence within " << limit_ms << " ms: offsets [";
        bool first = true;
        for (size_t n : list) {
            os << (first ? "" : ", ") << "(\"" << names[n] << "\", " << fmt_opt(offset_ms(n)) << ")";
            first = false;
        }
        os << "]";
        panic(os.str());
    }
    uint64_t converge(std::initializer_list<size_t> list, uint64_t ms, uint64_t limit_ms) {
        return converge(std::span<const size_t>(list.begin(), list.size()), ms, limit_ms);
    }

    /// The station operator (or its host clock) sets UTC.
    void station_sets(uint64_t unix_ms) const {
        unwrap(nodes[0]->try_set_local_network_time(PartialNetworkTime::from_unix_ms(unix_ms)), "station_sets");
    }

    std::vector<uint16_t> epochs() const {
        std::vector<uint16_t> out;
        for (const auto& n : nodes) out.push_back(n->network_time_epoch());
        return out;
    }
};

/// GS --Wi-Fi-- GATEWAY --CAN-- ACTUATOR, and GS --radio-- RF --CAN-- FC.
/// The actuator and the flight computer are each one relay away.
inline constexpr size_t GS = 0;
inline constexpr size_t GW = 1;
inline constexpr size_t AB = 2;
inline constexpr size_t RF = 3;
inline constexpr size_t FC = 4;
inline constexpr std::array<size_t, 4> BOARDS{GW, AB, RF, FC};

inline Net field_net(double radio_loss, uint64_t seed) {
    Net net(
        {
            {"GS", station()},
            {"GATEWAY", board()},
            {"ACTUATOR", board()},
            {"RF", board()},
            {"FC", board()},
        },
        seed);
    net.link(GS, GW, WIFI);
    net.link(GW, AB, CAN);
    net.link(GS, RF, LinkSpec{25, radio_loss});
    net.link(RF, FC, CAN);
    return net;
}

/// A station that booted with a stale clock: the whole network follows it.
inline Net synced_on_stale_station(double radio_loss, uint64_t seed) {
    Net net = field_net(radio_loss, seed);
    net.station_sets(UTC + net.mono() - FIELD_OFFSET);
    net.converge(BOARDS, 5, 30'000);
    net.run(20'000);
    return net;
}

/// Use as `ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, label))`.
inline void assert_locked_together(const Net& net, const std::string& label) {
    for (size_t n : BOARDS) {
        auto st = net.nodes[n]->timesync_status().value();
        ASSERT_EQ(st.state, SyncState::Locked) << label << ": " << net.names[n] << " " << fmt_status(st);
        ASSERT_TRUE(unsigned_abs(net.offset_ms(n).value()) <= 5)
            << label << ": " << net.names[n] << " off by " << fmt_opt(net.offset_ms(n)) << " ms";
        ASSERT_TRUE(!st.holding);
    }
    auto epochs = net.epochs();
    bool same = true;
    for (uint16_t e : epochs) same = same && e == epochs[0];
    ASSERT_TRUE(same) << label << ": epochs " << fmt_vec(epochs);
}

inline std::pair<DataType, DataEndpoint> flight_state() {
    sedsnet::test::ensure_common_test_schema();
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    DataType ty = unwrap(config::register_data_type_with_description(
                             "TS_EPOCH_FLIGHT_STATE", "",
                             MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                             std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 16),
                         "register TS_EPOCH_FLIGHT_STATE");
    return {ty, endpoint};
}

/// `Arc::<[u8]>::from([b])`.
inline sedsnet::SharedSlice<uint8_t> one_byte(uint8_t b) { return sedsnet::SharedSlice<uint8_t>::copy_from({b}); }

}  // namespace sedsnet::test::timesync_step_epoch
