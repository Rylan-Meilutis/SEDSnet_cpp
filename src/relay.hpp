// Port of src/relay.rs: compatibility facade for the forwarding-only role of
// the shared router. All queue ownership, transport, discovery and
// reliability live in `Router`; a `Relay` is a `Router` built with the relay
// preset (`RouterConfig::relay()`) that exposes no application publishing or
// local endpoint registration API.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "router.hpp"

namespace sedsnet::relay {

using router::Clock;
using router::Router;

/// `RelaySideId`.
using RelaySideId = size_t;
/// `IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES`.
inline constexpr size_t IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES = router::IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES;
/// `IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES`.
inline constexpr size_t IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES = router::IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES;
/// `DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT`.
inline constexpr size_t DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT = router::DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT;

/// `PacketHandlerFn` (`dyn Fn(&Packet) -> TelemetryResult<()>`).
using PacketHandlerFn = ArcFn<Result<void>(const Packet&)>;
/// `PackedHandlerFn` (`dyn Fn(&[u8]) -> TelemetryResult<()>`).
using PackedHandlerFn = ArcFn<Result<void>(std::span<const uint8_t>)>;

/// TX handler for a relay side: either packed or packet-based
/// (`RelayTxHandlerFn`, `#[derive(Clone)]`).
struct RelayTxHandlerFn {
    struct Packed {
        PackedHandlerFn handler;
    };
    struct Packet {
        PacketHandlerFn handler;
    };
    std::variant<Packed, Packet> v;

    static RelayTxHandlerFn make_packed(PackedHandlerFn f) { return RelayTxHandlerFn{Packed{std::move(f)}}; }
    static RelayTxHandlerFn make_packet(PacketHandlerFn f) { return RelayTxHandlerFn{Packet{std::move(f)}}; }
    const Packed* as_packed() const { return std::get_if<Packed>(&v); }
    const Packet* as_packet() const { return std::get_if<Packet>(&v); }
};

/// `pub use crate::routing_config::SideOptions as RelaySideOptions`.
using RelaySideOptions = routing_config::SideOptions;

/// One side of the relay – a name + TX handler (`RelaySide`).
struct RelaySide {
    SharedStr name;
    RelayTxHandlerFn tx_handler;
    RelaySideOptions opts;
};

/// `RelayItem`: `Packed(crate::SharedBytes)` or `Packet(Arc<Packet>)`.
struct RelayItem {
    std::variant<router::SharedBytes, std::shared_ptr<const sedsnet::Packet>> v;

    static RelayItem Packed(router::SharedBytes bytes) {
        return RelayItem{decltype(v)(std::in_place_index<0>, std::move(bytes))};
    }
    static RelayItem Packet(std::shared_ptr<const sedsnet::Packet> pkt) {
        return RelayItem{decltype(v)(std::in_place_index<1>, std::move(pkt))};
    }
    const router::SharedBytes* as_packed() const { return std::get_if<0>(&v); }
    const std::shared_ptr<const sedsnet::Packet>* as_packet() const { return std::get_if<1>(&v); }

    /// Derived `PartialEq` (an `Arc<Packet>` compares by value).
    friend bool operator==(const RelayItem& a, const RelayItem& b) {
        if (a.v.index() != b.v.index()) return false;
        if (a.v.index() == 0) return std::get<0>(a.v) == std::get<0>(b.v);
        const auto& pa = std::get<1>(a.v);
        const auto& pb = std::get<1>(b.v);
        if (!pa || !pb) return !pa && !pb;
        return *pa == *pb;
    }
};

/// Compatibility builder backed by the same configuration as Router
/// (`RelayConfig`, `#[derive(Clone)]`). The default is the relay preset.
class RelayConfig {
public:
    /// `Default`: `RouterConfig::relay()`.
    RelayConfig();
    /// `RelayConfig::new`.
    static RelayConfig make();
    RelayConfig with_sender(std::string_view sender) const;
    Result<RelayConfig> with_memory_config(config::RuntimeMemoryConfig memory) const;

    /// `pub(crate) core`.
    router::RouterConfig core;
};

/// A forwarding-only view of the same engine used by Router (`Relay`). It
/// exposes no application publishing or local endpoint registration API.
///
/// Like `Router`, a `Relay` is neither copyable nor movable: it is built in
/// place (`Relay::new` / `Relay::new_with_config` are its constructors) and
/// shared through a pointer.
class Relay {
public:
    /// `Relay::new`.
    explicit Relay(std::unique_ptr<Clock> clock);
    /// `Relay::new_with_config`.
    Relay(RelayConfig cfg, std::unique_ptr<Clock> clock);
    Relay(const Relay&) = delete;
    Relay& operator=(const Relay&) = delete;
    Relay(Relay&&) = delete;
    Relay& operator=(Relay&&) = delete;

    SharedStr sender() const;
    void set_sender(std::string_view sender) const;
    Result<void> note_side_link_probe_sample(RelaySideId side, size_t bytes, uint64_t duration_ms) const;
    /// See `Router::set_side_link_estimate`.
    Result<void> set_side_link_estimate(RelaySideId side, uint64_t rate_bps, uint32_t latency_us) const;
    RelaySideId add_side_packed(std::string_view name, PackedHandlerFn tx) const;
    RelaySideId add_side_packed_small_packets(std::string_view name, PackedHandlerFn tx, size_t max_frame_bytes) const;
    RelaySideId add_side_packed_with_options(std::string_view name, PackedHandlerFn tx, RelaySideOptions opts) const;
    RelaySideId add_side_packet(std::string_view name, PacketHandlerFn tx) const;
    RelaySideId add_side_packet_with_options(std::string_view name, PacketHandlerFn tx, RelaySideOptions opts) const;
    Result<void> remove_side(RelaySideId side) const;
    Result<void> set_side_ingress_enabled(RelaySideId side, bool enabled) const;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    /// Opt one packed egress into never-attempted newest-pending best-effort
    /// data. See `Router::set_latest_value_side`.
    Result<void> set_latest_value_side(std::optional<RelaySideId> side) const;
#endif
    Result<void> set_side_egress_enabled(RelaySideId side, bool enabled) const;
    Result<void> set_source_route_mode(std::optional<RelaySideId> src, RouteSelectionMode mode) const;
    Result<void> clear_source_route_mode(std::optional<RelaySideId> src) const;
    Result<void> set_route_weight(std::optional<RelaySideId> src, RelaySideId dst, uint32_t weight) const;
    Result<void> clear_route_weight(std::optional<RelaySideId> src, RelaySideId dst) const;
    Result<void> set_route_priority(std::optional<RelaySideId> src, RelaySideId dst, uint32_t priority) const;
    Result<void> clear_route_priority(std::optional<RelaySideId> src, RelaySideId dst) const;
    Result<void> set_route(std::optional<RelaySideId> src, RelaySideId dst, bool enabled) const;
    Result<void> set_typed_route(std::optional<RelaySideId> src, DataType ty, RelaySideId dst, bool enabled) const;
    Result<void> clear_typed_route(std::optional<RelaySideId> src, DataType ty, RelaySideId dst) const;
    Result<void> clear_route(std::optional<RelaySideId> src, RelaySideId dst) const;
    Result<void> announce_discovery() const;
    Result<void> announce_leave() const;
    Result<bool> poll_discovery() const;
    discovery::TopologySnapshot export_topology() const;
    std::optional<discovery::ClientStatsSnapshot> client_stats(std::string_view sender_id) const;
    diagnostics::RuntimeStatsSnapshot export_runtime_stats() const;
#if SEDSNET_FEATURE_STD
    /// See `Router::export_destination_paths`.
    std::vector<diagnostics::DestinationPathStats> export_destination_paths() const;
#endif
    std::string export_memory_layout_json() const;
    Result<void> rx_packed_from_side(RelaySideId src, std::span<const uint8_t> bytes) const;
    Result<void> rx_from_side(RelaySideId src, Packet packet) const;
    void clear_queues() const;
    void clear_rx_queue() const;
    void clear_tx_queue() const;
    Result<void> process_rx_queue() const;
    Result<void> process_tx_queue() const;
    Result<void> process_all_queues() const;
    Result<void> process_tx_queue_with_timeout(uint32_t timeout_ms) const;
    Result<void> process_rx_queue_with_timeout(uint32_t timeout_ms) const;
    Result<void> process_all_queues_with_timeout(uint32_t timeout_ms) const;
    Result<void> drain_queues_with_timeout(uint32_t timeout_ms) const;
    Result<void> periodic(uint32_t timeout_ms) const;

    // Packet FEC on relay sides (see fec.hpp and `Router::set_side_fec`). A
    // relay repairs on ingress and re-protects on egress: a frame rebuilt
    // from an ingress side's repairs is forwarded like any received frame,
    // and each egress side protects what it sends with its own parameters.
    // Repairs are never forwarded.
#if SEDSNET_FEATURE_FEC
    /// See `Router::set_side_fec`.
    Result<void> set_side_fec(RelaySideId side, fec::FecParams params) const;
    /// See `Router::side_fec`.
    Result<fec::FecParams> side_fec(RelaySideId side) const;
    /// See `Router::set_fec_enabled`.
    void set_fec_enabled(bool enabled) const;
    /// See `Router::fec_enabled`.
    bool fec_enabled() const;
    /// See `Router::set_side_fec_loss_hint`.
    Result<void> set_side_fec_loss_hint(RelaySideId side, std::optional<uint16_t> loss_permille) const;
    /// See `Router::fec_protect_frame`.
    Result<void> fec_protect_frame(RelaySideId side, std::span<const uint8_t> frame,
                                   DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const;
    /// See `Router::fec_flush_side`.
    Result<void> fec_flush_side(RelaySideId side, bool force,
                                DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const;
#endif
#if SEDSNET_FEC_RX
    /// FEC counters on relay sides (every build that decodes repairs,
    /// including `fec-decode-xor`). See `Router::fec_side_stats`.
    Result<fec::FecStats> fec_side_stats(RelaySideId side) const;
#endif

    /// `pub(crate) core`. Upstream's tests reach the shared engine through a
    /// `#[cfg(test)]` `Deref`; here the field is public for the same use.
    Router core;
};

/// Legacy Relay treated a finite packed-frame size as implicit template
/// mode, even when the caller left the old header flag false. Normalize that
/// preset once at the facade boundary (`legacy_chunk_options`).
RelaySideOptions legacy_chunk_options(RelaySideOptions opts);
/// `legacy_ingress_error`: the router's invalid-side message under the
/// relay's name.
TelemetryError legacy_ingress_error(TelemetryError error);

}  // namespace sedsnet::relay
