// Port of upstream src/tests/relay_managed_burst.rs: a burst of writes to one
// ordered managed variable relayed by a two-sided router onto a shared bus
// must reach every node behind it, whatever the spacing between writes.
//
// Topology: WRITER <-link-> RELAY <-bus-> {A, B, C}. Only the writer may
// write; every other node applies the variable through its update callback.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "binding_options.hpp"
#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;

constexpr size_t WRITER = 0;
constexpr size_t RELAY = 1;
constexpr std::array<const char*, 5> NAMES = {"WRITER", "RELAY", "A", "B", "C"};
constexpr uint64_t STEP_MS = 10;

/// `Outbox`.
using Outbox = FrameLog;

struct Side {
    size_t node = 0;
    RouterSideId id = 0;
    Outbox out;
    std::vector<size_t> peers;
};

/// `schema`.
std::pair<DataType, DataEndpoint> schema() {
    ensure_common_test_schema();
    auto ep_reg = config::register_endpoint("RELAY_BURST_EP", false);
    if (ep_reg.is_err()) std::abort();
    const DataEndpoint ep = ep_reg.value();
    auto ty_reg = config::register_data_type_with_description(
        "RELAY_BURST_STATE", "ordered managed state for the relay burst sim",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
        ReliableMode::Ordered, 16);
    if (ty_reg.is_err()) std::abort();
    return {ty_reg.value(), ep};
}

/// `side_options`.
RouterSideOptions side_options(size_t max_frame_bytes, size_t templates) {
    return binding_options::router_side_options_for_profile(false, router::SideTransportProfile::Ipv6Like,
                                                            max_frame_bytes, 0, templates);
}

/// `Sim`.
struct Sim {
    ManualClock now;
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Side> sides;
    DataType ty;
    DataEndpoint ep;
    /// Values each node's update callback saw, in order.
    std::vector<std::shared_ptr<std::pair<std::mutex, std::vector<uint8_t>>>> applied_;
    /// Bus frames of the managed type the relay sent.
    size_t relayed = 0;
    /// Side indices whose transmissions are lost (a node that went quiet).
    std::vector<size_t> mute;

    Sim() {
        auto [t, e] = schema();
        ty = t;
        ep = e;
        now.set(1'000);
        for (size_t i = 0; i < NAMES.size(); ++i) {
            auto node = Router::new_with_clock(RouterConfig::make({}).with_sender(NAMES[i]), now.boxed());
            const auto perm = i == WRITER ? NetworkVariablePermissions::READ_WRITE : NetworkVariablePermissions::READ_ONLY;
            if (node->enable_network_variable(ty, perm).is_err()) std::abort();
            auto seen = std::make_shared<std::pair<std::mutex, std::vector<uint8_t>>>();
            if (node->on_network_variable_update(ty,
                                                 [seen](const Packet& p) -> Result<void> {
                                                     std::lock_guard<std::mutex> g(seen->first);
                                                     seen->second.push_back(p.payload()[0]);
                                                     return Ok();
                                                 })
                    .is_err()) {
                std::abort();
            }
            nodes.push_back(std::move(node));
            applied_.push_back(std::move(seen));
        }
        // Neither hop runs hop-by-hop receipts: delivery is end to end, as on
        // a gateway between a polled serial link and a CAN FD bus.
        struct Spec {
            size_t node;
            const char* name;
            RouterSideOptions opts;
        };
        const Spec specs[] = {
            {WRITER, "link", side_options(1024, 16)}, {RELAY, "link", side_options(1024, 16)},
            {RELAY, "bus", side_options(128, 32)},    {2, "bus", side_options(128, 32)},
            {3, "bus", side_options(128, 32)},        {4, "bus", side_options(128, 32)},
        };
        for (const auto& spec : specs) {
            Side side;
            side.node = spec.node;
            side.id = nodes[spec.node]->add_side_packed_with_options(spec.name, side.out.handler(), spec.opts);
            sides.push_back(std::move(side));
        }
        sides[0].peers = {1};
        sides[1].peers = {0};
        sides[2].peers = {3, 4, 5};
        sides[3].peers = {2, 4, 5};
        sides[4].peers = {2, 3, 5};
        sides[5].peers = {2, 3, 4};
    }

    void deliver() {
        for (size_t from = 0; from < sides.size(); ++from) {
            const auto frames = sides[from].out.take();
            for (const auto& b : frames) {
                if (std::find(mute.begin(), mute.end(), from) != mute.end()) {
                    continue;
                }
                if (from == 2) {
                    auto env = wire_format::peek_routing_envelope(b);
                    if (env.is_ok() && env.value().ty == ty) relayed += 1;
                }
                const auto peers = sides[from].peers;
                for (size_t to : peers) {
                    (void)nodes[sides[to].node]->rx_packed_from_side(b, sides[to].id);
                }
            }
        }
    }

    void step() {
        now.advance(STEP_MS);
        for (const auto& node : nodes) {
            (void)node->periodic(0);
        }
        deliver();
        for (const auto& node : nodes) {
            (void)node->process_all_queues();
        }
        deliver();
    }

    void run(uint64_t ms) {
        for (uint64_t i = 0; i < ms / STEP_MS; ++i) {
            step();
        }
    }

    void bootstrap() {
        for (const auto& node : nodes) {
            if (node->announce_discovery().is_err()) std::abort();
        }
        run(3'000);
    }

    void write(uint8_t value) {
        const uint64_t ts = now.get();
        const uint8_t payload[] = {value};
        auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), NAMES[WRITER], ts, bytes_of(payload));
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(nodes[WRITER]->set_network_variable(std::move(pkt).value()).is_ok());
    }

    std::optional<uint8_t> value(size_t node) const {
        auto p = nodes[node]->cached_managed_variable(ty);
        if (!p) return std::nullopt;
        return p->payload()[0];
    }

    std::vector<uint8_t> applied(size_t node) const {
        std::lock_guard<std::mutex> g(applied_[node]->first);
        return applied_[node]->second;
    }

    /// `report`: `[(name, applied)]` of every node behind the writer.
    std::string report() const {
        std::string out = "[";
        for (size_t n = 1; n < NAMES.size(); ++n) {
            out += std::string("(\"") + NAMES[n] + "\", [";
            for (uint8_t v : applied(n)) out += std::to_string(v) + ",";
            out += "]) ";
        }
        return out + "]";
    }
};

/// `burst_values`.
void burst_values(uint64_t spacing_ms, const std::vector<uint8_t>& values) {
    Sim sim;
    sim.bootstrap();
    for (size_t i = 0; i < values.size(); ++i) {
        sim.write(values[i]);
        if (i + 1 < values.size()) {
            sim.run(spacing_ms);
        }
    }
    sim.run(10'000);
    const std::string report = sim.report();
    for (size_t node = 1; node < NAMES.size(); ++node) {
        EXPECT_EQ(sim.value(node), std::optional<uint8_t>(values.back()))
            << NAMES[node] << " ends on the last write: " << report;
        EXPECT_EQ(sim.applied(node), values)
            << NAMES[node] << " applied every write in order: " << report << " (relayed " << sim.relayed << ")";
    }
}

/// `burst`: eight writes, `spacing_ms` apart, with distinct values;
/// afterwards every node behind the relay has applied all of them, in order.
void burst(uint64_t spacing_ms) { burst_values(spacing_ms, {1, 2, 3, 4, 5, 6, 7, 8}); }

/// `burst_with_quiet_node`: one bus node stops answering (its receipts never
/// arrive). The relay acknowledged each write upstream when it accepted it,
/// so the writer can neither see nor repair a loss behind the relay; every
/// write must still reach the nodes that do answer, in order. Before the fix
/// each exhaustion of the quiet node's head frame discarded the writes
/// queued behind it: A and B applied 1, 3, 5, 7.
void burst_with_quiet_node(uint64_t spacing_ms) {
    Sim sim;
    sim.bootstrap();
    sim.mute = {5};
    const auto writer_before = sim.nodes[WRITER]->export_runtime_stats().reliable.exhausted;
    const std::vector<uint8_t> values = {1, 2, 3, 4, 5, 6, 7, 8};
    for (size_t i = 0; i < values.size(); ++i) {
        sim.write(values[i]);
        if (i + 1 < values.size()) {
            sim.run(spacing_ms);
        }
    }
    // At most two exhaustion windows (default 200 ms x 8 retries) after the
    // last write: the one it may queue behind and its own.
    sim.run(4'000);
    const std::string report = sim.report();
    for (size_t node : {2, 3}) {
        EXPECT_EQ(sim.applied(node), values) << NAMES[node] << " applied every write in order: " << report;
    }
    // The quiet node hears the bus (only its own frames are lost) and ends on
    // the last write too, whatever it missed of the tracked retries.
    EXPECT_EQ(sim.value(4), std::optional<uint8_t>(8)) << report;
    const auto relay = sim.nodes[RELAY]->export_runtime_stats().reliable.exhausted;
    EXPECT_GT(relay.end_to_end_ordered, 0u) << "the relay owns the quiet node's exhaustion";
    EXPECT_GT(relay.silent_owner_retired_ordered, 0u) << "and retires it from the queued writes";
    EXPECT_TRUE(sim.nodes[WRITER]->export_runtime_stats().reliable.exhausted == writer_before)
        << "nothing is exhausted at the writer";
}

}  // namespace

TEST(RelayManagedBurst, BurstOneSecondApartReachesEveryBusNode) { burst(1'000); }

TEST(RelayManagedBurst, BurstHundredMsApartReachesEveryBusNode) { burst(100); }

TEST(RelayManagedBurst, BurstFiveSecondsApartReachesEveryBusNode) { burst(5'000); }

/// Repeated writes of one value (fresh stamps) and then a different one.
TEST(RelayManagedBurst, RepeatedValueBurstOneSecondApartReachesEveryBusNode) {
    burst_values(1'000, {2, 2, 2, 2, 2, 2, 2, 1});
}

TEST(RelayManagedBurst, BurstOneSecondApartWithAQuietBusNodeReachesTheOthers) { burst_with_quiet_node(1'000); }

TEST(RelayManagedBurst, BurstHundredMsApartWithAQuietBusNodeReachesTheOthers) { burst_with_quiet_node(100); }

#endif  // SEDSNET_FEATURE_STD
