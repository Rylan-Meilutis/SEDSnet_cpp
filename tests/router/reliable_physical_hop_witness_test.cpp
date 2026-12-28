// Port of upstream src/tests/physical_hop_witness.rs: real advertisements
// distinguish logical address publishers from physical hop peers.
#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "discovery.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

using Clock64 = std::shared_ptr<std::atomic<uint64_t>>;
using Wire = std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>;

Clock64 new_clock(uint64_t start) { return std::make_shared<std::atomic<uint64_t>>(start); }

std::shared_ptr<Router> node(std::string_view name, const Clock64& clock) {
    return Router::new_with_clock(RouterConfig::make({}).with_sender(name), manual_clock(clock));
}

std::pair<RouterSideId, Wire> side(const Router& n) {
    auto wire = std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>();
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = true;
    RouterSideId s = n.add_side_packed_with_options(
        "physical test link",
        [wire](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> g(wire->first);
            wire->second.emplace_back(b.begin(), b.end());
            return Ok();
        },
        opts);
    return {s, wire};
}

std::vector<std::vector<uint8_t>> frames(const Wire& w) {
    std::lock_guard<std::mutex> g(w->first);
    return w->second;
}

bool is_type(const std::vector<uint8_t>& wire, DataType ty) {
    auto p = wire_format::unpack_packet(wire);
    return p.is_ok() && p.value().data_type() == ty;
}

std::vector<uint8_t> address(std::string_view name, const Clock64& clock) {
    auto source = node(name, clock);
    auto [s, out] = side(*source);
    (void)s;
    if (source->announce_discovery().is_err()) std::abort();
    if (source->process_all_queues().is_err()) std::abort();
    for (const auto& wire : frames(out)) {
        if (is_type(wire, DataType::DISCOVERY_ADDRESS)) return wire;
    }
    std::abort();  // expect("real producer emits Address17")
}

void announce(const Router& n, RouterSideId s, std::string_view name, uint64_t stamp) {
    Packet p = discovery::build_discovery_announce(name, stamp, {}).value();
    ASSERT_TRUE(n.rx_from_side(p, s).is_ok());
}

bool multiple(const Router& n, RouterSideId s, uint64_t now) {
    auto st = n.state.lock();
    return n.side_has_multiple_announcers_locked(st.get(), s, now);
}

discovery::AddressAdvertisement decode(const std::vector<uint8_t>& wire) {
    return discovery::decode_discovery_address(wire_format::unpack_packet(wire).value()).value();
}

const DiscoverySenderState& peer(const RouterInner& st, RouterSideId s, std::string_view name) {
    return *st.discovery_routes.find(s)->announcers.find(name)->second;
}

TEST(ReliablePhysicalHopWitness, ForwardedLogicalAddressesDoNotDisablePointToPointOrderedAck) {
    test::ensure_common_test_schema();
    auto clock = new_clock(0);
    auto receiver = node("PHYSICAL_LEAF", clock);
    auto [rs, acks] = side(*receiver);
    announce(*receiver, rs, "PHYSICAL_BRIDGE", 0);
    for (const char* name : {"LOGICAL_GS", "LOGICAL_VB", "LOGICAL_DAQ"}) {
        ASSERT_TRUE(receiver->rx_packed_from_side(address(name, clock), rs).is_ok());
    }
    ASSERT_EQ(receiver->state.lock()->discovery_routes.find(rs)->announcers.size(), 4u) << "logical routes remain intact";
    ASSERT_FALSE(multiple(*receiver, rs, 0)) << "forwardable Address17 cannot manufacture physical multidrop peers";
    DataEndpoint ep = config::register_endpoint_with_description("PHYSICAL_HOP_APP_EP", "test local consumer", false).value();
    const DataEndpoint eps[1] = {ep};
    DataType ty = config::register_data_type_with_description(
                      "PHYSICAL_HOP_APP", "ordinary ordered app",
                      MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), eps, ReliableMode::Ordered,
                      80)
                      .value();
    auto source = node("PHYSICAL_BRIDGE", clock);
    auto [ss, sent] = side(*source);
    source->clear_queues();
    {
        std::lock_guard<std::mutex> g(sent->first);
        sent->second.clear();
    }
    const uint8_t seven[4] = {7, 0, 0, 0};
    Packet packet = Packet::make(ty, eps, "PHYSICAL_BRIDGE", 0, bytes_of(seven)).value();
    uint64_t id = packet.packet_id();
    ASSERT_TRUE(send_reliable_to_side(*source, ss, RouterItem::from_packet(packet), false).is_ok());
    std::optional<std::vector<uint8_t>> wire;
    for (const auto& w : frames(sent)) {
        auto wid = wire_format::packet_id_from_wire(w);
        if (wid.is_ok() && wid.value() == id) {
            wire = w;
            break;
        }
    }
    ASSERT_TRUE(wire.has_value());
    ASSERT_TRUE(receiver->rx_packed_from_side(*wire, rs).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    std::optional<std::vector<uint8_t>> ack;
    for (const auto& w : frames(acks)) {
        auto p = wire_format::unpack_packet(w);
        if (p.is_err()) continue;
        const Packet& pk = p.value();
        auto pl = pk.payload();
        auto u32_at = [&](size_t o) {
            return static_cast<uint32_t>(pl[o]) | (static_cast<uint32_t>(pl[o + 1]) << 8) |
                   (static_cast<uint32_t>(pl[o + 2]) << 16) | (static_cast<uint32_t>(pl[o + 3]) << 24);
        };
        if (pk.data_type() == DataType::RELIABLE_ACK && pl.size() == 8 && u32_at(0) == ty.as_u32() && u32_at(4) == 1 &&
            pk.wire_target_senders().empty()) {
            ack = w;
            break;
        }
    }
    ASSERT_TRUE(ack.has_value()) << "actual ordinary hop ACK";
    ASSERT_TRUE(source->rx_packed_from_side(*ack, ss).is_ok());
    ASSERT_TRUE(source->state.lock()->reliable_tx.at(Router::reliable_key(ss, ty)).sent.empty());
}

// Not ported: actual_peer_layout only prints Rust's size_of/align_of of
// DiscoverySenderState (no assertion; C++ layout sizes are not Rust's).

TEST(ReliablePhysicalHopWitness, GenuineNonforwardablePeersAndZeroClockRemainShared) {
    auto clock = new_clock(0);
    auto receiver = node("TRUE_BUS", clock);
    auto [s, w] = side(*receiver);
    announce(*receiver, s, "DIRECT_A", 0);
    announce(*receiver, s, "DIRECT_B", 0);
    ASSERT_TRUE(multiple(*receiver, s, 0));
    auto st = receiver->state.lock();
    for (const auto& [name, p] : st->discovery_routes.find(s)->announcers) {
        ASSERT_TRUE(p->has_hop_local_evidence && p->last_hop_local_ms == 0) << name;
    }
}

TEST(ReliablePhysicalHopWitness, LogicalAddressFloodCannotKeepExpiredPhysicalPeerShared) {
    auto clock = new_clock(0);
    auto receiver = node("AGE_LEAF", clock);
    auto [s, w] = side(*receiver);
    announce(*receiver, s, "AGED_A", 0);
    announce(*receiver, s, "AGED_B", 0);
    ASSERT_TRUE(multiple(*receiver, s, 0));
    uint64_t later = discovery::DISCOVERY_ROUTE_TTL_MS + 1;
    clock->store(later);
    // Refresh logical reachability through the real Address decoder; never
    // physical age.
    ASSERT_TRUE(receiver->rx_packed_from_side(address("AGED_B", clock), s).is_ok());
    ASSERT_FALSE(multiple(*receiver, s, later));
    {
        auto st = receiver->state.lock();
        const auto& b = peer(st.get(), s, "AGED_B");
        ASSERT_EQ(b.last_seen_ms, later);
        ASSERT_EQ(b.last_hop_local_ms, 0u);
    }
    announce(*receiver, s, "AGED_A", later);
    ASSERT_FALSE(multiple(*receiver, s, later));
    // Actual retained empty Announce fastpath must renew B's physical witness.
    announce(*receiver, s, "AGED_B", later);
    ASSERT_TRUE(multiple(*receiver, s, later));
}

TEST(ReliablePhysicalHopWitness, ValidatedTopologyFullRetainedAndPackedFastpathRenewSamePeer) {
    auto clock = new_clock(0);
    auto receiver = node("TOPO_LEAF", clock);
    auto [s, w] = side(*receiver);
    auto wire = address("TOPO_DIRECT", clock);
    auto ad = decode(wire);
    ASSERT_TRUE(receiver->rx_packed_from_side(wire, s).is_ok());
    ASSERT_FALSE(peer(receiver->state.lock().get(), s, "TOPO_DIRECT").has_hop_local_evidence);
    const discovery::TopologyBoardNode boards[1] = {{"TOPO_DIRECT", {}, {}, {}}};
    Packet topology = discovery::build_discovery_topology("TOPO_DIRECT", 0, boards).value();
    ASSERT_TRUE(receiver->rx_from_side(topology, s).is_ok());
    ASSERT_TRUE(peer(receiver->state.lock().get(), s, "TOPO_DIRECT").has_hop_local_evidence);
    clock->store(17);
    Packet fresh_topology = discovery::build_discovery_topology("TOPO_DIRECT", 17, boards).value();
    ASSERT_TRUE(receiver->rx_from_side(fresh_topology, s).is_ok());
    ASSERT_EQ(peer(receiver->state.lock().get(), s, "TOPO_DIRECT").last_hop_local_ms, 17u);
    Packet compact_source =
        discovery::build_discovery_topology("@addr:" + std::to_string(ad.address), 0, boards).value();
    auto packed = wire_format::pack_packet(compact_source);
    clock->store(23);
    ASSERT_TRUE(receiver->consume_known_packed_topology(s, packed.span()).value());
    auto st = receiver->state.lock();
    ASSERT_EQ(st->discovery_routes.find(s)->announcers.size(), 1u);
    ASSERT_EQ(peer(st.get(), s, "TOPO_DIRECT").last_hop_local_ms, 23u);
}

TEST(ReliablePhysicalHopWitness, MalformedCrcSchemaAndGenericLivenessCannotRenewPhysicalAge) {
    auto clock = new_clock(0);
    auto receiver = node("BAD_LEAF", clock);
    auto [s, w] = side(*receiver);
    announce(*receiver, s, "DIRECT_VALID", 0);
    clock->store(99);
    const DataEndpoint disc[1] = {DataEndpoint::DISCOVERY};
    const uint8_t bad_announce[3] = {255, 7, 0};
    ASSERT_TRUE(Packet::make(DataType::DISCOVERY_ANNOUNCE, disc, "DIRECT_VALID", 99, bytes_of(bad_announce)).is_err())
        << "actual constructor rejects malformed announce width before RX";
    const uint8_t sources[4] = {1, 0, 0, 0};
    Packet malformed = Packet::make(DataType::DISCOVERY_TIMESYNC_SOURCES, disc, "DIRECT_VALID", 99, bytes_of(sources)).value();
    ASSERT_TRUE(receiver->rx_from_side(malformed, s).is_err());
    Packet valid = discovery::build_discovery_announce("DIRECT_VALID", 99, {}).value();
    auto packed = wire_format::pack_packet(valid);
    std::vector<uint8_t> bad(packed.span().begin(), packed.span().end());
    bad.back() ^= 1;
    (void)receiver->rx_packed_from_side(bad, s);
    receiver->refresh_peer_liveness(s, packet::sender_address_u32("DIRECT_VALID"));
    receiver->note_schema_received(s, "DIRECT_VALID");
    auto st = receiver->state.lock();
    const auto& p = peer(st.get(), s, "DIRECT_VALID");
    ASSERT_EQ(p.last_seen_ms, 99u);
    ASSERT_EQ(p.last_hop_local_ms, 0u);
}

TEST(ReliablePhysicalHopWitness, PhysicalClockWrapAndNumericAliasNeverUseZeroSentinel) {
    auto clock = new_clock(UINT64_MAX - 5);
    auto receiver = node("WRAP_LEAF", clock);
    auto [s, w] = side(*receiver);
    announce(*receiver, s, "WRAP_A", 0);
    announce(*receiver, s, "WRAP_B", 0);
    ASSERT_TRUE(multiple(*receiver, s, UINT64_MAX - 5));
    clock->store(3);
    ASSERT_TRUE(multiple(*receiver, s, 3));
    uint64_t later = discovery::DISCOVERY_ROUTE_TTL_MS + 1;
    clock->store(later);
    ASSERT_FALSE(multiple(*receiver, s, later));
    ASSERT_TRUE(receiver->rx_packed_from_side(address("WRAP_A", clock), s).is_ok());
    auto wire = address("WRAP_A", clock);
    auto ad = decode(wire);
    announce(*receiver, s, "@addr:" + std::to_string(ad.address), later);
    auto st = receiver->state.lock();
    ASSERT_EQ(st->discovery_routes.find(s)->announcers.size(), 2u);
    ASSERT_EQ(peer(st.get(), s, "WRAP_A").last_hop_local_ms, later);
    ASSERT_EQ(peer(st.get(), s, "WRAP_B").last_hop_local_ms, UINT64_MAX - 5);
}

TEST(ReliablePhysicalHopWitness, ColdNumericHopWitnessSurvivesActualAddressIdentityResolution) {
    auto clock = new_clock(0);
    auto receiver = node("COLD_ALIAS_LEAF", clock);
    auto [s, w] = side(*receiver);
    auto wire = address("COLD_DIRECT", clock);
    auto ad = decode(wire);
    std::string numeric = "@addr:" + std::to_string(ad.address);
    announce(*receiver, s, numeric, 0);
    ASSERT_TRUE(peer(receiver->state.lock().get(), s, numeric).has_hop_local_evidence);
    clock->store(11);
    ASSERT_TRUE(receiver->rx_packed_from_side(wire, s).is_ok());
    auto st = receiver->state.lock();
    const auto& peers = st->discovery_routes.find(s)->announcers;
    if (auto alias = peers.find(numeric); alias != peers.end()) {
        ASSERT_FALSE(alias->second->has_hop_local_evidence) << "logical alias may remain but cannot count twice";
        ASSERT_EQ(alias->second->last_hop_local_ms, 0u);
    }
    const auto& p = peer(st.get(), s, "COLD_DIRECT");
    ASSERT_TRUE(p.has_hop_local_evidence)
        << "same physical owner proof must survive actual numeric-to-hostname alias resolution";
    ASSERT_EQ(p.last_hop_local_ms, 0u) << "logical Address cannot refresh the physical observation";
}

TEST(ReliablePhysicalHopWitness, ActualCanonicalHopRefreshCannotDoubleCountOneNumericOwner) {
    auto clock = new_clock(0);
    auto receiver = node("ALIAS_GUARD_LEAF", clock);
    auto [s, w] = side(*receiver);
    auto wire = address("ALIAS_GUARD_DIRECT", clock);
    auto ad = decode(wire);
    std::string numeric = "@addr:" + std::to_string(ad.address);
    announce(*receiver, s, numeric, 0);
    ASSERT_FALSE(multiple(*receiver, s, 0));
    clock->store(11);
    ASSERT_TRUE(receiver->rx_packed_from_side(wire, s).is_ok());
    ASSERT_FALSE(multiple(*receiver, s, 11));
    clock->store(12);
    announce(*receiver, s, "ALIAS_GUARD_DIRECT", 12);
    ASSERT_FALSE(multiple(*receiver, s, 12))
        << "same actual numericowner cannot become two physicalpeers after valid canonical advertisement";
    announce(*receiver, s, "DIFFERENT_REAL_DIRECT", 12);
    ASSERT_TRUE(multiple(*receiver, s, 12)) << "actual distinct directpeer remains protected";
}

struct ColdAlias {
    std::shared_ptr<Router> receiver;
    RouterSideId s;
    Wire out;
    std::vector<uint8_t> wire;
    discovery::AddressAdvertisement ad;
    std::string numeric;
};

ColdAlias cold_alias_with_wrong_source(const Clock64& clock, std::string_view name) {
    ColdAlias c;
    c.receiver = node("MIGRATION_LEAF", clock);
    std::tie(c.s, c.out) = side(*c.receiver);
    c.wire = address(name, clock);
    c.ad = decode(c.wire);
    c.numeric = "@addr:" + std::to_string(c.ad.address);
    announce(*c.receiver, c.s, c.numeric, 0);
    Packet wrong = discovery::build_discovery_address("DIFFERENT_SOURCE", clock->load(), c.ad).value();
    if (c.receiver->rx_from_side(wrong, c.s).is_err()) std::abort();
    return c;
}

TEST(ReliablePhysicalHopWitness, WrongSourceDoesNotMigrateAndRealAddressDoesNotExtendTtl) {
    auto clock = new_clock(0);
    ColdAlias c = cold_alias_with_wrong_source(clock, "SOURCE_BOUND_DIRECT");
    {
        auto st = c.receiver->state.lock();
        ASSERT_TRUE(peer(st.get(), c.s, c.numeric).has_hop_local_evidence);
        ASSERT_FALSE(peer(st.get(), c.s, c.ad.hostname).has_hop_local_evidence);
    }
    uint64_t later = discovery::DISCOVERY_ROUTE_TTL_MS + 1;
    clock->store(later);
    ASSERT_TRUE(c.receiver->rx_packed_from_side(c.wire, c.s).is_ok());
    auto st = c.receiver->state.lock();
    ASSERT_EQ(peer(st.get(), c.s, c.ad.hostname).last_hop_local_ms, 0u);
    ASSERT_FALSE(peer(st.get(), c.s, c.ad.hostname).has_live_hop_local_evidence(later));
    const auto& peers = st->discovery_routes.find(c.s)->announcers;
    if (auto alias = peers.find(c.numeric); alias != peers.end()) {
        ASSERT_FALSE(alias->second->has_hop_local_evidence);
    }
}

TEST(ReliablePhysicalHopWitness, StaleSideOwnerCannotMigrateNewSidesPhysicalEvidence) {
    auto clock = new_clock(0);
    auto receiver = node("ABA_MIGRATION_LEAF", clock);
    auto [old, old_wire] = side(*receiver);
    RouterTxHandlerFn binding;
    {
        auto st = receiver->state.lock();
        binding = Router::side_ref(st.get(), old).value()->tx_handler;
    }
    ASSERT_TRUE(receiver->remove_side(old).is_ok());
    auto [s, w] = side(*receiver);
    ASSERT_EQ(s, old);
    auto wire = address("ABA_DIRECT", clock);
    auto ad = decode(wire);
    std::string numeric = "@addr:" + std::to_string(ad.address);
    announce(*receiver, s, numeric, 0);
    Packet wrong = discovery::build_discovery_address("DIFFERENT_SOURCE", 0, ad).value();
    ASSERT_TRUE(receiver->rx_from_side(wrong, s).is_ok());
    auto st = receiver->state.lock();
    Router::reconcile_unresolved_hop_alias_locked(st.get(), s, {ad.hostname, ad.address, ad.owner_hash}, ad.address, 0,
                                                  binding);
    ASSERT_TRUE(peer(st.get(), s, numeric).has_hop_local_evidence);
    ASSERT_FALSE(peer(st.get(), s, ad.hostname).has_hop_local_evidence);
}

TEST(ReliablePhysicalHopWitness, NewerCanonicalObservationSurvivesOldAddressCapture) {
    auto clock = new_clock(0);
    ColdAlias c = cold_alias_with_wrong_source(clock, "NEWER_DIRECT");
    clock->store(20);
    announce(*c.receiver, c.s, "NEWER_DIRECT", 20);
    RouterTxHandlerFn binding;
    {
        auto st = c.receiver->state.lock();
        binding = Router::side_ref(st.get(), c.s).value()->tx_handler;
    }
    auto st = c.receiver->state.lock();
    Router::reconcile_unresolved_hop_alias_locked(st.get(), c.s, {c.ad.hostname, c.ad.address, c.ad.owner_hash},
                                                  c.ad.address, 11, binding);
    ASSERT_EQ(peer(st.get(), c.s, "NEWER_DIRECT").last_hop_local_ms, 20u);
    ASSERT_FALSE(peer(st.get(), c.s, c.numeric).has_hop_local_evidence);
    ASSERT_EQ(peer(st.get(), c.s, c.numeric).last_hop_local_ms, 0u);
}

TEST(ReliablePhysicalHopWitness, CompetingKnownAddressOwnerKeepsConservativeNumericGuard) {
    auto clock = new_clock(0);
    ColdAlias c = cold_alias_with_wrong_source(clock, "CONTESTED_DIRECT");
    auto competitor = Router::new_with_clock(
        RouterConfig::make({}).with_sender("OTHER_KNOWN_OWNER").with_static_address(c.ad.address), manual_clock(clock));
    auto [cs, out] = side(*competitor);
    (void)cs;
    ASSERT_TRUE(competitor->announce_discovery().is_ok());
    ASSERT_TRUE(competitor->process_all_queues().is_ok());
    std::optional<std::vector<uint8_t>> other;
    for (const auto& w : frames(out)) {
        if (is_type(w, DataType::DISCOVERY_ADDRESS)) {
            other = w;
            break;
        }
    }
    ASSERT_TRUE(other.has_value());
    ASSERT_TRUE(c.receiver->rx_packed_from_side(*other, c.s).is_ok());
    ASSERT_TRUE(c.receiver->rx_packed_from_side(c.wire, c.s).is_ok());
    {
        auto st = c.receiver->state.lock();
        size_t same = 0;
        for (const auto& [name, p] : st->address_book) same += p->address == c.ad.address;
        ASSERT_GE(same, 2u) << "actual conflicting address ingestion premise";
        ASSERT_TRUE(peer(st.get(), c.s, c.numeric).has_hop_local_evidence);
    }
    announce(*c.receiver, c.s, "CONTESTED_DIRECT", 1);
    ASSERT_TRUE(multiple(*c.receiver, c.s, 0)) << "ambiguous same-address alias must not be silently merged";
}

}  // namespace
