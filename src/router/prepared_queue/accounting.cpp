// Port of src/router/prepared_queue/accounting.rs: additive conservative
// accounting for no-eviction prepared admission.
// Upstream module gate: `#[cfg(feature = "std")]`.

#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_STD

namespace {

size_t strings_len_saturated(const std::vector<std::string>& items) {
    size_t total = 0;
    for (const auto& s : items) total = sat_add(total, s.size());
    return total;
}

}  // namespace

size_t RouterInner::topology_board_byte_cost_saturated(const discovery::TopologyBoardNode& board) {
    return sat_add(sat_add(sat_add(board.sender_id.size(),
                                   sat_mul(board.reachable_endpoints.size(), rust_size::DATA_ENDPOINT)),
                           strings_len_saturated(board.reachable_timesync_sources)),
                   strings_len_saturated(board.connections));
}

size_t RouterInner::discovery_sender_byte_cost_saturated(std::string_view sender, const DiscoverySenderState& state) {
    size_t boards = 0;
    for (const auto& board : *state.topology_boards) boards = sat_add(boards, topology_board_byte_cost_saturated(board));
    size_t out = sender.size();
    out = sat_add(out, sat_mul(state.reachable.size(), rust_size::DATA_ENDPOINT));
    out = sat_add(out, sat_mul(state.advertised_reachable.size(), rust_size::DATA_ENDPOINT));
    out = sat_add(out, sat_mul(state.reachable_network_variables.size(), rust_size::DATA_TYPE));
    out = sat_add(out, strings_len_saturated(state.reachable_timesync_sources));
    out = sat_add(out, strings_len_saturated(state.advertised_reachable_timesync_sources));
    out = sat_add(out, boards);
    out = sat_add(out, rust_size::allocation_bytes(rust_size::DISCOVERY_SENDER_STATE));
    return out;
}

size_t RouterInner::discovery_route_byte_cost_saturated(RouterSideId side, const DiscoverySideState& route) {
    size_t announcers = 0;
    for (const auto& [sender, state] : route.announcers) {
        announcers = sat_add(announcers, discovery_sender_byte_cost_saturated(sender, *state));
    }
    size_t out = sat_add(rust_size::USIZE, rust_size::DISCOVERY_SIDE_STATE);
    out = sat_add(out, sat_mul(route.reachable.size(), rust_size::DATA_ENDPOINT));
    out = sat_add(out, sat_mul(route.reachable_network_variables.size(), rust_size::DATA_TYPE));
    out = sat_add(out, sat_mul(route.requested_network_variables.size(), rust_size::MANAGED_VARIABLE_SUBSCRIPTION));
    out = sat_add(out, strings_len_saturated(route.reachable_timesync_sources));
    out = sat_add(out, announcers);
    out = sat_add(out, sat_sub(side, side));
    return out;
}

size_t RouterInner::discovery_bytes_used_saturated() const {
    size_t total = 0;
    for (const auto& [side, route] : discovery_routes.get()) {
        total = sat_add(total, discovery_route_byte_cost_saturated(side, route));
    }
    return total;
}

size_t RouterInner::queued_packet_budget_used(const config::PreparedSchemaGuard& schema) const {
    size_t used = sat_add(received_queue.bytes_used(), transmit_queue.bytes_used());
    for (const auto& [id, side] : side_transport) {
        (void)id;
        used = sat_add(used, side->rx_chunk_bytes);
        used = sat_add(used, side->payload_codec.heap_bytes_saturated());
    }
    for (const auto& [id, sent] : end_to_end_reliable_tx) {
        (void)id;
        used = sat_add(sat_add(used, PENDING_TYPE_METADATA_BYTES),
                       sat_mul(static_cast<size_t>(sent->completion_epoch != 0), sizeof(uint64_t)));
    }
    used = sat_add(used, sat_mul(reliable_return_routes.size(), RELIABLE_RETURN_ROUTE_EXTRA_LOGICAL_BYTES));
    used = sat_add(used, recent_rx.max_bytes());
    for (const auto& [key, rx] : reliable_rx) {
        (void)key;
        for (const auto& [seq, bytes] : rx.buffered) {
            (void)seq;
            used = sat_add(sat_add(used, rust_size::SHARED_BYTES), bytes.len());
        }
    }
    used = sat_add(used, schema.bytes_used_saturated());
    used = sat_add(used, discovery_bytes_used_saturated());
    used = sat_add(used, codec_reserved_bytes);
    return used;
}

#endif  // SEDSNET_FEATURE_STD

}  // namespace sedsnet::router
