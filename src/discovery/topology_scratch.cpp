// Port of src/discovery/topology_scratch.rs: borrowed topology scratch views
// used to build payloads without cloning.
#include <algorithm>
#include <cstring>

#include "discovery.hpp"
#include "macros.hpp"

namespace sedsnet::discovery {

namespace {

size_t sat_add(size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; }
size_t sat_mul(size_t a, size_t b) { return (b != 0 && a > SIZE_MAX / b) ? SIZE_MAX : a * b; }

/// `usize::checked_next_power_of_two().unwrap_or(usize::MAX)`.
size_t grow(size_t bytes) {
    if (bytes <= 1) return 1;
    size_t p = 1;
    while (p < bytes) {
        if (p > SIZE_MAX / 2) return SIZE_MAX;
        p <<= 1;
    }
    return p;
}

bool contains_str(std::span<const std::string> values, std::string_view v) {
    return std::any_of(values.begin(), values.end(), [&](const std::string& s) { return s == v; });
}

}  // namespace

bool topology_payload_is_incremental(std::span<const uint8_t> payload) {
    uint8_t marker[4];
    write_le<uint32_t>(detail::DISCOVERY_TOPOLOGY_DELTA_MARKER, marker);
    return payload.size() >= 4 && std::memcmp(payload.data(), marker, 4) == 0;
}

bool apply_shared_topology_update(std::shared_ptr<const std::vector<TopologyBoardNode>>& retained,
                                  DiscoveryTopologyUpdate update) {
    if (!update.incremental) {
        if (retained && *retained == update.boards) return false;
        if (!retained && update.boards.empty()) return false;
        // A non-const vector: the router's peer records later mutate their
        // sole-owned boards in place (`Arc::make_mut`).
        retained = std::make_shared<std::vector<TopologyBoardNode>>(std::move(update.boards));
        return true;
    }
    // `Arc::make_mut`: clone the graph only while it is shared.
    std::shared_ptr<std::vector<TopologyBoardNode>> owned;
    if (retained && retained.use_count() == 1) {
        owned = std::const_pointer_cast<std::vector<TopologyBoardNode>>(retained);
    } else {
        owned = retained ? std::make_shared<std::vector<TopologyBoardNode>>(*retained)
                         : std::make_shared<std::vector<TopologyBoardNode>>();
        retained = owned;
    }
    return apply_topology_update(*owned, std::move(update));
}

void CloneScratch::buffer(size_t n) {
    if (n != 0) {
        size_t owned = sat_add(n, 32);
        bytes = sat_add(bytes, owned);
        largest = std::max(largest, owned);
    }
}

void CloneScratch::strings(std::span<const std::string> values) {
    buffer(sat_mul(values.size(), detail::RUST_STRING_BYTES));
    for (const auto& value : values) buffer(value.size());
}

void CloneScratch::graph(std::span<const TopologyBoardNode> boards, size_t new_nodes) {
    const size_t node_size = detail::TOPOLOGY_BOARD_NODE_BYTES;
    // COW clone then a geometrically grown node vector can coexist.
    buffer(sat_mul(boards.size(), node_size));
    buffer(sat_mul(sat_mul(sat_add(boards.size(), new_nodes), node_size), 2));
    for (const auto& board : boards) {
        buffer(board.sender_id.size());
        buffer(sat_mul(board.reachable_endpoints.size(), 4));
        strings(board.reachable_timesync_sources);
        strings(board.connections);
    }
}

std::pair<size_t, size_t> topology_snapshot_scratch(std::string_view sender, size_t local_endpoints,
                                                    size_t variables, size_t graph_copies, bool include_wire,
                                                    TopologyScratchPeerAt peer_at) {
    return topology_snapshot_scratch_impl(sender, local_endpoints, variables, graph_copies, include_wire, peer_at);
}

std::pair<size_t, size_t> topology_snapshot_scratch(std::string_view sender, size_t local_endpoints,
                                                    size_t variables, size_t graph_copies, bool include_wire,
                                                    std::span<const TopologyScratchPeer> peers) {
    auto at = [peers](size_t index) -> std::optional<TopologyScratchPeer> {
        if (index < peers.size()) return peers[index];
        return std::nullopt;
    };
    return topology_snapshot_scratch_impl(sender, local_endpoints, variables, graph_copies, include_wire,
                                          TopologyScratchPeerAt(at));
}

std::optional<TopologyScratchView> TopologyScratchViews::next() {
    if (finished_) return std::nullopt;
    for (;;) {
        if (current_) {
            const TopologyScratchPeer peer = *current_;
            if (peer.boards.empty()) {
                current_.reset();
                return TopologyScratchView{peer.name, peer.endpoints, peer.sources, {}, true};
            }
            if (next_board_ < peer.boards.size()) {
                const TopologyBoardNode& board = peer.boards[next_board_];
                next_board_ += 1;
                return TopologyScratchView{board.sender_id, board.reachable_endpoints,
                                           board.reachable_timesync_sources, board.connections,
                                           board.sender_id == peer.name};
            }
            current_.reset();
        }
        std::optional<TopologyScratchPeer> peer = (*peer_at_)(next_peer_);
        next_peer_ = next_peer_ == SIZE_MAX ? SIZE_MAX : next_peer_ + 1;
        if (peer) {
            current_ = peer;
            next_board_ = 0;
        } else {
            finished_ = true;
            return std::nullopt;
        }
    }
}

bool prior_scratch_view_matches(TopologyScratchViews views, size_t limit, std::string_view name,
                                const ScratchPriorQuery& query) {
    for (size_t taken = 0; taken < limit; ++taken) {
        std::optional<TopologyScratchView> old = views.next();
        if (!old) break;
        if (old->name != name) continue;
        bool matches = false;
        switch (query.kind) {
            case ScratchPriorQuery::Kind::Any:
                matches = true;
                break;
            case ScratchPriorQuery::Kind::Endpoint:
                matches = std::find(old->endpoints.begin(), old->endpoints.end(), query.endpoint) != old->endpoints.end();
                break;
            case ScratchPriorQuery::Kind::Source:
                matches = contains_str(old->sources, query.value);
                break;
            case ScratchPriorQuery::Kind::Connection:
                matches = contains_str(old->connections, query.value) || (old->backlink && query.value == query.sender);
                break;
            case ScratchPriorQuery::Kind::Backlink:
                matches = old->backlink || contains_str(old->connections, query.sender);
                break;
        }
        if (matches) return true;
    }
    return false;
}

std::pair<size_t, size_t> topology_snapshot_scratch_impl(std::string_view sender, size_t local_endpoints,
                                                         size_t variables, size_t graph_copies, bool include_wire,
                                                         const TopologyScratchPeerAt& peer_at) {
    const size_t node_size = detail::TOPOLOGY_BOARD_NODE_BYTES;
    const size_t string_size = detail::RUST_STRING_BYTES;
    size_t nodes = 1;
    size_t graph = sat_add(sat_add(sat_add(node_size, sat_mul(sender.size(), 2)),
                                   sat_mul(sat_add(local_endpoints, 1), 4)),
                           string_size);
    size_t wire = sat_add(sat_add(24, sat_mul(sender.size(), 2)), sat_mul(sat_add(local_endpoints, 1), 4));
    // Unique peer names (the iterator stops at the first missing peer).
    for (size_t index = 0;; ++index) {
        std::optional<TopologyScratchPeer> peer = peer_at(index);
        if (!peer) break;
        if (peer->name == sender) continue;
        bool seen = false;
        for (size_t old = 0; old < index; ++old) {
            std::optional<TopologyScratchPeer> prior = peer_at(old);
            if (!prior) break;
            if (prior->name == peer->name) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            graph = sat_add(sat_add(graph, string_size), peer->name.size());
            wire = sat_add(sat_add(wire, 4), peer->name.size());
        }
    }
    // Mirror the union used by merge_topology_boards without owned scratch.
    TopologyScratchViews views(&peer_at);
    TopologyScratchViews cursor = views;
    for (size_t index = 0;; ++index) {
        std::optional<TopologyScratchView> node = cursor.next();
        if (!node) break;
        if (node->name != sender && !prior_scratch_view_matches(views, index, node->name, ScratchPriorQuery::Any())) {
            nodes = sat_add(nodes, 1);
            graph = sat_add(sat_add(graph, node_size), node->name.size());
            wire = sat_add(sat_add(wire, 20), node->name.size());
        }
        for (DataEndpoint endpoint : node->endpoints) {
            if (!prior_scratch_view_matches(views, index, node->name, ScratchPriorQuery::Endpoint(endpoint))) {
                graph = sat_add(graph, 4);
                wire = sat_add(wire, 4);
            }
        }
        for (const std::string& source : node->sources) {
            if (!prior_scratch_view_matches(views, index, node->name, ScratchPriorQuery::Source(source))) {
                graph = sat_add(sat_add(graph, string_size), source.size());
                wire = sat_add(sat_add(wire, 4), source.size());
            }
        }
        for (const std::string& connection : node->connections) {
            if (connection != node->name &&
                !prior_scratch_view_matches(views, index, node->name, ScratchPriorQuery::Connection(connection, sender))) {
                graph = sat_add(sat_add(graph, string_size), connection.size());
                wire = sat_add(sat_add(wire, 4), connection.size());
            }
        }
        if (node->backlink && node->name != sender && !contains_str(node->connections, sender) &&
            !prior_scratch_view_matches(views, index, node->name, ScratchPriorQuery::Backlink(sender))) {
            graph = sat_add(sat_add(graph, string_size), sender.size());
            wire = sat_add(sat_add(wire, 4), sender.size());
        }
    }
    size_t largest = std::max<size_t>(1024, sat_mul(grow(nodes), node_size));
    if (include_wire) largest = std::max(largest, grow(wire));
    // Election and per-side serialization run in separate phases: account
    // for the live graph copies in this phase plus geometric vector growth.
    size_t additional = sat_add(sat_add(2048, sat_mul(graph, graph_copies)), sat_mul(variables, 32));
    return {additional, largest};
}

}  // namespace sedsnet::discovery
