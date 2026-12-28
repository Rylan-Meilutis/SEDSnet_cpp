// Port of upstream src/tests/sender_identity_match.rs.
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using packet::sender_address_u32;

std::unique_ptr<router::Clock> fixed(uint64_t ms) {
    return router::make_fn_clock([ms]() { return ms; });
}

std::string compact_of(std::string_view name) { return "@addr:" + std::to_string(sender_address_u32(name)); }

void learn(const Router& receiver, std::string_view name, uint32_t address) {
    PacketLog packets;
    auto producer = Router::new_with_clock(RouterConfig::make({}).with_hostname(name).with_static_address(address),
                                           fixed(1));
    producer->add_side_packet("wire", packets.handler());
    ASSERT_TRUE(producer->announce_discovery().is_ok());
    ASSERT_TRUE(producer->process_all_queues_with_timeout(0).is_ok());
    const RouterSideId side = receiver.add_side_packet(name, [](const Packet&) -> Result<void> { return Ok(); });
    for (const Packet& packet : packets.snapshot()) ASSERT_TRUE(receiver.rx_from_side(packet, side).is_ok());
    ASSERT_TRUE(receiver.process_all_queues_with_timeout(0).is_ok());
    auto entry = receiver.resolve_hostname(name);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->address, address);
}

TEST(RoutingSenderIdentity, SenderMatchNamedInvalidUnknownAndDiscoveredAliases) {
    auto receiver = Router::new_with_clock(
        RouterConfig::make({}).with_hostname("identity-receiver").with_static_address(5000), fixed(1));
    const std::string name = "identity-source";
    const std::string compact = compact_of(name);
    EXPECT_TRUE(receiver->sender_matches_hostname(name, name));
    EXPECT_FALSE(receiver->sender_matches_hostname(compact, name))
        << "a deterministic hash alone must never establish identity";
    const std::string sources[] = {"",
                                   "other-source",
                                   "@addr:",
                                   "@addr:+101",
                                   "@addr:-1",
                                   "@addr: 101",
                                   "@addr:101 ",
                                   "@addr:4294967296",
                                   "@addr:abc",
                                   "@addr:0",
                                   "@addr:unknown",
                                   std::string("identity-source\0", 16)};
    for (const auto& source : sources) EXPECT_FALSE(receiver->sender_matches_hostname(source, name)) << source;
    EXPECT_FALSE(receiver->sender_matches_hostname(name, ""));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:101", "@addr:101"));
    learn(*receiver, name, 101);
    EXPECT_TRUE(receiver->sender_matches_hostname(compact, name));
    EXPECT_TRUE(receiver->sender_matches_hostname("@addr:101", name));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:102", name));
    EXPECT_FALSE(receiver->sender_matches_hostname(compact, "other-source"));
    EXPECT_FALSE(receiver->sender_matches_hostname("identity-source", "IDENTITY-SOURCE"));
}

TEST(RoutingSenderIdentity, SenderMatchCompactCollisionsFailClosedWhileAssignedOwnersMatch) {
    auto receiver = Router::new_with_clock(
        RouterConfig::make({}).with_hostname("identity-collision-receiver").with_static_address(5000), fixed(1));
    const std::string a = "identity-collision-51666";
    const std::string b = "identity-collision-117548";
    EXPECT_EQ(sender_address_u32(a), 2711038533u);
    EXPECT_EQ(sender_address_u32(a), sender_address_u32(b));
    learn(*receiver, a, 101);
    EXPECT_TRUE(receiver->sender_matches_hostname("@addr:2711038533", a));
    learn(*receiver, b, 102);
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:2711038533", a));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:2711038533", b));
    EXPECT_TRUE(receiver->sender_matches_hostname("@addr:101", a));
    EXPECT_TRUE(receiver->sender_matches_hostname("@addr:102", b));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:101", b));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:102", a));
    // The existing assigned-address namespace stays authoritative.
    const std::string assigned = "identity-explicit-address-owner";
    learn(*receiver, assigned, 2711038533u);
    EXPECT_TRUE(receiver->sender_matches_hostname("@addr:2711038533", assigned));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:2711038533", a));
    EXPECT_FALSE(receiver->sender_matches_hostname("@addr:2711038533", b));
}

TEST(RoutingSenderIdentity, SenderMatchRetainedBridgeConnectionsWithoutAddressAdvertisement) {
    auto receiver =
        Router::new_with_clock(RouterConfig::make({}).with_hostname("identity-bridge-receiver"), fixed(1));
    const std::string name = "identity-far-source";
    const std::string alias = compact_of(name);
    EXPECT_FALSE(receiver->sender_matches_hostname(alias, name));
    discovery::TopologyBoardNode board;
    board.sender_id = "identity-bridge";
    board.connections = {name};
    auto topology = discovery::build_discovery_topology("identity-bridge", 1,
                                                        std::span<const discovery::TopologyBoardNode>(&board, 1));
    ASSERT_TRUE(topology.is_ok());
    const RouterSideId side = receiver->add_side_packet("bridge", [](const Packet&) -> Result<void> { return Ok(); });
    ASSERT_TRUE(receiver->rx_from_side(topology.value(), side).is_ok());
    ASSERT_TRUE(receiver->process_all_queues_with_timeout(0).is_ok());
    EXPECT_TRUE(receiver->sender_matches_hostname(alias, name));
}

// A board behind a relay that never learned a station's address (an empty
// address book) still identifies the station by the station predicate, while
// the general name match stays fail-closed.
TEST(RoutingSenderIdentity, StationMatchIdentifiesAStationABoardNeverLearned) {
    auto fc = Router::new_with_clock(RouterConfig::make({}).with_hostname("FC"), fixed(1'000));
    const std::string rrls = compact_of("RRLS");
    for (const auto& entry : fc->address_book()) EXPECT_NE(entry.hostname.view(), "RRLS");
    EXPECT_TRUE(fc->sender_matches_station(rrls, "RRLS"));
    EXPECT_FALSE(fc->sender_matches_hostname(rrls, "RRLS")) << "the general rule is unchanged";
    EXPECT_FALSE(fc->sender_matches_station(rrls, "GS"));
    EXPECT_TRUE(fc->sender_matches_station("RRLS", "RRLS")) << "a full-name sender, as before";
    const std::string bad[] = {"", "@addr:", "@addr:abc", "@addr:4294967296", std::string("RRLS\0", 5)};
    for (const auto& b : bad) EXPECT_FALSE(fc->sender_matches_station(b, "RRLS")) << b;
    EXPECT_FALSE(fc->sender_matches_station(rrls, ""));
    EXPECT_FALSE(fc->sender_matches_station(rrls, rrls));
}

// The station predicate fails closed when another name the receiver knows has
// the same compact identity, and an assigned address still decides.
TEST(RoutingSenderIdentity, StationMatchRefusesACompactIdentityAnotherKnownNameShares) {
    auto receiver = Router::new_with_clock(
        RouterConfig::make({}).with_hostname("identity-station-receiver").with_static_address(5000), fixed(1));
    const std::string station = "identity-collision-51666";
    const std::string other = "identity-collision-117548";
    const std::string compact = compact_of(station);
    EXPECT_EQ(sender_address_u32(station), sender_address_u32(other));
    EXPECT_TRUE(receiver->sender_matches_station(compact, station)) << "nothing known: the station's own identity";
    learn(*receiver, other, 102);
    EXPECT_FALSE(receiver->sender_matches_station(compact, station)) << "another known name shares it: refused";
    EXPECT_TRUE(receiver->sender_matches_station(compact, other))
        << "the known name itself, no other known name shares it";
    learn(*receiver, "identity-explicit-address-owner", sender_address_u32(station));
    EXPECT_FALSE(receiver->sender_matches_station(compact, station)) << "an assigned address decides alone";
}

}  // namespace
}  // namespace sedsnet::routing_test
