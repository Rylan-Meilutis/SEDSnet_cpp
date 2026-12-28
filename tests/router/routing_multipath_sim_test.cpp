// Port of upstream src/tests/multipath_sim.rs: two-path load-balancing
// simulation. One peer is reachable over a fast, low-latency link (an
// umbilical: UART/CAN class) and over a slow, high-latency link (a radio).
// Both routers learn both paths through discovery; links model serialization
// rate, propagation latency, a bounded driver queue (a full queue refuses
// with "side tx busy"), loss and outages.
//
// The scenarios measure which path each frame takes, delivery latency, the
// head-of-line stall an in-order consumer would see, throughput and the
// failover gap. The report cases are DISABLED_ (upstream `#[ignore]`); run
// them with --gtest_also_run_disabled_tests.
#include "routing_support.hpp"

#include <gtest/internal/gtest-port.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#include "fec.hpp"
#include "message_meta.hpp"

#if SEDSNET_FEATURE_TIMESYNC && SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

struct LinkSpec {
    /// Serialization rate, bytes per second.
    uint64_t rate_bps;
    /// One-way propagation latency, microseconds.
    uint64_t latency_us;
    /// Frames the driver accepts ahead of the wire before refusing.
    size_t queue_frames;
};

constexpr LinkSpec FAST{11'520, 2'000, 16};
constexpr LinkSpec SLOW{2'400, 60'000, 16};

struct Flight {
    uint64_t depart_us;
    uint64_t arrive_us;
    std::vector<uint8_t> bytes;
};

struct LinkState {
    uint64_t free_at_us = 0;
    std::vector<Flight> flight;
    bool up = true;
    uint64_t sent = 0;
    /// Data-type frames handed to this link: (sim ms, seq).
    std::vector<std::pair<uint64_t, uint64_t>> data_frames;
    /// Frames lost per 1000 while up (deterministic, by frame count).
    uint64_t loss_permille = 0;
};

/// Deterministic per-frame loss draw: a hash of the link's frame count.
uint64_t loss_draw(uint64_t n) {
    uint64_t x = n + 0x9E37'79B9'7F4A'7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58'476D'1CE4'E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D0'49BB'1331'11EBull;
    return (x ^ (x >> 31)) % 1'000;
}

struct Link {
    std::mutex mu;
    LinkSpec spec;
    LinkState state;
};

uint64_t read_seq(std::span<const uint8_t> payload) {
    uint64_t s = 0;
    for (size_t i = 0; i < 8 && i < payload.size(); ++i) s |= static_cast<uint64_t>(payload[i]) << (8 * i);
    return s;
}

struct SimSchema {
    DataType data;
    DataType urgent;
    DataType reverse;
    DataEndpoint ep;
    DataEndpoint reverse_ep;
};

SimSchema sim_schema(const std::string& tag, ReliableMode mode) {
    ensure_common_test_schema();
    // Upstream's cfg(test) registry seeds itself on the first schema query,
    // which here comes after the common fixture is registered: the
    // telemetry_config.test.json part then conflicts and is rejected whole,
    // and only the link-local IPC overlay (SOFTWARE_BUS, IPC_MESSAGE) lands.
    // Reproduce that so the discovery catalog, and with it every frame size
    // and link timing in the simulation, matches upstream's run.
    test::seed_test_schema();
    const DataEndpoint ep = config::register_endpoint("MP_SIM_EP_" + tag, false).value();
    const DataEndpoint reverse_ep = config::register_endpoint("MP_SIM_REV_EP_" + tag, false).value();
    const DataType reverse =
        config::register_data_type_with_description("MP_SIM_REVERSE_" + tag, "multipath sim downlink telemetry",
                                                    MessageElement::Static(40, MessageDataType::UInt8, MessageClass::Data),
                                                    std::span<const DataEndpoint>(&reverse_ep, 1), ReliableMode::None, 100)
            .value();
    const DataType data =
        config::register_data_type_with_description("MP_SIM_DATA_" + tag, "multipath sim stream",
                                                    MessageElement::Static(40, MessageDataType::UInt8, MessageClass::Data),
                                                    std::span<const DataEndpoint>(&ep, 1), mode, 100)
            .value();
    const DataType urgent =
        config::register_data_type_with_description("MP_SIM_URGENT_" + tag, "multipath sim urgent command",
                                                    MessageElement::Static(8, MessageDataType::UInt8, MessageClass::Data),
                                                    std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 250)
            .value();
    (void)set_type_scheduling_class(urgent, -1);
    return {data, urgent, reverse, ep, reverse_ep};
}

struct Got {
    DataType ty;
    uint64_t seq;
    uint64_t at;
};

struct Sim {
    ManualClock now;
    std::array<std::shared_ptr<Router>, 2> nodes;
    /// [node][path] side ids; path 0 = fast, 1 = slow.
    std::array<std::array<RouterSideId, 2>, 2> sides{};
    std::array<std::array<std::shared_ptr<Link>, 2>, 2> links;
    DataType data_ty;
    DataType urgent_ty;
    DataType reverse_ty;
    DataEndpoint ep;
    DataEndpoint reverse_ep;
    /// (type, seq, delivery ms) at node 1.
    std::shared_ptr<std::mutex> got_mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Got>> got = std::make_shared<std::vector<Got>>();
    std::vector<Got> published;
    uint64_t seq = 0;
    /// Node 1 sends downlink telemetry this often (0: never).
    uint64_t reverse_every_ms = 50;

    Sim(const std::string& tag, ReliableMode mode, LinkSpec fast, LinkSpec slow, bool fec = true) {
        const SimSchema schema = sim_schema(tag, mode);
        data_ty = schema.data;
        urgent_ty = schema.urgent;
        reverse_ty = schema.reverse;
        ep = schema.ep;
        reverse_ep = schema.reverse_ep;
        now.set(1'000);
        for (auto& node_links : links) {
            node_links[0] = std::make_shared<Link>();
            node_links[0]->spec = fast;
            node_links[1] = std::make_shared<Link>();
            node_links[1]->spec = slow;
        }
        std::vector<router::EndpointHandler> a_handlers;
        a_handlers.push_back(
            router::EndpointHandler::new_packet_handler(reverse_ep, [](const Packet&) -> Result<void> { return Ok(); }));
        nodes[0] = Router::new_with_clock(RouterConfig::make(std::move(a_handlers)).with_sender("MP_A"), now.boxed());
        auto sink = got;
        auto sink_mu = got_mu;
        auto clock = now;
        std::vector<router::EndpointHandler> b_handlers;
        b_handlers.push_back(router::EndpointHandler::new_packet_handler(
            ep, [sink, sink_mu, clock](const Packet& p) -> Result<void> {
                std::lock_guard<std::mutex> lock(*sink_mu);
                sink->push_back(Got{p.data_type(), read_seq(p.payload()), clock.get()});
                return Ok();
            }));
        nodes[1] = Router::new_with_clock(RouterConfig::make(std::move(b_handlers)).with_sender("MP_B"), now.boxed());
        const DataType data = data_ty;
        for (size_t node = 0; node < 2; ++node) {
            for (size_t path = 0; path < 2; ++path) {
                auto link = links[node][path];
                RouterSideOptions opts;
                opts.reliable_enabled = true;
                if (!fec) opts = opts.with_fec(fec::FecParams::OFF);
                sides[node][path] = nodes[node]->add_side_packed_with_options(
                    path == 0 ? "FAST" : "SLOW",
                    [link, clock, data](std::span<const uint8_t> bytes) -> Result<void> {
                        const uint64_t now_us = clock.get() * 1'000;
                        std::lock_guard<std::mutex> lock(link->mu);
                        const LinkSpec spec = link->spec;
                        LinkState& st = link->state;
                        size_t queued = 0;
                        for (const Flight& f : st.flight) queued += f.depart_us > now_us ? 1 : 0;
                        if (queued >= spec.queue_frames) return Err(TelemetryError::Io("side tx busy"));
                        const uint64_t rate = std::max<uint64_t>(spec.rate_bps, 1);
                        const uint64_t ser = (static_cast<uint64_t>(bytes.size()) * 1'000'000 + rate - 1) / rate;
                        const uint64_t depart = std::max(st.free_at_us, now_us) + ser;
                        st.free_at_us = depart;
                        st.sent += 1;
                        auto info = wire_format::peek_frame_info(bytes);
                        if (info.is_ok() && info.value().envelope.ty == data) {
                            auto pkt = wire_format::unpack_packet(bytes);
                            if (pkt.is_ok()) st.data_frames.emplace_back(now_us / 1'000, read_seq(pkt.value().payload()));
                        }
                        const bool lost = !st.up || (st.loss_permille != 0 && loss_draw(st.sent) < st.loss_permille);
                        if (!lost) {
                            st.flight.push_back(Flight{depart, depart + spec.latency_us, to_vec(bytes)});
                        } else {
                            // Occupies the wire, never arrives.
                            st.flight.push_back(Flight{depart, UINT64_MAX, {}});
                        }
                        return Ok();
                    },
                    opts);
            }
        }
    }

    uint64_t now_ms() const { return now.get(); }

    void set_up(size_t path, bool up) {
        for (auto& node_links : links) {
            std::lock_guard<std::mutex> lock(node_links[path]->mu);
            node_links[path]->state.up = up;
        }
    }

    /// Both directions of `path` lose `permille` of their frames while up.
    void set_loss(size_t path, uint64_t permille) {
        for (auto& node_links : links) {
            std::lock_guard<std::mutex> lock(node_links[path]->mu);
            node_links[path]->state.loss_permille = permille;
        }
    }

    uint64_t publish(DataType ty) {
        seq += 1;
        const size_t len = ty == urgent_ty ? 8 : 40;
        std::vector<uint8_t> payload(len, 0);
        for (size_t i = 0; i < 8; ++i) payload[i] = static_cast<uint8_t>(seq >> (8 * i));
        auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "MP_A", now_ms(),
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)))
                       .value();
        published.push_back(Got{ty, seq, now_ms()});
        (void)nodes[0]->tx_queue(std::move(pkt));
        return seq;
    }

    /// Node 1 publishes one downlink frame toward node 0.
    void publish_reverse() {
        auto pkt = Packet::make(reverse_ty, std::span<const DataEndpoint>(&reverse_ep, 1), "MP_B", now_ms(),
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(40, 0)))
                       .value();
        (void)nodes[1]->tx_queue(std::move(pkt));
    }

    /// One millisecond: service both routers, then deliver due frames.
    void step() {
        if (reverse_every_ms != 0 && now_ms() % reverse_every_ms == 0) publish_reverse();
        for (auto& node : nodes) (void)node->periodic(0);
        const uint64_t now_us = now_ms() * 1'000;
        for (size_t node = 0; node < 2; ++node) {
            for (size_t path = 0; path < 2; ++path) {
                std::vector<std::vector<uint8_t>> due;
                {
                    Link& link = *links[node][path];
                    std::lock_guard<std::mutex> lock(link.mu);
                    std::vector<Flight> kept;
                    for (Flight& f : link.state.flight) {
                        if (f.arrive_us <= now_us) {
                            due.push_back(f.bytes);
                        } else if (f.arrive_us != UINT64_MAX || f.depart_us > now_us) {
                            kept.push_back(std::move(f));
                        }
                    }
                    link.state.flight = std::move(kept);
                }
                const size_t peer = 1 - node;
                for (const auto& bytes : due) (void)nodes[peer]->rx_packed_from_side(bytes, sides[peer][path]);
            }
        }
        for (auto& node : nodes) (void)node->periodic(0);
        now.advance(1);
    }

    void run_ms(uint64_t ms) {
        for (uint64_t i = 0; i < ms; ++i) step();
    }

    /// The application declares both links' rate and latency.
    void declare_links() {
        for (size_t node = 0; node < 2; ++node) {
            for (size_t path = 0; path < 2; ++path) {
                LinkSpec spec;
                {
                    std::lock_guard<std::mutex> lock(links[node][path]->mu);
                    spec = links[node][path]->spec;
                }
                EXPECT_TRUE(nodes[node]
                                ->set_side_link_estimate(sides[node][path], spec.rate_bps,
                                                         static_cast<uint32_t>(spec.latency_us))
                                .is_ok());
            }
        }
    }

    /// Lets discovery learn both paths, then clears the counters.
    void warm_up() { warm_up_for(15'000); }

    void warm_up_for(uint64_t ms) {
        run_ms(ms);
        for (auto& node_links : links) {
            for (auto& link : node_links) {
                std::lock_guard<std::mutex> lock(link->mu);
                link->state.data_frames.clear();
            }
        }
        {
            std::lock_guard<std::mutex> lock(*got_mu);
            got->clear();
        }
        published.clear();
    }

    /// Data frames node 0 handed to each path since warm-up, by seq.
    std::vector<std::pair<uint64_t, uint64_t>> path_frames(size_t path) const {
        std::lock_guard<std::mutex> lock(links[0][path]->mu);
        return links[0][path]->state.data_frames;
    }
};

struct Metrics {
    size_t published = 0;
    size_t delivered = 0;
    size_t fast_frames = 0;
    size_t slow_frames = 0;
    uint64_t p50_ms = 0;
    uint64_t p95_ms = 0;
    uint64_t max_ms = 0;
    /// Mean / max time an in-order consumer holds a frame for an earlier one.
    double hol_mean_ms = 0.0;
    uint64_t hol_max_ms = 0;
    size_t out_of_order = 0;
    /// Longest gap between consecutive deliveries (failover).
    uint64_t max_gap_ms = 0;
    uint64_t throughput_bps = 0;
    /// Deliveries of a frame already delivered.
    size_t duplicates = 0;
};

std::string describe(const Metrics& m) {
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "Metrics { published: %zu, delivered: %zu, fast_frames: %zu, slow_frames: %zu, p50_ms: %llu, "
                  "p95_ms: %llu, max_ms: %llu, hol_mean_ms: %.1f, hol_max_ms: %llu, out_of_order: %zu, "
                  "max_gap_ms: %llu, throughput_bps: %llu, duplicates: %zu }",
                  m.published, m.delivered, m.fast_frames, m.slow_frames, (unsigned long long)m.p50_ms,
                  (unsigned long long)m.p95_ms, (unsigned long long)m.max_ms, m.hol_mean_ms,
                  (unsigned long long)m.hol_max_ms, m.out_of_order, (unsigned long long)m.max_gap_ms,
                  (unsigned long long)m.throughput_bps, m.duplicates);
    return buf;
}

Metrics metrics(const Sim& sim, DataType ty, uint64_t since_ms) {
    std::vector<Got> published;
    for (const Got& p : sim.published) {
        if (p.ty == ty && p.at >= since_ms) published.push_back(p);
    }
    std::vector<Got> got;
    {
        std::lock_guard<std::mutex> lock(*sim.got_mu);
        got = *sim.got;
    }
    std::map<uint64_t, uint64_t> first;
    std::vector<uint64_t> arrival_order;
    size_t duplicates = 0;
    for (const Got& g : got) {
        if (g.ty != ty) continue;
        if (first.count(g.seq) != 0) {
            duplicates += 1;
        } else {
            first.emplace(g.seq, g.at);
            arrival_order.push_back(g.seq);
        }
    }
    std::vector<uint64_t> lat;
    std::vector<uint64_t> hol;
    uint64_t release = 0;
    std::optional<uint64_t> last_delivery;
    uint64_t max_gap = 0;
    uint64_t bytes = 0;
    uint64_t t0 = UINT64_MAX;
    uint64_t t1 = 0;
    for (const Got& p : published) {
        auto it = first.find(p.seq);
        if (it == first.end()) continue;
        const uint64_t got_at = it->second;
        lat.push_back(got_at - p.at);
        release = std::max(release, got_at);
        hol.push_back(release - got_at);
        bytes += 40;
        t0 = std::min(t0, p.at);
        t1 = std::max(t1, got_at);
    }
    std::vector<uint64_t> deliveries;
    for (const Got& p : published) {
        auto it = first.find(p.seq);
        if (it != first.end()) deliveries.push_back(it->second);
    }
    std::sort(deliveries.begin(), deliveries.end());
    for (uint64_t d : deliveries) {
        if (last_delivery) max_gap = std::max(max_gap, d - *last_delivery);
        last_delivery = d;
    }
    size_t ooo = 0;
    for (size_t i = 1; i < arrival_order.size(); ++i) ooo += arrival_order[i] < arrival_order[i - 1] ? 1 : 0;
    std::set<uint64_t> seqs;
    for (const Got& p : published) seqs.insert(p.seq);
    auto count = [&](size_t path) {
        size_t n = 0;
        for (const auto& f : sim.path_frames(path)) n += seqs.count(f.second) != 0 ? 1 : 0;
        return n;
    };
    std::sort(lat.begin(), lat.end());
    auto pct = [&](size_t p) -> uint64_t {
        if (lat.empty()) return 0;
        const size_t index = (lat.size() - 1) * p / 100;
        return index < lat.size() ? lat[index] : 0;
    };
    Metrics m;
    m.published = published.size();
    m.delivered = lat.size();
    m.fast_frames = count(0);
    m.slow_frames = count(1);
    m.p50_ms = pct(50);
    m.p95_ms = pct(95);
    m.max_ms = lat.empty() ? 0 : lat.back();
    if (!hol.empty()) {
        uint64_t sum = 0;
        for (uint64_t h : hol) sum += h;
        m.hol_mean_ms = static_cast<double>(sum) / static_cast<double>(hol.size());
        m.hol_max_ms = *std::max_element(hol.begin(), hol.end());
    }
    m.out_of_order = ooo;
    m.max_gap_ms = max_gap;
    m.throughput_bps = t1 > t0 ? bytes * 1000 / (t1 - t0) : 0;
    m.duplicates = duplicates;
    return m;
}

void report(const std::string& name, const Metrics& m) {
    std::printf(
        "MPSIM %-28s pub %4zu got %4zu fast %4zu slow %4zu | lat p50 %5llu p95 %5llu max %5llu ms | hol mean %7.1f "
        "max %5llu ms ooo %3zu | gap %5llu ms | %6llu B/s | dup %3zu\n",
        name.c_str(), m.published, m.delivered, m.fast_frames, m.slow_frames, (unsigned long long)m.p50_ms,
        (unsigned long long)m.p95_ms, (unsigned long long)m.max_ms, m.hol_mean_ms, (unsigned long long)m.hol_max_ms,
        m.out_of_order, (unsigned long long)m.max_gap_ms, (unsigned long long)m.throughput_bps, m.duplicates);
}

/// Light periodic stream: 20 Hz, well under either link's capacity.
Metrics scenario_light(ReliableMode mode, const std::string& tag, bool declare) {
    Sim sim(tag, mode, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    const uint64_t start = sim.now_ms();
    for (uint64_t i = 0; i < 4'000; ++i) {
        if (i % 50 == 0) sim.publish(sim.data_ty);
        sim.step();
    }
    sim.run_ms(3'000);
    return metrics(sim, sim.data_ty, start);
}

/// Bursts of four frames every 100 ms (the four-packet dispatch example).
Metrics scenario_burst4(ReliableMode mode, const std::string& tag, bool declare) {
    Sim sim(tag, mode, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    const uint64_t start = sim.now_ms();
    for (uint64_t i = 0; i < 4'000; ++i) {
        if (i % 100 == 0) {
            for (int k = 0; k < 4; ++k) sim.publish(sim.data_ty);
        }
        sim.step();
    }
    sim.run_ms(3'000);
    return metrics(sim, sim.data_ty, start);
}

/// Offered load above the fast link alone but within both: two ~56-byte
/// frames every 9 ms (about 12.4 kB/s against 11.5 + 2.4 kB/s).
Metrics scenario_saturate(ReliableMode mode, const std::string& tag, bool declare) {
    Sim sim(tag, mode, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    const uint64_t start = sim.now_ms();
    // Reliable modes saturate for less time: retransmit storms make the
    // baseline's run very long.
    const uint64_t publish_ms = mode == ReliableMode::None ? 4'000 : 1'500;
    for (uint64_t i = 0; i < publish_ms; ++i) {
        if (i % 9 == 0) {
            sim.publish(sim.data_ty);
            sim.publish(sim.data_ty);
        }
        sim.step();
    }
    sim.run_ms(5'000);
    return metrics(sim, sim.data_ty, start);
}

/// 20 Hz stream; the fast path goes dark at 2 s for 3 s, then returns.
std::pair<Metrics, Metrics> scenario_failover(ReliableMode mode, const std::string& tag, bool declare) {
    Sim sim(tag, mode, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    const uint64_t start = sim.now_ms();
    for (uint64_t i = 0; i < 9'000; ++i) {
        if (i == 2'000) sim.set_up(0, false);
        if (i == 5'000) sim.set_up(0, true);
        if (i % 50 == 0) sim.publish(sim.data_ty);
        sim.step();
    }
    sim.run_ms(5'000);
    return {metrics(sim, sim.data_ty, start), metrics(sim, sim.data_ty, start + 6'000)};
}

/// Urgent commands during a saturating bulk stream.
Metrics scenario_urgent(const std::string& tag, bool declare) {
    Sim sim(tag, ReliableMode::None, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    const uint64_t start = sim.now_ms();
    for (uint64_t i = 0; i < 4'000; ++i) {
        if (i % 4 == 0) sim.publish(sim.data_ty);
        if (i % 500 == 250) sim.publish(sim.urgent_ty);
        sim.step();
    }
    sim.run_ms(3'000);
    Metrics m = metrics(sim, sim.urgent_ty, start);
    // Urgent frames counted per path from the raw link logs is not tracked;
    // report deliveries only.
    m.fast_frames = 0;
    m.slow_frames = 0;
    return m;
}

/// The urgent-under-failover load on a prepared, warmed-up `sim`: `burst`
/// stream frames every `every_ms`.
std::pair<Metrics, Metrics> run_urgent_failover(Sim& sim, size_t burst, uint64_t every_ms) {
    const uint64_t start = sim.now_ms();
    for (uint64_t i = 0; i < 9'000; ++i) {
        if (i == 2'000) sim.set_up(0, false);
        if (i == 5'000) sim.set_up(0, true);
        if (i % every_ms == 0) {
            for (size_t k = 0; k < burst; ++k) sim.publish(sim.data_ty);
        }
        if (i % 250 == 125) sim.publish(sim.urgent_ty);
        sim.step();
    }
    sim.run_ms(5'000);
    Metrics urgent = metrics(sim, sim.urgent_ty, start);
    urgent.fast_frames = 0;
    urgent.slow_frames = 0;
    return {urgent, metrics(sim, sim.data_ty, start)};
}

/// Urgent commands while an Ordered stream bursts and the fast path dies
/// (2 s) and returns (5 s): `(urgent, ordered stream)` metrics.
std::pair<Metrics, Metrics> scenario_urgent_ordered_failover(const std::string& tag, bool declare) {
    Sim sim(tag, ReliableMode::Ordered, FAST, SLOW);
    if (declare) sim.declare_links();
    sim.warm_up();
    return run_urgent_failover(sim, 4, 100);
}

/// Urgent commands while a `mode` stream sends `burst` frames every
/// `every_ms` and the fast path dies (2 s) and returns (5 s). `fec`: keep the
/// sides' default packet FEC (`FecParams::AUTO`); otherwise both paths run
/// without it.
std::pair<Metrics, Metrics> scenario_urgent_stream_failover(ReliableMode mode, const std::string& tag, bool declare,
                                                            size_t burst, uint64_t every_ms, bool fec) {
    Sim sim(tag, mode, FAST, SLOW, fec);
    if (declare) sim.declare_links();
    sim.warm_up();
    return run_urgent_failover(sim, burst, every_ms);
}

#if SEDSNET_FEATURE_FEC
/// Packet FEC on the radio of both nodes while the radio loses
/// `loss_permille` of its frames, under the urgent-under-failover load with a
/// `mode` stream (declared links).
std::tuple<Metrics, Metrics, fec::FecStats> scenario_fec_lossy_radio_failover(ReliableMode mode, const std::string& tag,
                                                                             uint64_t loss_permille, size_t burst,
                                                                             uint64_t every_ms) {
    Sim sim(tag, mode, FAST, SLOW);
    sim.declare_links();
    for (size_t node = 0; node < 2; ++node) {
        EXPECT_TRUE(sim.nodes[node]->set_side_fec(sim.sides[node][1], fec::FecParams::RADIO).is_ok());
    }
    sim.set_loss(1, loss_permille);
    sim.warm_up();
    auto [urgent, stream] = run_urgent_failover(sim, burst, every_ms);
    const fec::FecStats stats = sim.nodes[1]->fec_side_stats(sim.sides[1][1]).value();
    return {urgent, stream, stats};
}
#endif

const char* mode_label(ReliableMode mode) {
    switch (mode) {
        case ReliableMode::None:
            return "be";
        case ReliableMode::Unordered:
            return "unord";
        case ReliableMode::Ordered:
            return "ord";
    }
    return "";
}

const char* mode_debug(ReliableMode mode) {
    switch (mode) {
        case ReliableMode::None:
            return "None";
        case ReliableMode::Unordered:
            return "Unordered";
        case ReliableMode::Ordered:
            return "Ordered";
    }
    return "";
}

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

void run_case(const std::string& scenario, ReliableMode mode, bool declare) {
    const std::string d = declare ? "decl" : "learn";
    const std::string label = mode_label(mode);
    const std::string tag = upper(scenario) + "_" + label + "_" + d;
    const std::string name = d + "/" + scenario + "/" + label;
    // Every class, best effort included, is delivered at most once.
    auto once = [&](const Metrics& m) { EXPECT_EQ(m.duplicates, 0u) << name << " " << describe(m); };
    if (scenario == "light") {
        const Metrics m = scenario_light(mode, tag, declare);
        report(name, m);
        once(m);
    } else if (scenario == "burst4") {
        const Metrics m = scenario_burst4(mode, tag, declare);
        report(name, m);
        once(m);
    } else if (scenario == "saturate") {
        const Metrics m = scenario_saturate(mode, tag, declare);
        report(name, m);
        once(m);
    } else if (scenario == "failover") {
        auto [all, after] = scenario_failover(mode, tag, declare);
        report(name, all);
        report(d + "/failover-recovered/" + label, after);
        once(all);
    } else if (scenario == "urgent") {
        const Metrics m = scenario_urgent(tag, declare);
        report(d + "/urgent-under-load", m);
        once(m);
    } else if (scenario == "urgent-ord-failover") {
        auto [urgent, stream] = scenario_urgent_ordered_failover(tag, declare);
        report(d + "/urgent-ord-failover", urgent);
        report(d + "/urgent-ord-failover/stream", stream);
    } else {
        std::abort();  // unreachable!()
    }
}

/// Runs `body` in a fresh test process: discovery carries the whole
/// process-global schema, so cases sharing a process would each warm up with
/// a larger catalog than the last. The child reruns this one test.
template <class F>
void isolated(F&& body) {
    constexpr const char* CHILD = "SEDSNET_MULTIPATH_SIM_CHILD";
    if (std::getenv(CHILD) != nullptr) {
        body();
        return;
    }
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    const std::vector<std::string> argv = ::testing::internal::GetArgvs();
    ASSERT_FALSE(argv.empty());
    const std::string command = std::string(CHILD) + "=1 '" + argv[0] + "' --gtest_filter='" +
                                info->test_suite_name() + "." + info->name() +
                                "' --gtest_also_run_disabled_tests 2>&1";
    FILE* child = popen(command.c_str(), "r");
    ASSERT_NE(child, nullptr);
    std::string output;
    char line[1024];
    while (std::fgets(line, sizeof line, child) != nullptr) {
        output += line;
        const char* at = std::strstr(line, "MPSIM");
        if (at != nullptr) std::fputs(at, stdout);
    }
    const int status = pclose(child);
    EXPECT_EQ(status, 0) << output;
}

// The before/after table (upstream `report_cases!`, `#[ignore]`d).
#define MPSIM_REPORT_CASE(name, scenario, mode, declare) \
    TEST(RoutingMultipathSimReport, DISABLED_##name) {    \
        isolated([] { run_case(scenario, ReliableMode::mode, declare); }); \
    }

MPSIM_REPORT_CASE(learn_light_be, "light", None, false)
MPSIM_REPORT_CASE(learn_burst4_be, "burst4", None, false)
MPSIM_REPORT_CASE(learn_saturate_be, "saturate", None, false)
MPSIM_REPORT_CASE(learn_failover_be, "failover", None, false)
MPSIM_REPORT_CASE(learn_light_unord, "light", Unordered, false)
MPSIM_REPORT_CASE(learn_burst4_unord, "burst4", Unordered, false)
MPSIM_REPORT_CASE(learn_saturate_unord, "saturate", Unordered, false)
MPSIM_REPORT_CASE(learn_failover_unord, "failover", Unordered, false)
MPSIM_REPORT_CASE(learn_light_ord, "light", Ordered, false)
MPSIM_REPORT_CASE(learn_burst4_ord, "burst4", Ordered, false)
MPSIM_REPORT_CASE(learn_saturate_ord, "saturate", Ordered, false)
MPSIM_REPORT_CASE(learn_failover_ord, "failover", Ordered, false)
MPSIM_REPORT_CASE(learn_urgent, "urgent", None, false)
MPSIM_REPORT_CASE(learn_urgent_ord_failover, "urgent-ord-failover", Ordered, false)
MPSIM_REPORT_CASE(decl_light_be, "light", None, true)
MPSIM_REPORT_CASE(decl_burst4_be, "burst4", None, true)
MPSIM_REPORT_CASE(decl_saturate_be, "saturate", None, true)
MPSIM_REPORT_CASE(decl_failover_be, "failover", None, true)
MPSIM_REPORT_CASE(decl_light_unord, "light", Unordered, true)
MPSIM_REPORT_CASE(decl_burst4_unord, "burst4", Unordered, true)
MPSIM_REPORT_CASE(decl_saturate_unord, "saturate", Unordered, true)
MPSIM_REPORT_CASE(decl_failover_unord, "failover", Unordered, true)
MPSIM_REPORT_CASE(decl_light_ord, "light", Ordered, true)
MPSIM_REPORT_CASE(decl_burst4_ord, "burst4", Ordered, true)
MPSIM_REPORT_CASE(decl_saturate_ord, "saturate", Ordered, true)
MPSIM_REPORT_CASE(decl_failover_ord, "failover", Ordered, true)
MPSIM_REPORT_CASE(decl_urgent, "urgent", None, true)
MPSIM_REPORT_CASE(decl_urgent_ord_failover, "urgent-ord-failover", Ordered, true)

#undef MPSIM_REPORT_CASE

// ---- Regressions over the two-path simulation, each in its own process ----

/// Ordered bursts over an umbilical and a radio: every frame arrives, in
/// order, once, over the fast path.
TEST(RoutingMultipathSimRegressions, OrderedBurstsOverTwoPathsArriveInOrderAtFastPathLatency) {
    isolated([] {
        for (bool declare : {false, true}) {
            const std::string tag = std::string("REG_ORD_BURST_") + (declare ? "true" : "false");
            const Metrics m = scenario_burst4(ReliableMode::Ordered, tag, declare);
            EXPECT_EQ(m.delivered, m.published) << describe(m);
            EXPECT_EQ(m.out_of_order, 0u) << describe(m);
            EXPECT_EQ(m.duplicates, 0u) << describe(m);
            EXPECT_LE(m.p95_ms, 100u) << describe(m);
            EXPECT_EQ(m.slow_frames, 0u) << describe(m);
        }
    });
}

/// The fast path dies for 3 s under an Ordered stream (declared links):
/// nothing is lost, reordered, or delivered twice.
TEST(RoutingMultipathSimRegressions, OrderedFailoverDeliversEverythingOnceInOrder) {
    isolated([] {
        auto [all, after] = scenario_failover(ReliableMode::Ordered, "REG_ORD_FAIL", true);
        EXPECT_EQ(all.delivered, all.published) << describe(all);
        EXPECT_EQ(all.out_of_order, 0u) << describe(all);
        EXPECT_EQ(all.duplicates, 0u) << describe(all);
        // Back on the fast path once it has drained the backlog.
        EXPECT_LE(after.p50_ms, 20u) << describe(after);
    });
}

/// Unordered failover with declared links: the radio is not saturated by
/// copies of every frame or by stale backlog, so the stream recovers fast.
TEST(RoutingMultipathSimRegressions, UnorderedFailoverWithDeclaredLinksRecoversQuickly) {
    isolated([] {
        auto [all, after] = scenario_failover(ReliableMode::Unordered, "REG_UNORD_FAIL", true);
        (void)after;
        EXPECT_EQ(all.delivered, all.published) << describe(all);
        EXPECT_LE(all.p95_ms, 2'000u) << describe(all);
        EXPECT_LE(all.hol_mean_ms, 200.0) << describe(all);
    });
}

/// Fast streams failing over between two paths deliver every frame once:
/// late copies are recognised by their origin however many frames later they
/// arrive. Urgent commands (best effort) all arrive; with declared links
/// every stream frame does too.
void fast_stream_case(const std::string& name, ReliableMode mode, size_t burst, uint64_t every_ms, bool declare,
                      bool fec) {
    isolated([&] {
        const std::string tag = "REG_" + upper(name);
        auto [urgent, stream] = scenario_urgent_stream_failover(mode, tag, declare, burst, every_ms, fec);
        report("fast/" + name + "/urgent", urgent);
        report("fast/" + name + "/stream", stream);
        EXPECT_EQ(stream.duplicates, 0u) << name << " " << describe(stream);
        EXPECT_EQ(urgent.delivered, urgent.published) << name << " " << describe(urgent);
        // Urgent commands here are best effort: they carry an origin too
        // (SEDSnet 10), so every multipath copy is recognised.
        EXPECT_EQ(urgent.duplicates, 0u) << name << " " << describe(urgent);
        if (declare) EXPECT_EQ(stream.delivered, stream.published) << name << " " << describe(stream);
    });
}

#define MPSIM_FAST_STREAM_CASE(name, mode, burst, every, declare, fec) \
    TEST(RoutingMultipathSimRegressions, name) { fast_stream_case(#name, ReliableMode::mode, burst, every, declare, fec); }

MPSIM_FAST_STREAM_CASE(fast_unordered_bursts_declared_once, Unordered, 4, 100, true, false)
MPSIM_FAST_STREAM_CASE(fast_unordered_bursts_learned_once, Unordered, 4, 100, false, false)
MPSIM_FAST_STREAM_CASE(fast_unordered_40hz_declared_once, Unordered, 1, 25, true, false)
MPSIM_FAST_STREAM_CASE(fast_unordered_40hz_learned_once, Unordered, 1, 25, false, false)
MPSIM_FAST_STREAM_CASE(fast_ordered_bursts_declared_once, Ordered, 4, 100, true, false)
// The sides' default packet FEC (`FecParams::AUTO`) on both paths.
MPSIM_FAST_STREAM_CASE(fast_unordered_bursts_learned_default_fec_once, Unordered, 4, 100, false, true)

#undef MPSIM_FAST_STREAM_CASE

/// Urgent commands keep the lowest latency while an Ordered stream bursts and
/// the fast path fails and returns (declared links).
TEST(RoutingMultipathSimRegressions, UrgentFramesStayFastUnderOrderedFailoverLoad) {
    isolated([] {
        auto [urgent, stream] = scenario_urgent_ordered_failover("REG_URGENT_ORD", true);
        EXPECT_EQ(urgent.delivered, urgent.published) << describe(urgent);
        // Radio: 60 ms propagation plus one frame of serialization and a
        // little driver backlog; the umbilical: a few ms.
        EXPECT_LE(urgent.max_ms, 150u) << describe(urgent);
        EXPECT_LE(urgent.p50_ms, 20u) << describe(urgent);
        EXPECT_EQ(stream.delivered, stream.published) << describe(stream);
        EXPECT_EQ(stream.out_of_order, 0u);
        EXPECT_EQ(stream.duplicates, 0u);
    });
}

#if SEDSNET_FEATURE_FEC
/// Packet FEC and multipath scheduling together: both nodes protect their
/// radio side (`FecParams::RADIO`), the radio loses 10 % of its frames, and
/// the umbilical dies for 3 s under an Ordered or Unordered stream plus
/// urgent commands.
TEST(RoutingMultipathSim, FecOnLossyRadioWithMultipathFailover) {
    isolated([] {
        // 4-frame bursts every 100 ms (40 Hz) for both modes.
        for (ReliableMode mode : {ReliableMode::Ordered, ReliableMode::Unordered}) {
            const std::string dbg = mode_debug(mode);
            const std::string tag = "FEC_MP_" + dbg;
            auto [urgent, stream, stats] = scenario_fec_lossy_radio_failover(mode, tag, 100, 4, 100);
            report("fec/urgent/" + dbg, urgent);
            report("fec/stream/" + dbg, stream);
            std::printf("MPSIM fec/%s receiver radio repairs %u recovered %u\n", dbg.c_str(),
                        stats.repair_frames_received, stats.recovered_frames);
            EXPECT_EQ(stream.delivered, stream.published) << dbg << " " << describe(stream);
            EXPECT_EQ(stream.duplicates, 0u) << dbg << " " << describe(stream);
            EXPECT_EQ(urgent.duplicates, 0u) << dbg << " " << describe(urgent);
            if (mode == ReliableMode::Ordered) EXPECT_EQ(stream.out_of_order, 0u) << describe(stream);
            EXPECT_GT(stats.repair_frames_received, 0u) << dbg;
            EXPECT_GT(stats.recovered_frames, 0u) << dbg;
            // Urgent frames go on every path: the umbilical while it is up,
            // the lossy radio (with its repairs) while it is down. Best
            // effort: FEC rebuilds most frames the radio loses.
            EXPECT_GE(urgent.delivered * 10, urgent.published * 9) << describe(urgent);
            EXPECT_LE(urgent.p50_ms, 20u) << dbg << " " << describe(urgent);
            EXPECT_LE(urgent.p50_ms, stream.p50_ms) << dbg << " " << describe(urgent) << " " << describe(stream);
            EXPECT_LE(urgent.p95_ms, stream.p95_ms) << dbg << " " << describe(urgent) << " " << describe(stream);
        }
    });
}
#endif

/// Reliable traffic over both links teaches the sender each link's one-way
/// latency from hop ACKs and the far board's latency from its receipts.
TEST(RoutingMultipathSim, HopAcksAndReceiptsTeachLinkAndBoardLatency) {
    Sim sim("ESTIMATES", ReliableMode::Unordered, FAST, SLOW);
    sim.warm_up_for(4'000);
    for (int i = 0; i < 20; ++i) {
        sim.publish(sim.data_ty);
        sim.run_ms(50);
    }
    sim.run_ms(2'000);
    std::optional<diagnostics::AdaptiveLinkStats> fast;
    for (const auto& side : sim.nodes[0]->export_runtime_stats().sides) {
        if (side.side_id == sim.sides[0][0]) fast = side.adaptive;
    }
    ASSERT_TRUE(fast.has_value());
    // The true one-way latency is 2 ms plus serialization; the estimate is
    // the windowed minimum of half the hop round trip.
    EXPECT_GT(fast->latency_samples, 0u);
    EXPECT_TRUE(fast->latency_us >= 1'000 && fast->latency_us <= 20'000)
        << "fast link one-way estimate " << fast->latency_us;
    const auto paths = sim.nodes[0]->export_destination_paths();
    // The only board that acknowledges anything is the receiver.
    const diagnostics::DestinationPathStats* row = nullptr;
    for (const auto& p : paths) {
        if (std::string_view(p.source) == "receipt") {
            row = &p;
            break;
        }
    }
    ASSERT_NE(row, nullptr) << "no receipt-learned path to the board";
    EXPECT_TRUE(row->samples > 0 && row->latency_us > 0);
    EXPECT_EQ(row->side_name, row->side_id != sim.sides[0][0] ? "SLOW" : "FAST");
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_TIMESYNC && SEDSNET_FEATURE_STD
