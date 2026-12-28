// Port of upstream src/tests/timesync_radio_sim.rs.
//
// Host sim of the AV-bay time sync with real routers: GS (source) over a
// lossy turn-taking radio to RF, RF re-serving FC and PB over CAN. Stamps are
// taken where the firmware takes them (transmit complete at the UART, receive
// at the frame's last byte); what the stamps cannot see is modelled after
// them: modem buffering and waiting for the other station's turn (0..hold ms),
// air time, and loss in each direction. Each board runs on its own crystal.
//
// Porting notes:
// - Upstream's thread-locals (PATH_DESCRIBED, RF_STAMP_EARLY_MS, ...) are
//   `thread_local` here. Rust runs every test on a fresh thread, GoogleTest
//   runs them all on one, so every test starts with `reset_sim_state()`.
// - `#[ignore]` tests are `DISABLED_<name>` (run with
//   `--gtest_also_run_disabled_tests`). The two tests that re-launch the test
//   binary filter on those GoogleTest names.
// - `seed_timesync_nonce` is a test hook: SEDSNET_TEST_HOOKS is defined below.
#ifndef SEDSNET_TEST_HOOKS
#define SEDSNET_TEST_HOOKS 1
#endif

#include <gtest/gtest.h>

#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <limits>
#include <optional>
#include <stdexcept>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "i128_ops.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync/network_time.hpp"
#include "timesync/status.hpp"
#include "timesync_discipline.hpp"

namespace {

using sedsnet::Ok;
using sedsnet::Result;
using sedsnet::router::Clock;
using sedsnet::router::Router;
using sedsnet::router::RouterConfig;
using sedsnet::router::RouterSideId;
using sedsnet::timesync::NetworkTime;
using sedsnet::timesync::PartialNetworkTime;
using sedsnet::timesync::TimeSyncConfig;
using sedsnet::timesync::TimeSyncRole;
using sedsnet::timesync::TimeSyncStatus;
using sedsnet::timesync_discipline::SyncState;
using sedsnet::timesync_discipline::sync_state_is_synced;

using i128n = __int128;
using u128n = unsigned __int128;

i128n to_native(const sedsnet::i128& v) {
    return static_cast<i128n>((static_cast<u128n>(static_cast<uint64_t>(v.hi)) << 64) | v.lo);
}
sedsnet::i128 from_native(i128n v) {
    sedsnet::i128 out;
    out.lo = static_cast<uint64_t>(static_cast<u128n>(v));
    out.hi = static_cast<int64_t>(static_cast<uint64_t>(static_cast<u128n>(v) >> 64));
    return out;
}
u128n unsigned_abs(i128n v) { return v < 0 ? static_cast<u128n>(0) - static_cast<u128n>(v) : static_cast<u128n>(v); }

std::string i128_to_string(i128n v) {
    if (v == 0) return "0";
    bool neg = v < 0;
    u128n u = unsigned_abs(v);
    std::string s;
    while (u != 0) {
        s.push_back(static_cast<char>('0' + static_cast<int>(u % 10)));
        u /= 10;
    }
    if (neg) s.push_back('-');
    std::reverse(s.begin(), s.end());
    return s;
}

/// Rust `{:?}` of an f64 (shortest round-trip, `.0` on integral values).
std::string fmt_f64(double v) {
    if (std::isnan(v)) return "NaN";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    char buf[64];
    for (int prec = 1; prec <= 17; ++prec) {
        std::snprintf(buf, sizeof buf, "%.*g", prec, v);
        if (std::strtod(buf, nullptr) == v) break;
    }
    std::string s(buf);
    if (s.find_first_of(".e") == std::string::npos) s += ".0";
    return s;
}

std::string fmt_bool(bool b) { return b ? "true" : "false"; }

template <class T>
std::string fmt_opt_u64(const std::optional<T>& v) {
    return v ? "Some(" + std::to_string(*v) + ")" : std::string("None");
}

std::string fmt_opt_i128(const std::optional<i128n>& v) {
    return v ? "Some(" + i128_to_string(*v) + ")" : std::string("None");
}

const char* sync_state_name(SyncState s) {
    switch (s) {
        case SyncState::Unsynced:
            return "Unsynced";
        case SyncState::Acquiring:
            return "Acquiring";
        case SyncState::Locked:
            return "Locked";
        case SyncState::Holdover:
            return "Holdover";
    }
    return "?";
}

std::string fmt_status(const TimeSyncStatus& st) {
    return std::string("TimeSyncStatus { state: ") + sync_state_name(st.state) +
           ", stratum: " + std::to_string(st.stratum) + ", error_bound_ns: " + std::to_string(st.error_bound_ns) +
           ", offset_ns: " + std::to_string(st.offset_ns) + ", rate_ppb: " + std::to_string(st.rate_ppb) +
           ", last_sample_age_ms: " + std::to_string(st.last_sample_age_ms) +
           ", is_reference: " + fmt_bool(st.is_reference) + ", epoch: " + std::to_string(st.epoch) +
           ", newest_seen_epoch: " + std::to_string(st.newest_seen_epoch) + ", holding: " + fmt_bool(st.holding) +
           ", steps: " + std::to_string(st.steps) + ", last_step: " + (st.last_step ? "Some(..)" : "None") +
           ", steps_allowed: " + fmt_bool(st.steps_allowed) + " }";
}

constexpr i128n UTC_NS = static_cast<i128n>(1'793'000'000'000'000'000LL);
constexpr uint64_t MS = 1'000'000;

uint64_t local(uint64_t true_ns, int64_t skew_ppm) {
    i128n t = static_cast<i128n>(true_ns);
    return static_cast<uint64_t>(t + t * static_cast<i128n>(skew_ppm) / 1'000'000);
}

class Osc final : public Clock {
public:
    Osc(std::shared_ptr<std::atomic<uint64_t>> now_ns, int64_t skew_ppm)
        : now_ns_(std::move(now_ns)), skew_ppm_(skew_ppm) {}
    uint64_t now_ms() const override { return now_ns() / MS; }
    uint64_t now_ns() const override { return local(now_ns_->load(std::memory_order_seq_cst), skew_ppm_); }

private:
    std::shared_ptr<std::atomic<uint64_t>> now_ns_;
    int64_t skew_ppm_;
};

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    double unit() { return static_cast<double>(next() >> 11) / static_cast<double>(uint64_t{1} << 53); }
};

/// Link conditions.
struct RadioLink {
    /// Loss per frame in each direction.
    double loss;
    /// Probability that a frame waits for the other station's turn after its
    /// UART stamp, and the most it waits (uniform).
    double hold_p;
    double hold_ms;
    /// Fixed path after the stamp (modem, packet close, air), ms.
    double base_ms;
    /// Shortest wait of a held frame, ms (above 0: a held frame never
    /// crosses directly).
    double hold_min_ms;
    /// Only the station's frames wait (it waits for its gap; RF owns the
    /// turns): a one-sided, consistent asymmetry.
    bool station_only;
};

std::string fmt_link(const RadioLink& l) {
    return "RadioLink { loss: " + fmt_f64(l.loss) + ", hold_p: " + fmt_f64(l.hold_p) + ", hold_ms: " +
           fmt_f64(l.hold_ms) + ", base_ms: " + fmt_f64(l.base_ms) + ", hold_min_ms: " + fmt_f64(l.hold_min_ms) +
           ", station_only: " + fmt_bool(l.station_only) + " }";
}

struct NodeDef {
    const char* name;
    int64_t skew;
};
constexpr NodeDef NODES[4] = {{"GS", 0}, {"RF", 160}, {"FC", -90}, {"PB", 45}};
constexpr size_t NODES_LEN = 4;
constexpr size_t GS = 0;
/// 115200 baud, 10 bits per byte.
constexpr double BYTE_UART_MS = 10.0 / 115.2;

thread_local bool PATH_DESCRIBED = true;
/// RF's radio stamps taken this much too early (ms): (t1 transmit, t4 receive).
thread_local std::pair<double, double> RF_STAMP_EARLY_MS{0.0, 0.0};
/// FC's CAN stamps taken this much too early (ms): (t1 transmit, t4 receive),
/// and the stamping uncertainty FC describes for its CAN side (ms, 0: none).
thread_local std::tuple<double, double, double> FC_CAN_STAMP_EARLY_MS{0.0, 0.0, 0.0};
/// The GS host clock's error (ns): what the GS sets its network time to
/// each second is UTC plus this.
thread_local i128n GS_HOST_OFFSET_NS = 0;

/// Rust gives every test a fresh thread (fresh thread-locals); GoogleTest
/// runs them on one.
void reset_sim_state() {
    PATH_DESCRIBED = true;
    RF_STAMP_EARLY_MS = {0.0, 0.0};
    FC_CAN_STAMP_EARLY_MS = {0.0, 0.0, 0.0};
    GS_HOST_OFFSET_NS = 0;
}

constexpr size_t FC = 2;
constexpr size_t RF = 1;

/// RF radio stamp at local `ns`, moved early (negative: late) by the bias.
uint64_t rf_stamp(size_t node, bool radio, bool receive, uint64_t ns) {
    if (node == FC && !radio) {
        auto [t1, t4, unused] = FC_CAN_STAMP_EARLY_MS;
        (void)unused;
        return static_cast<uint64_t>(static_cast<int64_t>(ns) -
                                     static_cast<int64_t>((receive ? t4 : t1) * 1e6));
    }
    if (node != RF || !radio) {
        return ns;
    }
    auto [t1, t4] = RF_STAMP_EARLY_MS;
    return static_cast<uint64_t>(static_cast<int64_t>(ns) - static_cast<int64_t>((receive ? t4 : t1) * 1e6));
}

/// Upstream `crate::tests::CommonSchemaOnly` / `common_test_schema_only`:
/// only the common fixture's types and endpoints (internal ones stay) while
/// alive; the saved registry is merged back on drop.
class CommonSchemaOnly {
public:
    CommonSchemaOnly() {
        sedsnet::test::ensure_common_test_schema();
        auto fixture = sedsnet::config::schema_snapshot_from_json_str(
            sedsnet::test::read_file(sedsnet::test::data_path("legacy-test-schema.json")));
        if (fixture.is_err()) std::abort();
        saved_ = sedsnet::config::export_schema();
        for (const auto& ty : saved_.types) {
            bool keep = std::any_of(fixture.value().types.begin(), fixture.value().types.end(),
                                    [&](const auto& f) { return f.id == ty.id; });
            if (!keep) {
                // Internal types refuse removal and stay, as in every run.
                (void)sedsnet::config::remove_data_type(ty.id);
            }
        }
        for (const auto& ep : saved_.endpoints) {
            bool keep = std::any_of(fixture.value().endpoints.begin(), fixture.value().endpoints.end(),
                                    [&](const auto& f) { return f.id == ep.id; });
            if (!keep) {
                (void)sedsnet::config::remove_endpoint(ep.id);
            }
        }
    }
    ~CommonSchemaOnly() { (void)sedsnet::config::merge_owned_schema_snapshot(std::move(saved_)); }
    CommonSchemaOnly(const CommonSchemaOnly&) = delete;
    CommonSchemaOnly& operator=(const CommonSchemaOnly&) = delete;

private:
    sedsnet::config::OwnedRuntimeSchemaSnapshot saved_;
};

using Outbox = std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>;

/// (node, side, radio, outbox)
struct Side {
    size_t node;
    RouterSideId side;
    bool radio;
    Outbox out;
};

struct Flight {
    uint64_t at;
    size_t to;
    std::vector<uint8_t> bytes;
};

TimeSyncConfig cfg(bool source, uint64_t request_ms, uint64_t announce_ms) {
    TimeSyncConfig c;
    c.role = source ? TimeSyncRole::Source : TimeSyncRole::Consumer;
    c.priority = source ? 50 : 100;
    c.source_timeout_ms = 5'000;
    c.announce_interval_ms = announce_ms;
    c.request_interval_ms = request_ms;
    c.consumer_promotion_enabled = true;
    c.max_slew_ppm = 50'000;
    return c;
}

class Net {
public:
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::vector<std::shared_ptr<Router>> nodes;
    /// (node, side) of every side; outbox per side.
    std::vector<Side> sides;
    /// In flight: (arrival true ns, to side index, bytes).
    std::vector<Flight> flight;
    Rng rng;
    RadioLink link;

private:
    /// Discovery traffic shares the radio's air time and carries the whole
    /// registry; keep it what it is when the case runs alone. Declared last:
    /// built before the routers (constructor body), dropped first like
    /// upstream's first field.
    CommonSchemaOnly schema_;

public:
    Net(RadioLink link_, uint64_t seed)
        : now(std::make_shared<std::atomic<uint64_t>>(5'000'000'000ULL)), rng{seed | 1}, link(link_) {
        for (size_t i = 0; i < NODES_LEN; ++i) {
            // The GS defaults (1 s); the boards' firmware intervals (2 s).
            TimeSyncConfig ts = i == GS ? cfg(true, 1'000, 1'000) : cfg(false, 2'000, 2'000);
            nodes.push_back(Router::new_with_clock(RouterConfig().with_sender(NODES[i].name).with_timesync(ts),
                                                   std::make_unique<Osc>(now, NODES[i].skew)));
        }
        add_side(GS, true);   // 0: GS radio
        add_side(RF, true);   // 1: RF radio
        add_side(RF, false);  // 2: RF CAN
        add_side(2, false);   // 3: FC CAN
        add_side(3, false);   // 4: PB CAN
        if (PATH_DESCRIBED) {
            // RF describes its radio path: air plus receiving UART per byte.
            auto byte_ns = static_cast<uint32_t>(1e6 / 8.0 + BYTE_UART_MS * 1e6);
            nodes[RF]->set_side_timesync_path(sides[1].side, byte_ns, 0);
        }
        // RF knows its radio path's physical minimum one-way delay: the fixed
        // path after the stamps plus 20 B of air framing (a true lower bound).
        auto min_ns = static_cast<uint32_t>((link.base_ms + 20.0 / 8.0) * 1e6);
        nodes[RF]->set_side_timesync_min_delay(sides[1].side, min_ns);
        double fc_can_stamp_ms = std::get<2>(FC_CAN_STAMP_EARLY_MS);
        if (fc_can_stamp_ms > 0.0) {
            nodes[FC]->set_side_timesync_stamp_uncertainty(sides[3].side,
                                                           static_cast<uint32_t>(fc_can_stamp_ms * 1e6));
        }
    }

    void add_side(size_t node, bool radio) {
        Outbox out = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
        Outbox tx = out;
        RouterSideId side = nodes[node]->add_side_packed(
            radio ? "radio" : "can", [tx](std::span<const uint8_t> b) -> Result<void> {
                std::lock_guard<std::mutex> g(tx->first);
                tx->second.emplace_back(b.begin(), b.end());
                return Ok();
            });
        sides.push_back(Side{node, side, radio, out});
    }

    uint64_t true_ns() const { return now->load(std::memory_order_seq_cst); }

    uint64_t local_ns(size_t node, uint64_t true_ns_) const { return local(true_ns_, NODES[node].skew); }

    void step() {
        uint64_t t = true_ns();
        if (t % 1'000'000'000ULL < MS) {
            i128n offset = GS_HOST_OFFSET_NS;
            auto gs = NetworkTime::from_unix_ns(from_native(UTC_NS + static_cast<i128n>(t) + offset));
            if (!gs) throw std::runtime_error("called `Option::unwrap()` on a `None` value");
            nodes[GS]->set_local_network_time(PartialNetworkTime::from(*gs));
        }
        for (const auto& node : nodes) {
            (void)node->periodic(0);
        }
        for (size_t from = 0; from < sides.size(); ++from) {
            size_t node = sides[from].node;
            RouterSideId side = sides[from].side;
            bool radio = sides[from].radio;
            Outbox out = sides[from].out;
            std::vector<std::vector<uint8_t>> taken;
            {
                std::lock_guard<std::mutex> g(out->first);
                taken = std::move(out->second);
                out->second.clear();
            }
            for (auto& b : taken) {
                // Transmit complete at the UART (radio) or the CAN controller.
                nodes[node]->note_frame_sent(side, b, rf_stamp(node, radio, false, local_ns(node, t)));
                if (radio) {
                    size_t to = from == 0 ? 1 : 0;
                    if (rng.unit() < link.loss) {
                        continue;
                    }
                    // Air time plus the receiving UART per byte (store and
                    // forward), 20 B of air framing.
                    double ms = link.base_ms + (static_cast<double>(b.size()) + 20.0) / 8.0 +
                                static_cast<double>(b.size()) * BYTE_UART_MS;
                    if ((!link.station_only || from == 0) && rng.unit() < link.hold_p) {
                        ms += link.hold_min_ms + rng.unit() * (link.hold_ms - link.hold_min_ms);
                    }
                    flight.push_back(Flight{t + static_cast<uint64_t>(ms * static_cast<double>(MS)), to, std::move(b)});
                } else {
                    // One CAN bus: every other CAN side hears it 0.2..1.2 ms later.
                    for (size_t to = 2; to < sides.size(); ++to) {
                        if (to != from) {
                            uint64_t us = 200 + rng.next() % 1'000;
                            flight.push_back(Flight{t + us * 1'000, to, b});
                        }
                    }
                }
            }
        }
        uint64_t next = t + MS;
        std::vector<Flight> due;
        std::vector<Flight> keep;
        for (auto& f : flight) {
            if (f.at < next) {
                due.push_back(std::move(f));
            } else {
                keep.push_back(std::move(f));
            }
        }
        flight = std::move(keep);
        std::stable_sort(due.begin(), due.end(), [](const Flight& a, const Flight& b) { return a.at < b.at; });
        for (const auto& f : due) {
            size_t node = sides[f.to].node;
            RouterSideId side = sides[f.to].side;
            bool radio = sides[f.to].radio;
            // Receive stamp at the frame's last byte.
            uint64_t rx_ns = rf_stamp(node, radio, true, local_ns(node, f.at));
            (void)nodes[node]->rx_packed_from_side_at(f.bytes, side, rx_ns);
            (void)nodes[node]->drain_queues_with_timeout(0);
        }
        now->store(next, std::memory_order_seq_cst);
    }

    std::optional<i128n> error_ns(size_t node) const {
        auto n = nodes[node]->network_time_ns();
        if (!n) return std::nullopt;
        return to_native(*n) - (UTC_NS + static_cast<i128n>(true_ns()));
    }
};

/// Per board: |error| p50/p95/max (ms), and how often the reported error
/// bound was smaller than the real error while synced.
struct Stats {
    const char* name;
    double p50_ms;
    double p95_ms;
    double max_ms;
    double synced_fraction;
    size_t bound_violations;
    double bound_p50_ms;
};

std::string fmt_stats(const Stats& s) {
    return std::string("Stats { name: \"") + s.name + "\", p50_ms: " + fmt_f64(s.p50_ms) +
           ", p95_ms: " + fmt_f64(s.p95_ms) + ", max_ms: " + fmt_f64(s.max_ms) +
           ", synced_fraction: " + fmt_f64(s.synced_fraction) +
           ", bound_violations: " + std::to_string(s.bound_violations) + ", bound_p50_ms: " + fmt_f64(s.bound_p50_ms) +
           " }";
}

std::vector<Stats> run(RadioLink link, uint64_t warm_s, uint64_t measure_s, uint64_t seed) {
    Net net(link, seed);
    for (uint64_t i = 0; i < warm_s * 1'000; ++i) {
        net.step();
    }
    std::vector<std::vector<double>> errs(NODES_LEN);
    std::vector<std::vector<double>> bounds(NODES_LEN);
    std::vector<size_t> synced(NODES_LEN, 0);
    std::vector<size_t> violations(NODES_LEN, 0);
    size_t samples = 0;
    for (uint64_t i = 0; i < measure_s * 1'000; ++i) {
        net.step();
        if (i % 100 != 0) {
            continue;
        }
        samples += 1;
        for (size_t node = 1; node < NODES_LEN; ++node) {
            auto err = net.error_ns(node);
            if (!err) {
                continue;
            }
            errs[node].push_back(static_cast<double>(unsigned_abs(*err)) / 1e6);
            if (auto st = net.nodes[node]->timesync_status()) {
                if (sync_state_is_synced(st->state)) {
                    synced[node] += 1;
                }
                if (st->error_bound_ns != UINT64_MAX) {
                    bounds[node].push_back(static_cast<double>(st->error_bound_ns) / 1e6);
                    // Any reported bound, locked or not, must cover the error.
                    if (static_cast<u128n>(st->error_bound_ns) < unsigned_abs(*err)) {
                        violations[node] += 1;
                    }
                }
            }
        }
    }
    auto pct = [](std::vector<double>& v, double p) -> double {
        if (v.empty()) {
            return NAN;
        }
        std::sort(v.begin(), v.end());
        return v[static_cast<size_t>(static_cast<double>(v.size() - 1) * p)];
    };
    std::vector<Stats> out;
    for (size_t node = 1; node < NODES_LEN; ++node) {
        Stats s{};
        s.name = NODES[node].name;
        s.p50_ms = pct(errs[node], 0.5);
        s.p95_ms = pct(errs[node], 0.95);
        s.max_ms = pct(errs[node], 1.0);
        s.synced_fraction = static_cast<double>(synced[node]) / static_cast<double>(std::max<size_t>(samples, 1));
        s.bound_violations = violations[node];
        s.bound_p50_ms = pct(bounds[node], 0.5);
        out.push_back(s);
    }
    return out;
}

void report(const char* label, const std::vector<Stats>& stats) {
    for (const auto& s : stats) {
        std::printf(
            "%s %2s: |err| p50 %7.3f p95 %7.3f max %8.3f ms; synced %5.1f%%; reported bound p50 %7.3f ms; bound < err "
            "%zu\n",
            label, s.name, s.p50_ms, s.p95_ms, s.max_ms, s.synced_fraction * 100.0, s.bound_p50_ms, s.bound_violations);
    }
    std::fflush(stdout);
}

constexpr RadioLink CLEAN{
    /*loss*/ 0.0, /*hold_p*/ 0.5, /*hold_ms*/ 200.0, /*base_ms*/ 20.0, /*hold_min_ms*/ 0.0, /*station_only*/ false};
constexpr RadioLink LOSSY{0.3, 0.5, 200.0, 20.0, 0.0, false};

constexpr RadioLink with_loss(RadioLink l, double loss) {
    l.loss = loss;
    return l;
}
constexpr RadioLink with_hold_p(RadioLink l, double hold_p) {
    l.hold_p = hold_p;
    return l;
}

/// Every frame waits 20..200 ms after its stamps: no exchange ever crosses
/// directly. `STATION_WAITS` makes it one-sided: only the station's frames
/// wait (consistent asymmetry the samples cannot reveal by disagreeing).
constexpr RadioLink EVERY_WAITS = [] {
    RadioLink l = CLEAN;
    l.hold_p = 1.0;
    l.hold_min_ms = 20.0;
    return l;
}();
constexpr RadioLink STATION_WAITS = [] {
    RadioLink l = EVERY_WAITS;
    l.station_only = true;
    return l;
}();

using ShortBound = std::vector<std::tuple<const char*, size_t, size_t>>;

std::string fmt_short_bound(const ShortBound& res) {
    std::string s = "[";
    for (size_t i = 0; i < res.size(); ++i) {
        if (i) s += ", ";
        s += std::string("(\"") + std::get<0>(res[i]) + "\", " + std::to_string(std::get<1>(res[i])) + ", " +
             std::to_string(std::get<2>(res[i])) + ")";
    }
    return s + "]";
}

bool any_short(const ShortBound& res) {
    return std::any_of(res.begin(), res.end(), [](const auto& r) { return std::get<1>(r) != 0; });
}

/// Every 100 ms from boot, per board: samples reported synced (locked or
/// holdover) with a bound below the real error. The honest report the boards
/// owe: a bound that covers the error, or not synced.
std::pair<ShortBound, uint64_t> synced_with_short_bound(RadioLink link, uint64_t seconds, uint64_t seed) {
    Net net(link, seed);
    ShortBound out;
    for (size_t n = 1; n < NODES_LEN; ++n) out.emplace_back(NODES[n].name, 0, 0);
    for (uint64_t i = 0; i < seconds * 1'000; ++i) {
        net.step();
        if (i % 100 != 0) {
            continue;
        }
        for (size_t node = 1; node < NODES_LEN; ++node) {
            auto err = net.error_ns(node);
            auto st = net.nodes[node]->timesync_status();
            if (!err || !st) {
                continue;
            }
            if (sync_state_is_synced(st->state)) {
                std::get<2>(out[node - 1]) += 1;
                if (static_cast<u128n>(st->error_bound_ns) < unsigned_abs(*err)) {
                    if (std::get<1>(out[node - 1]) == 0) {
                        std::printf("first short bound: %s at %.1f s err %.3f ms bound %.3f ms %s\n",
                                    NODES[node].name, static_cast<double>(i) / 1e3,
                                    static_cast<double>(*err) / 1e6, static_cast<double>(st->error_bound_ns) / 1e6,
                                    sync_state_name(st->state));
                    }
                    std::get<1>(out[node - 1]) += 1;
                }
            }
        }
    }
    return {out, net.nodes[RF]->export_runtime_stats().timesync_sub_minimum_rejects};
}

/// Returns RF's sub-minimum rejections over all runs (through `rejects_out`).
void assert_honest_with_rf_stamps_early(double t1_ms, double t4_ms, uint64_t* rejects_out) {
    RF_STAMP_EARLY_MS = {t1_ms, t4_ms};
    std::vector<std::string> failures;
    uint64_t rejects = 0;
    const std::pair<const char*, RadioLink> links[] = {{"0%", CLEAN}, {"30%", LOSSY}};
    for (const auto& [label, link] : links) {
        for (uint64_t seed : {uint64_t{0x5eed}, uint64_t{0x9e3779b9}, uint64_t{7}}) {
            auto [res, rf_rejects] = synced_with_short_bound(link, 300, seed);
            rejects += rf_rejects;
            std::printf(
                "t1 early %s ms, t4 early %s ms, %s seed %llu: (board, synced with bound < error, synced samples) %s, RF "
                "sub-minimum rejects %llu\n",
                fmt_f64(t1_ms).c_str(), fmt_f64(t4_ms).c_str(), label, static_cast<unsigned long long>(seed),
                fmt_short_bound(res).c_str(), static_cast<unsigned long long>(rf_rejects));
            std::fflush(stdout);
            if (any_short(res)) {
                failures.push_back(std::string("(\"") + label + "\", " + std::to_string(seed) + ", " +
                                   fmt_short_bound(res) + ")");
            }
        }
    }
    RF_STAMP_EARLY_MS = {0.0, 0.0};
    std::string joined;
    for (size_t i = 0; i < failures.size(); ++i) joined += (i ? ", " : "") + failures[i];
    ASSERT_TRUE(failures.empty()) << "synced with a bound below the real error: [" << joined << "]";
    *rejects_out = rejects;
}

std::string join_failures(const std::vector<std::string>& failures) {
    std::string joined = "[";
    for (size_t i = 0; i < failures.size(); ++i) joined += (i ? ", " : "") + failures[i];
    return joined + "]";
}

/// 50% loss each way, seed 11: an early fit on lossy samples learns a rate
/// near 2% while the true one is -0.016%. Every reported bound, Acquiring
/// included, must cover the real error from boot: the frequency uncertainty
/// may not be capped below the rate the fit could be wrong by.
void heavy_loss_scenario() {
    auto stats = run(with_loss(LOSSY, 0.5), 0, 420, 11 * uint64_t{0x9e3779b9});
    report("50% seed 11", stats);
    for (const auto& s : stats) {
        ASSERT_EQ(s.bound_violations, 0u) << fmt_stats(s);
    }
}

void station_steps_scenario() {
    constexpr i128n H = 3'600'000'000'000LL;
    const i128n field = -(3 * H + 49 * static_cast<i128n>(60'000'000'000LL));
    const std::tuple<const char*, RadioLink, uint64_t> cases[] = {{"0%", CLEAN, 0x5eed},
                                                                   {"30%", LOSSY, 0x278dde6e4ULL}};
    for (const auto& [label, link, seed] : cases) {
        GS_HOST_OFFSET_NS = field;
        Net net(link, seed);
        for (int i = 0; i < 60'000; ++i) {
            net.step();
        }
        const std::pair<const char*, i128n> steps[] = {{"+3h49m", 0}, {"-4h", -4 * H}};
        for (const auto& [step, offset] : steps) {
            GS_HOST_OFFSET_NS = offset;
            auto rel = [](const Net& n_, size_t n) -> std::optional<i128n> {
                auto a = n_.nodes[n]->network_time_ns();
                if (!a) return std::nullopt;
                auto g = n_.nodes[GS]->network_time_ns();
                if (!g) return std::nullopt;
                return to_native(*a) - to_native(*g);
            };
            auto within = [&](const Net& n_, u128n ns) {
                for (size_t n = 1; n < NODES_LEN; ++n) {
                    auto e = rel(n_, n);
                    if (!(e && unsigned_abs(*e) <= ns)) return false;
                }
                return true;
            };
            std::optional<uint64_t> coarse;
            std::optional<uint64_t> fine;
            size_t violations = 0;
            for (uint64_t i = 0; i < 40'000; ++i) {
                net.step();
                if (!coarse && within(net, 50'000'000)) {
                    coarse = i;
                }
                if (!fine && within(net, 5'000'000)) {
                    fine = i;
                }
                if (i % 100 == 0) {
                    for (size_t n = 1; n < NODES_LEN; ++n) {
                        auto err = rel(net, n);
                        auto st = net.nodes[n]->timesync_status();
                        if (!err || !st) {
                            continue;
                        }
                        // Every bound a board reports in the GS's epoch covers
                        // its real error to the GS. (A board still in the old
                        // epoch, until it hears of the step, bounds its error to
                        // the old time base.)
                        if (st->epoch == net.nodes[GS]->network_time_epoch() && st->error_bound_ns != UINT64_MAX &&
                            static_cast<u128n>(st->error_bound_ns) < unsigned_abs(*err)) {
                            violations += 1;
                        }
                    }
                }
            }
            std::printf("%s %s: every board within 50 ms after %s ms, within 5 ms after %s ms; bound < error %zu\n",
                        label, step, fmt_opt_u64(coarse).c_str(), fmt_opt_u64(fine).c_str(), violations);
            std::fflush(stdout);
            ASSERT_TRUE(coarse && *coarse <= 3'000) << label << " " << step << ": coarse " << fmt_opt_u64(coarse);
            ASSERT_TRUE(fine && *fine <= 30'000) << label << " " << step << ": fine " << fmt_opt_u64(fine);
            ASSERT_EQ(violations, 0u) << label << " " << step;
            uint16_t gs_epoch = net.nodes[GS]->network_time_epoch();
            for (size_t n = 1; n < NODES_LEN; ++n) {
                const char* name = NODES[n].name;
                auto st = net.nodes[n]->timesync_status();
                ASSERT_TRUE(st.has_value()) << "called `Option::unwrap()` on a `None` value";
                ASSERT_TRUE(sync_state_is_synced(st->state)) << label << " " << step << " " << name << ": "
                                                             << fmt_status(*st);
                ASSERT_EQ(st->epoch, gs_epoch) << label << " " << step << " " << name;
            }
        }
        GS_HOST_OFFSET_NS = 0;
    }
}

// --- process helpers for the tests that re-launch the test binary ---

std::string current_exe() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    buf.resize(std::strlen(buf.c_str()));
    return buf;
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(n));
#endif
}

/// Runs `env... <this binary> args...`, returning (success, stdout).
std::pair<bool, std::string> run_self(const std::string& env, const std::string& args) {
    std::string cmd = env + " '" + current_exe() + "' " + args + " 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) throw std::runtime_error("run self: popen failed");
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) text.append(buf, n);
    int status = pclose(p);
    bool ok = status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return {ok, text};
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            if (start < text.size()) out.push_back(text.substr(start));
            break;
        }
        out.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

template <class T>
std::optional<T> env_parse(const char* name) {
    const char* v = std::getenv(name);
    if (!v || !*v) return std::nullopt;
    char* end = nullptr;
    errno = 0;
    T out;
    if constexpr (std::is_floating_point_v<T>) {
        out = std::strtod(v, &end);
    } else {
        if (*v == '-') return std::nullopt;
        unsigned long long x = std::strtoull(v, &end, 10);
        if (x > std::numeric_limits<T>::max()) return std::nullopt;
        out = static_cast<T>(x);
    }
    if (errno != 0 || !end || *end != '\0') return std::nullopt;
    return out;
}

}  // namespace

/// 0% loss with turn-taking holds: RF, FC and PB within 3 ms p95, and the
/// reported bound never below the real error.
TEST(TimesyncRadioSim, radio_sim_clean_link) {
    reset_sim_state();
    auto stats = run(CLEAN, 120, 180, 0x5eed);
    report("0%", stats);
    for (const auto& s : stats) {
        ASSERT_TRUE(s.synced_fraction > 0.9) << fmt_stats(s);
    }
    for (const auto& s : stats) {
        ASSERT_TRUE(s.p95_ms <= 3.0) << fmt_stats(s);
        ASSERT_EQ(s.bound_violations, 0u) << fmt_stats(s);
    }
}

/// 30% loss each way with turn-taking holds: a stated bound, and the
/// reported bound never below the real error.
TEST(TimesyncRadioSim, radio_sim_lossy_link) {
    reset_sim_state();
    auto stats = run(LOSSY, 120, 180, 0x5eed);
    report("30%", stats);
    for (const auto& s : stats) {
        ASSERT_TRUE(s.p95_ms <= 5.0) << fmt_stats(s);
        ASSERT_EQ(s.bound_violations, 0u) << fmt_stats(s);
    }
}

/// Every frame waits 0..200 ms for a turn after its stamps: no exchange ever
/// crosses directly, so there is no evidence for a tight bound. The bound must
/// never be below the real error (it widens and the boards report Acquiring).
TEST(TimesyncRadioSim, radio_sim_every_frame_waits) {
    reset_sim_state();
    const std::pair<const char*, RadioLink> cases[] = {
        {"0% every waits", EVERY_WAITS},
        {"30% every waits", with_loss(EVERY_WAITS, 0.3)},
        {"0% station waits", STATION_WAITS},
        {"30% station waits", with_loss(STATION_WAITS, 0.3)},
    };
    for (const auto& [label, link] : cases) {
        for (uint64_t seed : {uint64_t{0x5eed}, uint64_t{0x9e3779b9}}) {
            auto stats = run(link, 120, 180, seed);
            report(label, stats);
            for (const auto& s : stats) {
                ASSERT_EQ(s.bound_violations, 0u) << fmt_link(link) << " seed " << seed << " " << fmt_stats(s);
            }
        }
    }
}

/// A downstream board inherits an honest bound from a biased upstream: RF's
/// receive stamp early by 6..12 ms (small enough that RF may still lock on a
/// widened bound), FC and PB syncing to RF over CAN. Neither may report itself
/// synced with a bound below its real error, and the propagation is
/// exercised: they do lock on RF's (honest, wider) bound.
TEST(TimesyncRadioSim, radio_sim_downstream_inherits_honest_bound_from_biased_rf) {
    reset_sim_state();
    size_t downstream_synced = 0;
    // At 20 ms a few loss patterns lock RF on a bound below its error with
    // either the SEDSnet 6.0.3 or 7 frame sizes (3 of 80 seeded runs each,
    // identical counts): a stamp that far off is not covered.
    for (double t4_ms : {6.0, 12.0}) {
        RF_STAMP_EARLY_MS = {0.0, t4_ms};
        std::vector<std::string> failures;
        const std::pair<const char*, RadioLink> links[] = {{"0%", CLEAN}, {"30%", LOSSY}};
        for (const auto& [label, link] : links) {
            for (uint64_t seed : {uint64_t{0x5eed}, uint64_t{0x9e3779b9}, uint64_t{7}}) {
                auto [res, rejects] = synced_with_short_bound(link, 300, seed);
                std::printf("RF t4 early %s ms, %s seed %llu: %s, RF sub-minimum rejects %llu\n",
                            fmt_f64(t4_ms).c_str(), label, static_cast<unsigned long long>(seed),
                            fmt_short_bound(res).c_str(), static_cast<unsigned long long>(rejects));
                std::fflush(stdout);
                downstream_synced += std::get<2>(res[1]) + std::get<2>(res[2]);
                if (any_short(res)) {
                    failures.push_back("(" + fmt_f64(t4_ms) + ", \"" + label + "\", " + std::to_string(seed) + ", " +
                                       fmt_short_bound(res) + ")");
                }
            }
        }
        RF_STAMP_EARLY_MS = {0.0, 0.0};
        ASSERT_TRUE(failures.empty()) << "synced with a bound below the real error: " << join_failures(failures);
    }
    ASSERT_TRUE(downstream_synced > 0) << "FC/PB never locked: the propagation was not exercised";
}

/// FC's own CAN stamps off: early by 0.5 ms within the stamping uncertainty
/// FC describes for its CAN side (the bound must carry it), and by 1.5 ms
/// and 5 ms with nothing described (a round trip shorter than the turnaround
/// or than zero proves the stamp wrong; it must not tighten the bound).
TEST(TimesyncRadioSim, radio_sim_can_leg_stamp_error_stays_honest) {
    reset_sim_state();
    const std::pair<double, double> cases[] = {{0.5, 0.5}, {1.5, 0.0}, {5.0, 0.0}};
    for (const auto& [t4_ms, described_ms] : cases) {
        FC_CAN_STAMP_EARLY_MS = {0.0, t4_ms, described_ms};
        std::vector<std::string> failures;
        const std::pair<const char*, RadioLink> links[] = {{"0%", CLEAN}, {"30%", LOSSY}};
        for (const auto& [label, link] : links) {
            for (uint64_t seed : {uint64_t{0x5eed}, uint64_t{0x9e3779b9}, uint64_t{7}}) {
                auto res = synced_with_short_bound(link, 300, seed).first;
                std::printf("FC CAN t4 early %s ms (described %s ms), %s seed %llu: %s\n", fmt_f64(t4_ms).c_str(),
                            fmt_f64(described_ms).c_str(), label, static_cast<unsigned long long>(seed),
                            fmt_short_bound(res).c_str());
                std::fflush(stdout);
                if (any_short(res)) {
                    failures.push_back("(" + fmt_f64(t4_ms) + ", \"" + label + "\", " + std::to_string(seed) + ", " +
                                       fmt_short_bound(res) + ")");
                }
            }
        }
        FC_CAN_STAMP_EARLY_MS = {0.0, 0.0, 0.0};
        ASSERT_TRUE(failures.empty()) << "synced with a bound below the real error: " << join_failures(failures);
    }
}

/// RF's transmit stamp (t1) 38 ms early: the round trip looks 38 ms longer
/// and the phase 19 ms ahead. At every sample each board's bound covers its
/// real error or the board does not report itself synced. 38 ms late (the
/// round trip looks shorter, like an early t4) must stay honest too.
TEST(TimesyncRadioSim, radio_sim_rf_t1_stamped_38ms_early_stays_honest) {
    reset_sim_state();
    uint64_t rejects = 0;
    ASSERT_NO_FATAL_FAILURE(assert_honest_with_rf_stamps_early(38.0, 0.0, &rejects));
    ASSERT_EQ(rejects, 0u) << "a longer round trip proves nothing";
    ASSERT_NO_FATAL_FAILURE(assert_honest_with_rf_stamps_early(-38.0, 0.0, &rejects));
    ASSERT_TRUE(rejects > 0) << "sub-minimum round trips are counted";
}

/// RF's receive stamp (t4) 38 ms early: the round trip looks 38 ms shorter,
/// often below the radio's physical minimum, which proves a stamp is wrong;
/// it must never make a sample look like a direct crossing.
TEST(TimesyncRadioSim, radio_sim_rf_t4_stamped_38ms_early_stays_honest) {
    reset_sim_state();
    uint64_t rejects = 0;
    ASSERT_NO_FATAL_FAILURE(assert_honest_with_rf_stamps_early(0.0, 0.0, &rejects));
    ASSERT_EQ(rejects, 0u) << "true stamps never measure below the minimum";
    ASSERT_NO_FATAL_FAILURE(assert_honest_with_rf_stamps_early(0.0, 38.0, &rejects));
    ASSERT_TRUE(rejects > 0) << "sub-minimum round trips are counted";
}

/// Prints RF's error, bound, rate and sample age over time (diagnosis).
/// (`#[ignore = "host sim trace"]`)
TEST(TimesyncRadioSim, DISABLED_radio_sim_trace) {
    reset_sim_state();
    double loss = env_parse<double>("SIM_LOSS").value_or(0.3);
    double hold_p = env_parse<double>("SIM_HOLD").value_or(0.5);
    uint64_t seed = env_parse<uint64_t>("SIM_SEED").value_or(0x5eed);
    Net net(with_hold_p(with_loss(LOSSY, loss), hold_p), seed);
    for (uint64_t i = 0; i < 300'000; ++i) {
        net.step();
        if (i % 2'000 == 0) {
            auto st = net.nodes[RF]->timesync_status();
            ASSERT_TRUE(st.has_value()) << "called `Option::unwrap()` on a `None` value";
            std::printf(
                "t %5.0fs RF err %9.3f ms bound %9.3f ms state %s rate %8lld ppb offset %9.3f ms age %llu ms epoch %u "
                "steps %u last %s GS epoch %u\n",
                static_cast<double>(i) / 1e3, static_cast<double>(net.error_ns(RF).value_or(0)) / 1e6,
                static_cast<double>(st->error_bound_ns) / 1e6, sync_state_name(st->state),
                static_cast<long long>(st->rate_ppb), static_cast<double>(st->offset_ns) / 1e6,
                static_cast<unsigned long long>(st->last_sample_age_ms), static_cast<unsigned>(st->epoch),
                static_cast<unsigned>(st->steps), st->last_step ? "Some(..)" : "None",
                static_cast<unsigned>(net.nodes[GS]->network_time_epoch()));
        }
    }
    std::fflush(stdout);
}

/// Seeds and harsher links: every frame held (hold_p 1), and RF's radio path
/// undescribed (the 18 B request/response size difference becomes a bias).
/// (`#[ignore = "host sim sweep"]`)
TEST(TimesyncRadioSim, DISABLED_radio_sim_sweep) {
    reset_sim_state();
    size_t worst_violations = 0;
    const std::tuple<const char*, RadioLink, bool, bool> cases[] = {
        {"0% hold .5", CLEAN, true, true},
        {"30% hold .5", LOSSY, true, true},
        {"50% hold .5", with_loss(LOSSY, 0.5), true, true},
        {"0% undescribed", CLEAN, false, true},
        {"30% undescribed", LOSSY, false, true},
        {"0% hold 1", with_hold_p(CLEAN, 1.0), true, true},
        {"30% hold 1", with_hold_p(LOSSY, 1.0), true, true},
    };
    for (const auto& [label, link, described, honest] : cases) {
        PATH_DESCRIBED = described;
        double p95 = 0.0;
        double max = 0.0;
        double bound = 0.0;
        double synced = 1.0;
        for (uint64_t seed = 1; seed <= 6; ++seed) {
            for (const auto& s : run(link, 120, 300, seed * uint64_t{0x9e3779b9})) {
                p95 = std::fmax(p95, s.p95_ms);
                max = std::fmax(max, s.max_ms);
                bound = std::fmax(bound, s.bound_p50_ms);
                synced = std::fmin(synced, s.synced_fraction);
                if (honest) {
                    worst_violations += s.bound_violations;
                }
                if (s.bound_violations > 0 || s.p95_ms > 3.0) {
                    std::printf("%s seed %llu: %s\n", label, static_cast<unsigned long long>(seed),
                                fmt_stats(s).c_str());
                }
            }
        }
        std::printf("%16s: worst p95 %6.3f ms, max %7.3f ms, bound p50 up to %6.3f ms, synced >= %5.1f%%\n", label,
                    p95, max, bound, synced * 100.0);
        std::fflush(stdout);
    }
    PATH_DESCRIBED = true;
    ASSERT_EQ(worst_violations, 0u);
}

/// Reading the time sync status is an observation: a network whose boards'
/// status is read every 100 ms follows exactly the same trajectory as one
/// whose status is never read. Each trajectory runs in a fresh process
/// (the packet nonce counter is process-global, so nets sharing a process
/// diverge whatever they read).
TEST(TimesyncRadioSim, reading_timesync_status_does_not_change_the_trajectory) {
    reset_sim_state();
    auto run_probe = [](bool read) -> std::vector<std::string> {
        auto [ok, text] = run_self(std::string("TRAJECTORY_READ_STATUS=") + (read ? "1" : "0"),
                                   "--gtest_also_run_disabled_tests "
                                   "--gtest_filter=TimesyncRadioSim.DISABLED_timesync_trajectory_probe");
        (void)ok;
        std::vector<std::string> lines;
        for (auto& l : lines_of(text)) {
            if (l.rfind("TRAJ ", 0) == 0) lines.push_back(l);
        }
        EXPECT_TRUE(lines.size() > 20) << "probe produced no trajectory: " << text;
        return lines;
    };
    auto quiet = run_probe(false);
    ASSERT_FALSE(::testing::Test::HasFailure());
    auto watched = run_probe(true);
    ASSERT_FALSE(::testing::Test::HasFailure());
    for (size_t i = 0; i < std::min(quiet.size(), watched.size()); ++i) {
        ASSERT_EQ(quiet[i], watched[i]);
    }
    ASSERT_EQ(quiet.size(), watched.size());
}

/// Helper for [`reading_timesync_status_does_not_change_the_trajectory`]:
/// prints each board's clock error every 10 s, reading every board's status
/// every 100 ms when `TRAJECTORY_READ_STATUS=1`.
/// (`#[ignore = "run by reading_timesync_status_does_not_change_the_trajectory"]`)
TEST(TimesyncRadioSim, DISABLED_timesync_trajectory_probe) {
    reset_sim_state();
    const char* env = std::getenv("TRAJECTORY_READ_STATUS");
    bool read = env != nullptr && std::string(env) == "1";
    const std::pair<RadioLink, uint64_t> cases[] = {
        {with_loss(LOSSY, 0.5), 6 * uint64_t{0x9e3779b9}},
        {LOSSY, 0x5eed},
    };
    for (const auto& [link, seed] : cases) {
        Net net(link, seed);
        for (uint64_t i = 0; i < 240'000; ++i) {
            net.step();
            if (read && i % 100 == 0) {
                for (size_t n = 1; n < NODES_LEN; ++n) {
                    (void)net.nodes[n]->timesync_status();
                }
            }
            if (i % 10'000 == 0) {
                std::string errs = "[";
                for (size_t n = 1; n < NODES_LEN; ++n) {
                    if (n > 1) errs += ", ";
                    errs += fmt_opt_i128(net.error_ns(n));
                }
                errs += "]";
                std::printf("TRAJ %llu %llu %s\n", static_cast<unsigned long long>(seed),
                            static_cast<unsigned long long>(i), errs.c_str());
            }
        }
    }
    std::fflush(stdout);
}

/// The field fault on the AV-bay model (lossy turn-taking radio, RF relaying
/// to FC and PB over CAN, every board on its own crystal): the GS host clock
/// is 3 h 49 min behind, the network syncs to it, then the host clock is
/// corrected (+3 h 49 min) and later wrongly set 4 h back. After each, every
/// board is within 5 ms of the GS within seconds and reports itself synced
/// with an honest bound; nobody is left behind. (Slewed at 5% the first
/// correction took 76 h.)
///
/// Convergence under 30% loss depends on the loss pattern: over 24 seeds
/// about one step in eight takes longer than 30 s, identically with the
/// SEDSnet 6.0.3 and 7 frame sizes. The lossy seed here converges in both.
TEST(TimesyncRadioSim, radio_sim_station_steps_hours_both_ways) {
    reset_sim_state();
    station_steps_scenario();
}

TEST(TimesyncRadioSim, radio_sim_heavy_loss_bound_covers_error_while_acquiring) {
    reset_sim_state();
    heavy_loss_scenario();
}

/// Runs one scenario under the packet nonce sequence named by
/// `SEDS_TEST_NONCE_SEED` (as another test order would leave it).
/// (`#[ignore = "probe run by the seeded sweeps in a fresh process"]`)
TEST(TimesyncRadioSim, DISABLED_radio_sim_seeded_probe) {
    reset_sim_state();
    // Only meaningful when a seeded sweep launches it; a plain run of the
    // ignored tests has nothing to probe.
    const char* seed_text = std::getenv("SEDS_TEST_NONCE_SEED");
    if (seed_text == nullptr) {
        return;
    }
    auto seed = env_parse<uint32_t>("SEDS_TEST_NONCE_SEED");
    ASSERT_TRUE(seed.has_value()) << "called `Result::unwrap()` on an `Err` value";
    sedsnet::packet::seed_packet_nonce(*seed);
    sedsnet::router::seed_timesync_nonce(static_cast<uint16_t>(*seed));
    const char* scenario = std::getenv("SEDS_TEST_SCENARIO");
    if (scenario != nullptr && std::string(scenario) == "heavy_loss") {
        heavy_loss_scenario();
    } else {
        station_steps_scenario();
    }
}

/// Both scenarios under 20 nonce sequences each, every run in a fresh
/// process: their outcome depends on the nonce sequence (frame sizes and
/// receipt IDs), which the order of the other tests in a process sets.
/// (`#[ignore = "about two minutes; run explicitly"]`)
TEST(TimesyncRadioSim, DISABLED_radio_sim_scenarios_hold_under_20_nonce_sequences) {
    reset_sim_state();
    std::vector<std::string> failures;
    for (const char* scenario : {"station_steps", "heavy_loss"}) {
        for (uint32_t i = 0; i < 20; ++i) {
            uint32_t seed = 0xA5C31F27u + i * 0x01017F4Bu;  // wrapping
            auto [ok, text] = run_self(std::string("SEDS_TEST_NONCE_SEED=") + std::to_string(seed) +
                                           " SEDS_TEST_SCENARIO=" + scenario,
                                       "--gtest_also_run_disabled_tests "
                                       "--gtest_filter=TimesyncRadioSim.DISABLED_radio_sim_seeded_probe");
            if (!ok) {
                std::string why;
                for (const auto& l : lines_of(text)) {
                    // GoogleTest reports "Failure" where Rust panics.
                    if (l.find("panicked") != std::string::npos || l.find("assert") != std::string::npos ||
                        l.find("Failure") != std::string::npos) {
                        why = l;
                        break;
                    }
                }
                char hex[16];
                std::snprintf(hex, sizeof hex, "%#x", seed);
                failures.push_back(std::string(scenario) + " seed " + hex + ": " + why);
            }
        }
    }
    std::string joined;
    for (size_t i = 0; i < failures.size(); ++i) joined += (i ? "\n" : "") + failures[i];
    ASSERT_TRUE(failures.empty()) << failures.size() << " of 40 runs failed:\n" << joined;
}
