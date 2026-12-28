// Port of src/config/tuning.rs.
#include "config/tuning.hpp"

#include <atomic>
#include <optional>

#if SEDSNET_FEATURE_STD
#include <mutex>
#include <shared_mutex>
#endif

namespace sedsnet::config {

namespace {

#if SEDSNET_FEATURE_STD
struct DeviceIdentifier {
    std::shared_mutex lock;
    std::string value{DEVICE_IDENTIFIER};
};
DeviceIdentifier& device_identifier_slot() {
    static DeviceIdentifier slot;  // `OnceLock<RwLock<String>>`
    return slot;
}
#endif

// The batch settings take RAM only in builds that batch: elsewhere the
// runtime fields are accepted, ignored and read back as the build defaults.
#if SEDSNET_FEATURE_BATCH_DELTA
std::atomic<uint32_t> RUNTIME_BATCH_MAX_DELAY_MS{BATCH_MAX_DELAY_MS};
std::atomic<size_t> RUNTIME_BATCH_MAX_BYTES{BATCH_MAX_BYTES};
std::atomic<uint32_t> RUNTIME_BATCH_BYPASS_PRIORITY{BATCH_BYPASS_PRIORITY};
std::atomic<size_t> RUNTIME_BATCH_ZSTD_MIN_ITEMS{BATCH_ZSTD_MIN_ITEMS};
#endif
std::atomic<size_t> RUNTIME_PAYLOAD_COMPRESS_THRESHOLD{PAYLOAD_COMPRESS_THRESHOLD};
std::atomic<size_t> RUNTIME_STATIC_STRING_LENGTH{STATIC_STRING_LENGTH};
std::atomic<size_t> RUNTIME_STATIC_HEX_LENGTH{STATIC_HEX_LENGTH};
std::atomic<size_t> RUNTIME_STRING_PRECISION{STRING_PRECISION};
std::atomic<size_t> RUNTIME_MAX_HANDLER_RETRIES{MAX_HANDLER_RETRIES};
std::atomic<uint32_t> RUNTIME_RELIABLE_RETRANSMIT_MS{static_cast<uint32_t>(RELIABLE_RETRANSMIT_MS)};
std::atomic<uint32_t> RUNTIME_RELIABLE_MAX_RETRIES{RELIABLE_MAX_RETRIES};
std::atomic<size_t> RUNTIME_RELIABLE_MAX_PENDING{RELIABLE_MAX_PENDING};
std::atomic<size_t> RUNTIME_RELIABLE_MAX_RETURN_ROUTES{RELIABLE_MAX_RETURN_ROUTES};
std::atomic<size_t> RUNTIME_RELIABLE_MAX_END_TO_END_PENDING{RELIABLE_MAX_END_TO_END_PENDING};
std::atomic<size_t> RUNTIME_RELIABLE_MAX_END_TO_END_ACK_CACHE{RELIABLE_MAX_END_TO_END_ACK_CACHE};

#if SEDSNET_FEATURE_BATCH_DELTA && SEDSNET_FEATURE_STD
thread_local std::optional<uint32_t> TEST_BATCH_MAX_DELAY_MS;
#endif

constexpr auto R = std::memory_order_relaxed;

}  // namespace

std::string runtime_device_identifier() {
#if SEDSNET_FEATURE_STD
    auto& slot = device_identifier_slot();
    std::shared_lock<std::shared_mutex> guard(slot.lock);
    return slot.value;
#else
    return std::string(DEVICE_IDENTIFIER);
#endif
}

Result<void> set_runtime_device_identifier(std::string_view value) {
    if (value.empty()) return Err(TelemetryError::BadArg());
#if SEDSNET_FEATURE_STD
    auto& slot = device_identifier_slot();
    std::unique_lock<std::shared_mutex> guard(slot.lock);
    slot.value = std::string(value);
    return Ok();
#else
    return Err(TelemetryError::BadArg());
#endif
}

Result<void> RuntimeTuningConfig::validate() const {
    if (static_string_length == 0 || static_hex_length == 0 || max_handler_retries == 0 ||
        reliable_retransmit_ms == 0 || reliable_max_retries == 0 || reliable_max_pending == 0 ||
        reliable_max_return_routes == 0 || reliable_max_end_to_end_pending == 0 ||
        reliable_max_end_to_end_ack_cache == 0) {
        return Err(TelemetryError::BadArg());
    }
    return Ok();
}

Result<void> set_runtime_tuning_config(const RuntimeTuningConfig& cfg) {
    SEDS_TRY(cfg.validate());
    RUNTIME_PAYLOAD_COMPRESS_THRESHOLD.store(cfg.payload_compress_threshold, R);
    RUNTIME_STATIC_STRING_LENGTH.store(cfg.static_string_length, R);
    RUNTIME_STATIC_HEX_LENGTH.store(cfg.static_hex_length, R);
    RUNTIME_STRING_PRECISION.store(cfg.string_precision, R);
    RUNTIME_MAX_HANDLER_RETRIES.store(cfg.max_handler_retries, R);
    RUNTIME_RELIABLE_RETRANSMIT_MS.store(cfg.reliable_retransmit_ms, R);
    RUNTIME_RELIABLE_MAX_RETRIES.store(cfg.reliable_max_retries, R);
    RUNTIME_RELIABLE_MAX_PENDING.store(cfg.reliable_max_pending, R);
    RUNTIME_RELIABLE_MAX_RETURN_ROUTES.store(cfg.reliable_max_return_routes, R);
    RUNTIME_RELIABLE_MAX_END_TO_END_PENDING.store(cfg.reliable_max_end_to_end_pending, R);
    RUNTIME_RELIABLE_MAX_END_TO_END_ACK_CACHE.store(cfg.reliable_max_end_to_end_ack_cache, R);
#if SEDSNET_FEATURE_BATCH_DELTA
    RUNTIME_BATCH_MAX_DELAY_MS.store(cfg.batch_max_delay_ms, R);
    RUNTIME_BATCH_BYPASS_PRIORITY.store(cfg.batch_bypass_priority, R);
    RUNTIME_BATCH_MAX_BYTES.store(cfg.batch_max_bytes, R);
    RUNTIME_BATCH_ZSTD_MIN_ITEMS.store(cfg.batch_zstd_min_items, R);
#endif
    return Ok();
}

RuntimeTuningConfig runtime_tuning_config() {
    RuntimeTuningConfig cfg;
    cfg.payload_compress_threshold = runtime_payload_compress_threshold();
    cfg.static_string_length = runtime_static_string_length();
    cfg.static_hex_length = runtime_static_hex_length();
    cfg.string_precision = runtime_string_precision();
    cfg.max_handler_retries = runtime_max_handler_retries();
    cfg.reliable_retransmit_ms = static_cast<uint32_t>(runtime_reliable_retransmit_ms());
    cfg.reliable_max_retries = runtime_reliable_max_retries();
    cfg.reliable_max_pending = runtime_reliable_max_pending();
    cfg.reliable_max_return_routes = runtime_reliable_max_return_routes();
    cfg.reliable_max_end_to_end_pending = runtime_reliable_max_end_to_end_pending();
    cfg.reliable_max_end_to_end_ack_cache = runtime_reliable_max_end_to_end_ack_cache();
    cfg.batch_max_delay_ms = runtime_batch_max_delay_ms();
    cfg.batch_bypass_priority = runtime_batch_bypass_priority();
    cfg.batch_max_bytes = runtime_batch_max_bytes();
    cfg.batch_zstd_min_items = runtime_batch_zstd_min_items();
    return cfg;
}

uint32_t runtime_batch_max_delay_ms() {
#if SEDSNET_FEATURE_BATCH_DELTA && SEDSNET_FEATURE_STD
    if (TEST_BATCH_MAX_DELAY_MS.has_value()) return *TEST_BATCH_MAX_DELAY_MS;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    return RUNTIME_BATCH_MAX_DELAY_MS.load(R);
#else
    return BATCH_MAX_DELAY_MS;
#endif
}

#if SEDSNET_FEATURE_BATCH_DELTA
void set_test_batch_max_delay_ms(std::optional<uint32_t> ms) {
#if SEDSNET_FEATURE_STD
    TEST_BATCH_MAX_DELAY_MS = ms;
#else
    (void)ms;
#endif
}
#endif

#if SEDSNET_FEATURE_BATCH_DELTA
uint32_t runtime_batch_bypass_priority() { return RUNTIME_BATCH_BYPASS_PRIORITY.load(R); }
size_t runtime_batch_max_bytes() { return RUNTIME_BATCH_MAX_BYTES.load(R); }
size_t runtime_batch_zstd_min_items() { return RUNTIME_BATCH_ZSTD_MIN_ITEMS.load(R); }
#else
uint32_t runtime_batch_bypass_priority() { return BATCH_BYPASS_PRIORITY; }
size_t runtime_batch_max_bytes() { return BATCH_MAX_BYTES; }
size_t runtime_batch_zstd_min_items() { return BATCH_ZSTD_MIN_ITEMS; }
#endif
size_t runtime_payload_compress_threshold() { return RUNTIME_PAYLOAD_COMPRESS_THRESHOLD.load(R); }
size_t runtime_static_string_length() { return RUNTIME_STATIC_STRING_LENGTH.load(R); }
size_t runtime_static_hex_length() { return RUNTIME_STATIC_HEX_LENGTH.load(R); }
size_t runtime_string_precision() { return RUNTIME_STRING_PRECISION.load(R); }
size_t runtime_max_handler_retries() { return RUNTIME_MAX_HANDLER_RETRIES.load(R); }
uint64_t runtime_reliable_retransmit_ms() { return static_cast<uint64_t>(RUNTIME_RELIABLE_RETRANSMIT_MS.load(R)); }
uint32_t runtime_reliable_max_retries() { return RUNTIME_RELIABLE_MAX_RETRIES.load(R); }
size_t runtime_reliable_max_pending() { return RUNTIME_RELIABLE_MAX_PENDING.load(R); }
size_t runtime_reliable_max_return_routes() { return RUNTIME_RELIABLE_MAX_RETURN_ROUTES.load(R); }
size_t runtime_reliable_max_end_to_end_pending() { return RUNTIME_RELIABLE_MAX_END_TO_END_PENDING.load(R); }
size_t runtime_reliable_max_end_to_end_ack_cache() { return RUNTIME_RELIABLE_MAX_END_TO_END_ACK_CACHE.load(R); }

Result<RuntimeMemoryConfig> RuntimeMemoryConfig::make(size_t max_queue_budget, size_t max_recent_rx_ids,
                                                      size_t starting_queue_size, double queue_grow_step) {
    RuntimeMemoryConfig cfg;
    cfg.max_queue_budget = max_queue_budget;
    cfg.max_recent_rx_ids = max_recent_rx_ids;
    cfg.starting_queue_size = starting_queue_size;
    cfg.queue_grow_step = queue_grow_step;
    SEDS_TRY(cfg.validate());
    return cfg;
}

Result<void> RuntimeMemoryConfig::validate() const {
    if (max_queue_budget == 0) return Err(TelemetryError::BadArg());
    if (max_recent_rx_ids == 0) return Err(TelemetryError::BadArg());
    if (starting_queue_size == 0 || starting_queue_size > max_queue_budget) return Err(TelemetryError::BadArg());
    if (!std::isfinite(queue_grow_step) || queue_grow_step < 1.0) return Err(TelemetryError::BadArg());
    return Ok();
}

size_t RuntimeMemoryConfig::recent_rx_queue_bytes() const {
    size_t bytes = tuning_detail::saturating_mul(max_recent_rx_ids, sizeof(uint64_t));
    if (bytes > max_queue_budget) bytes = max_queue_budget;
    return bytes < 1 ? 1 : bytes;
}

}  // namespace sedsnet::config
