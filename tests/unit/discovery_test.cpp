// Port of src/discovery/bounded_decode_tests.rs, src/tests/borrowed_election.rs
// and src/tests/topology_scratch_sharing_equivalence.rs (estimator oracle),
// plus direct checks of the discovery helpers.
#include <gtest/gtest.h>

#include <map>

#include "discovery.hpp"
#include "macros.hpp"
#include "test_support.hpp"

using namespace sedsnet;
using namespace sedsnet::discovery;

namespace {

AddressAdvertisement borrowed_peer() {
    AddressAdvertisement a;
    a.hostname = "borrowed-peer";
    a.address = 42;
    a.requested_address = 42;
    a.mode = ADDRESS_MODE_STATIC;
    a.state = ADDRESS_STATE_APPROVED;
    a.birth_ms = 123;
    a.owner_hash = 456;
    a.reachable_endpoints = {DataEndpoint(4001)};
    a.reachable_network_variables = {DataType(4002)};
    a.reachable_timesync_sources = {"peer-clock"};
    a.link_capabilities = LinkCapabilities{1, 3, 2, 64, 40, 8};
    return a;
}

std::vector<uint8_t> bytes_of(const Packet& p) { return {p.payload().begin(), p.payload().end()}; }

Packet topology_packet(const std::vector<uint8_t>& payload) {
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    auto p = Packet::make(DataType::DISCOVERY_TOPOLOGY, eps, "GS", 0, SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
    EXPECT_TRUE(p.is_ok());
    return p.value();
}

}  // namespace

TEST(DiscoveryBoundedDecode, SchemaDeltaOwnsOnlyChangedDefinitionsAndValidatesTheWholePayload) {
    auto original = config::export_schema();
    auto updated = original;
    ASSERT_FALSE(updated.types.empty());
    DataType id = updated.types[0].id;
    updated.types[0].priority = 255;
    updated.types[0].endpoints.push_back(DataEndpoint(UINT32_MAX - 11));
    auto packet = build_discovery_schema_from_owned_snapshot("rf", 1, updated);
    ASSERT_TRUE(packet.is_ok());
    auto delta = decode_schema_changes(packet->payload());
    ASSERT_TRUE(delta.is_ok()) << delta.error().to_string();
    EXPECT_TRUE(delta->endpoints.empty());
    ASSERT_EQ(delta->types.size(), 1u);
    EXPECT_EQ(delta->types[0].id, id);
    EXPECT_EQ(delta->types[0].priority, 255);
    const auto& eps = delta->types[0].endpoints;
    EXPECT_NE(std::find(eps.begin(), eps.end(), DataEndpoint(UINT32_MAX - 11)), eps.end());
    auto malformed = bytes_of(packet.value());
    malformed.push_back(0);
    EXPECT_TRUE(decode_schema_changes(malformed).is_err());
    auto unchanged = build_discovery_schema_from_owned_snapshot("rf", 1, original);
    auto same = decode_schema_changes(unchanged->payload());
    ASSERT_TRUE(same.is_ok());
    EXPECT_TRUE(same->types.empty() && same->endpoints.empty());
}

TEST(DiscoveryBoundedDecode, SchemaDeltaRetainsUnknownEndpointsAndRuntimeTypes) {
    auto updated = config::export_schema();
    auto endpoint = updated.endpoints[0];
    endpoint.id = DataEndpoint(UINT32_MAX - 13);
    endpoint.name = "runtime_delta_endpoint";
    updated.endpoints.push_back(endpoint);
    auto ty = updated.types[0];
    ty.id = DataType(UINT32_MAX - 13);
    ty.name = "runtime_delta_type";
    ty.endpoints = {endpoint.id};
    updated.types.push_back(ty);
    auto packet = build_discovery_schema_from_owned_snapshot("rf", 1, updated);
    auto delta = decode_schema_changes(packet->payload());
    ASSERT_TRUE(delta.is_ok());
    ASSERT_EQ(delta->types.size(), 1u);
    ASSERT_EQ(delta->endpoints.size(), 1u);
    EXPECT_EQ(delta->types[0].id, ty.id);
    EXPECT_EQ(delta->types[0].endpoints, ty.endpoints);
    EXPECT_EQ(delta->endpoints[0].id, endpoint.id);
}

TEST(DiscoveryBoundedDecode, BorrowedAddressRequiresCompleteCountsStringsAndLinkContract) {
    auto advertisement = borrowed_peer();
    auto pkt = build_discovery_address("borrowed-peer", 1, advertisement);
    ASSERT_TRUE(pkt.is_ok());
    auto payload = bytes_of(pkt.value());
    auto view = decode_address_view(payload);
    ASSERT_TRUE(view.is_ok());
    EXPECT_EQ(view->hostname, advertisement.hostname);
    EXPECT_EQ(view->birth_ms, 123u);
    EXPECT_EQ(view->owner_hash, 456u);
    EXPECT_EQ(view->link_capabilities, advertisement.link_capabilities);
    EXPECT_EQ(view->endpoints().to_vec(), advertisement.reachable_endpoints);
    EXPECT_EQ(view->variables().to_vec(), advertisement.reachable_network_variables);
    EXPECT_EQ(view->sources().to_vec(), std::vector<std::string_view>{"peer-clock"});
    auto decoded = decode_discovery_address(pkt.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), advertisement);
    for (size_t end = 0; end < payload.size(); ++end) {
        EXPECT_TRUE(decode_address_view(std::span<const uint8_t>(payload).first(end)).is_err()) << "truncation " << end;
    }
    auto trailing = payload;
    trailing.push_back(0);
    EXPECT_TRUE(decode_address_view(trailing).is_err());
    auto bad_count = payload;
    size_t offset = 27 + 4 + advertisement.hostname.size();
    write_le<uint32_t>(UINT32_MAX, bad_count.data() + offset);
    EXPECT_TRUE(decode_address_view(bad_count).is_err());
    auto invalid_utf8 = payload;
    invalid_utf8[31] = 255;
    EXPECT_TRUE(decode_address_view(invalid_utf8).is_err());
}

TEST(DiscoveryBoundedDecode, EquivalentSchemaDefinitionsAreDetectedWithoutOwnedDecode) {
    auto one_endpoint = [](DataEndpoint id) {
        std::vector<uint8_t> payload;
        push_le<uint32_t>(payload, 3);
        push_le<uint32_t>(payload, 1);
        push_le<uint32_t>(payload, id.value);
        payload.push_back(0);
        auto meta = config::get_endpoint_meta(id);
        push_le<uint32_t>(payload, static_cast<uint32_t>(meta.name.size()));
        payload.insert(payload.end(), meta.name.view().begin(), meta.name.view().end());
        push_le<uint32_t>(payload, 0);
        push_le<uint32_t>(payload, 0);
        return payload;
    };
    auto known = discovery_schema_payload_is_fully_known(one_endpoint(DataEndpoint::DISCOVERY));
    ASSERT_TRUE(known.is_ok());
    EXPECT_TRUE(known.value());
    auto unknown = discovery_schema_payload_is_fully_known(one_endpoint(DataEndpoint(UINT32_MAX - 7)));
    ASSERT_TRUE(unknown.is_ok());
    EXPECT_FALSE(unknown.value());
}

TEST(DiscoveryBoundedDecode, ReusedIdsWithChangedSchemaAreNotTreatedAsKnown) {
    auto schema = config::export_schema();
    auto original = build_discovery_schema_from_owned_snapshot("test", 1, schema);
    ASSERT_TRUE(discovery_schema_payload_is_fully_known(original->payload()).value());
    for (int change = 0; change < 4; ++change) {
        auto updated = schema;
        switch (change) {
            case 0: updated.endpoints[0].name += "_CHANGED"; break;
            case 1: updated.endpoints[0].link_local_only = !updated.endpoints[0].link_local_only; break;
            case 2: updated.types[0].name += "_CHANGED"; break;
            default: updated.types[0].endpoints.push_back(DataEndpoint(UINT32_MAX - 7)); break;
        }
        auto packet = build_discovery_schema_from_owned_snapshot("test", 2, updated);
        EXPECT_FALSE(discovery_schema_payload_is_fully_known(packet->payload()).value())
            << "change " << change << " was silently ignored";
    }
}

TEST(DiscoveryBoundedDecode, UnknownManagedVariableIdsSurviveDiscoveryBeforeSchemaMerge) {
    DataType unknown(4090);
    DataEndpoint unknown_endpoint(4090);
    AddressAdvertisement a;
    a.hostname = "flight";
    a.address = 42;
    a.requested_address = 42;
    a.mode = ADDRESS_MODE_STATIC;
    a.state = ADDRESS_STATE_APPROVED;
    a.birth_ms = 10;
    a.owner_hash = 20;
    a.reachable_endpoints = {unknown_endpoint};
    a.reachable_network_variables = {unknown};
    a.link_capabilities = LinkCapabilities{1, 0, 0, 128, 40, 4};
    auto packet = build_discovery_address("FC", 1, a);
    auto decoded = decode_discovery_address(packet.value());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->reachable_endpoints, std::vector<DataEndpoint>{unknown_endpoint});
    EXPECT_EQ(decoded->reachable_network_variables, std::vector<DataType>{unknown});
    auto request = build_managed_variable_request("GS", 2, unknown);
    EXPECT_EQ(decode_managed_variable_request(request.value()).value(), unknown);
}

TEST(DiscoveryBoundedDecode, CorruptTimesyncCountIsRejectedWithoutReserving) {
    uint8_t max[4];
    write_le<uint32_t>(UINT32_MAX, max);
    EXPECT_TRUE(decode_discovery_timesync_sources_payload(max).is_err());
}

TEST(DiscoveryBoundedDecode, CorruptTopologyCountIsRejectedWithoutReserving) {
    uint8_t max[4];
    write_le<uint32_t>(UINT32_MAX, max);
    EXPECT_TRUE(decode_discovery_topology_payload(max).is_err());
}

TEST(DiscoveryBoundedDecode, CorruptSchemaCountsAreRejectedWithoutReserving) {
    std::vector<uint8_t> endpoints;
    push_le<uint32_t>(endpoints, 3);
    push_le<uint32_t>(endpoints, UINT32_MAX);
    EXPECT_TRUE(decode_discovery_schema_payload(endpoints).is_err());

    std::vector<uint8_t> types;
    push_le<uint32_t>(types, 3);
    push_le<uint32_t>(types, 0);
    push_le<uint32_t>(types, UINT32_MAX);
    EXPECT_TRUE(decode_discovery_schema_payload(types).is_err());
}

TEST(DiscoveryBoundedDecode, BorrowedTopologyComparisonRequiresExactUnchangedSemantics) {
    std::vector<TopologyBoardNode> nodes = {
        {"AB", {DataEndpoint(400)}, {"UTC"}, {"GS"}},
        {"VB", {DataEndpoint(401)}, {}, {"AB", "GS"}},
    };
    const std::string absent[] = {"ABSENT"};
    auto full = build_discovery_topology("GS", 0, nodes);
    auto delta = build_discovery_topology_delta("GS", 0, std::span<const TopologyBoardNode>(nodes).subspan(1), absent);
    ASSERT_TRUE(full.is_ok() && delta.is_ok());
    EXPECT_EQ(topology_payload_matches_retained(full->payload(), nodes), std::optional<bool>(true));
    EXPECT_EQ(topology_payload_matches_retained(delta->payload(), nodes), std::optional<bool>(false));
    const std::string vb[] = {"VB"};
    auto removal = build_discovery_topology_delta("GS", 0, {}, vb);
    EXPECT_EQ(topology_payload_matches_retained(removal->payload(), nodes), std::nullopt);
    EXPECT_EQ(topology_payload_matches_retained(full->payload(), std::span<const TopologyBoardNode>(nodes).first(1)),
              std::nullopt);
    for (const Packet* packet : {&full.value(), &delta.value()}) {
        auto payload = bytes_of(*packet);
        for (size_t end = 0; end < payload.size(); ++end) {
            EXPECT_EQ(topology_payload_matches_retained(std::span<const uint8_t>(payload).first(end), nodes),
                      std::nullopt);
        }
        auto trailing = payload;
        trailing.push_back(0);
        EXPECT_EQ(topology_payload_matches_retained(trailing, nodes), std::nullopt);
        // A shortcut acceptance agrees with the normal decoder and application.
        for (size_t index = 0; index < payload.size(); ++index) {
            for (int bit = 0; bit < 8; ++bit) {
                auto mutated = payload;
                mutated[index] ^= static_cast<uint8_t>(1u << bit);
                auto is_full = topology_payload_matches_retained(mutated, nodes);
                if (!is_full) continue;
                auto update = decode_discovery_topology_update(topology_packet(mutated));
                ASSERT_TRUE(update.is_ok());
                EXPECT_EQ(*is_full, !update->incremental);
                auto retained = nodes;
                EXPECT_FALSE(apply_topology_update(retained, update.value()));
                EXPECT_EQ(retained, nodes);
            }
        }
    }
}

// ---- src/tests/borrowed_election.rs

namespace {
std::string reference_election(const std::string& local_sender, const std::vector<TopologyBoardNode>& boards) {
    std::map<std::string, std::vector<std::string>> nodes;
    for (const auto& board : boards) {
        nodes[board.sender_id];
        for (const auto& peer : board.connections) {
            nodes[peer].push_back(board.sender_id);
            nodes[board.sender_id].push_back(peer);
        }
    }
    nodes[local_sender];
    for (auto& [k, peers] : nodes) {
        std::sort(peers.begin(), peers.end());
        peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
    }
    std::string best_sender = local_sender;
    size_t best_unreachable = SIZE_MAX, best_max_hops = SIZE_MAX, best_total_hops = SIZE_MAX;
    for (const auto& [sender, unused] : nodes) {
        std::vector<std::string> frontier{sender};
        std::map<std::string, size_t> seen{{sender, 0}};
        for (size_t idx = 0; idx < frontier.size(); ++idx) {
            std::string cur = frontier[idx];
            size_t cur_dist = seen[cur];
            for (const auto& peer : nodes[cur]) {
                if (!seen.count(peer)) {
                    seen[peer] = cur_dist + 1;
                    frontier.push_back(peer);
                }
            }
        }
        size_t unreachable = nodes.size() - seen.size();
        size_t max_hops = 0, total_hops = 0;
        for (const auto& [n, d] : seen) {
            max_hops = std::max(max_hops, d);
            total_hops += d;
        }
        bool better = unreachable < best_unreachable ||
                      (unreachable == best_unreachable && max_hops < best_max_hops) ||
                      (unreachable == best_unreachable && max_hops == best_max_hops && total_hops < best_total_hops) ||
                      (unreachable == best_unreachable && max_hops == best_max_hops && total_hops == best_total_hops &&
                       sender < best_sender);
        if (better) {
            best_sender = sender;
            best_unreachable = unreachable;
            best_max_hops = max_hops;
            best_total_hops = total_hops;
        }
    }
    return best_sender;
}
}  // namespace

TEST(DiscoveryElection, BorrowedElectionMatchesOwnedReferenceForPartialAndMixedGraphs) {
    for (uint32_t seed = 0; seed < 80; ++seed) {
        size_t width = 1 + seed % 10;
        std::vector<std::string> names;
        for (size_t i = 0; i < width + 3; ++i) {
            names.push_back(i % 3 == 0 ? "node_" + std::to_string(i) + "_\xCE\xB1" : "node_" + std::to_string(i));
        }
        uint32_t random = seed + 1;
        std::vector<TopologyBoardNode> boards;
        for (size_t i = 0; i < width; ++i) {
            random = random * 1664525u + 1013904223u;
            std::vector<std::string> connections;
            for (uint32_t c = 0; c < random % 7; ++c) {
                random = random * 1664525u + 1013904223u;
                connections.push_back(names[random % names.size()]);
            }
            if (seed % 4 == 0) connections.push_back(names[i]);
            if (!connections.empty()) connections.push_back(connections.front());
            boards.push_back({names[i], {}, {}, connections});
        }
        if (seed % 3 == 0) boards.push_back(boards[0]);
        if (seed % 2 == 0) std::reverse(boards.begin(), boards.end());
        auto before = boards;
        for (const std::string& local : {names[0], std::string("LOCAL_ONLY"), std::string()}) {
            EXPECT_EQ(elect_discovery_master(local, boards), reference_election(local, boards))
                << "seed " << seed << " local " << local;
        }
        EXPECT_EQ(boards, before);
    }
    EXPECT_EQ(elect_discovery_master("LOCAL", {}), "LOCAL");
}

// ---- topology_scratch: former estimator oracle (materialized views)

namespace {
std::pair<size_t, size_t> former_scratch(std::string_view sender, size_t local_endpoints, size_t variables,
                                         size_t graph_copies, bool include_wire,
                                         const std::vector<TopologyScratchPeer>& peers) {
    auto sadd = [](size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; };
    auto smul = [](size_t a, size_t b) { return (b && a > SIZE_MAX / b) ? SIZE_MAX : a * b; };
    const size_t node_size = detail::TOPOLOGY_BOARD_NODE_BYTES, string_size = detail::RUST_STRING_BYTES;
    size_t nodes = 1;
    size_t graph = sadd(sadd(sadd(node_size, smul(sender.size(), 2)), smul(local_endpoints + 1, 4)), string_size);
    size_t wire = sadd(sadd(24, smul(sender.size(), 2)), smul(local_endpoints + 1, 4));
    for (size_t i = 0; i < peers.size(); ++i) {
        bool seen = false;
        for (size_t j = 0; j < i; ++j) seen = seen || peers[j].name == peers[i].name;
        if (peers[i].name != sender && !seen) {
            graph = sadd(sadd(graph, string_size), peers[i].name.size());
            wire = sadd(sadd(wire, 4), peers[i].name.size());
        }
    }
    std::vector<TopologyScratchView> views;
    for (const auto& p : peers) {
        if (p.boards.empty()) views.push_back({p.name, p.endpoints, p.sources, {}, true});
        for (const auto& b : p.boards) {
            views.push_back({b.sender_id, b.reachable_endpoints, b.reachable_timesync_sources, b.connections,
                             b.sender_id == p.name});
        }
    }
    auto has = [](std::span<const std::string> v, std::string_view s) {
        return std::any_of(v.begin(), v.end(), [&](const std::string& x) { return x == s; });
    };
    for (size_t index = 0; index < views.size(); ++index) {
        const auto& node = views[index];
        auto prior = [&](auto pred) {
            for (size_t j = 0; j < index; ++j) {
                if (views[j].name == node.name && pred(views[j])) return true;
            }
            return false;
        };
        if (node.name != sender && !prior([](const auto&) { return true; })) {
            nodes += 1;
            graph = sadd(sadd(graph, node_size), node.name.size());
            wire = sadd(sadd(wire, 20), node.name.size());
        }
        for (DataEndpoint e : node.endpoints) {
            if (!prior([&](const auto& o) { return std::find(o.endpoints.begin(), o.endpoints.end(), e) != o.endpoints.end(); })) {
                graph = sadd(graph, 4);
                wire = sadd(wire, 4);
            }
        }
        for (const auto& s : node.sources) {
            if (!prior([&](const auto& o) { return has(o.sources, s); })) {
                graph = sadd(sadd(graph, string_size), s.size());
                wire = sadd(sadd(wire, 4), s.size());
            }
        }
        for (const auto& c : node.connections) {
            if (c != node.name && !prior([&](const auto& o) { return has(o.connections, c) || (o.backlink && c == sender); })) {
                graph = sadd(sadd(graph, string_size), c.size());
                wire = sadd(sadd(wire, 4), c.size());
            }
        }
        if (node.backlink && node.name != sender && !has(node.connections, sender) &&
            !prior([&](const auto& o) { return o.backlink || has(o.connections, sender); })) {
            graph = sadd(sadd(graph, string_size), sender.size());
            wire = sadd(sadd(wire, 4), sender.size());
        }
    }
    auto grow = [](size_t b) {
        size_t p = 1;
        while (p < b) p <<= 1;
        return p;
    };
    size_t largest = std::max<size_t>(1024, grow(nodes) * node_size);
    if (include_wire) largest = std::max(largest, grow(wire));
    return {2048 + graph * graph_copies + variables * 32, largest};
}
}  // namespace

TEST(DiscoveryTopologyScratch, EstimatorMatchesFormerOracle) {
    const char* names[] = {"GS", "AB", "VB", "FC", "RF", "GS"};
    for (uint32_t seed = 0; seed < 120; ++seed) {
        uint32_t random = seed * 2654435761u + 7;
        auto next = [&] { return random = random * 1664525u + 1013904223u; };
        std::vector<std::vector<TopologyBoardNode>> graphs;
        std::vector<std::vector<DataEndpoint>> endpoints;
        std::vector<std::vector<std::string>> sources;
        size_t peer_count = next() % 5;
        for (size_t p = 0; p < peer_count; ++p) {
            std::vector<TopologyBoardNode> g;
            size_t boards = next() % 4;
            for (size_t b = 0; b < boards; ++b) {
                TopologyBoardNode n;
                n.sender_id = names[next() % 6];
                for (uint32_t e = next() % 3; e > 0; --e) n.reachable_endpoints.push_back(DataEndpoint(next() % 4));
                for (uint32_t s = next() % 2; s > 0; --s) n.reachable_timesync_sources.push_back(next() % 2 ? "UTC" : "GPS");
                for (uint32_t c = next() % 3; c > 0; --c) n.connections.push_back(names[next() % 6]);
                g.push_back(n);
            }
            graphs.push_back(g);
            endpoints.push_back({DataEndpoint(next() % 5)});
            sources.push_back({next() % 2 ? "UTC" : "LOCAL"});
        }
        std::vector<TopologyScratchPeer> peers;
        for (size_t p = 0; p < peer_count; ++p) {
            peers.push_back({names[(seed + p) % 6], endpoints[p], sources[p], graphs[p]});
        }
        for (bool wire : {false, true}) {
            auto got = topology_snapshot_scratch("GS", seed % 3, seed % 5, 1 + seed % 3, wire, peers);
            auto want = former_scratch("GS", seed % 3, seed % 5, 1 + seed % 3, wire, peers);
            EXPECT_EQ(got, want) << "seed " << seed;
        }
    }
}

// ---- direct helper checks

TEST(DiscoveryHelpers, CadenceBacksOffAndResets) {
    DiscoveryCadenceState c;
    EXPECT_TRUE(c.due(0));
    c.on_announce_sent(100);
    EXPECT_EQ(c.next_announce_ms, 350u);
    EXPECT_EQ(c.current_interval_ms, 500u);
    for (int i = 0; i < 10; ++i) c.on_announce_sent(1000);
    EXPECT_EQ(c.current_interval_ms, DISCOVERY_SLOW_INTERVAL_MS);
    EXPECT_FALSE(c.due(1000));
    c.on_topology_change(2000);
    EXPECT_EQ(c.current_interval_ms, DISCOVERY_FAST_INTERVAL_MS);
    EXPECT_TRUE(c.due(2000));
    c.on_announce_sent(UINT64_MAX - 1);
    EXPECT_EQ(c.next_announce_ms, UINT64_MAX);
}

TEST(DiscoveryHelpers, MergeKeepsLastDuplicateAndUnionsFields) {
    std::vector<TopologyBoardNode> dst = {
        {"A", {DataEndpoint(1)}, {}, {"B"}},
        {"A", {DataEndpoint(2)}, {"UTC"}, {}},
    };
    std::vector<TopologyBoardNode> src = {{"A", {DataEndpoint(3), DataEndpoint::DISCOVERY}, {"GPS"}, {"C", "A"}},
                                          {"B", {}, {}, {}}};
    merge_topology_boards(dst, src);
    ASSERT_EQ(dst.size(), 2u);
    EXPECT_EQ(dst[0].sender_id, "A");
    EXPECT_EQ(dst[0].reachable_endpoints, (std::vector<DataEndpoint>{DataEndpoint(2), DataEndpoint(3)}));
    EXPECT_EQ(dst[0].reachable_timesync_sources, (std::vector<std::string>{"GPS", "UTC"}));
    EXPECT_EQ(dst[0].connections, std::vector<std::string>{"C"});
    EXPECT_EQ(dst[1].sender_id, "B");
}

TEST(DiscoveryHelpers, SharedTopologyUpdateCopiesOnlyWhenShared) {
    auto retained = std::make_shared<const std::vector<TopologyBoardNode>>(
        std::vector<TopologyBoardNode>{{"A", {}, {}, {}}});
    auto alias = retained;
    DiscoveryTopologyUpdate up{true, {{"B", {}, {}, {}}}, {}};
    EXPECT_TRUE(apply_shared_topology_update(retained, up));
    EXPECT_EQ(alias->size(), 1u);
    EXPECT_EQ(retained->size(), 2u);
    EXPECT_FALSE(apply_shared_topology_update(retained, DiscoveryTopologyUpdate{false, *retained, {}}));
    EXPECT_TRUE(topology_payload_is_incremental(std::vector<uint8_t>{0, 0, 0, 0, 1}));
    EXPECT_FALSE(topology_payload_is_incremental(std::vector<uint8_t>{0, 0, 0}));
}

TEST(DiscoveryHelpers, CloneScratchCountsSlack) {
    CloneScratch s;
    s.buffer(0);
    EXPECT_EQ(s.bytes, 0u);
    s.buffer(10);
    EXPECT_EQ(s.bytes, 42u);
    EXPECT_EQ(s.largest, 42u);
    std::vector<TopologyBoardNode> g = {{"AB", {DataEndpoint(1)}, {"U"}, {"GS"}}};
    CloneScratch t;
    t.graph(g, 1);
    const size_t n = detail::TOPOLOGY_BOARD_NODE_BYTES, str = detail::RUST_STRING_BYTES;
    size_t expect = (n + 32) + (2 * n * 2 + 32) + (2 + 32) + (4 + 32) + (str + 32) + (1 + 32) + (str + 32) + (2 + 32);
    EXPECT_EQ(t.bytes, expect);
}

TEST(DiscoveryHelpers, ScopedSchemaRequestBounds) {
    EXPECT_TRUE(build_scoped_discovery_schema_request("GS", 0, {}).is_err());
    const uint32_t dup[] = {5, 5};
    EXPECT_EQ(build_scoped_discovery_schema_request("GS", 0, dup).error(), TelemetryError::BadArg());
    const uint32_t zero[] = {0};
    EXPECT_TRUE(build_scoped_discovery_schema_request("GS", 0, zero).is_err());
    std::vector<uint32_t> nine(9);
    for (uint32_t i = 0; i < 9; ++i) nine[i] = i + 1;
    EXPECT_TRUE(build_scoped_discovery_schema_request("GS", 0, nine).is_err());
    EXPECT_TRUE(build_scoped_discovery_schema_request("GS", 0, std::span<const uint32_t>(nine).first(8)).is_ok());
    EXPECT_FALSE(schema_request_targets(std::vector<uint8_t>{}).has_value());
}

TEST(DiscoveryHelpers, TypeClassification) {
    EXPECT_TRUE(is_router_control_endpoint(DataEndpoint::TIME_SYNC));
    EXPECT_TRUE(is_router_control_endpoint(DataEndpoint::TELEMETRY_ERROR));
    EXPECT_FALSE(is_router_control_endpoint(DataEndpoint(4001)));
    EXPECT_TRUE(is_discovery_request_type(DataType::DISCOVERY_ADDRESS));
    EXPECT_TRUE(is_discovery_request_type(DataType::MANAGED_VARIABLE_REQUEST));
    EXPECT_FALSE(is_discovery_request_type(DataType::DISCOVERY_ANNOUNCE));
    EXPECT_TRUE(is_discovery_type(DataType::MANAGED_VARIABLE_VALUE));
    EXPECT_TRUE(is_announcer_bootstrap_type(DataType::DISCOVERY_TOPOLOGY));
    EXPECT_TRUE(is_periodic_discovery_request_type(DataType::DISCOVERY_SCHEMA_REQUEST));
}

TEST(DiscoveryHelpers, WrongPacketTypesAreRejected) {
    auto leave = build_discovery_leave("GS", 0).value();
    EXPECT_EQ(decode_discovery_announce(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_address(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_link_capabilities(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_managed_variable_request(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_timesync_sources(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_topology(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_topology_update(leave).error(), TelemetryError::InvalidType());
    EXPECT_EQ(decode_discovery_schema(leave).error(), TelemetryError::InvalidType());
    auto a = build_discovery_schema("GS", 1);
    ASSERT_TRUE(a.is_ok()) << a.error().to_string();
    auto b = build_discovery_schema("GS", 2);
    EXPECT_TRUE(same_schema_snapshot(a.value(), b.value()));
    EXPECT_FALSE(same_schema_snapshot(a.value(), leave));
    auto decoded = decode_discovery_schema(a.value());
    EXPECT_TRUE(decoded.is_ok()) << decoded.error().to_string();
}
