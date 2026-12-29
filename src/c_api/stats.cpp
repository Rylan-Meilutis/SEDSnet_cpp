// Port of src/c_api/stats.rs: topology, client, runtime, reliable and memory
// statistics exports.
#include "../c_api.hpp"
#include "platform.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

constexpr size_t I32_MAX = static_cast<size_t>(std::numeric_limits<int32_t>::max());

/// The optional counted sender argument of the client-stats exports.
router::Expected<std::string_view, int32_t> sender_arg(const char* sender, size_t sender_len) {
    using E = router::Expected<std::string_view, int32_t>;
    if (sender_len == 0) return E::ok(std::string_view());
    auto s = utf8_arg(sender, sender_len);
    if (!s) return E::err(status_from_err(TelemetryError::BadArg()));
    return E::ok(*s);
}

/// Per-board path estimates as a JSON array (hosted builds; `[]` without std).
template <class Node>
std::string destination_paths_json(const Node& node) {
#if SEDSNET_FEATURE_STD
    const auto rows = node.export_destination_paths();
    return destination_paths_to_json(rows);
#else
    (void)node;
    return "[]";
#endif
}

template <class Node>
int32_t client_stats_len(const Node& node, std::string_view sender_id) {
    auto stats = node.client_stats(sender_id);
    if (stats) return static_cast<int32_t>(client_stats_snapshot_to_json(*stats).size() + 1);
    return static_cast<int32_t>(std::string_view("null").size() + 1);
}

template <class Node>
int32_t client_stats_write(const Node& node, std::string_view sender_id, char* buf, size_t buf_len) {
    auto stats = node.client_stats(sender_id);
    if (stats) return write_str_to_buf(client_stats_snapshot_to_json(*stats), buf, buf_len);
    return write_str_to_buf("null", buf, buf_len);
}

/// Shared validation of the u32 counter copies.
bool words_args_ok(const void* r, const uint32_t* words, size_t capacity) {
    return !(r == nullptr ||
             (capacity != 0 && (words == nullptr || reinterpret_cast<uintptr_t>(words) % alignof(uint32_t) != 0)));
}

}  // namespace

extern "C" SEDSNET_EXPORT int32_t seds_router_export_topology_len(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(topology_snapshot_to_json(r->inner->export_topology()).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_export_topology(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(topology_snapshot_to_json(r->inner->export_topology()), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_router_export_client_stats_len(SedsRouter* r, const char* sender, size_t sender_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) return status_from_err(TelemetryError::BadArg());
    auto sender_id = sender_arg(sender, sender_len);
    if (sender_id.is_err()) return sender_id.error();
    return client_stats_len(*r->inner, sender_id.value());
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_export_client_stats(SedsRouter* r, const char* sender, size_t sender_len, char* buf,
                                                      size_t buf_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto sender_id = sender_arg(sender, sender_len);
    if (sender_id.is_err()) return as_seds_result(sender_id.error());
    return as_seds_result(client_stats_write(*r->inner, sender_id.value(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_router_export_runtime_stats_len(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(runtime_stats_snapshot_to_json(r->inner->export_runtime_stats()).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_export_runtime_stats(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(
        write_str_to_buf(runtime_stats_snapshot_to_json(r->inner->export_runtime_stats()), buf, buf_len));
}

/// Copy pending reliable metadata without heap scratch or changing delivery.
/// Returns the total pending count (which can exceed capacity), or a negative
/// status. Caller owns a valid, aligned writable array of `capacity` rows.
extern "C" SEDSNET_EXPORT int32_t seds_router_copy_reliable_pending(SedsRouter* r, size_t first, SedsReliablePendingRow* rows,
                                                     size_t capacity) {
    using Row = diagnostics::ReliablePendingRow;
    constexpr size_t ISIZE_MAX = static_cast<size_t>(std::numeric_limits<ptrdiff_t>::max());
    if (r == nullptr || (capacity != 0 && rows == nullptr) || capacity > ISIZE_MAX / sizeof(Row) ||
        (rows != nullptr && reinterpret_cast<uintptr_t>(rows) % alignof(Row) != 0)) {
        return status_from_err(TelemetryError::BadArg());
    }
    // SedsReliablePendingRow is diagnostics::ReliablePendingRow (layout
    // asserted in c_api.cpp), as the Rust signature takes the latter.
    std::span<Row> out;
    if (capacity != 0) out = std::span<Row>(reinterpret_cast<Row*>(rows), capacity);
    const size_t total = r->inner->copy_reliable_pending_stats(first, out);
    return static_cast<int32_t>(std::min(total, I32_MAX));
}

/// Copy versioned fixed memory counters without allocation. Returns the
/// required word count (16), even if capacity is smaller.
extern "C" SEDSNET_EXPORT int32_t seds_router_copy_memory_counters(SedsRouter* r, uint32_t* words, size_t capacity) {
    if (!words_args_ok(r, words, capacity)) return status_from_err(TelemetryError::BadArg());
    if (capacity != 0) {
        const auto counters = r->inner->memory_counters();
        std::memcpy(words, counters.data(), std::min(capacity, counters.size()) * sizeof(uint32_t));
    }
    return 16;
}

/// 1 for queued work, 0 if idle, or a negative status for an invalid router.
extern "C" SEDSNET_EXPORT int32_t seds_router_has_queued_work(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return r->inner->has_queued_work() ? 1 : 0;
}

/// Copy allocation-free queue accounting. Returns required word count (16).
extern "C" SEDSNET_EXPORT int32_t seds_router_copy_queue_counters(SedsRouter* r, uint32_t* words, size_t capacity) {
    if (!words_args_ok(r, words, capacity)) return status_from_err(TelemetryError::BadArg());
    if (capacity != 0) {
        const auto counters = r->inner->queue_counters();
        std::memcpy(words, counters.data(), std::min(capacity, counters.size()) * sizeof(uint32_t));
    }
    return 16;
}

extern "C" SEDSNET_EXPORT int32_t seds_router_export_memory_layout_len(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(r->inner->export_memory_layout_json().size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_export_memory_layout(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(r->inner->export_memory_layout_json(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_router_export_destination_paths_len(SedsRouter* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(destination_paths_json(*r->inner).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_export_destination_paths(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(destination_paths_json(*r->inner), buf, buf_len));
}

#if SEDSNET_C_API_HAS_RELAY
extern "C" SEDSNET_EXPORT int32_t seds_relay_export_topology_len(SedsRelay* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(topology_snapshot_to_json(r->inner->export_topology()).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_export_topology(SedsRelay* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(topology_snapshot_to_json(r->inner->export_topology()), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_export_client_stats_len(SedsRelay* r, const char* sender, size_t sender_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) return status_from_err(TelemetryError::BadArg());
    auto sender_id = sender_arg(sender, sender_len);
    if (sender_id.is_err()) return sender_id.error();
    return client_stats_len(*r->inner, sender_id.value());
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_export_client_stats(SedsRelay* r, const char* sender, size_t sender_len, char* buf,
                                                     size_t buf_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto sender_id = sender_arg(sender, sender_len);
    if (sender_id.is_err()) return as_seds_result(sender_id.error());
    return as_seds_result(client_stats_write(*r->inner, sender_id.value(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_export_runtime_stats_len(SedsRelay* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(runtime_stats_snapshot_to_json(r->inner->export_runtime_stats()).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_export_runtime_stats(SedsRelay* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(
        write_str_to_buf(runtime_stats_snapshot_to_json(r->inner->export_runtime_stats()), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_export_memory_layout_len(SedsRelay* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(r->inner->export_memory_layout_json().size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_export_memory_layout(SedsRelay* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(r->inner->export_memory_layout_json(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT int32_t seds_relay_export_destination_paths_len(SedsRelay* r) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(destination_paths_json(*r->inner).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_export_destination_paths(SedsRelay* r, char* buf, size_t buf_len) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(destination_paths_json(*r->inner), buf, buf_len));
}
#endif
