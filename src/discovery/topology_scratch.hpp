// Port of src/discovery/topology_scratch.rs: borrowed topology scratch
// views used to size payloads and clones without cloning (crate-visible
// upstream). Included by discovery.hpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace sedsnet::discovery {

/// `topology_payload_is_incremental`.
bool topology_payload_is_incremental(std::span<const uint8_t> payload);

/// `apply_shared_topology_update`: `Arc<Vec<TopologyBoardNode>>` with
/// `Arc::make_mut` copy-on-write for incremental updates.
bool apply_shared_topology_update(std::shared_ptr<const std::vector<TopologyBoardNode>>& retained,
                                  DiscoveryTopologyUpdate update);

/// `CloneScratch`: transient clone working storage (with per-allocation
/// slack), separate from logical queue accounting.
struct CloneScratch {
    size_t bytes = 0;
    size_t largest = 0;

    void buffer(size_t bytes);
    void strings(std::span<const std::string> strings);
    void graph(std::span<const TopologyBoardNode> boards, size_t new_nodes);
};

/// `TopologyScratchPeer`: (name, endpoints, time sources, boards).
struct TopologyScratchPeer {
    std::string_view name;
    std::span<const DataEndpoint> endpoints;
    std::span<const std::string> sources;
    std::span<const TopologyBoardNode> boards;
};

/// Non-owning `&dyn Fn(usize) -> Option<TopologyScratchPeer>`.
class TopologyScratchPeerAt {
public:
    template <class F, std::enable_if_t<!std::is_same_v<std::decay_t<F>, TopologyScratchPeerAt> &&
                                         std::is_invocable_r_v<std::optional<TopologyScratchPeer>, const F&, size_t>,
                                     int> = 0>
    TopologyScratchPeerAt(const F& f)  // NOLINT(google-explicit-constructor)
        : obj_(static_cast<const void*>(&f)), call_([](const void* o, size_t i) -> std::optional<TopologyScratchPeer> {
              return (*static_cast<const F*>(o))(i);
          }) {}
    std::optional<TopologyScratchPeer> operator()(size_t index) const { return call_(obj_, index); }

private:
    const void* obj_;
    std::optional<TopologyScratchPeer> (*call_)(const void*, size_t);
};

/// `topology_snapshot_scratch`: conservative (additional, largest) scratch for
/// the unique topology union. Upstream takes a cloneable iterator and looks
/// peers up with `peers.clone().nth(index)`; here the caller supplies that
/// indexed lookup directly.
std::pair<size_t, size_t> topology_snapshot_scratch(std::string_view sender, size_t local_endpoints,
                                                    size_t variables, size_t graph_copies, bool include_wire,
                                                    TopologyScratchPeerAt peer_at);
/// Convenience overload over a slice of peers.
std::pair<size_t, size_t> topology_snapshot_scratch(std::string_view sender, size_t local_endpoints,
                                                    size_t variables, size_t graph_copies, bool include_wire,
                                                    std::span<const TopologyScratchPeer> peers);

/// `TopologyScratchView`.
struct TopologyScratchView {
    std::string_view name;
    std::span<const DataEndpoint> endpoints;
    std::span<const std::string> sources;
    std::span<const std::string> connections;
    bool backlink = false;
};

/// `TopologyScratchViews`: borrowed lazy flattening of the peers' boards
/// (a peer without boards yields one backlink view of itself). Copying
/// never re-fetches the current peer; the first missing peer ends it.
class TopologyScratchViews {
public:
    explicit TopologyScratchViews(const TopologyScratchPeerAt* peer_at) : peer_at_(peer_at) {}
    std::optional<TopologyScratchView> next();

private:
    const TopologyScratchPeerAt* peer_at_;
    size_t next_peer_ = 0;
    std::optional<TopologyScratchPeer> current_;
    size_t next_board_ = 0;
    bool finished_ = false;
};

/// `ScratchPriorQuery`.
struct ScratchPriorQuery {
    enum class Kind : uint8_t { Any, Endpoint, Source, Connection, Backlink };
    Kind kind = Kind::Any;
    DataEndpoint endpoint;
    std::string_view value;   // Source / Connection value
    std::string_view sender;  // Connection / Backlink sender

    static ScratchPriorQuery Any() { return {}; }
    static ScratchPriorQuery Endpoint(DataEndpoint ep) { return {Kind::Endpoint, ep, {}, {}}; }
    static ScratchPriorQuery Source(std::string_view s) { return {Kind::Source, {}, s, {}}; }
    static ScratchPriorQuery Connection(std::string_view c, std::string_view sender) {
        return {Kind::Connection, {}, c, sender};
    }
    static ScratchPriorQuery Backlink(std::string_view sender) { return {Kind::Backlink, {}, {}, sender}; }
};

/// `prior_scratch_view_matches`: whether one of the first `limit` views of
/// `views` names `name` and matches `query`.
bool prior_scratch_view_matches(TopologyScratchViews views, size_t limit, std::string_view name,
                                const ScratchPriorQuery& query);

/// `topology_snapshot_scratch_impl`.
std::pair<size_t, size_t> topology_snapshot_scratch_impl(std::string_view sender, size_t local_endpoints,
                                                         size_t variables, size_t graph_copies, bool include_wire,
                                                         const TopologyScratchPeerAt& peer_at);

}  // namespace sedsnet::discovery
