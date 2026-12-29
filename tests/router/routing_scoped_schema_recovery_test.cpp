// Port of upstream src/tests/scoped_schema_recovery_audit.rs and its
// scoped_queries.rs / recovery_transport.rs: bounded, peer-scoped
// missing-catalog recovery. The upstream JSON audit reports (written only when
// an environment variable names an output file) are not reproduced; every
// assertion is.
#include <algorithm>
#include <map>
#include <tuple>

#include "../unit/side_transport_test_support.hpp"
#include "routing_relay_support.hpp"
#include "routing_schema_support.hpp"
#include "side_transport/tx_progress.hpp"

// `#[cfg(all(test, feature = "std"))]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::routing_test {
namespace {

using std::memory_order_relaxed;

struct Node {
    RouterPtr router;
    RouterSideId side;
    PacketLog sent;
};

Node capture_node(std::string_view name, std::shared_ptr<std::atomic<uint64_t>> clock) {
    auto node = Router::new_with_clock(sender_config(name), atomic_clock(std::move(clock)));
    PacketLog sent;
    const RouterSideId side = node->add_side_packet("shared-medium", sent.handler());
    return Node{node, side, sent};
}

void seed_missing(const Router& node, RouterSideId side, std::span<const uint32_t> addresses, uint64_t now) {
    auto st = node.state.lock();
    for (size_t i = 0; i < addresses.size(); ++i) {
        insert_announcer(*st, side, "PEER_" + std::to_string(i), full_topology_peer(addresses[i], now));
    }
    st->discovery_side_throttle[side].next_schema_request_ms = now;
}

std::vector<Packet> of_type(const std::vector<Packet>& packets, DataType ty) {
    std::vector<Packet> out;
    for (const Packet& p : packets) {
        if (p.data_type() == ty) out.push_back(p);
    }
    return out;
}

std::optional<Packet> last_of_type(const std::vector<Packet>& packets, DataType ty) {
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->data_type() == ty) return *it;
    }
    return std::nullopt;
}

std::vector<uint8_t> span_vec(std::optional<std::span<const uint8_t>> bytes) {
    if (!bytes) return {};
    return {bytes->begin(), bytes->end()};
}

// ---- scoped_queries.rs ----

TEST(RoutingScopedSchemaRecovery, ScopedQueryRecoversMissingPeerWithoutRepeatingCompleteKnownCatalog) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node receiver = capture_node("RECOVERING_NODE", clock);
    Node known = capture_node("KNOWN_PEER", clock);
    Node missing = capture_node("MISSING_PEER", clock);
    const RouterSideId side = receiver.side;
    {
        // Exact precondition under audit: topology already admitted, one
        // catalog absent. This does not seed has_schema or pretend a catalog
        // was received.
        auto st = receiver.router->state.lock();
        for (std::string_view name : {"KNOWN_PEER", "MISSING_PEER"}) {
            insert_announcer(*st, side, std::string(name), full_topology_peer(packet::sender_address_u32(name), 1000));
        }
        st->discovery_side_throttle[side].next_schema_request_ms = 1000;
    }
    size_t seen_requests = 0;
    size_t known_catalog_count = 0;
    std::optional<Packet> missing_catalog;

    for (uint64_t now : {1000u, 6000u, 11000u, 16000u}) {
        clock->store(now, memory_order_relaxed);
        {
            auto st = receiver.router->state.lock();
            for (auto& [name, peer] : st->discovery_routes.get_mut().at(side).announcers) {
                (void)name;
                peer->last_seen_ms = now;
            }
        }
        // Full, valid same-known-peer catalog is successfully learned each round.
        auto catalog = discovery::build_discovery_schema("KNOWN_PEER", now);
        ASSERT_TRUE(catalog.is_ok());
        auto wire = wire_format::pack_packet(catalog.value());
        ASSERT_TRUE(receiver.router->rx_packed_from_side(wire, side).is_ok());
        EXPECT_TRUE(announcer(*receiver.router->state.lock(), side, "KNOWN_PEER").has_schema);
        EXPECT_FALSE(announcer(*receiver.router->state.lock(), side, "MISSING_PEER").has_schema);
        ASSERT_TRUE(receiver.router->poll_discovery_announce().is_ok());
        ASSERT_TRUE(receiver.router->drain_queues_with_timeout(0).is_ok());
        const auto queries = of_type(receiver.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
        ASSERT_EQ(queries.size(), seen_requests + 1) << "one still-missing live peer must continue to recover";
        const Packet query = queries.back();
        seen_requests = queries.size();
        auto targets = discovery::schema_request_targets(query.payload());
        ASSERT_TRUE(targets.has_value()) << "automatic query is scoped";
        EXPECT_EQ(span_vec(targets), le_bytes_u32(packet::sender_address_u32("MISSING_PEER")));
        auto query_wire = wire_format::pack_packet(query);
        auto actual = wire_format::unpack_packet(query_wire);
        ASSERT_TRUE(actual.is_ok());
        EXPECT_TRUE(std::ranges::equal(actual.value().payload(), query.payload()));
        const size_t known_before = known.sent.snapshot().size();
        const size_t missing_before = missing.sent.snapshot().size();
        // Actual public Router ingress/response path, not a mocked responder.
        ASSERT_TRUE(known.router->rx_packed_from_side(query_wire, known.side).is_ok());
        ASSERT_TRUE(known.router->drain_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(missing.router->rx_packed_from_side(query_wire, missing.side).is_ok());
        ASSERT_TRUE(missing.router->drain_queues_with_timeout(0).is_ok());
        auto known_all = known.sent.snapshot();
        auto missing_all = missing.sent.snapshot();
        const auto known_replies =
            of_type(std::vector<Packet>(known_all.begin() + static_cast<std::ptrdiff_t>(known_before), known_all.end()),
                    DataType::DISCOVERY_SCHEMA);
        const auto missing_replies = of_type(
            std::vector<Packet>(missing_all.begin() + static_cast<std::ptrdiff_t>(missing_before), missing_all.end()),
            DataType::DISCOVERY_SCHEMA);
        EXPECT_TRUE(known_replies.empty()) << "already-known peer must leave this request unanswered";
        known_catalog_count += known_replies.size();
        ASSERT_EQ(missing_replies.size(), 1u) << "scoped missing peer still answers its legitimate recovery";
        missing_catalog = missing_replies[0];  // deliberately lost, not delivered
    }
    EXPECT_EQ(known_catalog_count, 0u);
    // Receiving the OTHER peer's real catalog is what closes the retry condition.
    clock->store(17000, memory_order_relaxed);
    ASSERT_TRUE(receiver.router->rx_packed_from_side(wire_format::pack_packet(*missing_catalog), side).is_ok());
    EXPECT_TRUE(announcer(*receiver.router->state.lock(), side, "MISSING_PEER").has_schema);
    clock->store(21000, memory_order_relaxed);
    ASSERT_TRUE(receiver.router->poll_discovery_announce().is_ok());
    ASSERT_TRUE(receiver.router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count_type(receiver.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST), 4u);
}

Packet query_with_body(std::span<const uint8_t> body, uint64_t now) {
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto p = Packet::make(DataType::DISCOVERY_SCHEMA_REQUEST, std::span<const DataEndpoint>(&ep, 1), "RECOVERING_NODE",
                          now, arc_bytes(body));
    if (p.is_err()) std::abort();
    return p.value();
}

TEST(RoutingScopedSchemaRecovery, ScopedRotationCoversMoreThanEightAndLegacyBuilderStaysEmpty) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node node = capture_node("OBSERVER", clock);
    const RouterSideId side = node.side;
    const std::vector<uint32_t> addresses{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    seed_missing(*node.router, side, addresses, 1000);
    std::vector<std::vector<uint32_t>> selected;
    for (uint64_t now : {1000u, 6000u, 11000u}) {
        clock->store(now, memory_order_relaxed);
        ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
        ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
        auto query = last_of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
        ASSERT_TRUE(query.has_value());
        auto targets = discovery::schema_request_targets(query->payload());
        ASSERT_TRUE(targets.has_value());
        auto scoped = scope_addresses(*targets);
        EXPECT_EQ(scoped.size(), 8u);
        selected.push_back(scoped);
        if (now == 1000) {
            for (uint64_t idle : {1001u, 2000u, 5999u}) {
                clock->store(idle, memory_order_relaxed);
                ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
                ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
                EXPECT_EQ(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST), 1u);
                auto state = node.router->state.lock();
                const auto& throttle = state->discovery_side_throttle.at(side);
                EXPECT_EQ(throttle.next_schema_request_ms, 6000u);
                EXPECT_EQ(throttle.schema_request_cursor, 8u);
            }
        }
    }
    EXPECT_EQ(selected[0], (std::vector<uint32_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    EXPECT_EQ(selected[1], (std::vector<uint32_t>{9, 10, 11, 1, 2, 3, 4, 5}));
    EXPECT_EQ(selected[2], (std::vector<uint32_t>{6, 7, 8, 9, 10, 11, 1, 2}));
    auto legacy = discovery::build_discovery_schema_request("OPERATOR", 1);
    ASSERT_TRUE(legacy.is_ok());
    EXPECT_TRUE(legacy.value().payload().empty());
    ASSERT_TRUE(node.router->request_schema().is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    auto last = last_of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
    ASSERT_TRUE(last.has_value());
    EXPECT_TRUE(last->payload().empty());
}

TEST(RoutingScopedSchemaRecovery, ScopedResponseMatchesCurrentAssignedAndLegacyAddressAfterReassignment) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node node = capture_node("RESPONDER", clock);
    const RouterSideId side = node.side;
    ASSERT_TRUE(node.router->set_address_assignment(router::AddressAssignmentMode::Static(0x1234)).is_ok());
    const std::vector<uint32_t> first_scope{0x1234};
    auto query = discovery::build_scoped_discovery_schema_request("RECOVERING_NODE", 1000, first_scope);
    ASSERT_TRUE(query.is_ok());
    ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(query.value()), side).is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 1u);
    ASSERT_TRUE(node.router->set_address_assignment(router::AddressAssignmentMode::Static(0x5678)).is_ok());
    node.sent.clear();
    clock->store(2000, memory_order_relaxed);
    auto old = discovery::build_scoped_discovery_schema_request("RECOVERING_NODE", 2000, first_scope);
    ASSERT_TRUE(old.is_ok());
    ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(old.value()), side).is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 0u);
    for (auto [at, address] : {std::pair<uint64_t, uint32_t>{3000, 0x5678},
                               std::pair<uint64_t, uint32_t>{4000, packet::sender_address_u32("RESPONDER")}}) {
        clock->store(at, memory_order_relaxed);
        const std::vector<uint32_t> scope{address};
        auto q = discovery::build_scoped_discovery_schema_request("RECOVERING_NODE", at, scope);
        ASSERT_TRUE(q.is_ok());
        ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(q.value()), side).is_ok());
        ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
        EXPECT_GT(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 0u);
        node.sent.clear();
    }
}

TEST(RoutingScopedSchemaRecovery, MalformedUnknownAndEmptyScopeKeepLegacyResponseSemantics) {
    ensure_common_test_schema();
    auto bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::vector<std::vector<uint8_t>> cases{
        {},
        bytes("legacy opaque"),
        bytes(std::string_view("SRQ\x02\x01\x01\0\0\0", 9)),
        bytes(std::string_view("SRQ\x01\0", 5)),
        bytes(std::string_view("SRQ\x01\x01\0\0\0\0", 9)),
        bytes(std::string_view("SRQ\x01\x02\x01\0\0\0\x01\0\0\0", 13)),
        bytes(std::string_view("SRQ\x01\x01\x01", 6)),
    };
    std::vector<uint8_t> too_many = bytes("SRQ\x01\x09");
    for (uint32_t v = 1; v <= 9; ++v) {
        auto le = le_bytes_u32(v);
        too_many.insert(too_many.end(), le.begin(), le.end());
    }
    cases.push_back(too_many);
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& body = cases[i];
        EXPECT_FALSE(discovery::schema_request_targets(body).has_value());
        Node node = capture_node("RESPONDER", shared_time(1000));
        const Packet p = query_with_body(body, i);
        ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(p), node.side).is_ok());
        ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 1u) << "case" << i;
    }
}

TEST(RoutingScopedSchemaRecovery, ExcludedScopeDoesNotCancelPendingOrOwnedCatalog) {
    ensure_common_test_schema();
    Node node = capture_node("RESPONDER", shared_time(1000));
    const RouterSideId side = node.side;
    auto broad = discovery::build_discovery_schema_request("RECOVERING_NODE", 1);
    ASSERT_TRUE(broad.is_ok());
    ASSERT_TRUE(node.router->learn_discovery_packet(broad.value(), side, true).is_ok());
    node.router->state.lock()->discovery_side_throttle.at(side).set_schema_response_pending(true);
    auto snapshot = [&] {
        auto st = node.router->state.lock();
        const auto& t = st->discovery_side_throttle.at(side);
        return std::make_tuple(t.schema_response_active(), t.schema_response_pending(), t.schema_response_phase,
                               t.schema_response_packet_id, st->transmit_queue.len());
    };
    const auto before = snapshot();
    EXPECT_TRUE(std::get<0>(before));
    const uint32_t assigned = node.router->current_address();
    const uint32_t target =
        (assigned != 0x9999 && packet::sender_address_u32("RESPONDER") != 0x9999) ? 0x9999u : 0x8888u;
    const std::vector<uint32_t> scope{target};
    auto excluded = discovery::build_scoped_discovery_schema_request("OTHER_RECOVERER", 2, scope);
    ASSERT_TRUE(excluded.is_ok());
    ASSERT_TRUE(node.router->learn_discovery_packet(excluded.value(), side, true).is_ok());
    EXPECT_EQ(before, snapshot());
}

TEST(RoutingScopedSchemaRecovery, RefusedQueryKeepsRotationCursorAndOriginalRetryCadence) {
    ensure_common_test_schema();
    auto now = shared_time(1000);
    auto memory = config::RuntimeMemoryConfig::make(1024 * 1024, 16, router::rust_size::TX_QUEUED, 1.0);
    ASSERT_TRUE(memory.is_ok());
    auto cfg = sender_config("OBSERVER").with_memory_config(memory.value());
    ASSERT_TRUE(cfg.is_ok());
    auto node = Router::new_with_clock(cfg.value(), atomic_clock(now));
    const RouterSideId side =
        node->add_side_packet("bus", [](const Packet&) -> Result<void> { return Ok(); });
    const std::vector<uint32_t> addresses{1, 2, 3, 4, 5, 6, 7, 8, 9};
    seed_missing(*node, side, addresses, 1000);
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto ack = Packet::make(DataType::RELIABLE_ACK, std::span<const DataEndpoint>(&ep, 1), "OWNER", 0,
                            arc_bytes(le_bytes_u64(42)));
    ASSERT_TRUE(ack.is_ok());
    ASSERT_TRUE(node->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(ack.value()), 255)).is_ok());
    EXPECT_TRUE(node->poll_discovery_announce().is_err());
    {
        auto st = node->state.lock();
        const auto& t = st->discovery_side_throttle.at(side);
        EXPECT_EQ(t.schema_request_cursor, 0u);
        EXPECT_EQ(t.next_schema_request_ms, 6000u);
    }
    node->clear_tx_queue();
    now->store(6000, memory_order_relaxed);
    ASSERT_TRUE(node->poll_discovery_announce().is_ok());
    EXPECT_EQ(node->state.lock()->discovery_side_throttle.at(side).schema_request_cursor, 8u);
}

TEST(RoutingScopedSchemaRecovery, StaleMissingPeerIsRemovedAndRestartedTopologyRequestsAgain) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node node = capture_node("OBSERVER", clock);
    const RouterSideId side = node.side;
    const std::vector<uint32_t> addresses{packet::sender_address_u32("PEER_0")};
    seed_missing(*node.router, side, addresses, 1000);
    clock->store(1001 + discovery::DISCOVERY_ROUTE_TTL_MS, memory_order_relaxed);
    ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    {
        auto st = node.router->state.lock();
        const auto* route = st->discovery_routes.find(side);
        EXPECT_FALSE(route != nullptr && route->announcers.count("PEER_0") != 0);
    }
    EXPECT_EQ(count_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST), 0u);
    const uint64_t now = 1002 + discovery::DISCOVERY_ROUTE_TTL_MS;
    clock->store(now, memory_order_relaxed);
    discovery::TopologyBoardNode board;
    board.sender_id = "PEER_0";
    auto topology = discovery::build_discovery_topology("PEER_0", now, std::span<const discovery::TopologyBoardNode>(&board, 1));
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(topology.value()), side).is_ok());
    {
        auto st = node.router->state.lock();
        const auto* route = st->discovery_routes.find(side);
        ASSERT_NE(route, nullptr);
        ASSERT_FALSE(route->announcers.empty());
        const auto& peer = *route->announcers.begin()->second;
        EXPECT_TRUE(peer.has_full_topology);
        EXPECT_FALSE(peer.has_schema);
        st->discovery_side_throttle[side].next_schema_request_ms = now;
    }
    ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    auto last = last_of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
    ASSERT_TRUE(last.has_value());
    auto targets = discovery::schema_request_targets(last->payload());
    ASSERT_TRUE(targets.has_value());
    const auto scoped = scope_addresses(*targets);
    EXPECT_NE(std::find(scoped.begin(), scoped.end(), packet::sender_address_u32("PEER_0")), scoped.end());
}

// ---- recovery_transport.rs ----

TEST(RoutingScopedSchemaRecovery, ScopedRequestReassemblesBeforeResponseOnSmallSdtTransport) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    auto source = Router::new_with_clock(sender_config("SOURCE"), fixed_clock(1000));
    FrameLog frames;
    const RouterSideId side = source->add_side_packed_with_options(
        "small", frames.handler(), RouterSideOptions{}.with_small_packet_transport(32));
    Node target = capture_node("TARGET", clock);
    std::vector<uint32_t> addresses{1, 2, 3, 4, 5, 6, 7, 8};
    addresses[0] = target.router->current_address();
    auto request = discovery::build_scoped_discovery_schema_request("SOURCE", 1000, addresses);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(send_reliable_to_side(*source, side, RouterItem::from_packet(request.value()), false).is_ok());
    const auto captured = frames.snapshot();
    ASSERT_GT(captured.size(), 1u);
    for (const auto& b : captured) EXPECT_LE(b.size(), 32u);
    for (size_t i = 0; i + 1 < captured.size(); ++i) {
        ASSERT_TRUE(target.router->rx_packed_from_side(captured[i], target.side).is_ok());
        ASSERT_TRUE(target.router->drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(count_type(target.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 0u);
    }
    ASSERT_TRUE(target.router->rx_packed_from_side(captured.back(), target.side).is_ok());
    ASSERT_TRUE(target.router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count_type(target.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 1u);
}

TEST(RoutingScopedSchemaRecovery, ZeroSourceAliasKeepsLegacyRecoveryWithoutPoisoningOtherPeers) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node node = capture_node("OBSERVER", clock);
    const RouterSideId side = node.side;
    // Address advertisements reject zero, but valid topology's compact sender
    // can be @addr:0. Exercise actual wire ingress, not just invented private
    // state.
    discovery::TopologyBoardNode board;
    board.sender_id = "@addr:0";
    auto topology =
        discovery::build_discovery_topology("@addr:0", 1000, std::span<const discovery::TopologyBoardNode>(&board, 1));
    ASSERT_TRUE(topology.is_ok());
    ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(topology.value()), side).is_ok());
    {
        auto st = node.router->state.lock();
        const auto* route = st->discovery_routes.find(side);
        ASSERT_NE(route, nullptr);
        EXPECT_EQ(route->announcers.count("@addr:0"), 1u);
    }
    const std::vector<uint32_t> addresses{0x1234};
    seed_missing(*node.router, side, addresses, 1000);
    ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    auto last = last_of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
    ASSERT_TRUE(last.has_value());
    EXPECT_TRUE(last->payload().empty())
        << "one unaddressable peer must preserve the old broad query, not fail all recovery";
    EXPECT_EQ(node.router->state.lock()->discovery_side_throttle.at(side).schema_request_cursor, 0u);
    auto schema = discovery::build_discovery_schema("@addr:0", 1001);
    ASSERT_TRUE(schema.is_ok());
    ASSERT_TRUE(node.router->rx_packed_from_side(wire_format::pack_packet(schema.value()), side).is_ok());
    clock->store(6000, memory_order_relaxed);
    ASSERT_TRUE(node.router->poll_discovery_announce().is_ok());
    ASSERT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
    last = last_of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(span_vec(discovery::schema_request_targets(last->payload())), le_bytes_u32(0x1234));
}

TEST(RoutingScopedSchemaRecovery, Finite192ByteSharedMediumCompletesMissingCatalogWithoutKnownReply) {
    ensure_common_test_schema();
    for (bool legacy : {false, true}) {
        auto now = shared_time(1000);
        auto credit = std::make_shared<std::atomic<size_t>>(192);
        struct Bus {
            std::mutex mu;
            std::vector<std::tuple<size_t, uint64_t, std::vector<uint8_t>>> accepted;
            std::vector<std::tuple<size_t, uint64_t, size_t, uint8_t>> history;
        };
        auto bus = std::make_shared<Bus>();
        std::vector<RouterPtr> nodes;
        std::vector<RouterSideId> sides;
        const char* names[3] = {"OBSERVER", "KNOWN_PEER", "MISSING_PEER"};
        for (size_t index = 0; index < 3; ++index) {
            auto node = Router::new_with_clock(sender_config(names[index]), atomic_clock(now));
            const RouterSideId side = node->add_side_packed_with_priority_and_options(
                "shared",
                [credit, bus, now, index](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
                    if (bytes.size() > 192) std::abort();  // assert!(bytes.len() <= 192)
                    size_t available = credit->load(memory_order_relaxed);
                    while (true) {
                        if (available < bytes.size()) return Err(TelemetryError::Io("side tx busy"));
                        if (credit->compare_exchange_weak(available, available - bytes.size(), memory_order_relaxed,
                                                          memory_order_relaxed)) {
                            break;
                        }
                    }
                    std::lock_guard<std::mutex> lock(bus->mu);
                    const uint64_t at = now->load(memory_order_relaxed);
                    bus->history.emplace_back(index, at, bytes.size(), priority);
                    bus->accepted.emplace_back(index, at, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                    return Ok();
                },
                RouterSideOptions{}.with_small_packet_transport(192));
            nodes.push_back(node);
            sides.push_back(side);
        }
        {
            auto st = nodes[0]->state.lock();
            for (auto [i, name] : {std::pair<size_t, const char*>{1, "KNOWN_PEER"}, {2, "MISSING_PEER"}}) {
                insert_announcer(*st, sides[0], name, full_topology_peer(nodes[i]->current_address(), 1000));
            }
            st->discovery_side_throttle[sides[0]].next_schema_request_ms = 1000;
        }
        auto initial = discovery::build_discovery_schema("KNOWN_PEER", 1000);
        ASSERT_TRUE(initial.is_ok());
        ASSERT_TRUE(nodes[0]->learn_discovery_packet(initial.value(), sides[0], true).is_ok());
        if (legacy) {
            auto query = discovery::build_discovery_schema_request("OBSERVER", 1000);
            ASSERT_TRUE(query.is_ok());
            ASSERT_TRUE(nodes[0]->emit_internal_tx(to_side_packet(sides[0], query.value()), true, true).is_ok());
        } else {
            ASSERT_TRUE(nodes[0]->poll_discovery_announce().is_ok());
        }
        std::optional<uint64_t> completed;
        // Explicit deterministic finite budget: 192 actual SDK bytes each
        // 150 ms, shared by all three senders; no carry/loan.
        for (uint64_t tick = 1000; tick <= 31000; tick += 150) {
            now->store(tick, memory_order_relaxed);
            credit->store(192, memory_order_relaxed);
            for (int round = 0; round < 12; ++round) {
                for (const auto& node : nodes) ASSERT_TRUE(node->drain_queues_with_timeout(0).is_ok());
                std::vector<std::tuple<size_t, uint64_t, std::vector<uint8_t>>> wire;
                {
                    std::lock_guard<std::mutex> lock(bus->mu);
                    wire.swap(bus->accepted);
                }
                if (wire.empty()) break;
                for (const auto& [from, at, bytes] : wire) {
                    (void)at;
                    for (size_t to = 0; to < nodes.size(); ++to) {
                        if (to != from) ASSERT_TRUE(nodes[to]->rx_packed_queue_from_side(bytes, sides[to]).is_ok());
                    }
                }
            }
            if (announcer(*nodes[0]->state.lock(), sides[0], "MISSING_PEER").has_schema) {
                completed = tick;
                // Let the old broadcast control's other catalog finish too.
                bool any = false;
                for (const auto& node : nodes) any = any || node->has_queued_work();
                if (!any) break;
            }
        }
        ASSERT_TRUE(completed.has_value()) << "legitimate missing catalog must fully assemble on finite192B medium";
        const uint64_t known_generations = nodes[1]->state.lock()->schema_response_sequence;
        if (legacy) {
            EXPECT_GT(known_generations, 0u) << "old emptyrequest control must actually create redundant known catalog";
        } else {
            EXPECT_EQ(known_generations, 0u) << "validscope must not startknowncataloggeneration";
        }
        std::lock_guard<std::mutex> lock(bus->mu);
        const auto& rows = bus->history;
        EXPECT_TRUE(std::any_of(rows.begin(), rows.end(), [](const auto& r) { return std::get<0>(r) == 2; }));
        EXPECT_TRUE(std::all_of(rows.begin(), rows.end(), [](const auto& r) { return std::get<2>(r) <= 192; }));
        std::map<uint64_t, size_t> per_time;
        for (const auto& r : rows) per_time[std::get<1>(r)] += std::get<2>(r);
        for (const auto& [time, total] : per_time) {
            (void)time;
            EXPECT_LE(total, 192u);
        }
    }
}

TEST(RoutingScopedSchemaRecovery, ExcludedRouterAndRelayStillForwardScopedRequestToDownstreamTarget) {
    ensure_common_test_schema();
    for (bool relay_role : {false, true}) {
        Node downstream = capture_node("DOWNSTREAM", shared_time(1000));
        ASSERT_TRUE(downstream.router->set_address_assignment(router::AddressAssignmentMode::Static(0x2222)).is_ok());
        FrameLog captured;
        const std::vector<uint32_t> scope{0x2222};
        auto request = discovery::build_scoped_discovery_schema_request("RECOVERER", 1000, scope);
        ASSERT_TRUE(request.is_ok());
        auto wire = wire_format::pack_packet(request.value());
        if (relay_role) {
            auto transit = new_relay_with_config(RelayConfig::make().with_sender("TRANSIT"), fixed_clock(1000));
            const RelaySideId source =
                transit->add_side_packed("upstream", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
            transit->add_side_packed("downstream", captured.handler());
            ASSERT_TRUE(transit->rx_packed_from_side(source, wire).is_ok());
            ASSERT_TRUE(transit->drain_queues_with_timeout(0).is_ok());
        } else {
            auto transit = Router::new_with_clock(sender_config("TRANSIT"), fixed_clock(1000));
            const RouterSideId source =
                transit->add_side_packed("upstream", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
            transit->add_side_packed("downstream", captured.handler());
            ASSERT_TRUE(transit->rx_packed_from_side(wire, source).is_ok());
            ASSERT_TRUE(transit->drain_queues_with_timeout(0).is_ok());
            EXPECT_EQ(transit->state.lock()->schema_response_sequence, 0u);
        }
        std::vector<Packet> forwarded;
        for (const auto& b : captured.snapshot()) {
            auto p = wire_format::unpack_packet(b);
            ASSERT_TRUE(p.is_ok());
            forwarded.push_back(p.value());
        }
        EXPECT_EQ(count_type(forwarded, DataType::DISCOVERY_SCHEMA_REQUEST), 1u) << "relay_role=" << relay_role;
        EXPECT_EQ(count_type(forwarded, DataType::DISCOVERY_SCHEMA), 0u);
        auto query = last_of_type(forwarded, DataType::DISCOVERY_SCHEMA_REQUEST);
        ASSERT_TRUE(query.has_value());
        EXPECT_TRUE(std::ranges::equal(query->payload(), request.value().payload()));
        ASSERT_TRUE(downstream.router->rx_packed_from_side(wire_format::pack_packet(*query), downstream.side).is_ok());
        ASSERT_TRUE(downstream.router->drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(count_type(downstream.sent.snapshot(), DataType::DISCOVERY_SCHEMA), 1u);
    }
}

TEST(RoutingScopedSchemaRecovery, ThrottleBooleanFlagsPreserveAllCombinationsAndIndependentState) {
    using Getter = bool (DiscoverySideThrottleState::*)() const;
    using Setter = void (DiscoverySideThrottleState::*)(bool);
    const Getter getters[5] = {
        &DiscoverySideThrottleState::schema_response_active, &DiscoverySideThrottleState::schema_response_started,
        &DiscoverySideThrottleState::schema_response_pending, &DiscoverySideThrottleState::pending_incremental,
        &DiscoverySideThrottleState::has_sent_full};
    const Setter setters[5] = {&DiscoverySideThrottleState::set_schema_response_active,
                               &DiscoverySideThrottleState::set_schema_response_started,
                               &DiscoverySideThrottleState::set_schema_response_pending,
                               &DiscoverySideThrottleState::set_pending_incremental,
                               &DiscoverySideThrottleState::set_has_sent_full};
    EXPECT_EQ(DiscoverySideThrottleState{}.flags, 0);
    for (uint8_t reserved : {uint8_t{0}, uint8_t{0xe0}}) {
        for (uint8_t combination = 0; combination < 32; ++combination) {
            DiscoverySideThrottleState state;
            state.flags = reserved;
            state.schema_request_cursor = 0x12345678;
            state.schema_response_phase = SchemaResponsePhase::Owned;
            state.incremental_retries_remaining = 7;
            state.next_schema_request_ms = 6000;
            state.next_schema_response_ms = 9000;
            for (size_t i = 0; i < 5; ++i) (state.*setters[i])((combination & (1 << i)) != 0);
            EXPECT_EQ(state.flags, reserved | combination);
            EXPECT_EQ(DiscoverySideThrottleState(state).flags, state.flags);
            for (size_t index = 0; index < 5; ++index) {
                for (bool value : {false, true}) {
                    DiscoverySideThrottleState copy = state;
                    (copy.*setters[index])(value);
                    const uint8_t expected =
                        value ? static_cast<uint8_t>(reserved | combination | (1 << index))
                              : static_cast<uint8_t>((reserved | combination) & ~(1 << index));
                    EXPECT_EQ(copy.flags, expected);
                    for (size_t bit = 0; bit < 5; ++bit) EXPECT_EQ((copy.*getters[bit])(), (expected & (1 << bit)) != 0);
                    EXPECT_EQ(copy.schema_request_cursor, 0x12345678u);
                    EXPECT_EQ(copy.schema_response_phase, SchemaResponsePhase::Owned);
                    EXPECT_EQ(copy.incremental_retries_remaining, 7);
                    EXPECT_EQ(copy.next_schema_request_ms, 6000u);
                    EXPECT_EQ(copy.next_schema_response_ms, 9000u);
                }
            }
        }
    }
}

// Run SMALL_BUDGET_NODE for ten minutes with one full-topology peer missing
// its catalog. Whenever the node names that peer in a schema request, the
// peer answers with its whole catalog in SDT chunks (`answer`), as on a CAN
// bus. Returns the request times.
std::pair<std::vector<uint64_t>, uint8_t> unanswerable_catalog_requests(bool answer) {
    ensure_common_test_schema();
    auto clock = shared_time(1000);
    Node node = capture_node("SMALL_BUDGET_NODE", clock);
    const RouterSideId side = node.side;
    const std::string peer = "LARGE_CATALOG_PEER";
    const uint32_t address = packet::sender_address_u32(peer);
    const std::vector<uint32_t> addresses{address};
    seed_missing(*node.router, side, addresses, 1000);
    {
        auto st = node.router->state.lock();
        auto& route = st->discovery_routes.get_mut().at(side);
        auto it = route.announcers.find("PEER_0");
        if (it == route.announcers.end()) std::abort();
        auto state = std::move(it->second);
        route.announcers.erase(it);
        route.announcers.insert_or_assign(peer, std::move(state));
    }
    auto catalog = discovery::build_discovery_schema(peer, 1000);
    if (catalog.is_err()) std::abort();
    std::vector<std::vector<uint8_t>> chunks;
    size_t next_chunk = 0;
    auto sent = side_transport::send_packet_chunks(
        catalog.value(), 110, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(peer.data()), peer.size()),
        next_chunk, [&](std::span<const uint8_t> chunk) -> Result<void> {
            chunks.emplace_back(chunk.begin(), chunk.end());
            return Ok();
        });
    if (sent.is_err()) std::abort();
    EXPECT_GT(chunks.size(), 8u) << "catalog spans many chunks: " << chunks.size();
    // Far less room than the catalog's chunk assembly needs, as on an 8 KiB
    // board receiving another board's 4-5 KiB catalog.
    size_t needed = 0;
    for (const auto& c : chunks) needed += c.size() + 48;
    {
        auto st = node.router->state.lock();
        const size_t protected_bytes = st->protected_metadata_bytes_used();
        st->memory.max_queue_budget = protected_bytes + needed / 2;
    }
    size_t handled = 0;
    for (uint64_t now = 1000; now <= 600'000; now += 1000) {
        clock->store(now, memory_order_relaxed);
        {
            auto st = node.router->state.lock();
            for (auto& [name, state] : st->discovery_routes.get_mut().at(side).announcers) {
                (void)name;
                state->last_seen_ms = now;
            }
        }
        EXPECT_TRUE(node.router->poll_discovery_announce().is_ok());
        EXPECT_TRUE(node.router->drain_queues_with_timeout(0).is_ok());
        const auto requests = of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST);
        for (size_t i = handled; i < requests.size(); ++i) {
            auto targets = discovery::schema_request_targets(requests[i].payload());
            if (!targets) std::abort();
            EXPECT_EQ(scope_addresses(*targets), std::vector<uint32_t>{address});
            if (answer) {
                for (const auto& chunk : chunks) (void)node.router->rx_packed_from_side(chunk, side);
                (void)node.router->drain_queues_with_timeout(0);
            }
        }
        handled = requests.size();
    }
    auto st = node.router->state.lock();
    const auto& state = announcer(*st, side, peer);
    EXPECT_FALSE(state.has_schema);
    std::vector<uint64_t> times;
    for (const Packet& p : of_type(node.sent.snapshot(), DataType::DISCOVERY_SCHEMA_REQUEST)) times.push_back(p.timestamp());
    return {times, state.schema_refusals};
}

// A catalog this node's chunk receive budget refuses can never be reassembled
// here. Back off per refusal; never give up entirely.
TEST(RoutingScopedSchemaRecovery, RefusedCatalogBacksOffInsteadOfBeingRequestedForever) {
    auto [times, refusals] = unanswerable_catalog_requests(true);
    EXPECT_GE(refusals, 3) << "refusals " << int(refusals);
    // 10 minutes at the 5 s baseline retry would be about 120 requests.
    EXPECT_LE(times.size(), 12u) << "requests after refusals";
    ASSERT_FALSE(times.empty());
    EXPECT_GE(times.back(), 400'000u) << "backed off, not abandoned";
    for (size_t i = 1; i < times.size(); ++i) {
        EXPECT_LE(times[i] - times[i - 1], discovery::DISCOVERY_SCHEMA_REFUSED_RETRY_MAX_MS + 1000);
    }
}

// A catalog that is merely lost (lossy link, nothing refused here) keeps the
// baseline recovery cadence: those requests also make the peer re-announce.
TEST(RoutingScopedSchemaRecovery, LostCatalogKeepsTheBaselineRecoveryCadence) {
    auto [times, refusals] = unanswerable_catalog_requests(false);
    EXPECT_EQ(refusals, 0);
    EXPECT_GE(times.size(), 100u) << "lost-catalog requests: " << times.size();
}

}  // namespace
}  // namespace sedsnet::routing_test
#endif  // SEDSNET_FEATURE_STD
