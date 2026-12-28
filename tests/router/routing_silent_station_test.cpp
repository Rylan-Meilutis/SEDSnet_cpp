// Port of upstream src/tests/silent_station_sim.rs: host sim of a station
// going silent (RRLS hand-back with its discovery leave lost): GS and RRLS
// share the radio with RF; FC sits behind RF on CAN. Both stations host the
// station endpoint. After the RRLS stops hearing and sending, RF's and FC's
// reliable station frames must keep reaching the GS.
#include <cstdio>

#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

constexpr size_t GS = 0;
constexpr size_t RR = 1;
constexpr size_t RF = 2;
constexpr size_t FC = 3;
const char* const NAMES[] = {"GS", "RRLS", "RF", "FC"};

struct GsDelivery {
    uint64_t at = 0;
    std::string sender;
    uint64_t seq = 0;
};

std::pair<DataType, DataEndpoint> station_schema(ReliableMode mode) {
    ensure_common_test_schema();
    const DataEndpoint ep = config::register_endpoint("SILENT_STATION_EP", false).value();
    const char* name = mode == ReliableMode::Ordered ? "SILENT_STATION_STATUS_ORDERED" : "SILENT_STATION_STATUS";
    const DataType ty = config::register_data_type_with_description(
                            name, "station status for the silent-station sim",
                            MessageElement::Static(8, MessageDataType::UInt8, MessageClass::Data),
                            std::span<const DataEndpoint>(&ep, 1), mode, 200)
                            .value();
    return {ty, ep};
}

struct Sim {
    /// (node, side, radio, outbox)
    struct Side {
        size_t node;
        RouterSideId side;
        bool radio;
        FrameLog out;
    };

    std::shared_ptr<std::atomic<uint64_t>> now = std::make_shared<std::atomic<uint64_t>>(1'000);
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Side> sides;
    std::vector<std::tuple<uint64_t, size_t, std::vector<uint8_t>>> flight;
    bool rr_silent = false;
    /// Frames of the station type delivered to the GS / RRLS handler, by sender.
    std::shared_ptr<std::pair<std::mutex, std::vector<GsDelivery>>> gs_got =
        std::make_shared<std::pair<std::mutex, std::vector<GsDelivery>>>();
    std::shared_ptr<std::atomic<size_t>> rr_got = std::make_shared<std::atomic<size_t>>(0);
    DataType ty;
    DataEndpoint ep;
    /// RF's radio writes of the station type: (ms, sender, packet id, targets).
    std::vector<std::tuple<uint64_t, std::string, uint64_t, std::vector<uint64_t>>> rf_air;

    explicit Sim(ReliableMode mode) {
        std::tie(ty, ep) = station_schema(mode);
        for (size_t i = 0; i < 4; ++i) {
            RouterConfig cfg;
            if (i == GS) {
                auto got = gs_got;
                auto clock = now;
                cfg = RouterConfig::make({router::EndpointHandler::new_packet_handler(
                    ep, [got, clock](const Packet& p) -> Result<void> {
                        uint64_t seq = 0;
                        for (int b = 0; b < 8; ++b) seq |= static_cast<uint64_t>(p.payload()[b]) << (8 * b);
                        std::lock_guard<std::mutex> lock(got->first);
                        got->second.push_back(GsDelivery{clock->load(), std::string(p.sender()), seq});
                        return Ok();
                    })});
            } else if (i == RR) {
                auto got = rr_got;
                cfg = RouterConfig::make({router::EndpointHandler::new_packet_handler(
                    ep, [got](const Packet&) -> Result<void> {
                        got->fetch_add(1);
                        return Ok();
                    })});
            } else {
                cfg = RouterConfig::make({});
            }
            auto c = now;
            nodes.push_back(Router::new_with_clock(cfg.with_sender(NAMES[i]),
                                                   router::make_fn_clock([c]() { return c->load(); })));
        }
        add_side(GS, true);   // 0
        add_side(RR, true);   // 1
        add_side(RF, true);   // 2
        add_side(RF, false);  // 3: RF CAN
        add_side(FC, false);  // 4: FC CAN
    }

    void add_side(size_t node, bool radio) {
        FrameLog out;
        const RouterSideId side = nodes[node]->add_side_packed(radio ? "radio" : "can", out.handler());
        sides.push_back(Side{node, side, radio, out});
    }

    void publish(size_t node, uint64_t seq) const {
        uint8_t le[8];
        for (int i = 0; i < 8; ++i) le[i] = static_cast<uint8_t>(seq >> (8 * i));
        auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), NAMES[node], seq,
                                sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(le, 8)))
                       .value();
        (void)nodes[node]->tx_queue(std::move(pkt));
    }

    void step() {
        const uint64_t t = now->load();
        for (size_t i = 0; i < nodes.size(); ++i) {
            if (i == RR && rr_silent) continue;
            (void)nodes[i]->periodic(0);
        }
        for (size_t from = 0; from < sides.size(); ++from) {
            const size_t node = sides[from].node;
            const bool radio = sides[from].radio;
            for (auto& b : sides[from].out.take()) {
                if (node == RR && rr_silent) continue;
                if (radio) {
                    if (node == RF) {
                        auto p = wire_format::unpack_packet(b);
                        if (p.is_ok() && p->data_type() == ty) {
                            const auto targets = p->wire_target_senders();
                            rf_air.emplace_back(t, std::string(p->sender()), p->packet_id(),
                                                std::vector<uint64_t>(targets.begin(), targets.end()));
                        }
                    }
                    for (size_t to = 0; to < 3; ++to) {
                        if (to != from) flight.emplace_back(t + 25, to, b);
                    }
                } else {
                    const size_t to = from == 3 ? 4 : 3;
                    flight.emplace_back(t + 1, to, std::move(b));
                }
            }
        }
        std::vector<std::tuple<uint64_t, size_t, std::vector<uint8_t>>> due;
        std::vector<std::tuple<uint64_t, size_t, std::vector<uint8_t>>> keep;
        for (auto& f : flight) {
            if (std::get<0>(f) <= t) {
                due.push_back(std::move(f));
            } else {
                keep.push_back(std::move(f));
            }
        }
        flight = std::move(keep);
        for (auto& [at, to, b] : due) {
            (void)at;
            const size_t node = sides[to].node;
            const RouterSideId side = sides[to].side;
            if (node == RR && rr_silent) continue;
            (void)nodes[node]->rx_packed_from_side(b, side);
        }
        now->store(t + 1);
    }

    uint64_t now_ms() const { return now->load(); }
};

struct Delivery {
    std::string sender;
    uint64_t seq;
    std::optional<uint64_t> delay;
};

// Runs: both stations up for `up_s`, then the RRLS silent for `silent_s`; RF
// and FC publish one station frame per second each. Returns, for frames
// published after the cut, the GS delivery delay of each (None: never).
std::pair<std::unique_ptr<Sim>, std::vector<Delivery>> run(ReliableMode mode, uint64_t up_s, uint64_t silent_s) {
    auto sim = std::make_unique<Sim>(mode);
    std::vector<std::tuple<std::string, uint64_t, uint64_t>> published;  // (sender, seq, at)
    uint64_t seq = 0;
    const uint64_t end = sim->now_ms() + (up_s + silent_s) * 1'000;
    const uint64_t cut = sim->now_ms() + up_s * 1'000;
    while (sim->now_ms() < end) {
        const uint64_t t = sim->now_ms();
        if (t >= cut) sim->rr_silent = true;
        if (t % 1'000 == 0) {
            seq += 1;
            sim->publish(RF, seq);
            published.emplace_back("RF", seq, t);
        }
        if (t % 1'000 == 500) {
            seq += 1;
            sim->publish(FC, seq);
            published.emplace_back("FC", seq, t);
        }
        sim->step();
    }
    std::vector<GsDelivery> got;
    {
        std::lock_guard<std::mutex> lock(sim->gs_got->first);
        got = sim->gs_got->second;
    }
    std::vector<Delivery> out;
    for (auto& [sender, s, at] : published) {
        if (at < cut) continue;
        std::optional<uint64_t> delivered;
        for (const auto& g : got) {
            if (g.sender == sender && g.seq == s) {
                delivered = g.at - at;
                break;
            }
        }
        out.push_back(Delivery{sender, s, delivered});
    }
    return {std::move(sim), std::move(out)};
}

std::pair<size_t, uint64_t> summary(const char* label, const Sim& sim, const std::vector<Delivery>& frames) {
    size_t lost = 0;
    uint64_t worst = 0;
    for (const auto& f : frames) {
        if (!f.delay) {
            ++lost;
        } else {
            worst = std::max(worst, *f.delay);
        }
    }
    const uint64_t gs = Router::sender_hash("GS");
    const uint64_t rr = Router::sender_hash("RRLS");
    size_t only_rr = 0, both = 0, only_gs = 0;
    for (const auto& row : sim.rf_air) {
        const auto& targets = std::get<3>(row);
        const bool has_gs = std::find(targets.begin(), targets.end(), gs) != targets.end();
        const bool has_rr = std::find(targets.begin(), targets.end(), rr) != targets.end();
        if (has_gs && has_rr) {
            ++both;
        } else if (has_rr) {
            ++only_rr;
        } else if (has_gs) {
            ++only_gs;
        }
    }
    std::printf(
        "%s: %zu frames after the cut, %zu never reached the GS, worst delay %llu ms; RF air targets both %zu, RRLS "
        "only %zu, GS only %zu\n",
        label, frames.size(), lost, static_cast<unsigned long long>(worst), both, only_rr, only_gs);
    return {lost, worst};
}

// The station frames published after the RRLS went silent reach the GS
// promptly: none lost, each within 2 s.
TEST(RoutingSilentStation, ASilentStationDoesNotStallFramesToTheOther) {
    // Ordered frames keep their exhaustion semantics (the application re-sends
    // from it); a silent station still costs an Ordered stream its tail, so
    // station-bound Ordered types should not be relied on alone.
    const ReliableMode mode = ReliableMode::Unordered;
    auto [sim, frames] = run(mode, 40, 50);
    const auto [lost, worst] = summary("Unordered", *sim, frames);
    {
        std::lock_guard<std::mutex> lock(sim->gs_got->first);
        std::printf("GS got %zu total, RRLS got %zu, RF air %zu\n", sim->gs_got->second.size(), sim->rr_got->load(),
                    sim->rf_air.size());
    }
    std::string late;
    for (const auto& f : frames) {
        if (!f.delay || *f.delay > 2'000) {
            late += " (" + f.sender + ", " + std::to_string(f.seq) + ", " +
                    (f.delay ? std::to_string(*f.delay) : std::string("None")) + ")";
        }
    }
    EXPECT_TRUE(lost == 0 && worst <= 2'000) << "Unordered: late or lost after the cut:" << late;
}

}  // namespace
}  // namespace sedsnet::routing_test
