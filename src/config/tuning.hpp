// Port of src/config/tuning.rs: build-time constants, runtime tuning and
// memory budget configuration.
//
// Upstream reads each constant from a build-time environment variable
// (`option_env!("KEY")`). The C++ port reads the macro `SEDSNET_CFG_<KEY>`
// instead (CMake sets the ones it exposes), with the same defaults.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "error.hpp"

namespace sedsnet::config {

namespace tuning_detail {
inline constexpr bool kStd =
#if SEDSNET_FEATURE_STD
    true;
#else
    false;
#endif
}  // namespace tuning_detail

/// `DEVICE_IDENTIFIER`.
#ifdef SEDSNET_CFG_DEVICE_IDENTIFIER
inline constexpr std::string_view DEVICE_IDENTIFIER = SEDSNET_CFG_DEVICE_IDENTIFIER;
#else
inline constexpr std::string_view DEVICE_IDENTIFIER = "TEST_PLATFORM";
#endif

/// `runtime_device_identifier`.
std::string runtime_device_identifier();
/// `set_runtime_device_identifier` (`BadArg` when empty, and always on embedded).
Result<void> set_runtime_device_identifier(std::string_view value);

/// `MAX_RECENT_RX_IDS`: 128 on host, 32 on embedded.
#ifdef SEDSNET_CFG_MAX_RECENT_RX_IDS
inline constexpr size_t MAX_RECENT_RX_IDS = SEDSNET_CFG_MAX_RECENT_RX_IDS;
#else
inline constexpr size_t MAX_RECENT_RX_IDS = tuning_detail::kStd ? 128 : 32;
#endif

/// `E2E_RX_WINDOW_MIN_MS`.
#ifdef SEDSNET_CFG_E2E_RX_WINDOW_MIN_MS
inline constexpr uint64_t E2E_RX_WINDOW_MIN_MS = SEDSNET_CFG_E2E_RX_WINDOW_MIN_MS;
#else
inline constexpr uint64_t E2E_RX_WINDOW_MIN_MS = 6000;
#endif

/// `ORDERED_RX_STREAMS`.
#ifdef SEDSNET_CFG_ORDERED_RX_STREAMS
inline constexpr size_t ORDERED_RX_STREAMS = SEDSNET_CFG_ORDERED_RX_STREAMS;
#else
inline constexpr size_t ORDERED_RX_STREAMS = 16;
#endif
/// `ORDERED_RX_HISTORY`.
inline constexpr size_t ORDERED_RX_HISTORY = 4;

/// `RX_REPLAY_PEERS`: 64 on host, 12 on embedded.
#ifdef SEDSNET_CFG_RX_REPLAY_PEERS
inline constexpr size_t RX_REPLAY_PEERS = SEDSNET_CFG_RX_REPLAY_PEERS;
#else
inline constexpr size_t RX_REPLAY_PEERS = tuning_detail::kStd ? 64 : 12;
#endif

/// `RX_REPLAY_WINDOW`: 4096 on host, 512 on embedded.
#ifdef SEDSNET_CFG_RX_REPLAY_WINDOW
inline constexpr size_t RX_REPLAY_WINDOW = SEDSNET_CFG_RX_REPLAY_WINDOW;
#else
inline constexpr size_t RX_REPLAY_WINDOW = tuning_detail::kStd ? 4096 : 512;
#endif

/// `RX_REPLAY_IDLE_MS`.
#ifdef SEDSNET_CFG_RX_REPLAY_IDLE_MS
inline constexpr uint64_t RX_REPLAY_IDLE_MS = SEDSNET_CFG_RX_REPLAY_IDLE_MS;
#else
inline constexpr uint64_t RX_REPLAY_IDLE_MS = 30000;
#endif

/// `E2E_RX_SEEN_SLOTS`: 32 on host, 8 on embedded.
#ifdef SEDSNET_CFG_E2E_RX_SEEN_SLOTS
inline constexpr size_t E2E_RX_SEEN_SLOTS = SEDSNET_CFG_E2E_RX_SEEN_SLOTS;
#else
inline constexpr size_t E2E_RX_SEEN_SLOTS = tuning_detail::kStd ? 32 : 8;
#endif

/// `STARTING_QUEUE_SIZE`.
#ifdef SEDSNET_CFG_STARTING_QUEUE_SIZE
inline constexpr size_t STARTING_QUEUE_SIZE = SEDSNET_CFG_STARTING_QUEUE_SIZE;
#else
inline constexpr size_t STARTING_QUEUE_SIZE = 128;
#endif

/// `MAX_QUEUE_BUDGET` (legacy alias `MAX_QUEUE_SIZE`).
#if defined(SEDSNET_CFG_MAX_QUEUE_BUDGET)
inline constexpr size_t MAX_QUEUE_BUDGET = SEDSNET_CFG_MAX_QUEUE_BUDGET;
#elif defined(SEDSNET_CFG_MAX_QUEUE_SIZE)
inline constexpr size_t MAX_QUEUE_BUDGET = SEDSNET_CFG_MAX_QUEUE_SIZE;
#else
inline constexpr size_t MAX_QUEUE_BUDGET = 1024 * 100;
#endif

#if SEDSNET_FEATURE_STD
/// `SCHEMA_JSON_CHUNK_BYTES` (std only; 0 becomes 1).
#ifdef SEDSNET_CFG_SCHEMA_JSON_CHUNK_BYTES
inline constexpr size_t SCHEMA_JSON_CHUNK_BYTES =
    (SEDSNET_CFG_SCHEMA_JSON_CHUNK_BYTES) == 0 ? 1 : (SEDSNET_CFG_SCHEMA_JSON_CHUNK_BYTES);
#else
inline constexpr size_t SCHEMA_JSON_CHUNK_BYTES = 512;
#endif
/// `SCHEMA_JSON_INPUT_MULTIPLIER`.
inline constexpr size_t SCHEMA_JSON_INPUT_MULTIPLIER = 8;
#endif

namespace tuning_detail {
constexpr size_t saturating_mul(size_t a, size_t b) {
    if (a != 0 && b > SIZE_MAX / a) return SIZE_MAX;
    return a * b;
}
constexpr size_t saturating_add(size_t a, size_t b) { return (b > SIZE_MAX - a) ? SIZE_MAX : a + b; }
}  // namespace tuning_detail

/// `RECENT_RX_QUEUE_BYTES`.
inline constexpr size_t RECENT_RX_QUEUE_BYTES =
    tuning_detail::saturating_mul(MAX_RECENT_RX_IDS, sizeof(uint64_t)) < MAX_QUEUE_BUDGET
        ? tuning_detail::saturating_mul(MAX_RECENT_RX_IDS, sizeof(uint64_t))
        : MAX_QUEUE_BUDGET;

/// `QUEUE_GROW_STEP`.
#ifdef SEDSNET_CFG_QUEUE_GROW_STEP
inline constexpr double QUEUE_GROW_STEP = SEDSNET_CFG_QUEUE_GROW_STEP;
#else
inline constexpr double QUEUE_GROW_STEP = 3.2;
#endif

/// `PAYLOAD_COMPRESS_THRESHOLD`.
#ifdef SEDSNET_CFG_PAYLOAD_COMPRESS_THRESHOLD
inline constexpr size_t PAYLOAD_COMPRESS_THRESHOLD = SEDSNET_CFG_PAYLOAD_COMPRESS_THRESHOLD;
#else
inline constexpr size_t PAYLOAD_COMPRESS_THRESHOLD = 128;
#endif

/// `STATIC_STRING_LENGTH`.
#ifdef SEDSNET_CFG_STATIC_STRING_LENGTH
inline constexpr size_t STATIC_STRING_LENGTH = SEDSNET_CFG_STATIC_STRING_LENGTH;
#else
inline constexpr size_t STATIC_STRING_LENGTH = 1024;
#endif

/// `STATIC_HEX_LENGTH`.
#ifdef SEDSNET_CFG_STATIC_HEX_LENGTH
inline constexpr size_t STATIC_HEX_LENGTH = SEDSNET_CFG_STATIC_HEX_LENGTH;
#else
inline constexpr size_t STATIC_HEX_LENGTH = 1024;
#endif

/// `STRING_PRECISION`.
#ifdef SEDSNET_CFG_STRING_PRECISION
inline constexpr size_t STRING_PRECISION = SEDSNET_CFG_STRING_PRECISION;
#else
inline constexpr size_t STRING_PRECISION = 8;
#endif

/// `STACK_PAYLOAD_SIZE` (`define_stack_payload!(env = "MAX_STACK_PAYLOAD",
/// default = 64)`: a missing, zero or invalid value gives the default).
#ifdef SEDSNET_CFG_MAX_STACK_PAYLOAD
inline constexpr size_t STACK_PAYLOAD_SIZE = (SEDSNET_CFG_MAX_STACK_PAYLOAD) > 0 ? (SEDSNET_CFG_MAX_STACK_PAYLOAD) : 64;
#else
inline constexpr size_t STACK_PAYLOAD_SIZE = 64;
#endif

/// `MAX_HANDLER_RETRIES`.
#ifdef SEDSNET_CFG_MAX_HANDLER_RETRIES
inline constexpr size_t MAX_HANDLER_RETRIES = SEDSNET_CFG_MAX_HANDLER_RETRIES;
#else
inline constexpr size_t MAX_HANDLER_RETRIES = 3;
#endif

/// `RELIABLE_RETRANSMIT_MS`.
#ifdef SEDSNET_CFG_RELIABLE_RETRANSMIT_MS
inline constexpr uint64_t RELIABLE_RETRANSMIT_MS = SEDSNET_CFG_RELIABLE_RETRANSMIT_MS;
#else
inline constexpr uint64_t RELIABLE_RETRANSMIT_MS = 200;
#endif

/// `RELIABLE_MAX_RETRIES`.
#ifdef SEDSNET_CFG_RELIABLE_MAX_RETRIES
inline constexpr uint32_t RELIABLE_MAX_RETRIES = SEDSNET_CFG_RELIABLE_MAX_RETRIES;
#else
inline constexpr uint32_t RELIABLE_MAX_RETRIES = 8;
#endif

/// `RELIABLE_MAX_PENDING`.
#ifdef SEDSNET_CFG_RELIABLE_MAX_PENDING
inline constexpr size_t RELIABLE_MAX_PENDING = SEDSNET_CFG_RELIABLE_MAX_PENDING;
#else
inline constexpr size_t RELIABLE_MAX_PENDING = 32;
#endif

/// `RELIABLE_MAX_RETURN_ROUTES` (defaults to `RELIABLE_MAX_PENDING`).
#ifdef SEDSNET_CFG_RELIABLE_MAX_RETURN_ROUTES
inline constexpr size_t RELIABLE_MAX_RETURN_ROUTES = SEDSNET_CFG_RELIABLE_MAX_RETURN_ROUTES;
#else
inline constexpr size_t RELIABLE_MAX_RETURN_ROUTES = RELIABLE_MAX_PENDING;
#endif

/// `RELIABLE_MAX_END_TO_END_PENDING` (defaults to `RELIABLE_MAX_PENDING`).
#ifdef SEDSNET_CFG_RELIABLE_MAX_END_TO_END_PENDING
inline constexpr size_t RELIABLE_MAX_END_TO_END_PENDING = SEDSNET_CFG_RELIABLE_MAX_END_TO_END_PENDING;
#else
inline constexpr size_t RELIABLE_MAX_END_TO_END_PENDING = RELIABLE_MAX_PENDING;
#endif

/// `RELIABLE_MAX_END_TO_END_ACK_CACHE` (defaults to `MAX_RECENT_RX_IDS`).
#ifdef SEDSNET_CFG_RELIABLE_MAX_END_TO_END_ACK_CACHE
inline constexpr size_t RELIABLE_MAX_END_TO_END_ACK_CACHE = SEDSNET_CFG_RELIABLE_MAX_END_TO_END_ACK_CACHE;
#else
inline constexpr size_t RELIABLE_MAX_END_TO_END_ACK_CACHE = MAX_RECENT_RX_IDS;
#endif

/// `BATCH_MAX_DELAY_MS` (0 = batching off).
#ifdef SEDSNET_CFG_BATCH_MAX_DELAY_MS
inline constexpr uint32_t BATCH_MAX_DELAY_MS = SEDSNET_CFG_BATCH_MAX_DELAY_MS;
#else
inline constexpr uint32_t BATCH_MAX_DELAY_MS = 0;
#endif

/// `BATCH_MAX_BYTES`.
#ifdef SEDSNET_CFG_BATCH_MAX_BYTES
inline constexpr size_t BATCH_MAX_BYTES = SEDSNET_CFG_BATCH_MAX_BYTES;
#else
inline constexpr size_t BATCH_MAX_BYTES = 160;
#endif

/// `BATCH_BYPASS_PRIORITY`.
#ifdef SEDSNET_CFG_BATCH_BYPASS_PRIORITY
inline constexpr uint32_t BATCH_BYPASS_PRIORITY = SEDSNET_CFG_BATCH_BYPASS_PRIORITY;
#else
inline constexpr uint32_t BATCH_BYPASS_PRIORITY = 128;
#endif

/// `BATCH_ZSTD_MIN_ITEMS`.
#ifdef SEDSNET_CFG_BATCH_ZSTD_MIN_ITEMS
inline constexpr size_t BATCH_ZSTD_MIN_ITEMS = SEDSNET_CFG_BATCH_ZSTD_MIN_ITEMS;
#else
inline constexpr size_t BATCH_ZSTD_MIN_ITEMS = 32;
#endif

/// `RuntimeTuningConfig`.
struct RuntimeTuningConfig {
    size_t payload_compress_threshold = PAYLOAD_COMPRESS_THRESHOLD;
    size_t static_string_length = STATIC_STRING_LENGTH;
    size_t static_hex_length = STATIC_HEX_LENGTH;
    size_t string_precision = STRING_PRECISION;
    size_t max_handler_retries = MAX_HANDLER_RETRIES;
    uint32_t reliable_retransmit_ms = static_cast<uint32_t>(RELIABLE_RETRANSMIT_MS);
    uint32_t reliable_max_retries = RELIABLE_MAX_RETRIES;
    size_t reliable_max_pending = RELIABLE_MAX_PENDING;
    size_t reliable_max_return_routes = RELIABLE_MAX_RETURN_ROUTES;
    size_t reliable_max_end_to_end_pending = RELIABLE_MAX_END_TO_END_PENDING;
    size_t reliable_max_end_to_end_ack_cache = RELIABLE_MAX_END_TO_END_ACK_CACHE;
    /// 0 = no batching. This and the other `batch_*` fields take effect only
    /// with batch-delta; other builds ignore them and read them back as the
    /// build defaults.
    uint32_t batch_max_delay_ms = BATCH_MAX_DELAY_MS;
    uint32_t batch_bypass_priority = BATCH_BYPASS_PRIORITY;
    size_t batch_max_bytes = BATCH_MAX_BYTES;
    size_t batch_zstd_min_items = BATCH_ZSTD_MIN_ITEMS;

    /// `validate`.
    Result<void> validate() const;

    friend bool operator==(const RuntimeTuningConfig&, const RuntimeTuningConfig&) = default;
};

/// `set_runtime_tuning_config`.
Result<void> set_runtime_tuning_config(const RuntimeTuningConfig& cfg);
/// `runtime_tuning_config`.
RuntimeTuningConfig runtime_tuning_config();

uint32_t runtime_batch_max_delay_ms();
#if SEDSNET_FEATURE_BATCH_DELTA
/// Test-thread batching delay (`set_test_batch_max_delay_ms`, upstream
/// `cfg(test)` only).
void set_test_batch_max_delay_ms(std::optional<uint32_t> ms);
#endif
uint32_t runtime_batch_bypass_priority();
size_t runtime_batch_max_bytes();
size_t runtime_batch_zstd_min_items();
size_t runtime_payload_compress_threshold();
size_t runtime_static_string_length();
size_t runtime_static_hex_length();
size_t runtime_string_precision();
size_t runtime_max_handler_retries();
uint64_t runtime_reliable_retransmit_ms();
uint32_t runtime_reliable_max_retries();
size_t runtime_reliable_max_pending();
size_t runtime_reliable_max_return_routes();
size_t runtime_reliable_max_end_to_end_pending();
size_t runtime_reliable_max_end_to_end_ack_cache();

/// `RuntimeMemoryConfig`.
struct RuntimeMemoryConfig {
    size_t max_queue_budget = MAX_QUEUE_BUDGET;
    size_t max_recent_rx_ids = MAX_RECENT_RX_IDS;
    size_t starting_queue_size = STARTING_QUEUE_SIZE;
    double queue_grow_step = QUEUE_GROW_STEP;

    /// `default_const`.
    static constexpr RuntimeMemoryConfig default_const() { return RuntimeMemoryConfig{}; }
    /// `RuntimeMemoryConfig::new` (validated).
    static Result<RuntimeMemoryConfig> make(size_t max_queue_budget, size_t max_recent_rx_ids,
                                            size_t starting_queue_size, double queue_grow_step);
    /// `validate`.
    Result<void> validate() const;
    /// `recent_rx_queue_bytes`.
    size_t recent_rx_queue_bytes() const;

    friend bool operator==(const RuntimeMemoryConfig&, const RuntimeMemoryConfig&) = default;
};

}  // namespace sedsnet::config
