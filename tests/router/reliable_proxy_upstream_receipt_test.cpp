// Port of upstream src/tests/proxy_upstream_receipt.rs.
//
// A segment proxy (a frozen owner with no local endpoint handler and a
// downstream route) acknowledges its upstream as soon as it has accepted the
// write and owns downstream delivery itself. A dead downstream owner is the
// proxy's exhaustion, never the publisher's.
//
// Topology: GS <-umbilical-> FC <-CAN bus-> {RF, PB}; RF <-radio-> RRLS.
// One ordered managed variable; every board applies it via its update
// callback only (no endpoint handler anywhere).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

constexpr size_t GS = 0;
constexpr size_t FC = 1;
constexpr size_t RF = 2;
constexpr size_t PB = 3;
constexpr size_t RR = 4;
constexpr std::array<const char*, 5> NAMES = {"GS", "FC", "RF", "PB", "RRLS"};

constexpr size_t UMB_GS = 0;
constexpr size_t UMB_FC = 1;
constexpr size_t CAN_FC = 2;
constexpr size_t CAN_RF = 3;
constexpr size_t CAN_PB = 4;
constexpr size_t RADIO_RF = 5;
constexpr size_t RADIO_RR = 6;

struct Outbox {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
};

struct Side {
    size_t node;
    RouterSideId id;
    std::shared_ptr<Outbox> out;
    /// Indices into `Sim::sides` this side's frames reach.
    std::vector<size_t> peers;
};

std::pair<DataType, DataEndpoint> schema() {
    sedsnet::test::ensure_common_test_schema();
    auto ep = config::register_endpoint("PROXY_RECEIPT_EP", false);
    EXPECT_TRUE(ep.is_ok());
    DataEndpoint e = ep.value();
    auto ty = config::register_data_type_with_description(
        "PROXY_RECEIPT_STATE", "ordered managed state for the proxy receipt sim",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&e, 1),
        ReliableMode::Ordered, 16);
    EXPECT_TRUE(ty.is_ok());
    return {ty.value(), e};
}

bool payload_is(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

struct Sim {
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::vector<std::shared_ptr<Router>> nodes;
    std::vector<Side> sides;
    DataType ty;
    DataEndpoint ep;
    std::vector<std::shared_ptr<std::atomic<size_t>>> applied;
    /// Drop everything the RRLS transmits (a listening station).
    bool rrls_mute = false;
    /// Drop the GS's receipts on the umbilical.
    bool gs_acks_lost = false;
    /// FC does not relay the variable onto CAN.
    bool fc_no_can_relay = false;
    /// Every delivered frame: (from side index, to side index, bytes).
    std::vector<std::tuple<size_t, size_t, std::vector<uint8_t>>> log;

    static Sim make(bool gs_writer) { return with_fc_handler(gs_writer, false); }

    /// `fc_handler`: FC also has an endpoint handler for the variable, so it is
    /// a local owner, not a segment proxy.
    static Sim with_fc_handler(bool gs_writer, bool fc_handler) {
        Sim sim;
        auto [ty, ep] = schema();
        sim.ty = ty;
        sim.ep = ep;
        sim.now = std::make_shared<std::atomic<uint64_t>>(1'000);
        for (size_t i = 0; i < NAMES.size(); ++i) {
            std::vector<EndpointHandler> handlers;
            if (i == FC && fc_handler) {
                handlers.push_back(EndpointHandler::new_packet_handler(ep, [](const Packet&) { return Ok(); }));
            }
            auto node = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(NAMES[i]),
                                               manual_clock(sim.now));
            auto perm = (i == GS && gs_writer) ? NetworkVariablePermissions::READ_WRITE
                                               : NetworkVariablePermissions::READ_ONLY;
            EXPECT_TRUE(node->enable_network_variable(ty, perm).is_ok());
            auto count = std::make_shared<std::atomic<size_t>>(0);
            EXPECT_TRUE(node->on_network_variable_update(ty, [count](const Packet&) {
                                count->fetch_add(1);
                                return Ok();
                            })
                            .is_ok());
            sim.nodes.push_back(node);
            sim.applied.push_back(count);
        }
        const std::pair<size_t, const char*> layout[] = {{GS, "umbilical"}, {FC, "umbilical"}, {FC, "can"},
                                                          {RF, "can"},       {PB, "can"},       {RF, "radio"},
                                                          {RR, "radio"}};
        for (const auto& [node, name] : layout) sim.add_side(node, name, {});
        sim.sides[UMB_GS].peers = {UMB_FC};
        sim.sides[UMB_FC].peers = {UMB_GS};
        sim.sides[CAN_FC].peers = {CAN_RF, CAN_PB};
        sim.sides[CAN_RF].peers = {CAN_FC, CAN_PB};
        sim.sides[CAN_PB].peers = {CAN_FC, CAN_RF};
        sim.sides[RADIO_RF].peers = {RADIO_RR};
        sim.sides[RADIO_RR].peers = {RADIO_RF};
        return sim;
    }

    size_t add_side(size_t node, const char* name, std::vector<size_t> peers) {
        auto out = std::make_shared<Outbox>();
        RouterSideId id = nodes[node]->add_side_packed(name, [out](std::span<const uint8_t> b) {
            std::lock_guard<std::mutex> g(out->m);
            out->frames.emplace_back(b.begin(), b.end());
            return Ok();
        });
        sides.push_back(Side{node, id, out, std::move(peers)});
        return sides.size() - 1;
    }

    /// Close the cycle: the GS on the radio with RF (and the RRLS), as on the
    /// pad: GS-umbilical-FC-CAN-RF-radio-GS.
    Sim with_gs_radio() && {
        size_t gs_radio = add_side(GS, "radio", {RADIO_RF, RADIO_RR});
        sides[RADIO_RF].peers.push_back(gs_radio);
        sides[RADIO_RR].peers.push_back(gs_radio);
        return std::move(*this);
    }

    static bool is_type(std::span<const uint8_t> bytes, DataType ty) {
        auto e = wire_format::peek_routing_envelope(bytes);
        return e.is_ok() && e.value().ty == ty;
    }
    static bool is_ack(std::span<const uint8_t> bytes) { return is_type(bytes, DataType::RELIABLE_ACK); }

    void deliver() {
        for (size_t from = 0; from < sides.size(); ++from) {
            std::vector<std::vector<uint8_t>> frames;
            {
                std::lock_guard<std::mutex> g(sides[from].out->m);
                frames.swap(sides[from].out->frames);
            }
            for (auto& b : frames) {
                if (sides[from].node == RR && rrls_mute) continue;
                if (from == UMB_GS && gs_acks_lost && is_ack(b)) continue;
                if (from == CAN_FC && fc_no_can_relay && is_type(b, ty)) continue;
                std::vector<size_t> peers = sides[from].peers;
                for (size_t to : peers) {
                    (void)nodes[sides[to].node]->rx_packed_from_side(b, sides[to].id);
                    log.emplace_back(from, to, b);
                }
            }
        }
    }

    void step() {
        now->fetch_add(50);
        for (const auto& node : nodes) (void)node->periodic(0);
        deliver();
        for (const auto& node : nodes) (void)node->process_all_queues();
        deliver();
    }

    void run(uint64_t ms) {
        for (uint64_t i = 0; i < ms / 50; ++i) step();
    }

    void bootstrap() {
        for (const auto& node : nodes) EXPECT_TRUE(node->announce_discovery().is_ok());
        run(3'000);
    }

    Packet packet(size_t node, uint64_t timestamp, uint8_t value) const {
        auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), NAMES[node], timestamp,
                              bytes_of(std::span<const uint8_t>(&value, 1)));
        if (p.is_err()) std::abort();
        return std::move(p).value();
    }

    std::vector<std::pair<uint64_t, std::vector<std::string>>> pending(size_t node) const {
        std::vector<std::pair<uint64_t, std::vector<std::string>>> out;
        for (const auto& p : nodes[node]->export_reliable_pending_stats()) {
            if (p.data_type != ty) continue;
            std::vector<std::string> owners;
            for (uint64_t h : p.pending_destinations) {
                std::string name = "?";
                for (const char* n : NAMES) {
                    if (Router::sender_hash(n) == h) {
                        name = n;
                        break;
                    }
                }
                owners.push_back(name);
            }
            out.emplace_back(p.packet_id, std::move(owners));
        }
        return out;
    }

    bool pending_owner(size_t node, const char* owner) const {
        for (const auto& [id, owners] : pending(node)) {
            if (std::find(owners.begin(), owners.end(), owner) != owners.end()) return true;
        }
        return false;
    }

    diagnostics::ReliableExhaustionCounts exhausted(size_t node) const {
        return nodes[node]->export_runtime_stats().reliable.exhausted;
    }

    uint64_t gave_up(size_t node) const {
        auto c = exhausted(node);
        return c.end_to_end_ordered + c.end_to_end_unordered + c.silent_owner_retired_ordered +
               c.silent_owner_retired_unordered;
    }

    std::optional<uint8_t> value(size_t node) const {
        auto p = nodes[node]->cached_managed_variable(ty);
        if (!p || p->payload().empty()) return std::nullopt;
        return p->payload()[0];
    }

    /// Receipts for `packet_id` sent out of side `from`.
    size_t acks_from(size_t from, uint64_t packet_id) const {
        size_t n = 0;
        for (const auto& [f, to, b] : log) {
            if (f != from || !is_ack(b)) continue;
            auto p = wire_format::unpack_packet(b);
            if (p.is_ok() && payload_is(p.value().payload(), packet_id)) ++n;
        }
        return n;
    }

    /// The first data frame of the managed type sent out of side `from`.
    std::optional<std::vector<uint8_t>> first_data_from(size_t from) const {
        for (const auto& [f, to, b] : log) {
            if (f == from && is_type(b, ty)) return b;
        }
        return std::nullopt;
    }
};

/// Case A: a listening RRLS (transmits nothing) is still advertised as an
/// owner. The GS's write completes once every reachable board applied it; RF
/// owns the RRLS delivery and gives it up itself.
TEST(ReliableProxyUpstreamReceipt, SilentDownstreamOwnerIsTheProxysExhaustionNotThePublishers) {
    Sim sim = Sim::make(true);
    sim.bootstrap();
    sim.rrls_mute = true;
    uint64_t before[3] = {sim.gave_up(GS), sim.gave_up(FC), sim.gave_up(RF)};
    ASSERT_TRUE(sim.nodes[GS]->set_network_variable(sim.packet(GS, 5'000, 15)).is_ok());
    // Well within the GS's own retry budget (8 x 200 ms).
    sim.run(600);
    for (size_t node : {FC, RF, PB, RR}) EXPECT_EQ(sim.value(node), std::optional<uint8_t>(15)) << NAMES[node];
    EXPECT_TRUE(sim.pending(GS).empty()) << "GS write completes";
    EXPECT_TRUE(sim.pending(FC).empty()) << "FC segment completes";
    EXPECT_TRUE(sim.pending_owner(RF, "RRLS")) << "RF owns the silent RRLS delivery";
    sim.run(6'000);
    EXPECT_TRUE(sim.pending(RF).empty()) << "RF gave the RRLS up";
    EXPECT_EQ(sim.gave_up(GS), before[0]) << "no exhaustion at the publisher";
    EXPECT_EQ(sim.gave_up(FC), before[1]) << "no exhaustion at FC";
    EXPECT_GT(sim.gave_up(RF), before[2]) << "RF counts the dead downstream owner";
    EXPECT_EQ(sim.applied[GS]->load(), 0u) << "a writer is not re-applied";
}

/// Case B: the GS's receipts are lost on the umbilical. The RRLS's write
/// completes at the RRLS; FC owns the GS delivery and its failure.
TEST(ReliableProxyUpstreamReceipt, LostUpstreamReceiptsAreTheSegmentProxysFailureNotThePublishers) {
    Sim sim = Sim::make(false);
    sim.bootstrap();
    sim.gs_acks_lost = true;
    uint64_t before[3] = {sim.gave_up(RR), sim.gave_up(RF), sim.gave_up(FC)};
    ASSERT_TRUE(sim.nodes[RR]->tx(sim.packet(RR, 6'000, 15)).is_ok());
    sim.run(600);
    for (size_t node : {GS, FC, RF, PB}) EXPECT_EQ(sim.value(node), std::optional<uint8_t>(15)) << NAMES[node];
    EXPECT_TRUE(sim.pending(RR).empty()) << "RRLS write completes";
    EXPECT_TRUE(sim.pending(RF).empty()) << "RF segment completes";
    EXPECT_TRUE(sim.pending_owner(FC, "GS")) << "FC owns the GS delivery";
    sim.run(6'000);
    EXPECT_TRUE(sim.pending(FC).empty()) << "FC gave the GS up";
    EXPECT_EQ(sim.gave_up(RR), before[0]) << "no exhaustion at the publisher";
    EXPECT_EQ(sim.gave_up(RF), before[1]) << "no exhaustion at RF";
    EXPECT_GT(sim.gave_up(FC), before[2]) << "FC counts the lost GS receipts";
}

/// A duplicate of an upstream packet the proxy already acknowledged, arriving
/// again on its original side, gets the receipt again: while the downstream
/// contract is still pending, and after it completed.
TEST(ReliableProxyUpstreamReceipt, DuplicateOnTheOriginalSideIsAcknowledgedAgain) {
    Sim sim = Sim::make(true);
    sim.bootstrap();
    sim.rrls_mute = true;
    ASSERT_TRUE(sim.nodes[GS]->set_network_variable(sim.packet(GS, 5'000, 15)).is_ok());
    sim.run(600);

    // RF: its RRLS delivery is still pending.
    auto frame = sim.first_data_from(CAN_FC);
    ASSERT_TRUE(frame.has_value()) << "FC forwarded the write on CAN";
    auto id = wire_format::packet_id_from_wire(*frame);
    ASSERT_TRUE(id.is_ok());
    EXPECT_FALSE(sim.pending(RF).empty()) << "RF still owns the RRLS delivery";
    size_t acks = sim.acks_from(CAN_RF, id.value());
    EXPECT_GE(acks, 1u) << "RF acknowledged FC";
    ASSERT_TRUE(sim.nodes[RF]->rx_packed_from_side(*frame, sim.sides[CAN_RF].id).is_ok());
    (void)sim.nodes[RF]->process_all_queues();
    sim.deliver();
    EXPECT_GT(sim.acks_from(CAN_RF, id.value()), acks) << "RF re-acknowledges a pending duplicate";

    // FC: its CAN segment completed.
    auto gs_frame = sim.first_data_from(UMB_GS);
    ASSERT_TRUE(gs_frame.has_value()) << "GS sent the write";
    auto gs_id = wire_format::packet_id_from_wire(*gs_frame);
    ASSERT_TRUE(gs_id.is_ok());
    EXPECT_TRUE(sim.pending(FC).empty());
    sim.run(400);
    acks = sim.acks_from(UMB_FC, gs_id.value());
    EXPECT_GE(acks, 1u) << "FC acknowledged GS";
    ASSERT_TRUE(sim.nodes[FC]->rx_packed_from_side(*gs_frame, sim.sides[UMB_FC].id).is_ok());
    (void)sim.nodes[FC]->process_all_queues();
    sim.deliver();
    EXPECT_GT(sim.acks_from(UMB_FC, gs_id.value()), acks) << "FC re-acknowledges a completed duplicate";
    // The duplicate recreated no downstream child contract.
    EXPECT_TRUE(sim.pending(FC).empty());
}

/// The pad's cycle, GS-umbilical-FC-CAN-RF-radio-GS: FC gets the GS's write
/// over the umbilical first and RF's forwarded copy over CAN as a duplicate.
/// FC receipts that duplicate back toward RF on the side it came from, so RF's
/// downstream contract completes and RF never exhausts.
TEST(ReliableProxyUpstreamReceipt, ADuplicateOnAnotherSideIsReceiptedBackOnThatSide) {
    Sim sim = Sim::with_fc_handler(true, true).with_gs_radio();
    sim.fc_no_can_relay = true;
    sim.bootstrap();
    uint64_t before = sim.gave_up(RF);
    ASSERT_TRUE(sim.nodes[GS]->set_network_variable(sim.packet(GS, 5'000, 15)).is_ok());
    // RF forwards the GS's radio copy to FC over CAN; FC already has it over
    // the umbilical. FC receipts that copy back over CAN at once.
    bool forwarded = false;
    uint64_t retry_ms = config::runtime_reliable_retransmit_ms();
    for (uint64_t i = 0; i < std::max<uint64_t>(retry_ms / 50, 2); ++i) {
        sim.run(50);
        forwarded |= sim.pending_owner(RF, "FC");
        if (forwarded && sim.pending(RF).empty()) break;
    }
    EXPECT_TRUE(forwarded) << "RF forwarded the write to FC";
    EXPECT_TRUE(sim.pending(RF).empty())
        << "RF's contract completes on FC's receipt of its first copy (within " << retry_ms << " ms)";
    for (size_t node : {FC, RF, PB, RR}) EXPECT_EQ(sim.value(node), std::optional<uint8_t>(15)) << NAMES[node];
    sim.run(6'000);
    EXPECT_TRUE(sim.pending(GS).empty()) << "GS write completes";
    EXPECT_TRUE(sim.pending(RF).empty()) << "RF's downstream contract completes";
    EXPECT_EQ(sim.gave_up(RF), before) << "no exhaustion at RF";
}

}  // namespace
