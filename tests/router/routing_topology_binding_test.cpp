// Port of upstream src/router/topology_binding_tests.rs: a P2P stream opened
// toward a topology-only peer (known through a bridge's connections, not an
// address advertisement) binds the peer's address on its first SYN|ACK and
// never rebinds; mismatches stay inert.
#include "routing_support.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::P2P_STREAM_ACK;
using router::P2P_STREAM_DATA;
using router::P2P_STREAM_FIN;
using router::P2P_STREAM_RST;
using router::P2P_STREAM_SYN;
using router::P2pStreamEvent;
using router::P2pStreamEventKind;

struct Observed {
    P2pStreamEventKind kind;
    uint32_t address;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> bytes_of(std::string_view s) { return {s.begin(), s.end()}; }

/// Upstream `Router::encode_p2p_payload` (`#[cfg(test)]`): a plain
/// (non-stream) P2P message.
Result<router::SharedBytes> encode_p2p_payload(std::string_view src_hostname, router::NodeAddress src_address,
                                               router::P2pPort src_port, router::P2pPort dst_port,
                                               std::span<const uint8_t> payload) {
    return Router::encode_p2p_message(src_hostname, src_address, src_port, dst_port, payload, false);
}

struct Identity {
    std::string sender;
    std::string name;
    uint32_t address;
};

struct Fixture {
    std::shared_ptr<Router> r;
    RouterSideId side = 0;
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Observed>> events = std::make_shared<std::vector<Observed>>();

    Fixture() {
        r = Router::new_with_clock(RouterConfig::make({}).with_sender("TOPO_SOURCE"),
                                   router::make_fn_clock([] { return uint64_t{0}; }));
        side = r->add_side_packed("bridge", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
        discovery::TopologyBoardNode board;
        board.sender_id = "TOPO_BRIDGE";
        board.connections = {"TOPO_LEAF"};
        const std::vector<discovery::TopologyBoardNode> boards{board};
        EXPECT_TRUE(r->rx_from_side(discovery::build_discovery_topology("TOPO_BRIDGE", 0, boards).value(), side).is_ok());
        EXPECT_TRUE(r->process_all_queues().is_ok());
        for (const auto& p : r->address_book()) EXPECT_NE(p.hostname.view(), "TOPO_LEAF");
        auto m = mu;
        auto output = events;
        EXPECT_TRUE(r->bind_p2p_stream_port(91, [m, output](P2pStreamEvent e) -> Result<void> {
                         std::lock_guard<std::mutex> lock(*m);
                         output->push_back(Observed{e.kind, e.peer_address, to_vec(e.payload)});
                         return Ok();
                     }).is_ok());
    }

    uint32_t open() const { return r->open_p2p_stream_to_hostname("TOPO_LEAF", 90, 91).value(); }

    void emit(const Identity& identity, std::pair<uint16_t, uint16_t> ports, uint8_t flags,
              std::pair<uint32_t, uint32_t> ids, std::string_view body) const {
        const auto body_bytes = bytes_of(body);
        const auto stream = Router::encode_p2p_stream_payload(flags, ids.first, ids.second, 0, body_bytes).value();
        const auto outer = Router::encode_p2p_stream_message(identity.name, identity.address, ports.first,
                                                             ports.second, std::span<const uint8_t>(stream))
                               .value();
        const DataEndpoint discovery_ep = DataEndpoint::DISCOVERY;
        const auto packet = Packet::make(DataType::P2P_MESSAGE, std::span<const DataEndpoint>(&discovery_ep, 1),
                                         identity.sender, 0,
                                         sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(outer)))
                                .value();
        const auto wire = wire_format::pack_packet(packet);
        ASSERT_TRUE(r->rx_packed_from_side(wire, side).is_ok());
    }

    void known(uint32_t address) const {
        auto peer = Router::new_with_clock(RouterConfig::make({}).with_sender("TOPO_LEAF").with_static_address(address),
                                           router::make_fn_clock([] { return uint64_t{0}; }));
        discovery::LinkCapabilities caps;
        caps.version = 1;
        const auto ad = peer->local_address_advertisement({}, {}, {}, caps, 0);
        std::optional<router::PreparedAddressRecords> staged;
        {
            auto st = r->state.lock();
            auto prepared = Router::prepare_address_record(*st, ad, 0);
            ASSERT_TRUE(prepared.is_ok());
            staged = std::move(prepared).value();
        }
        ASSERT_TRUE(r->ingest_prepared_address(ad, std::move(*staged)).is_ok());
    }

    std::tuple<uint32_t, bool, uint32_t, bool> session(uint32_t id) const {
        auto st = r->state.lock();
        const auto& s = st->local_services->p2p_stream_sessions.at(id);
        return {s.peer_address, s.peer_address_bound, s.peer_stream_id, s.connected};
    }

    uint64_t revision() const { return r->state.lock()->p2p_revision; }

    std::vector<Observed> observed() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *events;
    }
};

using Session = std::tuple<uint32_t, bool, uint32_t, bool>;

TEST(RoutingTopologyBinding, ProvisionalEarlyDataThenSynackBindsZeroAndNeverRebinds) {
    Fixture f;
    const uint32_t id = f.open();
    const uint32_t compact = packet::sender_address_u32("TOPO_LEAF");
    EXPECT_EQ(f.session(id), (Session{compact, false, 0, false}));
    // The existing actual codec permits declared node address 0. It is not a
    // source-stream-ID sentinel and must survive first address binding.
    const auto codec0 = bytes_of("codec0");
    const auto outer = encode_p2p_payload("TOPO_LEAF", 0, 90, 91, codec0).value();
    EXPECT_EQ(Router::decode_p2p_payload(outer).value().source_address, 0u);
    f.emit({"TOPO_LEAF", "TOPO_LEAF", 0}, {90, 91}, P2P_STREAM_DATA, {7, id}, "early");
    EXPECT_EQ(f.session(id), (Session{compact, false, 0, false}));
    {
        const auto events = f.observed();
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].kind, P2pStreamEventKind::Data);
        EXPECT_EQ(events[0].address, 0u);
        EXPECT_EQ(events[0].payload, bytes_of("early"));
    }
    f.emit({"TOPO_LEAF", "TOPO_LEAF", 0}, {90, 91}, P2P_STREAM_SYN | P2P_STREAM_ACK, {7, id}, "");
    EXPECT_EQ(f.session(id), (Session{0, true, 7, true}));
    const uint64_t revision = f.revision();
    const size_t count = f.observed().size();
    for (uint8_t flags : {static_cast<uint8_t>(P2P_STREAM_SYN | P2P_STREAM_ACK), P2P_STREAM_DATA, P2P_STREAM_FIN,
                          P2P_STREAM_RST}) {
        f.emit({"TOPO_LEAF", "TOPO_LEAF", 1}, {90, 91}, flags, {7, id}, "");
        EXPECT_EQ(f.revision(), revision);
        EXPECT_EQ(f.observed().size(), count);
        EXPECT_EQ(f.session(id), (Session{0, true, 7, true}));
    }
    f.emit({"TOPO_LEAF", "TOPO_LEAF", 0}, {90, 91}, P2P_STREAM_DATA, {7, id}, "bound");
    const auto events = f.observed();
    ASSERT_FALSE(events.empty());
    EXPECT_EQ(events.back().payload, bytes_of("bound"));
}

TEST(RoutingTopologyBinding, ProvisionalMismatchesAreInertAndKnownBookConstrainsFirstAck) {
    Fixture f;
    const uint32_t id = f.open();
    const Session before = f.session(id);
    uint64_t rev = f.revision();
    struct Case {
        const char* sender;
        const char* name;
        std::pair<uint16_t, uint16_t> ports;
        std::pair<uint32_t, uint32_t> ids;
    };
    for (const Case& c : {Case{"OTHER", "TOPO_LEAF", {90, 91}, {7, id}}, Case{"OTHER", "OTHER", {90, 91}, {7, id}},
                          Case{"TOPO_LEAF", "TOPO_LEAF", {92, 91}, {7, id}},
                          Case{"TOPO_LEAF", "TOPO_LEAF", {90, 92}, {7, id}},
                          Case{"TOPO_LEAF", "TOPO_LEAF", {90, 91}, {7, id + 1}},
                          Case{"TOPO_LEAF", "TOPO_LEAF", {90, 91}, {0, id}}}) {
        f.emit({c.sender, c.name, 77}, c.ports, P2P_STREAM_SYN | P2P_STREAM_ACK, c.ids, "");
        EXPECT_EQ(f.session(id), before);
        EXPECT_EQ(f.revision(), rev);
        EXPECT_TRUE(f.observed().empty());
    }
    f.known(77);
    rev = f.revision();
    f.emit({"TOPO_LEAF", "TOPO_LEAF", 78}, {90, 91}, P2P_STREAM_SYN | P2P_STREAM_ACK, {7, id}, "");
    EXPECT_EQ(f.session(id), before);
    EXPECT_EQ(f.revision(), rev);
    EXPECT_TRUE(f.observed().empty());
    f.emit({"TOPO_LEAF", "TOPO_LEAF", 77}, {90, 91}, P2P_STREAM_SYN | P2P_STREAM_ACK, {7, id}, "");
    EXPECT_EQ(f.session(id), (Session{77, true, 7, true}));
}

TEST(RoutingTopologyBinding, StaleAssignedTargetNeverBecomesProvisionalBeforeAllocation) {
    Fixture f;
    f.known(77);
    const auto old = f.r->resolve_hostname("TOPO_LEAF");
    ASSERT_TRUE(old.has_value());
    f.known(78);
    auto snapshot = [&] {
        auto st = f.r->state.lock();
        const auto& s = *st->local_services;
        return std::make_tuple(st->p2p_revision, s.next_p2p_stream_id, s.p2p_stream_sessions.size());
    };
    const auto before = snapshot();
    auto opened = f.r->open_p2p_stream_to_entry(*old, 90, 91);
    ASSERT_TRUE(opened.is_err());
    EXPECT_TRUE(opened.error().is(TelemetryError::Kind::Io, "p2p target identity changed"));
    EXPECT_EQ(before, snapshot());
}

TEST(RoutingTopologyBinding, CompactAliasAcceptsOnlyCurrentUniqueTopologyName) {
    Fixture f;
    const uint32_t id = f.open();
    const std::string alias = "@addr:" + std::to_string(packet::sender_address_u32("TOPO_LEAF"));
    EXPECT_TRUE(f.r->sender_matches_hostname(alias, "TOPO_LEAF"));
    const uint64_t rev = f.revision();
    f.emit({"@addr:0", "TOPO_LEAF", 77}, {90, 91}, P2P_STREAM_SYN | P2P_STREAM_ACK, {7, id}, "");
    EXPECT_EQ(f.revision(), rev);
    EXPECT_EQ(std::get<2>(f.session(id)), 0u);
    f.emit({alias, "TOPO_LEAF", 77}, {90, 91}, P2P_STREAM_SYN | P2P_STREAM_ACK, {7, id}, "");
    EXPECT_EQ(f.session(id), (Session{77, true, 7, true}));
}

TEST(RoutingTopologyBinding, CompactP2pFramingRoundTripsAndKeepsStreamsApartFromDatagrams) {
    const auto data = bytes_of(std::string_view("SDSP\x01" "data", 9));
    const auto plain = encode_p2p_payload("NODE", 0xDEAD'BEEF, 49152, 4000, data).value();
    EXPECT_EQ(plain.len(), 1u + 2 + 3 + 4 + 1 + 4 + 9);
    const auto decoded = Router::decode_p2p_payload(plain).value();
    EXPECT_EQ(decoded.source_hostname, "NODE");
    EXPECT_EQ(decoded.source_address, 0xDEAD'BEEFu);
    EXPECT_EQ(decoded.source_port, 49152);
    EXPECT_EQ(decoded.destination_port, 4000);
    EXPECT_EQ(to_vec(decoded.payload), data);
    EXPECT_FALSE(Router::decode_p2p_stream_payload(decoded).value().has_value());
    const auto body = bytes_of("body");
    const auto section = Router::encode_p2p_stream_payload(P2P_STREAM_DATA, 3, 7, 300, body).value();
    const auto message =
        Router::encode_p2p_stream_message("NODE", 1, 49152, 4000, std::span<const uint8_t>(section)).value();
    // tag, ports 2+3, address 4, hostname 1+4, ids 1+1, sequence 2, body 4.
    EXPECT_EQ(message.len(), 1u + 5 + 4 + 5 + 4 + 4);
    const auto decoded_message = Router::decode_p2p_payload(message).value();
    const auto stream = Router::decode_p2p_stream_payload(decoded_message).value();
    ASSERT_TRUE(stream.has_value());
    EXPECT_EQ(stream->flags, P2P_STREAM_DATA);
    EXPECT_EQ(stream->source_stream_id, 3u);
    EXPECT_EQ(stream->destination_stream_id, 7u);
    EXPECT_EQ(stream->sequence, 300u);
    EXPECT_EQ(to_vec(stream->payload), body);
    // Version 1 tags, stray flag bits and truncation are rejected.
    const std::vector<uint8_t> bad1{1, 0, 0};
    const std::vector<uint8_t> bad2{0x81, 1, 1, 0, 0, 0, 0, 0};
    const std::vector<uint8_t> bad3(message.begin(), message.begin() + 7);
    for (const auto& bad : {bad1, bad2, bad3}) EXPECT_TRUE(Router::decode_p2p_payload(bad).is_err());
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
