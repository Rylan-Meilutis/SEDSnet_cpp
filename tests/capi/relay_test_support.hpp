// Shared fixtures for the relay C API tests (upstream src/c_api/tests.rs and
// tests/**: `Box::into_raw(Box::new(SedsRelay { inner: Arc::new(relay) }))`,
// `export_relay_json` and the JSON shape checks).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "sedsnet.h"
#include "c_api/relay_handle.hpp"
#include "discovery.hpp"
#include "json_value.hpp"
#include "relay.hpp"
#include "router_test_support.hpp"

namespace sedsnet::capi_test {

/// `Box::into_raw(Box::new(SedsRelay { inner: Arc::new(relay) }))` around a
/// `Relay::new(Box::new(TestClock { now_ms }))`; free with `seds_relay_free`.
inline SedsRelay* relay_with_clock(std::shared_ptr<std::atomic<uint64_t>> now) {
    return new SedsRelay{std::make_shared<relay::Relay>(std::make_unique<TestClock>(std::move(now)))};
}

/// `Relay::new(Box::new(TestClock { now_ms: Arc::new(AtomicU64::new(0)) }))`.
inline SedsRelay* relay_at_zero() { return relay_with_clock(std::make_shared<std::atomic<uint64_t>>(0)); }

/// `build_discovery_announce(sender, ts, &[DataEndpoint(101)]).unwrap()`.
inline Packet discovery_101(std::string_view sender, uint64_t ts) {
    const DataEndpoint ep(101);
    return discovery::build_discovery_announce(sender, ts, std::span<const DataEndpoint>(&ep, 1)).value();
}

/// `(*relay).inner.rx_from_side(side as RelaySideId, pkt).unwrap()`.
inline void relay_rx(SedsRelay* relay, int32_t side, Packet pkt) {
    ASSERT_TRUE(relay->inner->rx_from_side(static_cast<relay::RelaySideId>(side), std::move(pkt)).is_ok());
}

using RelayLenFn = int32_t (*)(SedsRelay*);
using RelayExportFn = SedsResult (*)(SedsRelay*, char*, size_t);

/// `export_relay_json`: size with `len_fn`, export, cut at the first NUL.
inline std::string export_relay_json(SedsRelay* relay, RelayLenFn len_fn, RelayExportFn export_fn) {
    const int32_t len = len_fn(relay);
    EXPECT_GT(len, 0);
    if (len <= 0) {
        return std::string();
    }
    std::vector<char> buf(static_cast<size_t>(len), '\0');
    EXPECT_EQ(static_cast<int32_t>(export_fn(relay, buf.data(), buf.size())), 0);
    size_t nul = 0;
    while (nul < buf.size() && buf[nul] != '\0') {
        ++nul;
    }
    return std::string(buf.data(), nul);
}

/// `serde_json::from_str::<Value>(text).unwrap()`.
inline json::JsonValue parse_json(const std::string& text) {
    json::JsonParser parser(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    json::JsonValue v;
    EXPECT_TRUE(parser.parse_content(v)) << text;
    EXPECT_TRUE(parser.at_end()) << text;
    return v;
}

/// `Value::get(key)` on an object (`nullptr` when absent or not an object).
inline const json::JsonValue* jget(const json::JsonValue& v, std::string_view key) {
    if (v.kind != json::JsonValue::Kind::Object) {
        return nullptr;
    }
    for (const auto& [k, val] : v.object) {
        if (k == key) {
            return &val;
        }
    }
    return nullptr;
}

inline bool is_kind(const json::JsonValue* v, json::JsonValue::Kind kind) { return v != nullptr && v->kind == kind; }
inline bool is_u64(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::U64); }
inline bool is_bool(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::Bool); }
inline bool is_str(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::String); }
inline bool is_array(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::Array); }
inline bool is_object(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::Object); }
inline bool is_null(const json::JsonValue* v) { return is_kind(v, json::JsonValue::Kind::Null); }

/// First element of the array `arr` whose `field` is the string `value`.
inline const json::JsonValue* find_by_str(const json::JsonValue* arr, std::string_view field, std::string_view value) {
    if (!is_array(arr)) {
        return nullptr;
    }
    for (const auto& item : arr->array) {
        const auto* f = jget(item, field);
        if (is_str(f) && f->s == value) {
            return &item;
        }
    }
    return nullptr;
}

/// `assert_runtime_json_shape`.
inline void assert_runtime_json_shape(const json::JsonValue& doc, std::string_view expected_side_name) {
    for (const char* k : {"sides", "route_modes", "route_overrides", "typed_route_overrides", "route_weights",
                          "route_priorities"}) {
        EXPECT_TRUE(is_array(jget(doc, k))) << k;
    }
    for (const char* k : {"queues", "reliable", "discovery"}) {
        EXPECT_TRUE(is_object(jget(doc, k))) << k;
    }
    EXPECT_TRUE(is_u64(jget(doc, "total_handler_failures")));
    EXPECT_TRUE(is_u64(jget(doc, "total_handler_retries")));

    const auto* side = find_by_str(jget(doc, "sides"), "side_name", expected_side_name);
    ASSERT_NE(side, nullptr);
    for (const char* k :
         {"side_id", "tx_packets", "tx_bytes", "rx_packets", "rx_bytes", "relayed_tx_packets", "relayed_rx_packets",
          "tx_retries", "max_frame_bytes", "compact_header_target_bytes", "max_side_transport_templates",
          "side_transport_full_frames", "side_transport_compact_frames", "side_transport_compact_delta_frames",
          "side_transport_compact_omitted_timestamp_frames", "side_transport_chunk_frames",
          "side_transport_chunk_reclaims", "side_transport_raw_bytes", "side_transport_wire_bytes",
          "side_transport_bytes_saved", "side_transport_compact_target_misses", "side_transport_template_evictions",
          "side_transport_tx_template_count", "side_transport_rx_template_count"}) {
        EXPECT_TRUE(is_u64(jget(*side, k))) << k;
    }
    for (const char* k : {"reliable_enabled", "link_local_enabled", "ingress_enabled", "egress_enabled",
                          "header_template_enabled"}) {
        EXPECT_TRUE(is_bool(jget(*side, k))) << k;
    }
    EXPECT_TRUE(is_array(jget(*side, "data_types")));
    EXPECT_TRUE(is_str(jget(*side, "side_transport_profile")));
    for (const char* k :
         {"side_transport_min_compact_overhead_bytes", "side_transport_max_compact_overhead_bytes"}) {
        const auto* v = jget(*side, k);
        EXPECT_TRUE(is_u64(v) || is_null(v)) << k;
    }

    const auto* adaptive = jget(*side, "adaptive");
    ASSERT_NE(adaptive, nullptr);
    EXPECT_TRUE(is_bool(jget(*adaptive, "auto_balancing_enabled")));
    for (const char* k : {"estimated_capacity_bps", "peak_capacity_bps", "current_usage_bps", "peak_usage_bps",
                          "available_headroom_bps", "effective_weight", "last_observed_ms", "sample_count",
                          "capacity_source", "latency_us", "latency_samples", "loss_per_1024", "backlog_us",
                          "rx_gap_ms", "last_rx_ms"}) {
        EXPECT_TRUE(is_u64(jget(*adaptive, k))) << k;
    }
    EXPECT_TRUE(is_str(jget(*adaptive, "health")));

    const auto* queues = jget(doc, "queues");
    ASSERT_NE(queues, nullptr);
    for (const char* k : {"rx_len", "tx_len", "shared_queue_bytes_used"}) {
        EXPECT_TRUE(is_u64(jget(*queues, k))) << k;
    }
    const auto* reliable = jget(doc, "reliable");
    ASSERT_NE(reliable, nullptr);
    EXPECT_TRUE(is_u64(jget(*reliable, "reliable_return_route_count")));
    EXPECT_TRUE(is_u64(jget(*reliable, "end_to_end_pending_count")));
    const auto* disc = jget(doc, "discovery");
    ASSERT_NE(disc, nullptr);
    EXPECT_TRUE(is_u64(jget(*disc, "route_count")));
    EXPECT_TRUE(is_u64(jget(*disc, "announcer_count")));
    EXPECT_NE(jget(*disc, "current_announce_interval_ms"), nullptr);
    EXPECT_NE(jget(*disc, "next_announce_ms"), nullptr);
}

/// `assert_topology_json_shape`.
inline void assert_topology_json_shape(const json::JsonValue& doc, std::string_view local_sender) {
    for (const char* k : {"advertised_endpoints", "advertised_endpoint_ids", "advertised_timesync_sources", "routers",
                          "links", "routes"}) {
        EXPECT_TRUE(is_array(jget(doc, k))) << k;
    }
    const auto* local = find_by_str(jget(doc, "routers"), "sender_id", local_sender);
    ASSERT_NE(local, nullptr);
    for (const char* k : {"connections", "reachable_endpoints", "reachable_endpoint_ids", "reachable_timesync_sources"}) {
        EXPECT_TRUE(is_array(jget(*local, k))) << k;
    }

    const auto* routes = jget(doc, "routes");
    ASSERT_TRUE(is_array(routes) && !routes->array.empty());
    const auto& route = routes->array.front();
    EXPECT_TRUE(is_u64(jget(route, "side_id")));
    EXPECT_TRUE(is_str(jget(route, "side_name")));
    for (const char* k : {"reachable_endpoints", "reachable_endpoint_ids", "announcers"}) {
        EXPECT_TRUE(is_array(jget(route, k))) << k;
    }
    const auto* announcers = jget(route, "announcers");
    ASSERT_TRUE(is_array(announcers) && !announcers->array.empty());
    const auto& announcer = announcers->array.front();
    const auto* names = jget(announcer, "reachable_endpoints");
    ASSERT_TRUE(is_array(names));
    for (const auto& n : names->array) {
        EXPECT_EQ(n.kind, json::JsonValue::Kind::String);
    }
    const auto* ids = jget(announcer, "reachable_endpoint_ids");
    ASSERT_TRUE(is_array(ids));
    for (const auto& n : ids->array) {
        EXPECT_EQ(n.kind, json::JsonValue::Kind::U64);
    }
}

}  // namespace sedsnet::capi_test
