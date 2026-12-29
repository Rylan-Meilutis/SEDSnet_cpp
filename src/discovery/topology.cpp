// Port of src/discovery/topology.rs: topology boards (normalization,
// merging, payload encode/decode, deltas and master election).
#include "small_map.hpp"
#include <algorithm>
#include <map>

#include "discovery.hpp"
#include "macros.hpp"
#include "small_sort.hpp"

namespace sedsnet::discovery {

using namespace codec;

namespace {

size_t remaining(std::span<const uint8_t> payload, size_t cursor) {
    return payload.size() > cursor ? payload.size() - cursor : 0;
}

template <class T>
bool contains(const std::vector<T>& v, const T& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}

template <class T>
bool strictly_increasing(const std::vector<T>& v) {
    for (size_t i = 1; i < v.size(); ++i) {
        if (!(v[i - 1] < v[i])) return false;
    }
    return true;
}

/// `sort_by(sender_id)` for board lists. Rust's `sort_unstable_by` keeps
/// equal elements in order for slices of up to 20 (insertion sort), which
/// decides which duplicate `dedup_by` keeps: host builds use a stable sort
/// to reproduce it. Embedded builds use the shared heapsort, as upstream.
/// Up to 20 boards this is that same in-place insertion sort: like Rust's,
/// it allocates nothing (`std::stable_sort` takes a scratch buffer, and
/// upstream's tests/memory_pressure.rs requires an unchanged-topology
/// `merge_topology_boards` to make no allocation).
void sort_boards(std::vector<TopologyBoardNode>& boards) {
    auto less = [](const TopologyBoardNode& a, const TopologyBoardNode& b) { return a.sender_id < b.sender_id; };
#if SEDSNET_FEATURE_EMBEDDED
    small_sort::sort_by(std::span<TopologyBoardNode>(boards), less);
#else
    if (boards.size() <= 20) {
        for (size_t i = 1; i < boards.size(); ++i) {
            for (size_t j = i; j > 0 && less(boards[j], boards[j - 1]); --j) std::swap(boards[j], boards[j - 1]);
        }
        return;
    }
    std::stable_sort(boards.begin(), boards.end(), less);
#endif
}

Result<Packet> topology_packet(std::string_view sender, uint64_t timestamp_ms, std::vector<uint8_t> payload) {
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    return Packet::make(DataType::DISCOVERY_TOPOLOGY, eps, sender, timestamp_ms,
                        SharedSlice<uint8_t>::from_vector(std::move(payload)));
}

bool board_is_canonical(const TopologyBoardNode& board) {
    for (DataEndpoint ep : board.reachable_endpoints) {
        if (is_router_control_endpoint(ep)) return false;
    }
    if (!strictly_increasing(board.reachable_endpoints)) return false;
    if (!strictly_increasing(board.reachable_timesync_sources)) return false;
    for (const std::string& peer : board.connections) {
        if (peer == board.sender_id) return false;
    }
    return strictly_increasing(board.connections);
}

// Advertisers already normalize their graphs; borrow those buffers instead
// of duplicating every node just to serialize them. Unsorted inputs are
// normalized first.
Result<std::vector<uint8_t>> topology_payload(std::span<const TopologyBoardNode> boards,
                                              const std::span<const std::string>* removed) {
    bool canonical = true;
    for (size_t i = 1; i < boards.size() && canonical; ++i) {
        if (!(boards[i - 1].sender_id < boards[i].sender_id)) canonical = false;
    }
    for (size_t i = 0; i < boards.size() && canonical; ++i) {
        if (!board_is_canonical(boards[i])) canonical = false;
    }
    std::vector<TopologyBoardNode> owned;
    std::span<const TopologyBoardNode> normalized = boards;
    if (!canonical) {
        owned.assign(boards.begin(), boards.end());
        normalize_topology_boards(owned);
        normalized = owned;
    }
    size_t length = 4;
    auto add = [&](size_t bytes) { length = length > SIZE_MAX - bytes ? SIZE_MAX : length + bytes; };
    for (const auto& board : normalized) {
        add(16);
        add(board.sender_id.size());
        add(board.reachable_endpoints.size() > SIZE_MAX / 4 ? SIZE_MAX : board.reachable_endpoints.size() * 4);
        for (const auto& value : board.reachable_timesync_sources) {
            add(4);
            add(value.size());
        }
        for (const auto& value : board.connections) {
            add(4);
            add(value.size());
        }
    }
    if (removed) {
        add(8);
        for (const auto& value : *removed) {
            add(4);
            add(value.size());
        }
    }
    std::vector<uint8_t> payload;
    if (canonical) {
        // Saturation becomes a fallible capacity error (Rust `try_reserve_exact`
        // refuses more than isize::MAX bytes), never wrapped growth.
        if (length > static_cast<size_t>(PTRDIFF_MAX)) return Err(TelemetryError::Io("memory pressure"));
        payload.reserve(length);
    }
    if (removed) push_le<uint32_t>(payload, detail::DISCOVERY_TOPOLOGY_DELTA_MARKER);
    push_le<uint32_t>(payload, static_cast<uint32_t>(normalized.size()));
    for (const auto& board : normalized) {
        SEDS_TRY(encode_string(payload, board.sender_id));
        push_le<uint32_t>(payload, static_cast<uint32_t>(board.reachable_endpoints.size()));
        for (DataEndpoint ep : board.reachable_endpoints) push_le<uint32_t>(payload, ep.as_u32());
        push_le<uint32_t>(payload, static_cast<uint32_t>(board.reachable_timesync_sources.size()));
        for (const auto& source : board.reachable_timesync_sources) SEDS_TRY(encode_string(payload, source));
        push_le<uint32_t>(payload, static_cast<uint32_t>(board.connections.size()));
        for (const auto& peer : board.connections) SEDS_TRY(encode_string(payload, peer));
    }
    if (removed) {
        push_le<uint32_t>(payload, static_cast<uint32_t>(removed->size()));
        for (const auto& sender_id : *removed) SEDS_TRY(encode_string(payload, sender_id));
    }
    return payload;
}

Result<uint32_t> read_count(std::span<const uint8_t> payload, size_t& cursor, const char* label) {
    if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack(label));
    uint32_t out = read_le<uint32_t>(payload.data() + cursor);
    cursor += 4;
    return out;
}

Result<std::vector<TopologyBoardNode>> decode_topology_boards(std::span<const uint8_t> payload, size_t& cursor,
                                                              size_t count) {
    // Each board has at minimum a string length and three collection counts.
    SEDS_TRY_ASSIGN(std::vector<TopologyBoardNode> boards,
                    detail::bounded_wire_vec<TopologyBoardNode>(payload, cursor, count, 16,
                                                                "discovery topology board count"));
    for (size_t n = 0; n < count; ++n) {
        TopologyBoardNode board;
        SEDS_TRY_ASSIGN(board.sender_id, decode_string(payload, cursor, "discovery topology sender id"));

        SEDS_TRY_ASSIGN(uint32_t endpoint_count, read_count(payload, cursor, "discovery topology endpoint count"));
        SEDS_TRY_ASSIGN(board.reachable_endpoints,
                        detail::bounded_wire_vec<DataEndpoint>(payload, cursor, endpoint_count, 4,
                                                               "discovery topology endpoint count"));
        for (uint32_t e = 0; e < endpoint_count; ++e) {
            if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack("discovery topology endpoint"));
            DataEndpoint ep(read_le<uint32_t>(payload.data() + cursor));
            cursor += 4;
            if (!is_discovery_endpoint(ep)) board.reachable_endpoints.push_back(ep);
        }

        SEDS_TRY_ASSIGN(uint32_t source_count,
                        read_count(payload, cursor, "discovery topology timesync source count"));
        SEDS_TRY_ASSIGN(board.reachable_timesync_sources,
                        detail::bounded_wire_vec<std::string>(payload, cursor, source_count, 4,
                                                              "discovery topology timesync source count"));
        for (uint32_t s = 0; s < source_count; ++s) {
            SEDS_TRY_ASSIGN(std::string source, decode_string(payload, cursor, "discovery topology timesync source"));
            if (!source.empty()) board.reachable_timesync_sources.push_back(std::move(source));
        }

        SEDS_TRY_ASSIGN(uint32_t connection_count,
                        read_count(payload, cursor, "discovery topology connection count"));
        SEDS_TRY_ASSIGN(board.connections,
                        detail::bounded_wire_vec<std::string>(payload, cursor, connection_count, 4,
                                                              "discovery topology connection count"));
        for (uint32_t c = 0; c < connection_count; ++c) {
            SEDS_TRY_ASSIGN(std::string peer, decode_string(payload, cursor, "discovery topology connection"));
            if (!peer.empty()) board.connections.push_back(std::move(peer));
        }
        boards.push_back(std::move(board));
    }
    return boards;
}

}  // namespace

void sort_dedup_strings(std::vector<std::string>& items) {
    small_sort::sort(std::span<std::string>(items));
    items.erase(std::unique(items.begin(), items.end()), items.end());
}

void normalize_topology_boards(std::vector<TopologyBoardNode>& boards) {
    for (auto& board : boards) {
        std::erase_if(board.reachable_endpoints, [](DataEndpoint ep) { return is_router_control_endpoint(ep); });
        small_sort::sort(std::span<DataEndpoint>(board.reachable_endpoints));
        board.reachable_endpoints.erase(std::unique(board.reachable_endpoints.begin(), board.reachable_endpoints.end()),
                                        board.reachable_endpoints.end());
        sort_dedup_strings(board.reachable_timesync_sources);
        const std::string& self = board.sender_id;
        std::erase_if(board.connections, [&](const std::string& peer) { return peer == self; });
        sort_dedup_strings(board.connections);
    }
    sort_boards(boards);
    boards.erase(std::unique(boards.begin(), boards.end(),
                             [](const TopologyBoardNode& a, const TopologyBoardNode& b) {
                                 return a.sender_id == b.sender_id;
                             }),
                 boards.end());
}

std::vector<TopologyLink> topology_links_from_boards(std::span<const TopologyBoardNode> boards) {
    std::vector<TopologyLink> links;
    for (const auto& board : boards) {
        for (const auto& peer : board.connections) {
            if (peer == board.sender_id) continue;
            if (board.sender_id <= peer) {
                links.push_back(TopologyLink{board.sender_id, peer});
            } else {
                links.push_back(TopologyLink{peer, board.sender_id});
            }
        }
    }
    small_sort::sort_by(std::span<TopologyLink>(links), [](const TopologyLink& a, const TopologyLink& b) {
        if (a.source != b.source) return a.source < b.source;
        return a.target < b.target;
    });
    links.erase(std::unique(links.begin(), links.end()), links.end());
    return links;
}

void merge_topology_boards(std::vector<TopologyBoardNode>& dst, std::span<const TopologyBoardNode> src) {
    // Reuse retained nodes; keep the last of duplicate destination IDs.
    size_t index = 0;
    while (index < dst.size()) {
        bool later = false;
        for (size_t j = index + 1; j < dst.size(); ++j) {
            if (dst[j].sender_id == dst[index].sender_id) {
                later = true;
                break;
            }
        }
        if (later) {
            dst.erase(dst.begin() + static_cast<std::ptrdiff_t>(index));
        } else {
            ++index;
        }
    }
    for (const auto& board : src) {
        auto entry = std::find_if(dst.begin(), dst.end(),
                                  [&](const TopologyBoardNode& node) { return node.sender_id == board.sender_id; });
        if (entry != dst.end()) {
            for (DataEndpoint endpoint : board.reachable_endpoints) {
                if (!contains(entry->reachable_endpoints, endpoint)) entry->reachable_endpoints.push_back(endpoint);
            }
            for (const auto& source : board.reachable_timesync_sources) {
                if (!contains(entry->reachable_timesync_sources, source)) {
                    entry->reachable_timesync_sources.push_back(source);
                }
            }
            for (const auto& connection : board.connections) {
                if (!contains(entry->connections, connection)) entry->connections.push_back(connection);
            }
        } else {
            dst.push_back(board);
        }
    }
    normalize_topology_boards(dst);
}

std::pair<std::vector<DataEndpoint>, std::vector<std::string>> summarize_topology_boards(
    std::span<const TopologyBoardNode> boards) {
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<std::string> reachable_timesync_sources;
    for (const auto& board : boards) {
        for (DataEndpoint endpoint : board.reachable_endpoints) {
            if (!is_router_control_endpoint(endpoint) && !contains(reachable_endpoints, endpoint)) {
                reachable_endpoints.push_back(endpoint);
            }
        }
        for (const auto& source : board.reachable_timesync_sources) {
            if (!contains(reachable_timesync_sources, source)) reachable_timesync_sources.push_back(source);
        }
    }
    small_sort::sort(std::span<DataEndpoint>(reachable_endpoints));
    reachable_endpoints.erase(std::unique(reachable_endpoints.begin(), reachable_endpoints.end()),
                              reachable_endpoints.end());
    std::erase_if(reachable_endpoints, [](DataEndpoint ep) { return is_router_control_endpoint(ep); });
    sort_dedup_strings(reachable_timesync_sources);
    return {std::move(reachable_endpoints), std::move(reachable_timesync_sources)};
}

Result<Packet> build_discovery_topology(std::string_view sender, uint64_t timestamp_ms,
                                        std::span<const TopologyBoardNode> boards) {
    SEDS_TRY_ASSIGN(std::vector<uint8_t> payload, topology_payload(boards, nullptr));
    return topology_packet(sender, timestamp_ms, std::move(payload));
}

bool apply_topology_update(std::vector<TopologyBoardNode>& retained, DiscoveryTopologyUpdate update) {
    if (!update.incremental) {
        if (retained == update.boards) return false;
        retained = std::move(update.boards);
        return true;
    }
    size_t old_len = retained.size();
    std::erase_if(retained, [&](const TopologyBoardNode& board) {
        bool removed = contains(update.removed, board.sender_id);
        bool replaced = std::any_of(update.boards.begin(), update.boards.end(),
                                    [&](const TopologyBoardNode& r) { return r.sender_id == board.sender_id; });
        return removed && !replaced;
    });
    bool changed = old_len != retained.size();
    for (auto& board : update.boards) {
        auto old = std::find_if(retained.begin(), retained.end(),
                                [&](const TopologyBoardNode& o) { return o.sender_id == board.sender_id; });
        if (old != retained.end()) {
            if (!(*old == board)) {
                *old = std::move(board);
                changed = true;
            }
        } else {
            retained.push_back(std::move(board));
            changed = true;
        }
    }
    if (changed) normalize_topology_boards(retained);
    return changed;
}

std::pair<std::vector<TopologyBoardNode>, std::vector<std::string>> topology_delta(
    std::span<const TopologyBoardNode> previous, std::span<const TopologyBoardNode> current) {
    std::vector<TopologyBoardNode> boards;
    for (const auto& node : current) {
        auto old = std::find_if(previous.begin(), previous.end(),
                                [&](const TopologyBoardNode& o) { return o.sender_id == node.sender_id; });
        if (old == previous.end() || !(*old == node)) boards.push_back(node);
    }
    std::vector<std::string> removed;
    for (const auto& old : previous) {
        bool still = std::any_of(current.begin(), current.end(),
                                 [&](const TopologyBoardNode& n) { return n.sender_id == old.sender_id; });
        if (!still) removed.push_back(old.sender_id);
    }
    return {std::move(boards), std::move(removed)};
}

Result<Packet> build_discovery_topology_delta(std::string_view sender, uint64_t timestamp_ms,
                                              std::span<const TopologyBoardNode> boards,
                                              std::span<const std::string> removed) {
    SEDS_TRY_ASSIGN(std::vector<uint8_t> payload, topology_payload(boards, &removed));
    return topology_packet(sender, timestamp_ms, std::move(payload));
}

Result<std::vector<TopologyBoardNode>> decode_discovery_topology(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_TOPOLOGY) return Err(TelemetryError::InvalidType());
    SEDS_TRY_ASSIGN(DiscoveryTopologyUpdate update, decode_discovery_topology_update(pkt));
    return std::move(update.boards);
}

std::optional<bool> topology_payload_matches_retained(std::span<const uint8_t> payload,
                                                      std::span<const TopologyBoardNode> retained) {
    std::span<const uint8_t> input = payload;
    auto word = [&](uint32_t& out) -> bool {
        if (input.size() < 4) return false;
        out = read_le<uint32_t>(input.data());
        input = input.subspan(4);
        return true;
    };
    auto text = [&](std::string_view& out) -> bool {
        uint32_t count32 = 0;
        if (!word(count32)) return false;
        size_t count = count32;
        if (input.size() < count) return false;
        std::span<const uint8_t> head = input.first(count);
        input = input.subspan(count);
        if (!packet::detail::utf8_valid(head)) return false;
        out = std::string_view(reinterpret_cast<const char*>(head.data()), head.size());
        return true;
    };
    uint32_t first = 0;
    if (!word(first)) return std::nullopt;
    bool full = first != detail::DISCOVERY_TOPOLOGY_DELTA_MARKER;
    uint32_t count32 = first;
    if (!full && !word(count32)) return std::nullopt;
    size_t count = count32;
    if ((full && count != retained.size()) || count > input.size() / 16) return std::nullopt;
    std::optional<std::string_view> previous;
    for (size_t n = 0; n < count; ++n) {
        std::string_view name;
        if (!text(name)) return std::nullopt;
        // Duplicate or unordered nodes require normalization in the decoder.
        if (previous && *previous >= name) return std::nullopt;
        previous = name;
        auto board = std::find_if(retained.begin(), retained.end(),
                                  [&](const TopologyBoardNode& b) { return b.sender_id == name; });
        if (board == retained.end()) return std::nullopt;
        uint32_t w = 0;
        if (!word(w) || w != board->reachable_endpoints.size()) return std::nullopt;
        for (DataEndpoint endpoint : board->reachable_endpoints) {
            if (!word(w) || w != endpoint.as_u32()) return std::nullopt;
        }
        for (const std::vector<std::string>* values : {&board->reachable_timesync_sources, &board->connections}) {
            if (!word(w) || w != values->size()) return std::nullopt;
            for (const auto& value : *values) {
                std::string_view t;
                if (!text(t) || t != value) return std::nullopt;
            }
        }
    }
    if (!full) {
        uint32_t removed32 = 0;
        if (!word(removed32)) return std::nullopt;
        size_t removed = removed32;
        if (removed > input.size() / 4) return std::nullopt;
        for (size_t n = 0; n < removed; ++n) {
            std::string_view name;
            if (!text(name)) return std::nullopt;
            if (std::any_of(retained.begin(), retained.end(),
                            [&](const TopologyBoardNode& b) { return b.sender_id == name; })) {
                return std::nullopt;
            }
        }
    }
    if (!input.empty()) return std::nullopt;
    return full;
}

Result<DiscoveryTopologyUpdate> decode_discovery_topology_update(const Packet& pkt) {
    if (pkt.data_type() != DataType::DISCOVERY_TOPOLOGY) return Err(TelemetryError::InvalidType());
    std::span<const uint8_t> payload = pkt.payload();
    if (payload.size() < 4) return Err(TelemetryError::Unpack("discovery topology board count"));
    uint32_t first = read_le<uint32_t>(payload.data());
    if (first != detail::DISCOVERY_TOPOLOGY_DELTA_MARKER) {
        SEDS_TRY_ASSIGN(std::vector<TopologyBoardNode> boards, decode_discovery_topology_payload(payload));
        return DiscoveryTopologyUpdate{false, std::move(boards), {}};
    }
    if (payload.size() < 8) return Err(TelemetryError::Unpack("discovery topology delta count"));
    size_t count = read_le<uint32_t>(payload.data() + 4);
    size_t cursor = 8;
    SEDS_TRY_ASSIGN(std::vector<TopologyBoardNode> boards, decode_topology_boards(payload, cursor, count));
    if (remaining(payload, cursor) < 4) return Err(TelemetryError::Unpack("discovery topology removal count"));
    size_t removed_count = read_le<uint32_t>(payload.data() + cursor);
    cursor += 4;
    SEDS_TRY_ASSIGN(std::vector<std::string> removed,
                    detail::bounded_wire_vec<std::string>(payload, cursor, removed_count, 4,
                                                          "discovery topology removal count"));
    for (size_t n = 0; n < removed_count; ++n) {
        SEDS_TRY_ASSIGN(std::string id, decode_string(payload, cursor, "discovery topology removed sender id"));
        removed.push_back(std::move(id));
    }
    if (cursor != payload.size()) return Err(TelemetryError::Unpack("discovery topology trailing bytes"));
    normalize_topology_boards(boards);
    small_sort::sort(std::span<std::string>(removed));
    removed.erase(std::unique(removed.begin(), removed.end()), removed.end());
    return DiscoveryTopologyUpdate{true, std::move(boards), std::move(removed)};
}

Result<std::vector<TopologyBoardNode>> decode_discovery_topology_payload(std::span<const uint8_t> payload) {
    if (payload.size() < 4) return Err(TelemetryError::Unpack("discovery topology board count"));
    size_t count = read_le<uint32_t>(payload.data());
    size_t cursor = 4;
    SEDS_TRY_ASSIGN(std::vector<TopologyBoardNode> boards, decode_topology_boards(payload, cursor, count));
    if (cursor != payload.size()) return Err(TelemetryError::Unpack("discovery topology trailing bytes"));
    normalize_topology_boards(boards);
    return boards;
}

std::string elect_discovery_master(std::string_view local_sender, std::span<const TopologyBoardNode> boards) {
    OrdMap<std::string_view, std::vector<std::string_view>> nodes;
    for (const auto& board : boards) {
        nodes[board.sender_id];
        for (const auto& peer : board.connections) {
            nodes[peer].push_back(board.sender_id);
            nodes[board.sender_id].push_back(peer);
        }
    }
    nodes[local_sender];
    for (auto& [name, peers] : nodes) {
        small_sort::sort(std::span<std::string_view>(peers));
        peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
    }

    std::string_view best_sender = local_sender;
    size_t best_unreachable = SIZE_MAX;
    size_t best_max_hops = SIZE_MAX;
    size_t best_total_hops = SIZE_MAX;

    // Compact index workspaces reused across candidate roots.
    std::vector<std::string_view> names;
    names.reserve(nodes.size());
    for (const auto& entry : nodes) names.push_back(entry.first);
    std::vector<size_t> distances(names.size(), SIZE_MAX);
    std::vector<size_t> frontier;
    frontier.reserve(names.size());
    for (size_t source_index = 0; source_index < names.size(); ++source_index) {
        std::string_view sender = names[source_index];
        std::fill(distances.begin(), distances.end(), SIZE_MAX);
        frontier.clear();
        frontier.push_back(source_index);
        distances[source_index] = 0;
        size_t idx = 0;
        while (idx < frontier.size()) {
            size_t current = frontier[idx];
            idx += 1;
            size_t current_distance = distances[current];
            auto it = nodes.find(names[current]);
            if (it == nodes.end()) continue;
            for (std::string_view peer : it->second) {
                auto pos = std::lower_bound(names.begin(), names.end(), peer);
                if (pos == names.end() || *pos != peer) continue;
                size_t peer_index = static_cast<size_t>(pos - names.begin());
                if (distances[peer_index] == SIZE_MAX) {
                    distances[peer_index] = current_distance + 1;
                    frontier.push_back(peer_index);
                }
            }
        }
        size_t unreachable = names.size() > frontier.size() ? names.size() - frontier.size() : 0;
        size_t max_hops = 0;
        size_t total_hops = 0;
        for (size_t d : distances) {
            if (d == SIZE_MAX) continue;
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
    return std::string(best_sender);
}

}  // namespace sedsnet::discovery
