// Port of src/discovery.rs and src/discovery/{codec,messages,schema,
// topology,topology_scratch}.rs: discovery control messages (announce,
// time sources, topology, schema, requests, leave, link capabilities,
// address), their bounded decoders, and the topology graph helpers.
//
// Rust `pub use self::{messages,schema,topology}::*` and
// `pub(crate) use self::topology_scratch::*` re-export every item into
// `discovery`; here they are declared in this header (topology_scratch in
// discovery/topology_scratch.hpp, included below) inside
// `sedsnet::discovery`. The codec readers stay in `discovery::codec`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "config/ids.hpp"
#include "error.hpp"
#include "packet.hpp"

namespace sedsnet::discovery {

inline constexpr uint64_t DISCOVERY_ROUTE_TTL_MS = 30'000;
inline constexpr uint64_t DISCOVERY_FAST_INTERVAL_MS = 250;
inline constexpr uint64_t DISCOVERY_SLOW_INTERVAL_MS = 5'000;
inline constexpr uint64_t DISCOVERY_SLOW_LINK_CAPACITY_BPS = 512;
inline constexpr uint64_t DISCOVERY_SLOW_LINK_PING_INTERVAL_MS = 15'000;
inline constexpr uint64_t DISCOVERY_SLOW_LINK_FULL_INTERVAL_MS = 120'000;
/// Retry only links with an unreceived topology baseline, not healthy links.
inline constexpr uint64_t DISCOVERY_BASELINE_RETRY_MS = 5'000;
/// First retry interval for a heard sender no discovery describes (doubles
/// for at most three requests, resets once described).
inline constexpr uint64_t DISCOVERY_TOPOLOGY_RETRY_MS = 1'000;
/// Let the address and full topology in a normal bootstrap arrive together.
inline constexpr uint64_t DISCOVERY_BASELINE_GRACE_MS = 1'000;
/// Cap of the doubled retry interval for a peer whose catalog this node's
/// chunk receive budget refused.
inline constexpr uint64_t DISCOVERY_SCHEMA_REFUSED_RETRY_MAX_MS = 160'000;
/// Compact topology advertisements emitted for each change.
inline constexpr uint8_t DISCOVERY_INCREMENTAL_RETRY_COUNT = 3;
inline constexpr uint64_t TIMESYNC_SLOW_LINK_MIN_INTERVAL_MS = 30'000;

namespace detail {
/// `DISCOVERY_TOPOLOGY_DELTA_MARKER` (private upstream): a zero-node full
/// topology is never emitted, so zero marks the incremental extension.
inline constexpr uint32_t DISCOVERY_TOPOLOGY_DELTA_MARKER = 0;

/// `bounded_wire_vec`: validate an untrusted wire count before reserving
/// storage (every element consumes at least `minimum_encoded_bytes`).
template <class T>
Result<std::vector<T>> bounded_wire_vec(std::span<const uint8_t> payload, size_t cursor, size_t count,
                                        size_t minimum_encoded_bytes, const char* label) {
    size_t remaining = payload.size() > cursor ? payload.size() - cursor : 0;
    if (minimum_encoded_bytes == 0 || count > remaining / minimum_encoded_bytes) {
        return Err(TelemetryError::Unpack(label));
    }
    std::vector<T> values;
    values.reserve(count);
    return values;
}

/// `crate::router::encode_slice_le` for `u32` words (the router helper the
/// announce and managed-variable builders use).
// TODO(router): upstream `router::encode_slice_le`; drop this copy once the
// router port provides it.
std::vector<uint8_t> encode_u32_slice_le(std::span<const uint32_t> words);

/// Upstream `size_of::<String>()` / `size_of::<Vec<T>>()` (24 on 64-bit,
/// 12 on 32-bit targets), for scratch and admission accounting. This and
/// the sizes below were measured with rustc 1.99.1 on upstream 6b8f12a for
/// aarch64-apple-darwin, thumbv7em-none-eabihf (embedded) and
/// arm-linux-androideabi (std); features do not change them.
inline constexpr size_t RUST_STRING_BYTES = 3 * sizeof(size_t);
/// Upstream `size_of::<TopologyBoardNode>()` (a String and three Vecs: 96 / 48).
inline constexpr size_t TOPOLOGY_BOARD_NODE_BYTES = 4 * RUST_STRING_BYTES;
/// Upstream `size_of::<OwnedEndpointDefinition>()` (56 / 32).
inline constexpr size_t OWNED_ENDPOINT_DEFINITION_BYTES = sizeof(size_t) == 8 ? 56 : 32;
/// Upstream `size_of::<OwnedDataTypeDefinition>()` (96 / 52).
inline constexpr size_t OWNED_DATA_TYPE_DEFINITION_BYTES = sizeof(size_t) == 8 ? 96 : 52;
}  // namespace detail

/// `DiscoveryCadenceState`.
struct DiscoveryCadenceState {
    uint64_t current_interval_ms = DISCOVERY_FAST_INTERVAL_MS;
    uint64_t next_announce_ms = 0;

    /// Switches discovery back to fast cadence and schedules an immediate announce.
    void on_topology_change(uint64_t now_ms) {
        current_interval_ms = DISCOVERY_FAST_INTERVAL_MS;
        next_announce_ms = now_ms;
    }
    /// Advances the cadence after sending an announce, backing off toward the slow interval.
    void on_announce_sent(uint64_t now_ms);
    /// `true` when discovery should emit another announce at `now_ms`.
    bool due(uint64_t now_ms) const { return now_ms >= next_announce_ms; }

    friend bool operator==(const DiscoveryCadenceState&, const DiscoveryCadenceState&) = default;
};

/// `TopologyBoardNode`.
struct TopologyBoardNode {
    std::string sender_id;
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<std::string> reachable_timesync_sources;
    std::vector<std::string> connections;
    friend bool operator==(const TopologyBoardNode&, const TopologyBoardNode&) = default;
};

/// `TopologyLink`.
struct TopologyLink {
    std::string source;
    std::string target;
    friend bool operator==(const TopologyLink&, const TopologyLink&) = default;
};

/// `TopologyAnnouncerRoute`.
struct TopologyAnnouncerRoute {
    std::string sender_id;
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<DataType> reachable_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    std::vector<TopologyBoardNode> routers;
    uint64_t last_seen_ms = 0;
    uint64_t age_ms = 0;
    friend bool operator==(const TopologyAnnouncerRoute&, const TopologyAnnouncerRoute&) = default;
};

/// `TopologySideRoute`.
struct TopologySideRoute {
    size_t side_id = 0;
    std::string side_name;
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<DataType> reachable_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    std::vector<TopologyAnnouncerRoute> announcers;
    uint64_t last_seen_ms = 0;
    uint64_t age_ms = 0;
    friend bool operator==(const TopologySideRoute&, const TopologySideRoute&) = default;
};

/// `TopologySnapshot`.
struct TopologySnapshot {
    std::vector<DataEndpoint> advertised_endpoints;
    std::vector<std::string> advertised_timesync_sources;
    std::vector<TopologyBoardNode> routers;
    std::vector<TopologyLink> links;
    std::vector<TopologySideRoute> routes;
    uint64_t current_announce_interval_ms = 0;
    uint64_t next_announce_ms = 0;
    friend bool operator==(const TopologySnapshot&, const TopologySnapshot&) = default;
};

/// `ClientStatsSnapshot`.
struct ClientStatsSnapshot {
    std::string sender_id;
    bool connected = false;
    std::vector<size_t> side_ids;
    std::vector<std::string> side_names;
    std::optional<uint64_t> last_seen_ms;
    std::optional<uint64_t> age_ms;
    std::vector<DataEndpoint> reachable_endpoints;
    std::vector<std::string> reachable_timesync_sources;
    uint64_t packets_sent = 0;
    uint64_t packets_received = 0;
    uint64_t bytes_sent = 0;
    uint64_t bytes_received = 0;
    friend bool operator==(const ClientStatsSnapshot&, const ClientStatsSnapshot&) = default;
};

inline constexpr uint32_t LINK_CAPABILITY_HEADER_TEMPLATES = 0x00000001;
inline constexpr uint32_t LINK_CAPABILITY_CHUNKING = 0x00000002;
inline constexpr uint32_t LINK_CAPABILITY_RELIABILITY = 0x00000004;
inline constexpr uint32_t LINK_CAPABILITY_CRYPTO = 0x00000008;
inline constexpr uint32_t LINK_CAPABILITY_END_TO_END_RELIABILITY = 0x00000010;
inline constexpr uint32_t LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS = 0x00000020;
/// Can decode optional canonical payload compression.
inline constexpr uint32_t LINK_CAPABILITY_PAYLOAD_COMPRESSION = 0x00000040;
/// Sends FEC repair frames on this link (see fec.hpp). A side on
/// `FecParams::AUTO` does not set it.
inline constexpr uint32_t LINK_CAPABILITY_FEC = 0x00000080;
/// Decodes FEC repair frames on this link (builds with `fec`, `fec-xor` or
/// `fec-decode-xor`).
inline constexpr uint32_t LINK_CAPABILITY_FEC_DECODE = 0x00000100;
/// Decodes delta batches (0x6A) without an outer codec.
inline constexpr uint32_t LINK_CAPABILITY_BATCH_DELTA = 0x00000200;
/// Decodes delta batches whose body uses the lz-lite outer codec.
inline constexpr uint32_t LINK_CAPABILITY_BATCH_LZ = 0x00000400;
/// Decodes delta batches whose body uses the zstd outer codec.
inline constexpr uint32_t LINK_CAPABILITY_BATCH_ZSTD = 0x00000800;

inline constexpr uint8_t LINK_PROFILE_CANONICAL = 0;
inline constexpr uint8_t LINK_PROFILE_TEMPLATE = 1;
inline constexpr uint8_t LINK_PROFILE_IPV6_LIKE = 2;
inline constexpr uint8_t LINK_PROFILE_IPV4_LIKE = 3;

inline constexpr uint8_t ADDRESS_MODE_DYNAMIC = 0;
inline constexpr uint8_t ADDRESS_MODE_REQUESTED = 1;
inline constexpr uint8_t ADDRESS_MODE_STATIC = 2;
inline constexpr uint8_t ADDRESS_STATE_REQUEST = 0;
inline constexpr uint8_t ADDRESS_STATE_APPROVED = 1;

/// `LinkCapabilities`.
struct LinkCapabilities {
    uint8_t version = 0;
    uint32_t flags = 0;
    uint8_t profile = 0;
    uint32_t max_frame_bytes = 0;
    uint32_t compact_header_target_bytes = 0;
    uint32_t max_side_transport_templates = 0;
    friend bool operator==(const LinkCapabilities&, const LinkCapabilities&) = default;
};

/// `AddressAdvertisement`.
struct AddressAdvertisement {
    std::string hostname;
    uint32_t address = 0;
    uint32_t requested_address = 0;
    uint8_t mode = 0;
    uint8_t state = 0;
    uint64_t birth_ms = 0;
    uint64_t owner_hash = 0;
    std::vector<DataEndpoint> reachable_endpoints;
    /// Network-variable data types available through this sender and the
    /// routers behind it.
    std::vector<DataType> reachable_network_variables;
    std::vector<std::string> reachable_timesync_sources;
    LinkCapabilities link_capabilities;
    friend bool operator==(const AddressAdvertisement&, const AddressAdvertisement&) = default;
};

/// `is_router_control_endpoint`.
constexpr bool is_router_control_endpoint(DataEndpoint ep) {
    return ep == DataEndpoint::TELEMETRY_ERROR || ep == DataEndpoint::TIME_SYNC || ep == DataEndpoint::DISCOVERY;
}

/// `is_discovery_endpoint`: reserved for discovery control traffic.
constexpr bool is_discovery_endpoint(DataEndpoint ep) { return ep == DataEndpoint::DISCOVERY; }

/// `is_announcer_bootstrap_type` (crate-visible upstream).
constexpr bool is_announcer_bootstrap_type(DataType ty) {
    return ty == DataType::DISCOVERY_ADDRESS || ty == DataType::DISCOVERY_ANNOUNCE ||
           ty == DataType::DISCOVERY_TIMESYNC_SOURCES || ty == DataType::DISCOVERY_TOPOLOGY;
}

/// `is_periodic_discovery_request_type` (crate-visible upstream).
constexpr bool is_periodic_discovery_request_type(DataType ty) {
    return ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST;
}

/// `is_discovery_type`: discovery control packet types.
constexpr bool is_discovery_type(DataType ty) {
    return ty == DataType::DISCOVERY_ANNOUNCE || ty == DataType::DISCOVERY_TIMESYNC_SOURCES ||
           ty == DataType::DISCOVERY_TOPOLOGY || ty == DataType::DISCOVERY_SCHEMA ||
           ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST ||
           ty == DataType::MANAGED_VARIABLE_REQUEST || ty == DataType::MANAGED_VARIABLE_VALUE ||
           ty == DataType::DISCOVERY_LEAVE || ty == DataType::DISCOVERY_LINK_CAPABILITIES ||
           ty == DataType::DISCOVERY_ADDRESS;
}

/// `is_discovery_request_type`.
constexpr bool is_discovery_request_type(DataType ty) {
    return ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST ||
           ty == DataType::MANAGED_VARIABLE_REQUEST || ty == DataType::DISCOVERY_LEAVE ||
           ty == DataType::DISCOVERY_ADDRESS;
}

// ---------------------------------------------------------------------------
// codec.rs: length-checked string and integer readers
// ---------------------------------------------------------------------------
namespace codec {
/// `decode_string` (u32 length + UTF-8, owned).
Result<std::string> decode_string(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// `encode_string` (u32 length + bytes).
Result<void> encode_string(std::vector<uint8_t>& payload, std::string_view value);
/// `read_u8`.
Result<uint8_t> read_u8(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// `read_u32`.
Result<uint32_t> read_u32(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// `skip_string` (no UTF-8 check; embedded/test upstream).
Result<void> skip_string(std::span<const uint8_t> payload, size_t& cursor, const char* label);
/// `borrowed_schema_string` (u32 length + UTF-8, borrowed).
Result<std::string_view> borrowed_schema_string(std::span<const uint8_t> payload, size_t& cursor, const char* label);
}  // namespace codec

// ---------------------------------------------------------------------------
// messages.rs
// ---------------------------------------------------------------------------

/// `build_discovery_announce`.
Result<Packet> build_discovery_announce(std::string_view sender, uint64_t timestamp_ms,
                                        std::span<const DataEndpoint> endpoints);
/// `decode_discovery_announce`.
Result<std::vector<DataEndpoint>> decode_discovery_announce(const Packet& pkt);
/// `decode_discovery_payload`: sorted, deduplicated non-discovery endpoints.
Result<std::vector<DataEndpoint>> decode_discovery_payload(std::span<const uint8_t> payload);
/// `build_discovery_timesync_sources`.
Result<Packet> build_discovery_timesync_sources(std::string_view sender, uint64_t timestamp_ms,
                                                std::span<const std::string_view> sources);
Result<Packet> build_discovery_timesync_sources(std::string_view sender, uint64_t timestamp_ms,
                                                std::span<const std::string> sources);
/// `build_discovery_topology_request`.
Result<Packet> build_discovery_topology_request(std::string_view sender, uint64_t timestamp_ms);
/// `build_discovery_schema_request`.
Result<Packet> build_discovery_schema_request(std::string_view sender, uint64_t timestamp_ms);
/// `SCHEMA_REQUEST_MAX_TARGETS` (crate-visible upstream).
inline constexpr size_t SCHEMA_REQUEST_MAX_TARGETS = 8;
/// `schema_request_targets`: the target address words of a versioned,
/// bounded schema request body, or `nullopt` (legacy broadcast semantics).
std::optional<std::span<const uint8_t>> schema_request_targets(std::span<const uint8_t> payload);
/// `build_scoped_discovery_schema_request`.
Result<Packet> build_scoped_discovery_schema_request(std::string_view sender, uint64_t timestamp_ms,
                                                     std::span<const uint32_t> addresses);
/// `build_discovery_leave`.
Result<Packet> build_discovery_leave(std::string_view sender, uint64_t timestamp_ms);
/// `build_discovery_link_capabilities`.
Result<Packet> build_discovery_link_capabilities(std::string_view sender, uint64_t timestamp_ms,
                                                 LinkCapabilities capabilities);
/// `decode_discovery_link_capabilities`.
Result<LinkCapabilities> decode_discovery_link_capabilities(const Packet& pkt);
/// `build_discovery_address`.
Result<Packet> build_discovery_address(std::string_view sender, uint64_t timestamp_ms,
                                       const AddressAdvertisement& ad);

/// The borrowed iterator `AddressView::endpoints` / `variables` return
/// (upstream `impl Iterator`): little-endian 4-byte IDs of the payload,
/// without the discovery-internal ones. It allocates nothing.
template <class Id>
class AddressIds {
public:
    class iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Id;
        using difference_type = std::ptrdiff_t;
        using pointer = const Id*;
        using reference = Id;

        iterator() = default;
        iterator(std::span<const uint8_t> rest, bool (*skip)(Id)) : rest_(rest), skip_(skip) { settle(); }
        Id operator*() const { return current(); }
        iterator& operator++() {
            rest_ = rest_.subspan(4);
            settle();
            return *this;
        }
        iterator operator++(int) {
            iterator old = *this;
            ++*this;
            return old;
        }
        friend bool operator==(const iterator& a, const iterator& b) { return a.rest_.size() == b.rest_.size(); }

    private:
        Id current() const {
            return Id(uint32_t{rest_[0]} | (uint32_t{rest_[1]} << 8) | (uint32_t{rest_[2]} << 16) |
                      (uint32_t{rest_[3]} << 24));
        }
        void settle() {
            if (rest_.size() < 4) rest_ = {};
            while (!rest_.empty() && skip_(current())) {
                rest_ = rest_.subspan(4);
                if (rest_.size() < 4) rest_ = {};
            }
        }
        std::span<const uint8_t> rest_;
        bool (*skip_)(Id) = nullptr;
    };

    AddressIds(std::span<const uint8_t> bytes, bool (*skip)(Id)) : bytes_(bytes), skip_(skip) {}
    iterator begin() const { return iterator(bytes_, skip_); }
    iterator end() const { return iterator(); }
    /// `Iterator::count`.
    size_t count() const { return static_cast<size_t>(std::distance(begin(), end())); }
    /// `collect::<Vec<_>>()`.
    std::vector<Id> to_vec() const { return std::vector<Id>(begin(), end()); }

private:
    std::span<const uint8_t> bytes_;
    bool (*skip_)(Id);
};

/// The borrowed iterator `AddressView::sources` returns: the non-empty
/// length-prefixed strings of the payload, stopping at the first malformed
/// one (upstream `iter::from_fn(..).filter(..)`). It allocates nothing.
class AddressSources {
public:
    class iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;
        using pointer = const std::string_view*;
        using reference = std::string_view;

        iterator() = default;
        explicit iterator(std::span<const uint8_t> payload) : payload_(payload) { advance(); }
        std::string_view operator*() const { return current_; }
        iterator& operator++() {
            advance();
            return *this;
        }
        iterator operator++(int) {
            iterator old = *this;
            ++*this;
            return old;
        }
        friend bool operator==(const iterator& a, const iterator& b) {
            return a.done_ == b.done_ && (a.done_ || a.cursor_ == b.cursor_);
        }

    private:
        /// Steps to the next non-empty string (discovery/messages.cpp).
        void advance();
        std::span<const uint8_t> payload_;
        size_t cursor_ = 0;
        std::string_view current_;
        bool done_ = true;
    };

    explicit AddressSources(std::span<const uint8_t> payload) : payload_(payload) {}
    iterator begin() const { return iterator(payload_); }
    iterator end() const { return iterator(); }
    /// `Iterator::count`.
    size_t count() const { return static_cast<size_t>(std::distance(begin(), end())); }
    /// `collect::<Vec<_>>()`.
    std::vector<std::string_view> to_vec() const { return std::vector<std::string_view>(begin(), end()); }

private:
    std::span<const uint8_t> payload_;
};

/// `AddressView`: borrowed, fully validated address summary (borrows the
/// payload).
struct AddressView {
    std::string_view hostname;
    uint32_t address = 0;
    uint32_t requested_address = 0;
    uint8_t mode = 0;
    uint8_t state = 0;
    uint64_t birth_ms = 0;
    uint64_t owner_hash = 0;
    std::span<const uint8_t> reachable_endpoints;
    std::span<const uint8_t> reachable_network_variables;
    std::span<const uint8_t> reachable_timesync_sources;
    LinkCapabilities link_capabilities;

    AddressIds<DataEndpoint> endpoints() const;
    AddressIds<DataType> variables() const;
    AddressSources sources() const;
};

/// `decode_address_view` (crate-visible upstream).
Result<AddressView> decode_address_view(std::span<const uint8_t> payload);
/// `decode_discovery_address`.
Result<AddressAdvertisement> decode_discovery_address(const Packet& pkt);
/// `build_managed_variable_request`.
Result<Packet> build_managed_variable_request(std::string_view sender, uint64_t timestamp_ms, DataType ty);
/// `decode_managed_variable_request`.
Result<DataType> decode_managed_variable_request(const Packet& pkt);
/// `decode_discovery_timesync_sources`.
Result<std::vector<std::string>> decode_discovery_timesync_sources(const Packet& pkt);
/// `decode_discovery_timesync_sources_payload`: sorted, deduplicated sources.
Result<std::vector<std::string>> decode_discovery_timesync_sources_payload(std::span<const uint8_t> payload);

// ---------------------------------------------------------------------------
// schema.rs
// ---------------------------------------------------------------------------

/// `scan_schema_changes`: checks a version-3 schema payload without owned
/// decoding; returns (all definitions known, the changed ones when `retain`).
/// Upstream compiles it for embedded builds and tests only.
Result<std::pair<bool, config::OwnedRuntimeSchemaSnapshot>> scan_schema_changes(std::span<const uint8_t> payload,
                                                                               bool retain);
/// `discovery_schema_payload_is_fully_known` (test-only upstream).
Result<bool> discovery_schema_payload_is_fully_known(std::span<const uint8_t> payload);
/// `decode_schema_changes` (embedded builds and tests upstream).
Result<config::OwnedRuntimeSchemaSnapshot> decode_schema_changes(std::span<const uint8_t> payload);
/// `build_discovery_schema`: the complete runtime schema snapshot.
Result<Packet> build_discovery_schema(std::string_view sender, uint64_t timestamp_ms);
/// `build_discovery_schema_from_snapshot`.
Result<Packet> build_discovery_schema_from_snapshot(std::string_view sender, uint64_t timestamp_ms,
                                                    const config::RuntimeSchemaSnapshot& schema);
/// `build_discovery_schema_from_owned_snapshot` (descriptions omitted).
Result<Packet> build_discovery_schema_from_owned_snapshot(std::string_view sender, uint64_t timestamp_ms,
                                                          const config::OwnedRuntimeSchemaSnapshot& schema);
/// `decode_discovery_schema`.
Result<config::OwnedRuntimeSchemaSnapshot> decode_discovery_schema(const Packet& pkt);
/// `decode_discovery_schema_payload`.
Result<config::OwnedRuntimeSchemaSnapshot> decode_discovery_schema_payload(std::span<const uint8_t> payload);
/// `same_schema_snapshot` (crate-visible upstream).
bool same_schema_snapshot(const Packet& existing, const Packet& incoming);

// ---------------------------------------------------------------------------
// topology.rs
// ---------------------------------------------------------------------------

/// `sort_dedup_strings` (module-private upstream).
void sort_dedup_strings(std::vector<std::string>& items);
/// `normalize_topology_boards`.
void normalize_topology_boards(std::vector<TopologyBoardNode>& boards);
/// `topology_links_from_boards`.
std::vector<TopologyLink> topology_links_from_boards(std::span<const TopologyBoardNode> boards);
/// `merge_topology_boards`.
void merge_topology_boards(std::vector<TopologyBoardNode>& dst, std::span<const TopologyBoardNode> src);
/// `summarize_topology_boards`.
std::pair<std::vector<DataEndpoint>, std::vector<std::string>> summarize_topology_boards(
    std::span<const TopologyBoardNode> boards);
/// `build_discovery_topology`.
Result<Packet> build_discovery_topology(std::string_view sender, uint64_t timestamp_ms,
                                        std::span<const TopologyBoardNode> boards);

/// `DiscoveryTopologyUpdate`.
struct DiscoveryTopologyUpdate {
    bool incremental = false;
    std::vector<TopologyBoardNode> boards;
    std::vector<std::string> removed;
    friend bool operator==(const DiscoveryTopologyUpdate&, const DiscoveryTopologyUpdate&) = default;
};

/// `apply_topology_update`: whether `retained` changed.
bool apply_topology_update(std::vector<TopologyBoardNode>& retained, DiscoveryTopologyUpdate update);
/// `topology_delta`: (changed or new nodes, removed sender IDs).
std::pair<std::vector<TopologyBoardNode>, std::vector<std::string>> topology_delta(
    std::span<const TopologyBoardNode> previous, std::span<const TopologyBoardNode> current);
/// `build_discovery_topology_delta`.
Result<Packet> build_discovery_topology_delta(std::string_view sender, uint64_t timestamp_ms,
                                              std::span<const TopologyBoardNode> boards,
                                              std::span<const std::string> removed);
/// `decode_discovery_topology`.
Result<std::vector<TopologyBoardNode>> decode_discovery_topology(const Packet& pkt);
/// `topology_payload_matches_retained` (crate-visible upstream): `true` for a
/// matching full baseline, `false` for a matching delta, `nullopt` otherwise.
std::optional<bool> topology_payload_matches_retained(std::span<const uint8_t> payload,
                                                      std::span<const TopologyBoardNode> retained);
/// `decode_discovery_topology_update`.
Result<DiscoveryTopologyUpdate> decode_discovery_topology_update(const Packet& pkt);
/// `decode_discovery_topology_payload`.
Result<std::vector<TopologyBoardNode>> decode_discovery_topology_payload(std::span<const uint8_t> payload);
/// `elect_discovery_master`.
std::string elect_discovery_master(std::string_view local_sender, std::span<const TopologyBoardNode> boards);

}  // namespace sedsnet::discovery

#include "discovery/topology_scratch.hpp"
