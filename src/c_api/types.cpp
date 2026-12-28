// Port of src/c_api/types.rs: status helpers and C <-> Rust conversions.
#include "../c_api.hpp"

namespace sedsnet::c_api {

Result<void> side_callback_result(int32_t code, const char* error) {
    if (code == status_from_result_code(SedsResultCode::SedsOk)) return Ok();
    if (code == status_from_err(TelemetryError::Io("side tx busy"))) return Err(TelemetryError::Io("side tx busy"));
    return Err(TelemetryError::Io(error));
}

#if SEDSNET_FEATURE_TIMESYNC
void write_network_time(SedsNetworkTime* out, const timesync::NetworkTimeReading& reading) {
    out->has_unix_time_ms = reading.unix_time_ms.has_value();
    out->unix_time_ms = reading.unix_time_ms.value_or(0);
    out->has_year = reading.time.year.has_value();
    out->year = reading.time.year.value_or(0);
    out->has_month = reading.time.month.has_value();
    out->month = reading.time.month.value_or(0);
    out->has_day = reading.time.day.has_value();
    out->day = reading.time.day.value_or(0);
    out->has_hour = reading.time.hour.has_value();
    out->hour = reading.time.hour.value_or(0);
    out->has_minute = reading.time.minute.has_value();
    out->minute = reading.time.minute.value_or(0);
    out->has_second = reading.time.second.has_value();
    out->second = reading.time.second.value_or(0);
    out->has_nanosecond = reading.time.nanosecond.has_value();
    out->nanosecond = reading.time.nanosecond.value_or(0);
}
#endif

Result<DataType> dtype_from_u32(uint32_t x) {
    auto ty = DataType::try_from_u32(x);
    if (!ty) return Err(TelemetryError::InvalidType());
    return *ty;
}

Result<RouteSelectionMode> route_selection_mode_from_i32(int32_t x) {
    switch (x) {
        case 0: return RouteSelectionMode::Fanout;
        case 1: return RouteSelectionMode::Weighted;
        case 2: return RouteSelectionMode::Failover;
        default: return Err(TelemetryError::BadArg());
    }
}

Result<router::SideTransportProfile> side_transport_profile_from_code(uint32_t code) {
    switch (code) {
        case SEDS_SIDE_TRANSPORT_PROFILE_CANONICAL_CODE: return router::SideTransportProfile::Canonical;
        case SEDS_SIDE_TRANSPORT_PROFILE_TEMPLATE_CODE: return router::SideTransportProfile::Template;
        case SEDS_SIDE_TRANSPORT_PROFILE_IPV6_LIKE_CODE: return router::SideTransportProfile::Ipv6Like;
        case SEDS_SIDE_TRANSPORT_PROFILE_IPV4_LIKE_CODE: return router::SideTransportProfile::Ipv4Like;
        default: return Err(TelemetryError::BadArg());
    }
}

SedsRuntimeTuningConfig tuning_to_ffi(const config::RuntimeTuningConfig& cfg) {
    SedsRuntimeTuningConfig out{};
    out.payload_compress_threshold = cfg.payload_compress_threshold;
    out.static_string_length = cfg.static_string_length;
    out.static_hex_length = cfg.static_hex_length;
    out.string_precision = cfg.string_precision;
    out.max_handler_retries = cfg.max_handler_retries;
    out.reliable_retransmit_ms = cfg.reliable_retransmit_ms;
    out.reliable_max_retries = cfg.reliable_max_retries;
    out.reliable_max_pending = cfg.reliable_max_pending;
    out.reliable_max_return_routes = cfg.reliable_max_return_routes;
    out.reliable_max_end_to_end_pending = cfg.reliable_max_end_to_end_pending;
    out.reliable_max_end_to_end_ack_cache = cfg.reliable_max_end_to_end_ack_cache;
    out.batch_max_delay_ms = cfg.batch_max_delay_ms;
    out.batch_bypass_priority = cfg.batch_bypass_priority;
    out.batch_max_bytes = cfg.batch_max_bytes;
    out.batch_zstd_min_items = cfg.batch_zstd_min_items;
    return out;
}

config::RuntimeTuningConfig tuning_from_ffi(const SedsRuntimeTuningConfig& cfg) {
    config::RuntimeTuningConfig out;
    out.payload_compress_threshold = cfg.payload_compress_threshold;
    out.static_string_length = cfg.static_string_length;
    out.static_hex_length = cfg.static_hex_length;
    out.string_precision = cfg.string_precision;
    out.max_handler_retries = cfg.max_handler_retries;
    out.reliable_retransmit_ms = cfg.reliable_retransmit_ms;
    out.reliable_max_retries = cfg.reliable_max_retries;
    out.reliable_max_pending = cfg.reliable_max_pending;
    out.reliable_max_return_routes = cfg.reliable_max_return_routes;
    out.reliable_max_end_to_end_pending = cfg.reliable_max_end_to_end_pending;
    out.reliable_max_end_to_end_ack_cache = cfg.reliable_max_end_to_end_ack_cache;
    out.batch_max_delay_ms = cfg.batch_max_delay_ms;
    out.batch_bypass_priority = cfg.batch_bypass_priority;
    out.batch_max_bytes = cfg.batch_max_bytes;
    out.batch_zstd_min_items = cfg.batch_zstd_min_items;
    return out;
}

Result<config::RuntimeMemoryConfig> runtime_memory_from_ffi(const SedsRuntimeMemoryConfig* ptr) {
    if (ptr == nullptr) return config::RuntimeMemoryConfig{};
    const SedsRuntimeMemoryConfig cfg = *ptr;
    return config::RuntimeMemoryConfig::make(cfg.max_queue_budget, cfg.max_recent_rx_ids, cfg.starting_queue_size,
                                             cfg.queue_grow_step);
}

}  // namespace sedsnet::c_api
