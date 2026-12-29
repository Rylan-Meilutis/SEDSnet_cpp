// Port of src/c_api/json.rs: JSON rendering of topology, client and runtime
// statistics snapshots for the C API. The output is byte-for-byte upstream's
// (field order, number formatting, escaping).
#include "small_map.hpp"
#include "../c_api.hpp"

#include <charconv>
#include <map>

#include "../binding_options.hpp"

namespace sedsnet::c_api {

namespace {

/// `json_push_escaped`: Rust iterates `char`s; `char::is_control` is the
/// Unicode Cc category (U+0000..U+001F, U+007F..U+009F), written `\u{:04x}`.
void json_push_escaped(std::string& out, std::string_view s) {
    static const char HEX[] = "0123456789abcdef";
    auto push_u = [&](uint32_t c) {
        out += "\\u";
        out.push_back(HEX[(c >> 12) & 0xF]);
        out.push_back(HEX[(c >> 8) & 0xF]);
        out.push_back(HEX[(c >> 4) & 0xF]);
        out.push_back(HEX[c & 0xF]);
    };
    out.push_back('"');
    for (size_t i = 0; i < s.size(); ++i) {
        const auto b = static_cast<unsigned char>(s[i]);
        switch (b) {
            case '"': out += "\\\""; continue;
            case '\\': out += "\\\\"; continue;
            case '\n': out += "\\n"; continue;
            case '\r': out += "\\r"; continue;
            case '\t': out += "\\t"; continue;
            default: break;
        }
        if (b < 0x20 || b == 0x7F) {
            push_u(b);
        } else if (b == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) >= 0x80 &&
                   static_cast<unsigned char>(s[i + 1]) <= 0x9F) {
            // U+0080..U+009F (C1 controls), encoded C2 80..C2 9F.
            push_u(static_cast<unsigned char>(s[i + 1]));
            ++i;
        } else {
            out.push_back(static_cast<char>(b));
        }
    }
    out.push_back('"');
}

template <class T>
void push_num(std::string& out, T v) {
    char buf[48];
    auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, res.ptr);
}

void push_bool(std::string& out, bool v) { out += v ? "true" : "false"; }

template <class T>
void push_optional_num(std::string& out, const std::optional<T>& v) {
    if (v) {
        push_num(out, *v);
    } else {
        out += "null";
    }
}

using EndpointNames = OrdMap<DataEndpoint, std::string>;

EndpointNames endpoint_names() {
    EndpointNames names;
    for (auto& def : config::known_endpoints()) names.insert_or_assign(def.id, std::move(def.name));
    return names;
}

void push_endpoint_name(std::string& out, const EndpointNames& names, DataEndpoint ep) {
    auto it = names.find(ep);
    if (it != names.end()) {
        json_push_escaped(out, it->second);
    } else {
        std::string fallback = "endpoint_";
        push_num(fallback, ep.as_u32());
        json_push_escaped(out, fallback);
    }
}

void push_endpoint_ids_array(std::string& out, std::span<const DataEndpoint> vals) {
    out.push_back('[');
    for (size_t idx = 0; idx < vals.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        push_num(out, vals[idx].as_u32());
    }
    out.push_back(']');
}

void push_endpoint_names_array(std::string& out, const EndpointNames& names, std::span<const DataEndpoint> vals) {
    out.push_back('[');
    for (size_t idx = 0; idx < vals.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        push_endpoint_name(out, names, vals[idx]);
    }
    out.push_back(']');
}

void push_string_array(std::string& out, std::span<const std::string> vals) {
    out.push_back('[');
    for (size_t idx = 0; idx < vals.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        json_push_escaped(out, vals[idx]);
    }
    out.push_back(']');
}

void push_type_ids_array(std::string& out, std::span<const DataType> vals) {
    out.push_back('[');
    for (size_t idx = 0; idx < vals.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        push_num(out, vals[idx].as_u32());
    }
    out.push_back(']');
}

void push_board(std::string& out, const EndpointNames& names, const discovery::TopologyBoardNode& board) {
    out.push_back('{');
    out += "\"sender_id\":";
    json_push_escaped(out, board.sender_id);
    out += ",\"reachable_endpoints\":";
    push_endpoint_names_array(out, names, board.reachable_endpoints);
    out += ",\"reachable_endpoint_ids\":";
    push_endpoint_ids_array(out, board.reachable_endpoints);
    out += ",\"reachable_timesync_sources\":";
    push_string_array(out, board.reachable_timesync_sources);
    out += ",\"connections\":";
    push_string_array(out, board.connections);
    out.push_back('}');
}

/// `"<key>":<n>` with a leading comma unless `first`.
template <class T>
void field(std::string& out, const char* key, T v, bool first = false) {
    if (!first) out.push_back(',');
    out.push_back('"');
    out += key;
    out += "\":";
    push_num(out, v);
}

}  // namespace

std::string topology_snapshot_to_json(const discovery::TopologySnapshot& snap) {
    const EndpointNames names = endpoint_names();
    std::string out;
    out.push_back('{');
    out += "\"advertised_endpoints\":";
    push_endpoint_names_array(out, names, snap.advertised_endpoints);
    out += ",\"advertised_endpoint_ids\":";
    push_endpoint_ids_array(out, snap.advertised_endpoints);
    out += ",\"advertised_timesync_sources\":";
    push_string_array(out, snap.advertised_timesync_sources);
    out += ",\"routers\":[";
    for (size_t idx = 0; idx < snap.routers.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        push_board(out, names, snap.routers[idx]);
    }
    out.push_back(']');
    out += ",\"links\":[";
    for (size_t idx = 0; idx < snap.links.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& link = snap.links[idx];
        out.push_back('{');
        out += "\"source\":";
        json_push_escaped(out, link.source);
        out += ",\"target\":";
        json_push_escaped(out, link.target);
        out.push_back('}');
    }
    out.push_back(']');
    out += ",\"routes\":[";
    for (size_t route_idx = 0; route_idx < snap.routes.size(); ++route_idx) {
        if (route_idx != 0) out.push_back(',');
        const auto& route = snap.routes[route_idx];
        out.push_back('{');
        out += "\"side_id\":";
        push_num(out, route.side_id);
        out += ",";
        out += "\"side_name\":";
        json_push_escaped(out, route.side_name);
        out += ",\"reachable_endpoints\":";
        push_endpoint_names_array(out, names, route.reachable_endpoints);
        out += ",\"reachable_endpoint_ids\":";
        push_endpoint_ids_array(out, route.reachable_endpoints);
        out += ",\"reachable_network_variables\":";
        push_type_ids_array(out, route.reachable_network_variables);
        out += ",\"reachable_timesync_sources\":";
        push_string_array(out, route.reachable_timesync_sources);
        out += ",\"announcers\":[";
        for (size_t ann_idx = 0; ann_idx < route.announcers.size(); ++ann_idx) {
            if (ann_idx != 0) out.push_back(',');
            const auto& announcer = route.announcers[ann_idx];
            out.push_back('{');
            out += "\"sender_id\":";
            json_push_escaped(out, announcer.sender_id);
            out += ",\"reachable_endpoints\":";
            push_endpoint_names_array(out, names, announcer.reachable_endpoints);
            out += ",\"reachable_endpoint_ids\":";
            push_endpoint_ids_array(out, announcer.reachable_endpoints);
            out += ",\"reachable_network_variables\":";
            push_type_ids_array(out, announcer.reachable_network_variables);
            out += ",\"reachable_timesync_sources\":";
            push_string_array(out, announcer.reachable_timesync_sources);
            out += ",\"routers\":[";
            for (size_t board_idx = 0; board_idx < announcer.routers.size(); ++board_idx) {
                if (board_idx != 0) out.push_back(',');
                push_board(out, names, announcer.routers[board_idx]);
            }
            out += "],\"last_seen_ms\":";
            push_num(out, announcer.last_seen_ms);
            out += ",\"age_ms\":";
            push_num(out, announcer.age_ms);
            out.push_back('}');
        }
        out += "],\"last_seen_ms\":";
        push_num(out, route.last_seen_ms);
        out += ",\"age_ms\":";
        push_num(out, route.age_ms);
        out.push_back('}');
    }
    out += "],\"current_announce_interval_ms\":";
    push_num(out, snap.current_announce_interval_ms);
    out += ",\"next_announce_ms\":";
    push_num(out, snap.next_announce_ms);
    out.push_back('}');
    return out;
}

std::string client_stats_snapshot_to_json(const discovery::ClientStatsSnapshot& stats) {
    const EndpointNames names = endpoint_names();
    std::string out;
    out.push_back('{');
    out += "\"sender_id\":";
    json_push_escaped(out, stats.sender_id);
    out += ",\"connected\":";
    push_bool(out, stats.connected);
    out += ",\"side_ids\":[";
    for (size_t idx = 0; idx < stats.side_ids.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        push_num(out, stats.side_ids[idx]);
    }
    out.push_back(']');
    out += ",\"side_names\":";
    push_string_array(out, stats.side_names);
    out += ",\"last_seen_ms\":";
    push_optional_num(out, stats.last_seen_ms);
    out += ",\"age_ms\":";
    push_optional_num(out, stats.age_ms);
    out += ",\"reachable_endpoints\":";
    push_endpoint_names_array(out, names, stats.reachable_endpoints);
    out += ",\"reachable_endpoint_ids\":";
    push_endpoint_ids_array(out, stats.reachable_endpoints);
    out += ",\"reachable_timesync_sources\":";
    push_string_array(out, stats.reachable_timesync_sources);
    field(out, "packets_sent", stats.packets_sent);
    field(out, "packets_received", stats.packets_received);
    field(out, "bytes_sent", stats.bytes_sent);
    field(out, "bytes_received", stats.bytes_received);
    out.push_back('}');
    return out;
}

std::string runtime_stats_snapshot_to_json(const diagnostics::RuntimeStatsSnapshot& snap) {
    auto push_optional_route_mode = [](std::string& out, const std::optional<RouteSelectionMode>& v) {
        if (v) {
            json_push_escaped(out, binding_options::route_selection_mode_name(*v));
        } else {
            out += "null";
        }
    };

    std::string out;
    out.push_back('{');

    out += "\"sides\":[";
    for (size_t side_idx = 0; side_idx < snap.sides.size(); ++side_idx) {
        if (side_idx != 0) out.push_back(',');
        const auto& side = snap.sides[side_idx];
        out.push_back('{');
        field(out, "side_id", side.side_id, true);
        out += ",\"side_name\":";
        json_push_escaped(out, side.side_name);
        out += ",\"reliable_enabled\":";
        push_bool(out, side.reliable_enabled);
        out += ",\"link_local_enabled\":";
        push_bool(out, side.link_local_enabled);
        out += ",\"header_template_enabled\":";
        push_bool(out, side.header_template_enabled);
        field(out, "max_frame_bytes", side.max_frame_bytes);
        field(out, "compact_header_target_bytes", side.compact_header_target_bytes);
        field(out, "max_side_transport_templates", side.max_side_transport_templates);
        out += ",\"side_transport_profile\":";
        json_push_escaped(out, side.side_transport_profile);
        out += ",\"ingress_enabled\":";
        push_bool(out, side.ingress_enabled);
        out += ",\"egress_enabled\":";
        push_bool(out, side.egress_enabled);
        field(out, "tx_packets", side.tx_packets);
        field(out, "tx_bytes", side.tx_bytes);
        field(out, "rx_packets", side.rx_packets);
        field(out, "rx_bytes", side.rx_bytes);
        field(out, "relayed_tx_packets", side.relayed_tx_packets);
        field(out, "relayed_tx_bytes", side.relayed_tx_bytes);
        field(out, "relayed_rx_packets", side.relayed_rx_packets);
        field(out, "relayed_rx_bytes", side.relayed_rx_bytes);
        field(out, "local_delivery_packets", side.local_delivery_packets);
        field(out, "tx_retries", side.tx_retries);
        field(out, "tx_handler_failures", side.tx_handler_failures);
        field(out, "local_handler_failures", side.local_handler_failures);
        field(out, "total_handler_retries", side.total_handler_retries);
        field(out, "side_transport_full_frames", side.side_transport_full_frames);
        field(out, "side_transport_compact_frames", side.side_transport_compact_frames);
        field(out, "side_transport_compact_delta_frames", side.side_transport_compact_delta_frames);
        field(out, "side_transport_compact_omitted_timestamp_frames",
              side.side_transport_compact_omitted_timestamp_frames);
        field(out, "side_transport_chunk_frames", side.side_transport_chunk_frames);
        field(out, "side_transport_chunk_reclaims", side.side_transport_chunk_reclaims);
        field(out, "side_transport_raw_bytes", side.side_transport_raw_bytes);
        field(out, "side_transport_wire_bytes", side.side_transport_wire_bytes);
        field(out, "side_transport_bytes_saved", side.side_transport_bytes_saved);
        field(out, "side_transport_compact_target_misses", side.side_transport_compact_target_misses);
        field(out, "side_transport_template_evictions", side.side_transport_template_evictions);
        field(out, "side_transport_tx_template_count", side.side_transport_tx_template_count);
        field(out, "side_transport_rx_template_count", side.side_transport_rx_template_count);
        out += ",\"side_transport_min_compact_overhead_bytes\":";
        push_optional_num(out, side.side_transport_min_compact_overhead_bytes);
        out += ",\"side_transport_max_compact_overhead_bytes\":";
        push_optional_num(out, side.side_transport_max_compact_overhead_bytes);
        out += ",\"adaptive\":{";
        out += "\"auto_balancing_enabled\":";
        push_bool(out, side.adaptive.auto_balancing_enabled);
        const auto& a = side.adaptive;
        field(out, "estimated_capacity_bps", a.estimated_capacity_bps);
        field(out, "peak_capacity_bps", a.peak_capacity_bps);
        field(out, "current_usage_bps", a.current_usage_bps);
        field(out, "peak_usage_bps", a.peak_usage_bps);
        field(out, "available_headroom_bps", a.available_headroom_bps);
        field(out, "effective_weight", a.effective_weight);
        field(out, "last_observed_ms", a.last_observed_ms);
        field(out, "sample_count", a.sample_count);
        field(out, "capacity_source", static_cast<unsigned>(a.capacity_source));
        field(out, "latency_us", a.latency_us);
        field(out, "latency_samples", a.latency_samples);
        field(out, "loss_per_1024", static_cast<unsigned>(a.loss_per_1024));
        field(out, "backlog_us", a.backlog_us);
        field(out, "rx_gap_ms", a.rx_gap_ms);
        field(out, "last_rx_ms", a.last_rx_ms);
        // `{}` of a &str inside literal quotes: not escaped (upstream).
        out += ",\"health\":\"";
        out += a.health;
        out += "\"";
        out.push_back('}');
        out += ",\"data_types\":[";
        for (size_t type_idx = 0; type_idx < side.data_types.size(); ++type_idx) {
            if (type_idx != 0) out.push_back(',');
            const auto& t = side.data_types[type_idx];
            out.push_back('{');
            field(out, "data_type", t.data_type.as_u32(), true);
            field(out, "tx_packets", t.tx_packets);
            field(out, "tx_bytes", t.tx_bytes);
            field(out, "rx_packets", t.rx_packets);
            field(out, "rx_bytes", t.rx_bytes);
            field(out, "relayed_tx_packets", t.relayed_tx_packets);
            field(out, "relayed_tx_bytes", t.relayed_tx_bytes);
            field(out, "relayed_rx_packets", t.relayed_rx_packets);
            field(out, "relayed_rx_bytes", t.relayed_rx_bytes);
            field(out, "tx_retries", t.tx_retries);
            field(out, "handler_failures", t.handler_failures);
            out.push_back('}');
        }
        out += "]}";
    }
    out.push_back(']');

    out += ",\"route_modes\":[";
    for (size_t idx = 0; idx < snap.route_modes.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& mode = snap.route_modes[idx];
        out.push_back('{');
        out += "\"src_side_id\":";
        push_optional_num(out, mode.src_side_id);
        out += ",\"selection_mode\":";
        push_optional_route_mode(out, mode.selection_mode);
        field(out, "cursor", mode.cursor);
        out.push_back('}');
    }
    out.push_back(']');

    out += ",\"route_overrides\":[";
    for (size_t idx = 0; idx < snap.route_overrides.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& route = snap.route_overrides[idx];
        out.push_back('{');
        out += "\"src_side_id\":";
        push_optional_num(out, route.src_side_id);
        field(out, "dst_side_id", route.dst_side_id);
        out += ",\"enabled\":";
        push_bool(out, route.enabled);
        out.push_back('}');
    }
    out.push_back(']');

    out += ",\"typed_route_overrides\":[";
    for (size_t idx = 0; idx < snap.typed_route_overrides.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& route = snap.typed_route_overrides[idx];
        out.push_back('{');
        out += "\"src_side_id\":";
        push_optional_num(out, route.src_side_id);
        field(out, "data_type", route.data_type.as_u32());
        field(out, "dst_side_id", route.dst_side_id);
        out += ",\"enabled\":";
        push_bool(out, route.enabled);
        out.push_back('}');
    }
    out.push_back(']');

    out += ",\"route_weights\":[";
    for (size_t idx = 0; idx < snap.route_weights.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& weight = snap.route_weights[idx];
        out.push_back('{');
        out += "\"src_side_id\":";
        push_optional_num(out, weight.src_side_id);
        field(out, "dst_side_id", weight.dst_side_id);
        field(out, "weight", weight.weight);
        out.push_back('}');
    }
    out.push_back(']');

    out += ",\"route_priorities\":[";
    for (size_t idx = 0; idx < snap.route_priorities.size(); ++idx) {
        if (idx != 0) out.push_back(',');
        const auto& priority = snap.route_priorities[idx];
        out.push_back('{');
        out += "\"src_side_id\":";
        push_optional_num(out, priority.src_side_id);
        field(out, "dst_side_id", priority.dst_side_id);
        field(out, "priority", priority.priority);
        out.push_back('}');
    }
    out.push_back(']');

    const auto& q = snap.queues;
    out += ",\"queues\":{";
    field(out, "rx_len", q.rx_len, true);
    field(out, "rx_bytes", q.rx_bytes);
    field(out, "tx_len", q.tx_len);
    field(out, "tx_bytes", q.tx_bytes);
    field(out, "replay_len", q.replay_len);
    field(out, "replay_bytes", q.replay_bytes);
    field(out, "recent_rx_len", q.recent_rx_len);
    field(out, "recent_rx_bytes", q.recent_rx_bytes);
    field(out, "reliable_rx_buffered_len", q.reliable_rx_buffered_len);
    field(out, "reliable_rx_buffered_bytes", q.reliable_rx_buffered_bytes);
    field(out, "shared_queue_bytes_used", q.shared_queue_bytes_used);
    out.push_back('}');

    const auto& rel = snap.reliable;
    out += ",\"reliable\":{";
    field(out, "reliable_return_route_count", rel.reliable_return_route_count, true);
    field(out, "end_to_end_pending_count", rel.end_to_end_pending_count);
    field(out, "end_to_end_pending_destination_count", rel.end_to_end_pending_destination_count);
    field(out, "end_to_end_acked_cache_count", rel.end_to_end_acked_cache_count);
    out += ",\"exhausted\":{";
    field(out, "end_to_end_ordered", rel.exhausted.end_to_end_ordered, true);
    field(out, "end_to_end_unordered", rel.exhausted.end_to_end_unordered);
    field(out, "hop_ordered", rel.exhausted.hop_ordered);
    field(out, "hop_unordered", rel.exhausted.hop_unordered);
    field(out, "silent_owner_retired_ordered", rel.exhausted.silent_owner_retired_ordered);
    field(out, "silent_owner_retired_unordered", rel.exhausted.silent_owner_retired_unordered);
    field(out, "silent_owner_completed_ordered", rel.exhausted.silent_owner_completed_ordered);
    field(out, "silent_owner_completed_unordered", rel.exhausted.silent_owner_completed_unordered);
    out.push_back('}');
    out += ",\"anti_replay\":{";
    field(out, "origin_epoch", static_cast<unsigned>(rel.anti_replay.origin_epoch), true);
    field(out, "sources", rel.anti_replay.sources);
    field(out, "duplicates", rel.anti_replay.duplicates);
    field(out, "stale", rel.anti_replay.stale);
    field(out, "deferred", rel.anti_replay.deferred);
    field(out, "restarts", rel.anti_replay.restarts);
    field(out, "epoch_reuses", rel.anti_replay.epoch_reuses);
    field(out, "echoes", rel.anti_replay.echoes);
    field(out, "forgotten", rel.anti_replay.forgotten);
    out += "}}";

    out += ",\"discovery\":{";
    field(out, "route_count", snap.discovery.route_count, true);
    field(out, "announcer_count", snap.discovery.announcer_count);
    out += ",\"current_announce_interval_ms\":";
    push_optional_num(out, snap.discovery.current_announce_interval_ms);
    out += ",\"next_announce_ms\":";
    push_optional_num(out, snap.discovery.next_announce_ms);
    out.push_back('}');

    field(out, "total_handler_failures", snap.total_handler_failures);
    field(out, "total_handler_retries", snap.total_handler_retries);
    field(out, "timesync_sub_minimum_rejects", snap.timesync_sub_minimum_rejects);
    out.push_back('}');
    return out;
}

#if SEDSNET_FEATURE_STD
std::string destination_paths_to_json(std::span<const diagnostics::DestinationPathStats> rows) {
    std::string out = "[";
    for (size_t index = 0; index < rows.size(); ++index) {
        if (index != 0) out.push_back(',');
        const auto& row = rows[index];
        out.push_back('{');
        field(out, "destination", row.destination, true);
        out += ",\"sender_id\":";
        if (row.sender_id) {
            json_push_escaped(out, *row.sender_id);
        } else {
            out += "null";
        }
        out += ",\"side_name\":";
        json_push_escaped(out, row.side_name);
        field(out, "side_id", row.side_id);
        field(out, "latency_us", row.latency_us);
        field(out, "samples", row.samples);
        field(out, "last_sample_ms", row.last_sample_ms);
        field(out, "first_hop_capacity_bps", row.first_hop_capacity_bps);
        out += ",\"source\":\"";
        out += row.source;
        out += "\"}";
    }
    out.push_back(']');
    return out;
}
#endif

}  // namespace sedsnet::c_api
