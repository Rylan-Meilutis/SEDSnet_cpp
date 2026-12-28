// Port of src/relay.rs: the forwarding-only facade over the shared router.
#include "relay.hpp"

namespace sedsnet::relay {

namespace {

Result<void> map_ingress(Result<void> result) {
    if (result.is_err()) return Err(legacy_ingress_error(std::move(result).error()));
    return Ok();
}

}  // namespace

RelayConfig::RelayConfig() : core(router::RouterConfig::relay()) {}

RelayConfig RelayConfig::make() { return RelayConfig(); }

RelayConfig RelayConfig::with_sender(std::string_view sender) const {
    RelayConfig out = *this;
    out.core = out.core.with_sender(sender);
    return out;
}

Result<RelayConfig> RelayConfig::with_memory_config(config::RuntimeMemoryConfig memory) const {
    RelayConfig out = *this;
    SEDS_TRY_ASSIGN(out.core, out.core.with_memory_config(memory));
    return out;
}

Relay::Relay(std::unique_ptr<Clock> clock) : Relay(RelayConfig(), std::move(clock)) {}

Relay::Relay(RelayConfig cfg, std::unique_ptr<Clock> clock) : core(std::move(cfg.core), std::move(clock)) {}

SharedStr Relay::sender() const { return core.sender(); }

void Relay::set_sender(std::string_view sender) const { core.set_sender(sender); }

Result<void> Relay::note_side_link_probe_sample(RelaySideId side, size_t bytes, uint64_t duration_ms) const {
    return core.note_side_link_probe_sample(side, bytes, duration_ms);
}

Result<void> Relay::set_side_link_estimate(RelaySideId side, uint64_t rate_bps, uint32_t latency_us) const {
    return core.set_side_link_estimate(side, rate_bps, latency_us);
}

RelaySideId Relay::add_side_packed(std::string_view name, PackedHandlerFn tx) const {
    return core.add_side_packed(name, std::move(tx));
}

RelaySideId Relay::add_side_packed_small_packets(std::string_view name, PackedHandlerFn tx,
                                                 size_t max_frame_bytes) const {
    return core.add_side_packed_small_packets(name, std::move(tx), max_frame_bytes);
}

RelaySideId Relay::add_side_packed_with_options(std::string_view name, PackedHandlerFn tx,
                                                RelaySideOptions opts) const {
    return core.add_side_packed_with_options(name, std::move(tx), legacy_chunk_options(opts));
}

RelaySideId Relay::add_side_packet(std::string_view name, PacketHandlerFn tx) const {
    return core.add_side_packet(name, std::move(tx));
}

RelaySideId Relay::add_side_packet_with_options(std::string_view name, PacketHandlerFn tx,
                                                RelaySideOptions opts) const {
    return core.add_side_packet_with_options(name, std::move(tx), opts);
}

Result<void> Relay::remove_side(RelaySideId side) const { return core.remove_side(side); }

Result<void> Relay::set_side_ingress_enabled(RelaySideId side, bool enabled) const {
    return core.set_side_ingress_enabled(side, enabled);
}

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
Result<void> Relay::set_latest_value_side(std::optional<RelaySideId> side) const {
    return core.set_latest_value_side(side);
}
#endif

Result<void> Relay::set_side_egress_enabled(RelaySideId side, bool enabled) const {
    return core.set_side_egress_enabled(side, enabled);
}

Result<void> Relay::set_source_route_mode(std::optional<RelaySideId> src, RouteSelectionMode mode) const {
    return core.set_source_route_mode(src, mode);
}

Result<void> Relay::clear_source_route_mode(std::optional<RelaySideId> src) const {
    return core.clear_source_route_mode(src);
}

Result<void> Relay::set_route_weight(std::optional<RelaySideId> src, RelaySideId dst, uint32_t weight) const {
    return core.set_route_weight(src, dst, weight);
}

Result<void> Relay::clear_route_weight(std::optional<RelaySideId> src, RelaySideId dst) const {
    return core.clear_route_weight(src, dst);
}

Result<void> Relay::set_route_priority(std::optional<RelaySideId> src, RelaySideId dst, uint32_t priority) const {
    return core.set_route_priority(src, dst, priority);
}

Result<void> Relay::clear_route_priority(std::optional<RelaySideId> src, RelaySideId dst) const {
    return core.clear_route_priority(src, dst);
}

Result<void> Relay::set_route(std::optional<RelaySideId> src, RelaySideId dst, bool enabled) const {
    return core.set_route(src, dst, enabled);
}

Result<void> Relay::set_typed_route(std::optional<RelaySideId> src, DataType ty, RelaySideId dst,
                                    bool enabled) const {
    return core.set_typed_route(src, ty, dst, enabled);
}

Result<void> Relay::clear_typed_route(std::optional<RelaySideId> src, DataType ty, RelaySideId dst) const {
    return core.clear_typed_route(src, ty, dst);
}

Result<void> Relay::clear_route(std::optional<RelaySideId> src, RelaySideId dst) const {
    return core.clear_route(src, dst);
}

Result<void> Relay::announce_discovery() const { return core.announce_discovery(); }

Result<void> Relay::announce_leave() const { return core.announce_leave(); }

Result<bool> Relay::poll_discovery() const { return core.poll_discovery(); }

discovery::TopologySnapshot Relay::export_topology() const { return core.export_topology(); }

std::optional<discovery::ClientStatsSnapshot> Relay::client_stats(std::string_view sender_id) const {
    return core.client_stats(sender_id);
}

diagnostics::RuntimeStatsSnapshot Relay::export_runtime_stats() const { return core.export_runtime_stats(); }

#if SEDSNET_FEATURE_STD
std::vector<diagnostics::DestinationPathStats> Relay::export_destination_paths() const {
    return core.export_destination_paths();
}
#endif

std::string Relay::export_memory_layout_json() const { return core.export_memory_layout_json(); }

Result<void> Relay::rx_packed_from_side(RelaySideId src, std::span<const uint8_t> bytes) const {
    return map_ingress(core.rx_packed_queue_from_side(bytes, src));
}

Result<void> Relay::rx_from_side(RelaySideId src, Packet packet) const {
    return map_ingress(core.rx_queue_from_side(std::move(packet), src));
}

void Relay::clear_queues() const { core.clear_queues(); }

void Relay::clear_rx_queue() const { core.clear_rx_queue(); }

void Relay::clear_tx_queue() const { core.clear_tx_queue(); }

Result<void> Relay::process_rx_queue() const { return core.process_rx_queue(); }

Result<void> Relay::process_tx_queue() const { return core.process_tx_queue(); }

Result<void> Relay::process_all_queues() const { return core.process_all_queues(); }

Result<void> Relay::process_tx_queue_with_timeout(uint32_t timeout_ms) const {
    return core.process_tx_queue_with_timeout(timeout_ms);
}

Result<void> Relay::process_rx_queue_with_timeout(uint32_t timeout_ms) const {
    return core.process_rx_queue_with_timeout(timeout_ms);
}

Result<void> Relay::process_all_queues_with_timeout(uint32_t timeout_ms) const {
    return core.process_all_queues_with_timeout(timeout_ms);
}

Result<void> Relay::drain_queues_with_timeout(uint32_t timeout_ms) const {
    return core.drain_queues_with_timeout(timeout_ms);
}

Result<void> Relay::periodic(uint32_t timeout_ms) const { return core.periodic(timeout_ms); }

#if SEDSNET_FEATURE_FEC
Result<void> Relay::set_side_fec(RelaySideId side, fec::FecParams params) const {
    return core.set_side_fec(side, params);
}

Result<fec::FecParams> Relay::side_fec(RelaySideId side) const { return core.side_fec(side); }

void Relay::set_fec_enabled(bool enabled) const { core.set_fec_enabled(enabled); }

bool Relay::fec_enabled() const { return core.fec_enabled(); }

Result<void> Relay::set_side_fec_loss_hint(RelaySideId side, std::optional<uint16_t> loss_permille) const {
    return core.set_side_fec_loss_hint(side, loss_permille);
}

Result<void> Relay::fec_protect_frame(RelaySideId side, std::span<const uint8_t> frame,
                                      DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const {
    return core.fec_protect_frame(side, frame, emit);
}

Result<void> Relay::fec_flush_side(RelaySideId side, bool force,
                                   DynFnMut<Result<void>(std::span<const uint8_t>)> emit) const {
    return core.fec_flush_side(side, force, emit);
}
#endif

#if SEDSNET_FEC_RX
Result<fec::FecStats> Relay::fec_side_stats(RelaySideId side) const { return core.fec_side_stats(side); }
#endif

RelaySideOptions legacy_chunk_options(RelaySideOptions opts) {
    if (opts.max_frame_bytes != 0) opts.header_template_enabled = true;
    return opts;
}

TelemetryError legacy_ingress_error(TelemetryError error) {
    if (error.is(TelemetryError::Kind::HandlerError, "router: invalid side id")) {
        return TelemetryError::HandlerError("relay: invalid side id");
    }
    return error;
}

}  // namespace sedsnet::relay
