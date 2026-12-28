#ifndef SEDSPRINTF_C_H
#define SEDSPRINTF_C_H
/* ============================================================================
    Static raw C/C++ ABI header for sedsnet.

    Runtime data types and endpoints are registered at runtime; this header only
    carries built-in IDs and ABI shapes.
   ============================================================================ */
#include <stdint.h>
#include <stddef.h>
#include <string.h> /* for strlen in string macros */
#include <stdbool.h> /* for bool type */

#ifdef __cplusplus
extern "C" {

#endif

/* =================================================================
   Public built-in enums / constants. User schema entries are registered at runtime.
   ================================================================= */
typedef enum SedsDataType {
  /* GPS data (typically 3× f32: latitude, longitude, altitude). */
  SEDS_DT_GPS_DATA = 100,
  /* IMU data (typically 6× f32: accel/gyro vector). */
  SEDS_DT_IMU_DATA = 101,
  /* Battery status (e.g. voltage, current, etc.). */
  SEDS_DT_BATTERY_STATUS = 102,
  /* Compact system status code (single u8). */
  SEDS_DT_SYSTEM_STATUS = 103,
  /* Barometric pressure sensor data. */
  SEDS_DT_BAROMETER_DATA = 104,
  /* Generic string message payload. */
  SEDS_DT_MESSAGE_DATA = 105,
  /* Heartbeat message (no payload). */
  SEDS_DT_HEARTBEAT = 106,
  /* Time source announce (priority, time_ms). */
  SEDS_DT_TIME_SYNC_ANNOUNCE = 4,
  /* Time sync request (seq, t1_ms). */
  SEDS_DT_TIME_SYNC_REQUEST = 5,
  /* Time sync response (seq, t1_ms, t2_ms, t3_ms). */
  SEDS_DT_TIME_SYNC_RESPONSE = 6,
  /* Endpoint discovery advertisement (dynamic list of endpoint IDs). */
  SEDS_DT_DISCOVERY_ANNOUNCE = 7,
  /* Time sync source discovery advertisement (dynamic list of sender IDs). */
  SEDS_DT_DISCOVERY_TIMESYNC_SOURCES = 8,
  /* Full board-topology discovery advertisement (boards, endpoints, and connections). */
  SEDS_DT_DISCOVERY_TOPOLOGY = 9,
  /* Internal reliable-delivery acknowledgement (type, seq). */
  SEDS_DT_RELIABLE_ACK = 1,
  /* Internal reliable-delivery selective acknowledgement (type, seq). */
  SEDS_DT_RELIABLE_PARTIAL_ACK = 3,
  /* Internal reliable-delivery retransmit request (type, seq). */
  SEDS_DT_RELIABLE_PACKET_REQUEST = 2,
  /* Built-in TelemetryError */
  SEDS_DT_TELEMETRY_ERROR = 0,
} SedsDataType;

typedef enum SedsDataEndpoint {
  /* On-board storage (e.g. SD card / flash). */
  SEDS_EP_SD_CARD = 100,
  /* Radio or external link (telemetry uplink/downlink). */
  SEDS_EP_RADIO = 101,
  /* Time sync routing endpoint (always forwarded). */
  SEDS_EP_TIME_SYNC = 200,
  /* Discovery control endpoint for internal route advertisements. */
  SEDS_EP_DISCOVERY = 201,
  /* Built-in TelemetryError endpoint */
  SEDS_EP_TELEMETRY_ERROR = 202,
} SedsDataEndpoint;

typedef enum SedsResult {
  SEDS_OK = 0,
  SEDS_ERR = -1,
  SEDS_GENERIC_ERROR = -2,
  SEDS_INVALID_TYPE = -3,
  SEDS_SIZE_MISMATCH = -4,
  SEDS_SIZE_MISMATCH_ERROR = -5,
  SEDS_EMPTY_ENDPOINTS = -6,
  SEDS_TIMESTAMP_INVALID = -7,
  SEDS_MISSING_PAYLOAD = -8,
  SEDS_HANDLER_ERROR = -9,
  SEDS_BAD_ARG = -10,
  SEDS_PERMISSION_DENIED = -11,
  SEDS_SERIALIZE = -12,
  SEDS_DESERIALIZE = -13,
  SEDS_IO = -14,
  SEDS_INVALID_UTF8 = -15,
  SEDS_TYPE_MISMATCH = -16,
  SEDS_INVALID_LINK_ID = -17,
  SEDS_PACKET_TOO_LARGE = -18,
} SedsResult;
/* ======================================================================== */
typedef uint64_t (* SedsNowMsFn)(void * user);

typedef struct SedsRouter SedsRouter;

typedef struct SedsRelay SedsRelay;

typedef struct SedsName
{
    const char * ptr;
    size_t len;
} SedsName;

typedef struct SedsTypeRef
{
    SedsDataType id;
} SedsTypeRef;

typedef struct SedsEndpointRef
{
    SedsDataEndpoint id;
} SedsEndpointRef;

typedef struct SedsSideRef
{
    int32_t id;
} SedsSideRef;

typedef struct SedsRuntimeMemoryConfig
{
    size_t max_queue_budget;
    size_t max_recent_rx_ids;
    size_t starting_queue_size;
    double queue_grow_step;
} SedsRuntimeMemoryConfig;

typedef struct SedsRuntimeTuningConfig
{
    size_t payload_compress_threshold;
    size_t static_string_length;
    size_t static_hex_length;
    size_t string_precision;
    size_t max_handler_retries;
    uint32_t reliable_retransmit_ms;
    uint32_t reliable_max_retries;
    size_t reliable_max_pending;
    size_t reliable_max_return_routes;
    size_t reliable_max_end_to_end_pending;
    size_t reliable_max_end_to_end_ack_cache;
} SedsRuntimeTuningConfig;

#define SEDS_NAME_LITERAL(s_) ((SedsName){ (s_), sizeof(s_) - 1U })
#define SEDS_NAME_NULL ((SedsName){ NULL, 0U })
#define SEDS_TYPE_REF(id_) ((SedsTypeRef){ (SedsDataType)(id_) })
#define SEDS_ENDPOINT_REF(id_) ((SedsEndpointRef){ (SedsDataEndpoint)(id_) })
#define SEDS_SIDE_REF(id_) ((SedsSideRef){ (int32_t)(id_) })
#define SEDS_SIDE_INVALID ((SedsSideRef){ -1 })

#define SEDS_E2E_PREFER_OFF 0U
#define SEDS_E2E_PREFER_ON 1U
#define SEDS_E2E_REQUIRE_ON 2U
#define SEDS_ROUTER_E2E_DISABLED 0U
#define SEDS_ROUTER_E2E_REQUIRED_ONLY 1U
#define SEDS_ROUTER_E2E_PREFERRED 2U
#define SEDS_ROUTER_E2E_FORCE_ALL 3U

static inline SedsName seds_name_cstr(const char * s)
{
    return (SedsName){ s, s ? strlen(s) : 0U };
}

static inline bool seds_side_is_valid(SedsSideRef side)
{
    return side.id >= 0;
}

typedef struct SedsPacketView
{
    uint32_t ty;
    size_t data_size;

    const char * sender;
    size_t sender_len;

    const uint32_t * endpoints;
    size_t num_endpoints;

    uint64_t timestamp;
    const uint8_t * payload;
    size_t payload_len;
} SedsPacketView;

typedef struct SedsP2pMessageView
{
    const char * source_hostname;
    size_t source_hostname_len;
    uint32_t source_address;
    uint16_t source_port;
    uint16_t destination_port;
    const uint8_t * payload;
    size_t payload_len;
} SedsP2pMessageView;

#define SEDS_P2P_STREAM_ACCEPTED 1U
#define SEDS_P2P_STREAM_CONNECTED 2U
#define SEDS_P2P_STREAM_DATA 3U
#define SEDS_P2P_STREAM_CLOSED 4U
#define SEDS_P2P_STREAM_RESET 5U

typedef struct SedsP2pStreamEventView
{
    uint8_t kind;
    uint32_t stream_id;
    uint32_t peer_stream_id;
    uint32_t sequence;
    const char * peer_hostname;
    size_t peer_hostname_len;
    uint32_t peer_address;
    uint16_t local_port;
    uint16_t peer_port;
    const uint8_t * payload;
    size_t payload_len;
} SedsP2pStreamEventView;

typedef struct SedsEndpointInfo
{
    bool exists;
    uint32_t id;
    bool link_local_only;
    const char * name;
    size_t name_len;
    const char * description;
    size_t description_len;
} SedsEndpointInfo;

typedef struct SedsDataTypeInfo
{
    bool exists;
    uint32_t id;
    bool is_static;
    size_t element_count;
    uint8_t message_data_type;
    uint8_t message_class;
    uint8_t reliable;
    uint8_t priority;
    uint8_t e2e_encryption;
    size_t fixed_size;
    const uint32_t * endpoints;
    size_t num_endpoints;
    const char * name;
    size_t name_len;
    const char * description;
    size_t description_len;
} SedsDataTypeInfo;

typedef struct SedsNetworkTime
{
    bool has_unix_time_ms;
    uint64_t unix_time_ms;
    bool has_year;
    int32_t year;
    bool has_month;
    uint8_t month;
    bool has_day;
    uint8_t day;
    bool has_hour;
    uint8_t hour;
    bool has_minute;
    uint8_t minute;
    bool has_second;
    uint8_t second;
    bool has_nanosecond;
    uint32_t nanosecond;
} SedsNetworkTime;

typedef enum SedsElemKind
{
    SEDS_EK_UNSIGNED = 0,
    SEDS_EK_SIGNED = 1,
    SEDS_EK_FLOAT = 2
} SedsElemKind;


typedef enum SedsRouterMode
{
    Seds_RM_Sink = 0,
    Seds_RM_Relay = 1,
} SedsRouterMode;

typedef enum SedsRouteSelectionMode
{
    Seds_RSM_Fanout = 0,
    Seds_RSM_Weighted = 1,
    Seds_RSM_Failover = 2,
} SedsRouteSelectionMode;

typedef enum SedsSideTransportProfile
{
    SEDS_SIDE_TRANSPORT_PROFILE_CANONICAL = 0,
    SEDS_SIDE_TRANSPORT_PROFILE_TEMPLATE = 1,
    SEDS_SIDE_TRANSPORT_PROFILE_IPV6_LIKE = 2,
    SEDS_SIDE_TRANSPORT_PROFILE_IPV4_LIKE = 3,
} SedsSideTransportProfile;

typedef enum SedsLinkCapabilityFlags
{
    SEDS_LINK_CAPABILITY_HEADER_TEMPLATES = 0x00000001U,
    SEDS_LINK_CAPABILITY_CHUNKING = 0x00000002U,
    SEDS_LINK_CAPABILITY_RELIABILITY = 0x00000004U,
    SEDS_LINK_CAPABILITY_CRYPTO = 0x00000008U,
    SEDS_LINK_CAPABILITY_END_TO_END_RELIABILITY = 0x00000010U,
    SEDS_LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS = 0x00000020U,
} SedsLinkCapabilityFlags;


typedef SedsResult (* SedsTransmitFn)(const uint8_t * bytes, size_t len, void * user);

typedef SedsResult (* SedsEndpointHandlerFn)(const SedsPacketView * pkt, void * user);

typedef SedsResult (* SedsSerializedHandlerFn)(const uint8_t * bytes, size_t len, void * user);
typedef SedsSerializedHandlerFn SedsPackedHandlerFn;
typedef SedsResult (* SedsP2pHandlerFn)(const SedsP2pMessageView * msg, void * user);
typedef SedsResult (* SedsP2pStreamHandlerFn)(const SedsP2pStreamEventView * event, void * user);

typedef struct SedsLocalEndpointDesc
{
    uint32_t endpoint;
    SedsEndpointHandlerFn packet_handler; /* optional */
    union {
        SedsSerializedHandlerFn serialized_handler; /* optional, legacy name */
        SedsPackedHandlerFn packed_handler; /* optional, upstream name */
    };
    void * user;
} SedsLocalEndpointDesc;

/** @brief Legacy byte logger without timestamp or queue flag. */
SedsResult seds_router_log_bytes(SedsRouter * r, SedsDataType ty, const uint8_t * data, size_t len);

/** @brief Legacy f32 logger without timestamp or queue flag. */
SedsResult seds_router_log_f32(SedsRouter * r, SedsDataType ty, const float * vals, size_t n_vals);

/** @brief Legacy typed logger without timestamp or queue flag. */
SedsResult seds_router_log_typed(SedsRouter * r,
                                 SedsDataType ty,
                                 const void * data,
                                 size_t count,
                                 size_t elem_size,
                                 SedsElemKind elem_kind);

/** @brief Legacy typed logger that enqueues instead of sending immediately. */
SedsResult seds_router_log_queue_typed(SedsRouter * r,
                                       SedsDataType ty,
                                       const void * data,
                                       size_t count,
                                       size_t elem_size,
                                       SedsElemKind elem_kind);

/** @brief Byte logger with optional timestamp + queue flag. */
SedsResult seds_router_log_bytes_ex(SedsRouter * r,
                                    SedsDataType ty,
                                    const uint8_t * data,
                                    size_t len,
                                    const uint64_t * timestamp_ms_opt,
                                    int queue);

/** @brief f32 logger with optional timestamp + queue flag. */
SedsResult seds_router_log_f32_ex(SedsRouter * r,
                                  SedsDataType ty,
                                  const float * vals,
                                  size_t n_vals,
                                  const uint64_t * timestamp_ms_opt,
                                  int queue);

/* ==============================
   String / error formatting
   ============================== */

/** @brief Return required buffer length for formatting packet header text. */
int32_t seds_pkt_header_string_len(const SedsPacketView * pkt);

/** @brief Return required buffer length for formatting full packet text. */
int32_t seds_pkt_to_string_len(const SedsPacketView * pkt);

/** @brief Return required buffer length for formatting an error code string. */
int32_t seds_error_to_string_len(const int32_t error_code);

/** @brief Format only packet header fields into @p buf. */
SedsResult seds_pkt_header_string(const SedsPacketView * pkt, char * buf, size_t buf_len);

/** @brief Format full packet fields (header + payload) into @p buf. */
SedsResult seds_pkt_to_string(const SedsPacketView * pkt, char * buf, size_t buf_len);

/** @brief Convert a SedsResult / TelemetryError code to text. */
SedsResult seds_error_to_string(int32_t error_code, char * buf, size_t buf_len);

/** @brief Read the process-wide default device identifier used by packet helpers. */
SedsResult seds_runtime_device_identifier(char * buf, size_t buf_len);

/** @brief Set the process-wide default device identifier used by packet helpers. */
SedsResult seds_set_runtime_device_identifier(const char * sender, size_t sender_len);

/** @brief Read process-wide runtime tuning values. */
SedsResult seds_get_runtime_tuning_config(SedsRuntimeTuningConfig * out);

/** @brief Replace process-wide runtime tuning values. */
SedsResult seds_set_runtime_tuning_config(const SedsRuntimeTuningConfig * cfg);

/* ==============================
   Router lifecycle
   ============================== */

/**
 * @brief Create a router instance.
 *
 * `now_ms_cb` is optional. On `std` builds, passing `NULL` makes the router use its own internal
 * monotonic clock. On `no_std` builds, provide a monotonic clock callback.
 *
 * @return Non-NULL handle on success; NULL on failure.
 */
SedsRouter * seds_router_new(
                             SedsRouterMode mode,
                             SedsNowMsFn now_ms_cb,
                             void * user,
                             const SedsLocalEndpointDesc * handlers,
                             size_t n_handlers
                             );

SedsRouter * seds_router_new_ex(
                                SedsRouterMode mode,
                                SedsNowMsFn now_ms_cb,
                                void * user,
                                const SedsLocalEndpointDesc * handlers,
                                size_t n_handlers,
                                uint8_t e2e_mode,
                                uint32_t e2e_key_id
                                );

SedsRouter * seds_router_new_with_memory(
                                         SedsRouterMode mode,
                                         SedsNowMsFn now_ms_cb,
                                         void * user,
                                         const SedsLocalEndpointDesc * handlers,
                                         size_t n_handlers,
                                         uint8_t e2e_mode,
                                         uint32_t e2e_key_id,
                                         const SedsRuntimeMemoryConfig * memory
                                         );

/** @brief Destroy a router created by seds_router_new(). */
void seds_router_free(SedsRouter * r);

/** @brief Override the router sender identifier used for discovery, control, and logged packets. */
SedsResult seds_router_set_sender(SedsRouter * r, const char * sender, size_t sender_len);
SedsResult seds_router_set_sender_id(SedsRouter * r, const char * sender, size_t sender_len);
SedsResult seds_router_current_address(SedsRouter * r, uint32_t * out_address);
SedsResult seds_router_configure_address(SedsRouter * r, uint8_t address_mode, uint32_t requested_address);
SedsResult seds_router_resolve_hostname_address(SedsRouter * r,
                                                const char * hostname,
                                                size_t hostname_len,
                                                uint32_t * out_address);
SedsResult seds_router_bind_p2p_port(SedsRouter * r, uint16_t port, SedsP2pHandlerFn cb, void * user);
SedsResult seds_router_clear_p2p_port(SedsRouter * r, uint16_t port);
SedsResult seds_router_send_p2p_to_hostname(SedsRouter * r,
                                            const char * hostname,
                                            size_t hostname_len,
                                            uint16_t dst_port,
                                            uint16_t src_port,
                                            const uint8_t * payload,
                                            size_t payload_len);
SedsResult seds_router_send_p2p_to_address(SedsRouter * r,
                                           uint32_t address,
                                           uint16_t dst_port,
                                           uint16_t src_port,
                                           const uint8_t * payload,
                                           size_t payload_len);
SedsResult seds_router_bind_p2p_stream_port(SedsRouter * r, uint16_t port, SedsP2pStreamHandlerFn cb, void * user);
SedsResult seds_router_clear_p2p_stream_port(SedsRouter * r, uint16_t port);
SedsResult seds_router_open_p2p_stream_to_hostname(SedsRouter * r,
                                                   const char * hostname,
                                                   size_t hostname_len,
                                                   uint16_t dst_port,
                                                   uint16_t src_port,
                                                   uint32_t * out_stream_id);
SedsResult seds_router_open_p2p_stream_to_address(SedsRouter * r,
                                                  uint32_t address,
                                                  uint16_t dst_port,
                                                  uint16_t src_port,
                                                  uint32_t * out_stream_id);
SedsResult seds_router_send_p2p_stream(SedsRouter * r,
                                       uint32_t stream_id,
                                       const uint8_t * payload,
                                       size_t payload_len);
SedsResult seds_router_close_p2p_stream(SedsRouter * r, uint32_t stream_id);
SedsResult seds_router_reset_p2p_stream(SedsRouter * r, uint32_t stream_id);

/**
 * @brief Read the router's current internally-synthesized network time in Unix milliseconds.
 *
 * Requires a build with the `timesync` feature and an available network time estimate.
 */
SedsResult seds_router_get_network_time_ms(SedsRouter * r, uint64_t * out_ms);

/**
 * @brief Read the router's current internally-synthesized network time components.
 *
 * Requires a build with the `timesync` feature. Presence flags indicate which
 * components are currently known.
 */
SedsResult seds_router_get_network_time(SedsRouter * r, SedsNetworkTime * out);

/**
 * @brief Configure the router's internal time-sync runtime.
 *
 * `role`: 0=Consumer, 1=Source, 2=Auto.
 * Requires a build with the `timesync` feature.
 */
SedsResult seds_router_configure_timesync(
    SedsRouter * r,
    bool enabled,
    uint32_t role,
    uint64_t priority,
    uint64_t source_timeout_ms,
    uint64_t announce_interval_ms,
    uint64_t request_interval_ms
);

/**
 * @brief Poll the router's internal time-sync runtime and queue any due announce/request traffic.
 *
 * This is the non-blocking hook intended for the application's main loop. Call it periodically,
 * then run the normal queue processing functions. If `out_did_queue` is non-NULL, it is set to
 * `true` when a time-sync packet was queued during this call.
 *
 * Requires a build with the `timesync` feature.
 */
SedsResult seds_router_poll_timesync(SedsRouter * r, bool * out_did_queue);

/**
 * @brief Queue a built-in discovery advertisement immediately.
 *
 * This advertises the router's locally reachable endpoints and, when time sync is
 * enabled, any local time source sender IDs.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_router_announce_discovery(SedsRouter * r);
SedsResult seds_router_announce_leave(SedsRouter * r);

/**
 * @brief Poll the router's internal discovery runtime and queue any due discovery traffic.
 *
 * This is the non-blocking hook intended for the application's main loop. Call it periodically,
 * then run the normal queue processing functions. If `out_did_queue` is non-NULL, it is set to
 * `true` when a discovery packet was queued during this call.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_router_poll_discovery(SedsRouter * r, bool * out_did_queue);

SedsResult seds_router_enable_managed_variable(SedsRouter * r, SedsDataType ty);
SedsResult seds_router_enable_network_variable(SedsRouter * r, SedsDataType ty, bool can_read, bool can_write);
SedsResult seds_router_on_network_variable_update(SedsRouter * r,
                                                  SedsDataType ty,
                                                  SedsEndpointHandlerFn cb,
                                                  void * user);
void seds_router_disable_managed_variable(SedsRouter * r, SedsDataType ty);
SedsResult seds_router_request_managed_variable(SedsRouter * r, SedsDataType ty);
SedsResult seds_router_set_network_variable_packed(SedsRouter * r, const uint8_t * bytes, size_t len);
SedsResult seds_router_seed_managed_variable_packed(SedsRouter * r, const uint8_t * bytes, size_t len);
int32_t seds_router_cached_managed_variable_packed_len(SedsRouter * r, SedsDataType ty);
int32_t seds_router_get_network_variable_packed_len(SedsRouter * r, SedsDataType ty, uint32_t stale_after_ms);
int32_t seds_router_cached_managed_variable_packed(SedsRouter * r, SedsDataType ty, uint8_t * out, size_t out_len);
int32_t seds_router_get_network_variable_packed(SedsRouter * r,
                                                SedsDataType ty,
                                                uint32_t stale_after_ms,
                                                uint8_t * out,
                                                size_t out_len);

/**
 * @brief Return required buffer length for a JSON discovery-topology snapshot.
 *
 * The exported JSON mirrors the Rust topology export shape, including top-level
 * `routers` plus per-side `announcers`.
 *
 * Requires a build with the `discovery` feature.
 */
int32_t seds_router_export_topology_len(SedsRouter * r);

/**
 * @brief Export the router's current discovery-topology snapshot as JSON.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_router_export_topology(SedsRouter * r, char * buf, size_t buf_len);
int32_t seds_router_export_client_stats_len(SedsRouter * r, const char * sender, size_t sender_len);
SedsResult seds_router_export_client_stats(SedsRouter * r,
                                           const char * sender,
                                           size_t sender_len,
                                           char * buf,
                                           size_t buf_len);
int32_t seds_router_export_runtime_stats_len(SedsRouter * r);
SedsResult seds_router_export_runtime_stats(SedsRouter * r, char * buf, size_t buf_len);
int32_t seds_router_export_memory_layout_len(SedsRouter * r);
SedsResult seds_router_export_memory_layout(SedsRouter * r, char * buf, size_t buf_len);

/**
 * @brief Run one router maintenance cycle.
 *
 * This polls time sync, polls discovery when enabled in the build, and then
 * processes RX/TX queues for up to @p timeout_ms milliseconds.
 */
SedsResult seds_router_periodic(SedsRouter * r, uint32_t timeout_ms);

/**
 * @brief Run one router maintenance cycle without polling time sync.
 *
 * This still polls discovery when enabled in the build, then processes RX/TX
 * queues for up to @p timeout_ms milliseconds.
 */
SedsResult seds_router_periodic_no_timesync(SedsRouter * r, uint32_t timeout_ms);

/**
 * @brief Set the router's local/master network time source with partial fields.
 *
 * Requires a build with the `timesync` feature. Presence flags indicate which
 * components are being updated. Complete date+time values are anchored at the
 * commit point so brief context switches during the call do not stale the clock.
 */
SedsResult seds_router_set_local_network_time(
    SedsRouter * r,
    bool has_year,
    int32_t year,
    bool has_month,
    uint8_t month,
    bool has_day,
    uint8_t day,
    bool has_hour,
    uint8_t hour,
    bool has_minute,
    uint8_t minute,
    bool has_second,
    uint8_t second,
    bool has_nanosecond,
    uint32_t nanosecond
);

SedsResult seds_router_set_local_network_date(
    SedsRouter * r,
    int32_t year,
    uint8_t month,
    uint8_t day
);

SedsResult seds_router_set_local_network_time_hm(
    SedsRouter * r,
    uint8_t hour,
    uint8_t minute
);

SedsResult seds_router_set_local_network_time_hms(
    SedsRouter * r,
    uint8_t hour,
    uint8_t minute,
    uint8_t second
);

SedsResult seds_router_set_local_network_time_hms_millis(
    SedsRouter * r,
    uint8_t hour,
    uint8_t minute,
    uint8_t second,
    uint16_t millisecond
);

SedsResult seds_router_set_local_network_time_hms_nanos(
    SedsRouter * r,
    uint8_t hour,
    uint8_t minute,
    uint8_t second,
    uint32_t nanosecond
);

SedsResult seds_router_set_local_network_datetime(
    SedsRouter * r,
    int32_t year,
    uint8_t month,
    uint8_t day,
    uint8_t hour,
    uint8_t minute,
    uint8_t second
);

SedsResult seds_router_set_local_network_datetime_millis(
    SedsRouter * r,
    int32_t year,
    uint8_t month,
    uint8_t day,
    uint8_t hour,
    uint8_t minute,
    uint8_t second,
    uint16_t millisecond
);

SedsResult seds_router_set_local_network_datetime_nanos(
    SedsRouter * r,
    int32_t year,
    uint8_t month,
    uint8_t day,
    uint8_t hour,
    uint8_t minute,
    uint8_t second,
    uint32_t nanosecond
);

/* ==============================
   Router side registration
   ============================== */

/** @brief Add a serialized TX side. Returns side id or negative SedsResult. */
int32_t seds_router_add_side_serialized(
    SedsRouter * r,
    const char * name,
    size_t name_len,
    SedsTransmitFn tx,
    void * tx_user,
    bool reliable_enabled
);
int32_t seds_router_add_side_packed(
    SedsRouter * r,
    const char * name,
    size_t name_len,
    SedsTransmitFn tx,
    void * tx_user,
    bool reliable_enabled
);
int32_t seds_router_add_side_packed_small_packets(
    SedsRouter * r,
    const char * name,
    size_t name_len,
    SedsTransmitFn tx,
    void * tx_user,
    bool reliable_enabled,
    size_t max_frame_bytes
);
int32_t seds_router_add_side_packed_profile(
    SedsRouter * r,
    const char * name,
    size_t name_len,
    SedsTransmitFn tx,
    void * tx_user,
    bool reliable_enabled,
    SedsSideTransportProfile profile,
    size_t max_frame_bytes,
    size_t compact_header_target_bytes,
    size_t max_side_transport_templates
);

/** @brief Add a packet-view TX side. Returns side id or negative SedsResult. */
int32_t seds_router_add_side_packet(
    SedsRouter * r,
    const char * name,
    size_t name_len,
    SedsEndpointHandlerFn tx,
    void * tx_user,
    bool reliable_enabled
);

/** @brief Remove a router side by its previously returned side id. */
SedsResult seds_router_remove_side(SedsRouter * r, int32_t side_id);

/** @brief Enable or disable packet ingress from a router side. */
SedsResult seds_router_set_side_ingress_enabled(SedsRouter * r, int32_t side_id, bool enabled);

/** @brief Enable or disable packet egress toward a router side. */
SedsResult seds_router_set_side_egress_enabled(SedsRouter * r, int32_t side_id, bool enabled);

/** @brief Mark a router side as link-local-capable for link-local-only endpoint traffic. */
SedsResult seds_router_set_side_link_local_enabled(SedsRouter * r, int32_t side_id, bool enabled);
SedsResult seds_router_note_side_link_probe_sample(SedsRouter * r,
                                                   int32_t side_id,
                                                   size_t bytes,
                                                   uint64_t duration_ms);

/**
 * @brief Override whether traffic from @p src_side_id may be routed to @p dst_side_id.
 * Pass -1 for @p src_side_id to target locally-originated router TX traffic.
 */
SedsResult seds_router_set_route(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id, bool enabled);

/**
 * @brief Clear a route override so the router falls back to its default routing behavior.
 * Pass -1 for @p src_side_id to target locally-originated router TX traffic.
 */
SedsResult seds_router_clear_route(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id);
SedsResult seds_router_set_typed_route(SedsRouter * r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id, bool enabled);
SedsResult seds_router_clear_typed_route(SedsRouter * r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id);

SedsResult seds_router_set_source_route_mode(SedsRouter * r, int32_t src_side_id, SedsRouteSelectionMode mode);
SedsResult seds_router_clear_source_route_mode(SedsRouter * r, int32_t src_side_id);
SedsResult seds_router_set_route_weight(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id, uint32_t weight);
SedsResult seds_router_clear_route_weight(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id);
SedsResult seds_router_set_route_priority(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id, uint32_t priority);
SedsResult seds_router_clear_route_priority(SedsRouter * r, int32_t src_side_id, int32_t dst_side_id);

/* ==============================
   NEW: schema helper
   ============================== */

/**
 * @brief Return the fixed schema payload size (in bytes) required for a type.
 * @return size (>=0) on success; negative SedsResult on error (e.g., invalid type).
 */
int32_t seds_dtype_expected_size(SedsDataType ty);
bool seds_endpoint_exists(uint32_t endpoint);
bool seds_dtype_exists(uint32_t ty);
SedsResult seds_endpoint_register(uint32_t endpoint, const char * name, size_t name_len, bool link_local_only);
SedsResult seds_endpoint_register_ex(uint32_t endpoint,
                                     const char * name,
                                     size_t name_len,
                                     const char * description,
                                     size_t description_len,
                                     bool link_local_only);
SedsResult seds_dtype_register(uint32_t ty,
                               const char * name,
                               size_t name_len,
                               bool is_static,
                               size_t element_count,
                               uint8_t message_data_type,
                               uint8_t message_class,
                               uint8_t reliable,
                               uint8_t priority,
                               const uint32_t * endpoints,
                               size_t num_endpoints);
SedsResult seds_dtype_register_ex(uint32_t ty,
                                  const char * name,
                                  size_t name_len,
                                  const char * description,
                                  size_t description_len,
                                  bool is_static,
                                  size_t element_count,
                                  uint8_t message_data_type,
                                  uint8_t message_class,
                                  uint8_t reliable,
                                  uint8_t priority,
                                  const uint32_t * endpoints,
                                  size_t num_endpoints);
SedsResult seds_dtype_set_e2e_encryption_policy(uint32_t ty, uint8_t policy);
SedsResult seds_schema_register_json_bytes(const uint8_t * json, size_t json_len);
SedsResult seds_schema_register_json_file(const char * path, size_t path_len);
SedsResult seds_endpoint_get_info(uint32_t endpoint, SedsEndpointInfo * out);
SedsResult seds_endpoint_get_info_by_name(const char * name, size_t name_len, SedsEndpointInfo * out);
SedsResult seds_dtype_get_info(uint32_t ty, uint32_t * endpoints_out, size_t endpoints_cap, SedsDataTypeInfo * out);
SedsResult seds_dtype_get_info_by_name(const char * name,
                                       size_t name_len,
                                       uint32_t * endpoints_out,
                                       size_t endpoints_cap,
                                       SedsDataTypeInfo * out);
SedsResult seds_endpoint_remove(uint32_t endpoint);
SedsResult seds_endpoint_remove_by_name(const char * name, size_t name_len);
SedsResult seds_dtype_remove(uint32_t ty);
SedsResult seds_dtype_remove_by_name(const char * name, size_t name_len);

/* ==============================
   NEW: unified logging entry points
   ============================== */

/**
 * @brief Unified typed logger with optional timestamp + queue flag.
 *
 * If @p timestamp_ms_opt is NULL, the router’s monotonic clock will be used.
 * If @p queue is non-zero, the packet is queued instead of sent immediately.
 *
 * For multi-byte element types, values are encoded in little-endian.
 * The total bytes (count * elem_size) MUST equal the schema size.
 */
SedsResult seds_router_log_typed_ex(SedsRouter * r,
                                    SedsDataType ty,
                                    const void * data,
                                    size_t count,
                                    size_t elem_size,
                                    SedsElemKind elem_kind,
                                    const uint64_t * timestamp_ms_opt, /* NULL => now */
                                    int queue /* 0 = immediate, non-zero = queue */);

/**
 * @brief String/byte logger that pads or truncates to the schema’s size.
 *
 * Copies at most @p len bytes from @p bytes into an internal buffer sized to the
 * schema’s fixed size for @p ty. If @p len < schema, remaining bytes are zeroed.
 * If @p len > schema, input is truncated.
 *
 * This avoids SEDS_SIZE_MISMATCH for fixed-size “message” types while preserving
 * the Router’s size invariants.
 */
SedsResult seds_router_log_string_ex(SedsRouter * r,
                                     SedsDataType ty,
                                     const char * bytes,
                                     size_t len,
                                     const uint64_t * timestamp_ms_opt, /* NULL => now */
                                     int queue /* 0 = immediate, non-zero = queue */);

/* ==============================
   Legacy convenience (still supported)
   ============================== */

/** @brief Receive serialized packet bytes immediately (non-queued). */
SedsResult seds_router_receive_serialized(SedsRouter * r, const uint8_t * bytes, size_t len);
SedsResult seds_router_receive_packed(SedsRouter * r, const uint8_t * bytes, size_t len);

/** @brief Receive a packet view immediately (non-queued). */
SedsResult seds_router_receive(SedsRouter * r, const SedsPacketView * view);

/** @brief Transmit a packet view immediately. */
SedsResult seds_router_transmit_message(SedsRouter * r, const SedsPacketView * view);

/** @brief Process TX queue until empty. */
SedsResult seds_router_process_tx_queue(SedsRouter * r);

/** @brief Enqueue a packet view for TX processing. */
SedsResult seds_router_transmit_message_queue(SedsRouter * r, const SedsPacketView * view);

/** @brief Enqueue serialized bytes for TX processing. */
SedsResult seds_router_transmit_serialized_message_queue(SedsRouter * r, const uint8_t * bytes, size_t len);
SedsResult seds_router_transmit_packed_message_queue(SedsRouter * r, const uint8_t * bytes, size_t len);

/** @brief Transmit serialized bytes immediately. */
SedsResult seds_router_transmit_serialized_message(SedsRouter * r, const uint8_t * bytes, size_t len);
SedsResult seds_router_transmit_packed_message(SedsRouter * r, const uint8_t * bytes, size_t len);

/** @brief Process RX queue until empty. */
SedsResult seds_router_process_rx_queue(SedsRouter * r);

/** @brief Enqueue serialized bytes for RX processing. */
SedsResult seds_router_rx_serialized_packet_to_queue(SedsRouter * r, const uint8_t * bytes, size_t len);
SedsResult seds_router_rx_packed_packet_to_queue(SedsRouter * r, const uint8_t * bytes, size_t len);

/** @brief Enqueue a packet view for RX processing. */
SedsResult seds_router_rx_packet_to_queue(SedsRouter * r, const SedsPacketView * view);

/** @brief Process TX queue for up to @p timeout_ms (0 drains fully). */
SedsResult seds_router_process_tx_queue_with_timeout(SedsRouter * r, uint32_t timeout_ms);

/** @brief Process RX queue for up to @p timeout_ms (0 drains fully). */
SedsResult seds_router_process_rx_queue_with_timeout(SedsRouter * r, uint32_t timeout_ms);

/** @brief Process TX and RX queues for up to @p timeout_ms (0 drains fully). */
SedsResult seds_router_process_all_queues_with_timeout(SedsRouter * r, uint32_t timeout_ms);

/** @brief Process TX and RX queues until empty. */
SedsResult seds_router_process_all_queues(SedsRouter * r);

/** @brief Clear TX and RX queues without processing. */
SedsResult seds_router_clear_queues(SedsRouter * r);

/** @brief Clear RX queue without processing. */
SedsResult seds_router_clear_rx_queue(SedsRouter * r);

/** @brief Clear TX queue without processing. */
SedsResult seds_router_clear_tx_queue(SedsRouter * r);

/** @brief Immediate receive with explicit ingress side id. */
SedsResult seds_router_receive_serialized_from_side(
    SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len);
SedsResult seds_router_receive_packed_from_side(
    SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len);

/** @brief Immediate packet receive with explicit ingress side id. */
SedsResult seds_router_receive_from_side(
    SedsRouter* r, uint32_t side_id, const SedsPacketView* view);

/** @brief Enqueue serialized receive with explicit ingress side id. */
SedsResult seds_router_rx_serialized_packet_to_queue_from_side(
    SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len);
SedsResult seds_router_rx_packed_packet_to_queue_from_side(
    SedsRouter* r, uint32_t side_id, const uint8_t* bytes, size_t len);

/** @brief Enqueue packet receive with explicit ingress side id. */
SedsResult seds_router_rx_packet_to_queue_from_side(
    SedsRouter* r, uint32_t side_id, const SedsPacketView* view);


/* ==============================
   Payload extraction / serialization helpers
   ============================== */

/** @brief Borrow raw payload bytes and optionally return length in bytes. */
const void * seds_pkt_bytes_ptr(const SedsPacketView * pkt, size_t * out_len);

/** @brief Borrow payload as elements of @p elem_size and optionally return count. */
const void * seds_pkt_data_ptr(const SedsPacketView * pkt, size_t elem_size, size_t * out_count);

/** @brief Copy raw payload bytes to @p dst. */
int32_t seds_pkt_copy_bytes(const SedsPacketView * pkt, void * dst, size_t dst_len);

/** @brief Copy payload elements to @p dst using caller-supplied element size. */
int32_t seds_pkt_copy_data(const SedsPacketView * pkt, size_t elem_size, void * dst, size_t dst_elems);


/**
 * Typed payload getters using Packet::data_as_* helpers.
 *
 * Semantics (matching seds_pkt_copy_data / Rust side):
 *  - If out is NULL or out_elems == 0 or out_elems < needed:
 *       returns the required element count (>= 0), performs NO copy.
 *  - On success:
 *       returns the number of elements written (>= 0).
 *  - On error:
 *       returns a negative SedsResult error code.
 */

int32_t seds_pkt_get_f32 (const SedsPacketView * pkt, float    * out, size_t out_elems);
int32_t seds_pkt_get_f64 (const SedsPacketView * pkt, double   * out, size_t out_elems);

int32_t seds_pkt_get_u8  (const SedsPacketView * pkt, uint8_t  * out, size_t out_elems);
int32_t seds_pkt_get_u16 (const SedsPacketView * pkt, uint16_t * out, size_t out_elems);
int32_t seds_pkt_get_u32 (const SedsPacketView * pkt, uint32_t * out, size_t out_elems);
int32_t seds_pkt_get_u64 (const SedsPacketView * pkt, uint64_t * out, size_t out_elems);

int32_t seds_pkt_get_i8  (const SedsPacketView * pkt, int8_t   * out, size_t out_elems);
int32_t seds_pkt_get_i16 (const SedsPacketView * pkt, int16_t  * out, size_t out_elems);
int32_t seds_pkt_get_i32 (const SedsPacketView * pkt, int32_t  * out, size_t out_elems);
int32_t seds_pkt_get_i64 (const SedsPacketView * pkt, int64_t  * out, size_t out_elems);

int32_t seds_pkt_get_bool(const SedsPacketView * pkt, bool     * out, size_t out_elems);

/**
 * String getter for MessageDataType::String payloads.
 *
 * Semantics:
 *  - If buf is NULL or buf_len == 0:
 *       returns required length INCLUDING terminating NUL (>= 1), no copy.
 *  - If buf_len is too small:
 *       writes as much as fits (buf_len-1 chars), NUL-terminates,
 *       returns required length (>= 1).
 *  - On success:
 *       returns 0.
 *  - On error:
 *       returns negative SedsResult error code.
 */
int32_t seds_pkt_get_string(const SedsPacketView * pkt, char * buf, size_t buf_len);

/* @brief Get the length of a string payload (Including NUL terminator).
 * @return length (>=0) on success; SedsResult on error.
 */
int32_t seds_pkt_get_string_len(const SedsPacketView * pkt);


/** @brief Generic typed payload extraction helper. */
SedsResult seds_pkt_get_typed(const SedsPacketView * pkt,
                              void * out,
                              size_t count,
                              size_t elem_size,
                              SedsElemKind elem_kind);

/** @brief Return required serialized length for @p view. */
int32_t seds_pkt_serialize_len(const SedsPacketView * view);
int32_t seds_pkt_pack_len(const SedsPacketView * view);

/** @brief Serialize packet view into @p out. */
int32_t seds_pkt_serialize(const SedsPacketView * view, uint8_t * out, size_t out_len);
int32_t seds_pkt_pack(const SedsPacketView * view, uint8_t * out, size_t out_len);

typedef struct SedsOwnedPacket SedsOwnedPacket;

/** @brief Deserialize bytes into an owned packet object. */
SedsOwnedPacket * seds_pkt_deserialize_owned(const uint8_t * bytes, size_t len);
SedsOwnedPacket * seds_pkt_unpack_owned(const uint8_t * bytes, size_t len);

/** @brief Convert owned packet into borrowed packet view fields. */
SedsResult seds_owned_pkt_view(const SedsOwnedPacket * pkt, SedsPacketView * out_view);

/** @brief Free owned packet object. */
void seds_owned_pkt_free(SedsOwnedPacket * pkt);

/** @brief Validate serialized packet bytes. */
SedsResult seds_pkt_validate_serialized(const uint8_t * bytes, size_t len);
SedsResult seds_pkt_validate_packed(const uint8_t * bytes, size_t len);

typedef struct SedsOwnedHeader SedsOwnedHeader;

/** @brief Deserialize only packet header fields into an owned header object. */
SedsOwnedHeader * seds_pkt_deserialize_header_owned(const uint8_t * bytes, size_t len);
SedsOwnedHeader * seds_pkt_unpack_header_owned(const uint8_t * bytes, size_t len);

/** @brief Convert owned header into borrowed packet-view-compatible fields. */
SedsResult seds_owned_header_view(const SedsOwnedHeader * h, SedsPacketView * out_view);

/** @brief Free owned header object. */
void seds_owned_header_free(SedsOwnedHeader * h);

/* ==============================
   Relay lifecycle
   ============================== */

/**
 * @brief Create a new relay instance.
 *
 * @param now_ms_cb  Optional monotonic clock callback (may be NULL).
 * @param user       Opaque user pointer passed back into @p now_ms_cb.
 *
 * @return Non-NULL relay handle on success; NULL on failure.
 */
SedsRelay * seds_relay_new(SedsNowMsFn now_ms_cb, void * user);
SedsRelay * seds_relay_new_with_memory(SedsNowMsFn now_ms_cb,
                                       void * user,
                                       const SedsRuntimeMemoryConfig * memory);

/**
 * @brief Destroy a relay previously returned by seds_relay_new().
 */
void seds_relay_free(SedsRelay * r);
SedsResult seds_relay_set_sender_id(SedsRelay * r, const char * sender, size_t sender_len);

/**
 * @brief Queue a built-in discovery advertisement immediately for this relay.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_relay_announce_discovery(SedsRelay * r);
SedsResult seds_relay_announce_leave(SedsRelay * r);

/**
 * @brief Poll the relay's internal discovery runtime and queue any due discovery traffic.
 *
 * If `out_did_queue` is non-NULL, it is set to `true` when a discovery packet was
 * queued during this call.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_relay_poll_discovery(SedsRelay * r, bool * out_did_queue);

/**
 * @brief Return required buffer length for a relay JSON discovery-topology snapshot.
 *
 * Requires a build with the `discovery` feature.
 */
int32_t seds_relay_export_topology_len(SedsRelay * r);

/**
 * @brief Export the relay's current discovery-topology snapshot as JSON.
 *
 * Requires a build with the `discovery` feature.
 */
SedsResult seds_relay_export_topology(SedsRelay * r, char * buf, size_t buf_len);
int32_t seds_relay_export_client_stats_len(SedsRelay * r, const char * sender, size_t sender_len);
SedsResult seds_relay_export_client_stats(SedsRelay * r,
                                          const char * sender,
                                          size_t sender_len,
                                          char * buf,
                                          size_t buf_len);
int32_t seds_relay_export_runtime_stats_len(SedsRelay * r);
SedsResult seds_relay_export_runtime_stats(SedsRelay * r, char * buf, size_t buf_len);
int32_t seds_relay_export_memory_layout_len(SedsRelay * r);
SedsResult seds_relay_export_memory_layout(SedsRelay * r, char * buf, size_t buf_len);

/**
 * @brief Run one relay maintenance cycle.
 *
 * This polls discovery when enabled in the build, then processes RX/TX queues
 * for up to @p timeout_ms milliseconds.
 */
SedsResult seds_relay_periodic(SedsRelay * r, uint32_t timeout_ms);

/**
 * @brief Add a new side/network to the relay.
 *
 * The side is identified by a small integer ID (0,1,2,...) returned from
 * this function. The same SedsTransmitFn type is used as for SedsRouter.
 *
 * @param r         Relay handle.
 * @param name      Optional UTF-8 name (may be NULL).
 * @param name_len  Length of @p name in bytes (0 if unused).
 * @param tx        TX callback for this side (must not be NULL).
 * @param tx_user   Opaque user pointer passed to @p tx.
 * @param reliable_enabled  Enable reliable ACK/ordering on this side.
 *
 * @return On success: non-negative side ID.
 *         On error:   negative SedsResult error code.
 */
int32_t seds_relay_add_side_serialized(SedsRelay * r,
                            const char * name,
                            size_t name_len,
                            SedsTransmitFn tx,
                            void * tx_user,
                            bool reliable_enabled);
int32_t seds_relay_add_side_packed(SedsRelay * r,
                            const char * name,
                            size_t name_len,
                            SedsTransmitFn tx,
                            void * tx_user,
                            bool reliable_enabled);
int32_t seds_relay_add_side_packed_small_packets(SedsRelay * r,
                            const char * name,
                            size_t name_len,
                            SedsTransmitFn tx,
                            void * tx_user,
                            bool reliable_enabled,
                            size_t max_frame_bytes);
int32_t seds_relay_add_side_packed_profile(SedsRelay * r,
                            const char * name,
                            size_t name_len,
                            SedsTransmitFn tx,
                            void * tx_user,
                            bool reliable_enabled,
                            SedsSideTransportProfile profile,
                            size_t max_frame_bytes,
                            size_t compact_header_target_bytes,
                            size_t max_side_transport_templates);

/**
 * @brief Add a new side/network to the relay whose TX callback receives packets.
 *
 * The callback uses the same SedsPacketView shape as router endpoint handlers.
 * This is useful when the “side” is an in-process consumer instead of a raw
 * network link.
 *
 * @param r         Relay handle.
 * @param name      Optional UTF-8 name (may be NULL).
 * @param name_len  Length of @p name in bytes (0 if unused).
 * @param tx        TX callback for this side (packet-based, must not be NULL).
 * @param tx_user   Opaque user pointer passed to @p tx.
 * @param reliable_enabled  Enable reliable ACK/ordering on this side.
 *
 * @return On success: non-negative side ID.
 *         On error:   negative SedsResult error code.
 */
int32_t seds_relay_add_side_packet(SedsRelay *r,
                                   const char *name,
                                   size_t name_len,
                                   SedsEndpointHandlerFn tx,
                                   void *tx_user,
                                   bool reliable_enabled);

SedsResult seds_relay_remove_side(SedsRelay * r, int32_t side_id);
SedsResult seds_relay_set_side_ingress_enabled(SedsRelay * r, int32_t side_id, bool enabled);
SedsResult seds_relay_set_side_egress_enabled(SedsRelay * r, int32_t side_id, bool enabled);
SedsResult seds_relay_set_side_link_local_enabled(SedsRelay * r, int32_t side_id, bool enabled);
SedsResult seds_relay_note_side_link_probe_sample(SedsRelay * r,
                                                  int32_t side_id,
                                                  size_t bytes,
                                                  uint64_t duration_ms);
SedsResult seds_relay_set_route(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id, bool enabled);
SedsResult seds_relay_clear_route(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id);
SedsResult seds_relay_set_typed_route(SedsRelay * r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id, bool enabled);
SedsResult seds_relay_clear_typed_route(SedsRelay * r, int32_t src_side_id, uint32_t ty, int32_t dst_side_id);
SedsResult seds_relay_set_source_route_mode(SedsRelay * r, int32_t src_side_id, SedsRouteSelectionMode mode);
SedsResult seds_relay_clear_source_route_mode(SedsRelay * r, int32_t src_side_id);
SedsResult seds_relay_set_route_weight(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id, uint32_t weight);
SedsResult seds_relay_clear_route_weight(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id);
SedsResult seds_relay_set_route_priority(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id, uint32_t priority);
SedsResult seds_relay_clear_route_priority(SedsRelay * r, int32_t src_side_id, int32_t dst_side_id);


/**
 * @brief Feed serialized bytes that arrived on a given side into the relay.
 *
 * This corresponds to “RX from network into relay”. The relay will fan-out
 * the packet to all other sides when you later call the process_* functions.
 *
 * @param r        Relay handle.
 * @param side_id  Side ID returned by seds_relay_add_side().
 * @param bytes    Serialized packet bytes.
 * @param len      Length of @p bytes.
 *
 * @return SEDS_OK on success or a negative SedsResult on error.
 */
SedsResult seds_relay_rx_serialized_from_side(SedsRelay * r,
                                              uint32_t side_id,
                                              const uint8_t * bytes,
                                              size_t len);
SedsResult seds_relay_rx_packed_from_side(SedsRelay * r,
                                          uint32_t side_id,
                                          const uint8_t * bytes,
                                          size_t len);


/**
 * @brief Feed a Packet (described by SedsPacketView) that arrived on
 *        a given side into the relay.
 *
 * This is the packet-based counterpart to seds_relay_rx_serialized_from_side().
 *
 * @param r        Relay handle.
 * @param side_id  Side ID returned by seds_relay_add_side*().
 * @param view     Packet view describing the incoming packet.
 *
 * @return SEDS_OK on success or a negative SedsResult on error.
 */
SedsResult seds_relay_rx_packet_from_side(SedsRelay *r,
                                          uint32_t side_id,
                                          const SedsPacketView *view);


/* --- Relay queue processing (matching router style) --- */

/**
 * @brief Process all pending RX in the relay RX queue (expand into TX).
 */
SedsResult seds_relay_process_rx_queue(SedsRelay * r);

/**
 * @brief Process all pending TX in the relay TX queue (invoke side TX callbacks).
 */
SedsResult seds_relay_process_tx_queue(SedsRelay * r);

/**
 * @brief Process both RX and TX queues until they are empty.
 */
SedsResult seds_relay_process_all_queues(SedsRelay * r);

/**
 * @brief Clear both RX and TX queues without processing.
 */
SedsResult seds_relay_clear_queues(SedsRelay * r);

/* --- Relay queue processing with time budget (ms) --- */

/**
 * @brief Process RX queue until timeout (ms) or completion.
 *
 * If @p timeout_ms is 0, drains the queue fully.
 */
SedsResult seds_relay_process_rx_queue_with_timeout(SedsRelay * r, uint32_t timeout_ms);

/**
 * @brief Process TX queue until timeout (ms) or completion.
 *
 * If @p timeout_ms is 0, drains the queue fully.
 */
SedsResult seds_relay_process_tx_queue_with_timeout(SedsRelay * r, uint32_t timeout_ms);

/**
 * @brief Process RX and TX queues until timeout (ms) or completion.
 *
 * If @p timeout_ms is 0, drains both queues fully.
 */
SedsResult seds_relay_process_all_queues_with_timeout(SedsRelay * r, uint32_t timeout_ms);


static inline SedsResult seds_type_ref_by_name(SedsName name, SedsTypeRef * out)
{
    SedsDataTypeInfo info;
    SedsResult result;
    if (!out) {
        return SEDS_BAD_ARG;
    }
    result = seds_dtype_get_info_by_name(name.ptr, name.len, NULL, 0U, &info);
    if (result != SEDS_OK || !info.exists) {
        return result != SEDS_OK ? result : SEDS_INVALID_TYPE;
    }
    out->id = (SedsDataType)info.id;
    return SEDS_OK;
}

static inline SedsResult seds_endpoint_ref_by_name(SedsName name, SedsEndpointRef * out)
{
    SedsEndpointInfo info;
    SedsResult result;
    if (!out) {
        return SEDS_BAD_ARG;
    }
    result = seds_endpoint_get_info_by_name(name.ptr, name.len, &info);
    if (result != SEDS_OK || !info.exists) {
        return result != SEDS_OK ? result : SEDS_BAD_ARG;
    }
    out->id = (SedsDataEndpoint)info.id;
    return SEDS_OK;
}

static inline bool seds_type_ref_exists(SedsTypeRef ty)
{
    return seds_dtype_exists((uint32_t)ty.id);
}

static inline bool seds_endpoint_ref_exists(SedsEndpointRef endpoint)
{
    return seds_endpoint_exists((uint32_t)endpoint.id);
}

static inline int32_t seds_type_ref_expected_size(SedsTypeRef ty)
{
    return seds_dtype_expected_size(ty.id);
}

#if defined(SEDS_ENABLE_CRYPTOGRAPHY)
typedef SedsResult (* SedsCryptoSealFn)(
    uint32_t key_id,
    const uint8_t * nonce,
    size_t nonce_len,
    const uint8_t * aad,
    size_t aad_len,
    const uint8_t * plaintext,
    size_t plaintext_len,
    uint8_t * ciphertext_out,
    size_t ciphertext_cap,
    size_t * ciphertext_len_out,
    uint8_t * tag_out,
    size_t tag_cap,
    size_t * tag_len_out,
    void * user);

typedef SedsResult (* SedsCryptoOpenFn)(
    uint32_t key_id,
    const uint8_t * nonce,
    size_t nonce_len,
    const uint8_t * aad,
    size_t aad_len,
    const uint8_t * ciphertext,
    size_t ciphertext_len,
    const uint8_t * tag,
    size_t tag_len,
    uint8_t * plaintext_out,
    size_t plaintext_cap,
    size_t * plaintext_len_out,
    void * user);

typedef struct SedsManagedCredentialInfo
{
    uint64_t subject_id;
    uint32_t key_id;
    uint64_t epoch;
    uint64_t not_before_ms;
    uint64_t not_after_ms;
    uint32_t permissions;
} SedsManagedCredentialInfo;

SedsResult seds_crypto_register_provider(SedsCryptoSealFn seal, SedsCryptoOpenFn open, void * user);
void seds_crypto_clear_provider(void);
SedsResult seds_crypto_register_software_key(uint32_t key_id, const uint8_t * key, size_t key_len);
void seds_crypto_clear_software_keys(void);
SedsResult seds_crypto_issue_managed_credential(const uint8_t * root_key,
                                                size_t root_key_len,
                                                uint64_t subject_id,
                                                uint32_t key_id,
                                                uint64_t epoch,
                                                uint64_t not_before_ms,
                                                uint64_t not_after_ms,
                                                uint32_t permissions,
                                                uint8_t * out,
                                                size_t out_cap,
                                                size_t * out_len);
SedsResult seds_crypto_verify_managed_credential(const uint8_t * root_key,
                                                 size_t root_key_len,
                                                 const uint8_t * credential,
                                                 size_t credential_len,
                                                 uint64_t now_ms,
                                                 SedsManagedCredentialInfo * out_info);
SedsResult seds_crypto_seal(uint32_t key_id,
                            const uint8_t * nonce,
                            size_t nonce_len,
                            const uint8_t * aad,
                            size_t aad_len,
                            const uint8_t * plaintext,
                            size_t plaintext_len,
                            uint8_t * ciphertext_out,
                            size_t ciphertext_cap,
                            size_t * ciphertext_len_out,
                            uint8_t * tag_out,
                            size_t tag_cap,
                            size_t * tag_len_out);
SedsResult seds_crypto_open(uint32_t key_id,
                            const uint8_t * nonce,
                            size_t nonce_len,
                            const uint8_t * aad,
                            size_t aad_len,
                            const uint8_t * ciphertext,
                            size_t ciphertext_len,
                            const uint8_t * tag,
                            size_t tag_len,
                            uint8_t * plaintext_out,
                            size_t plaintext_cap,
                            size_t * plaintext_len_out);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

/* ============================================================================
   Header-only helpers for C++ call sites (no extern "C")
   ============================================================================ */
#if defined(__cplusplus)
namespace seds_detail
{
    template < typename
    T >
    struct elem_traits;
    template<>
    struct elem_traits<uint8_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_UNSIGNED;
        static constexpr size_t size = 1;
    };
    template<>
    struct elem_traits<uint16_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_UNSIGNED;
        static constexpr size_t size = 2;
    };
    template<>
    struct elem_traits<uint32_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_UNSIGNED;
        static constexpr size_t size = 4;
    };
    template<>
    struct elem_traits<uint64_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_UNSIGNED;
        static constexpr size_t size = 8;
    };
    template<>
    struct elem_traits<int8_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_SIGNED;
        static constexpr size_t size = 1;
    };
    template<>
    struct elem_traits<int16_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_SIGNED;
        static constexpr size_t size = 2;
    };
    template<>
    struct elem_traits<int32_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_SIGNED;
        static constexpr size_t size = 4;
    };
    template<>
    struct elem_traits<int64_t>
    {
        static constexpr SedsElemKind kind = SEDS_EK_SIGNED;
        static constexpr size_t size = 8;
    };
    template<>
    struct elem_traits<float>
    {
        static constexpr SedsElemKind kind = SEDS_EK_FLOAT;
        static constexpr size_t size = 4;
    };
    template<>
    struct elem_traits<double>
    {
        static constexpr SedsElemKind kind = SEDS_EK_FLOAT;
        static constexpr size_t size = 8;
    };
}

template<typename T>
static inline SedsResult seds_router_log(SedsRouter * r, SedsDataType ty, const T * data, size_t count)
{
    return seds_router_log_typed_ex(r, ty, data, count,
                                    seds_detail::elem_traits<T>::size,
                                    seds_detail::elem_traits<T>::kind,
                                    /*ts*/NULL, /*queue*/0);
}

template<typename T>
static inline SedsResult seds_router_log_queue(SedsRouter * r, SedsDataType ty, const T * data, size_t count)
{
    return seds_router_log_typed_ex(r, ty, data, count,
                                    seds_detail::elem_traits<T>::size,
                                    seds_detail::elem_traits<T>::kind,
                                    /*ts*/NULL, /*queue*/1);
}

template<typename T>
static inline SedsResult seds_router_log_ts(SedsRouter * r, SedsDataType ty, uint64_t ts_ms, const T * data,
                                            size_t count)
{
    return seds_router_log_typed_ex(r, ty, data, count,
                                    seds_detail::elem_traits<T>::size,
                                    seds_detail::elem_traits<T>::kind,
                                    &ts_ms, /*queue*/0);
}

template<typename T>
static inline SedsResult seds_router_log_queue_ts(SedsRouter * r, SedsDataType ty, uint64_t ts_ms, const T * data,
                                                  size_t count)
{
    return seds_router_log_typed_ex(r, ty, data, count,
                                    seds_detail::elem_traits<T>::size,
                                    seds_detail::elem_traits<T>::kind,
                                    &ts_ms, /*queue*/1);
}

/* String convenience for C++ */
static inline SedsResult seds_router_log_cstr(SedsRouter * r, SedsDataType ty, const char * s)
{
    return seds_router_log_string_ex(r, ty, s, s ? strlen(s) : 0, NULL, 0);
}
static inline SedsResult seds_router_log_cstr_ts(SedsRouter * r, SedsDataType ty, uint64_t ts, const char * s)
{
    return seds_router_log_string_ex(r, ty, s, s ? strlen(s) : 0, &ts, 0);
}
static inline SedsResult seds_router_log_cstr_queue(SedsRouter * r, SedsDataType ty, const char * s)
{
    return seds_router_log_string_ex(r, ty, s, s ? strlen(s) : 0, NULL, 1);
}
static inline SedsResult seds_router_log_cstr_queue_ts(SedsRouter * r, SedsDataType ty, uint64_t ts, const char * s)
{
    return seds_router_log_string_ex(r, ty, s, s ? strlen(s) : 0, &ts, 1);
}

/* Extractor remains the same */
template<typename T>
static inline SedsResult seds_pkt_get(const SedsPacketView * pkt, T * out, size_t count)
{
    return seds_pkt_get_typed(pkt, out, count,
                              seds_detail::elem_traits<T>::size,
                              seds_detail::elem_traits<T>::kind);
}
#endif /* __cplusplus */

/* ============================================================================
   C11 _Generic convenience macros (string-safe)
   ============================================================================ */
#if !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L

#define SEDS__KIND_SIZE(x, KIND_OUT, SIZE_OUT) do {                                    \
    _Static_assert(sizeof(*(x))==1 || sizeof(*(x))==2 ||                                \
                   sizeof(*(x))==4 || sizeof(*(x))==8,                                  \
                   "element size must be 1,2,4,8");                                     \
    (SIZE_OUT) = (size_t)sizeof(*(x));                                                  \
    (KIND_OUT) = _Generic(*(x),                                                         \
        unsigned char: SEDS_EK_UNSIGNED,                                                \
        uint16_t:      SEDS_EK_UNSIGNED,                                                \
        uint32_t:      SEDS_EK_UNSIGNED,                                                \
        uint64_t:      SEDS_EK_UNSIGNED,                                                \
        signed char:   SEDS_EK_SIGNED,                                                  \
        int16_t:       SEDS_EK_SIGNED,                                                  \
        int32_t:       SEDS_EK_SIGNED,                                                  \
        int64_t:       SEDS_EK_SIGNED,                                                  \
        float:         SEDS_EK_FLOAT,                                                   \
        double:        SEDS_EK_FLOAT,                                                   \
        default:       SEDS_EK_UNSIGNED                                                 \
    );                                                                                  \
} while(0)

/* === Generic typed (non-string) shortcuts === */
#define seds_router_log(router, datatype, data, count)                                  \
    (__extension__({                                                                    \
        const void   *_s_data  = (const void*)(data);                                   \
        size_t        _s_count = (size_t)(count);                                       \
        size_t        _s_esize;                                                         \
        SedsElemKind  _s_kind;                                                          \
        SEDS__KIND_SIZE((data), _s_kind, _s_esize);                                      \
        seds_router_log_typed_ex((router), (datatype), _s_data, _s_count,               \
                                 _s_esize, _s_kind, NULL, 0);                            \
    }))

#define seds_router_log_queue(router, datatype, data, count)                            \
    (__extension__({                                                                    \
        const void   *_s_data  = (const void*)(data);                                   \
        size_t        _s_count = (size_t)(count);                                       \
        size_t        _s_esize;                                                         \
        SedsElemKind  _s_kind;                                                          \
        SEDS__KIND_SIZE((data), _s_kind, _s_esize);                                      \
        seds_router_log_typed_ex((router), (datatype), _s_data, _s_count,               \
                                 _s_esize, _s_kind, NULL, 1);                            \
    }))

#define seds_router_log_ts(router, datatype, ts_ms, data, count)                        \
    (__extension__({                                                                    \
        const void   *_s_data  = (const void*)(data);                                   \
        size_t        _s_count = (size_t)(count);                                       \
        size_t        _s_esize;                                                         \
        SedsElemKind  _s_kind;                                                          \
        const uint64_t _s_ts = (uint64_t)(ts_ms);                                       \
        SEDS__KIND_SIZE((data), _s_kind, _s_esize);                                      \
        seds_router_log_typed_ex((router), (datatype), _s_data, _s_count,               \
                                 _s_esize, _s_kind, &_s_ts, 0);                          \
    }))

#define seds_router_log_queue_ts(router, datatype, ts_ms, data, count)                  \
    (__extension__({                                                                    \
        const void   *_s_data  = (const void*)(data);                                   \
        size_t        _s_count = (size_t)(count);                                       \
        size_t        _s_esize;                                                         \
        SedsElemKind  _s_kind;                                                          \
        const uint64_t _s_ts = (uint64_t)(ts_ms);                                       \
        SEDS__KIND_SIZE((data), _s_kind, _s_esize);                                      \
        seds_router_log_typed_ex((router), (datatype), _s_data, _s_count,               \
                                 _s_esize, _s_kind, &_s_ts, 1);                          \
    }))

/* === STRING-SAFE shortcuts (no size mismatch) ===
 * These macros are for NUL-terminated strings (char* / const char*).
 * They compute strlen and call the string-aware EX function which pads/truncates
 * to the schema’s fixed size behind the scenes.
 */
#define seds_router_log_cstr(router, datatype, cstr)                                    \
    (__extension__({                                                                    \
        const char *_s = (const char*)(cstr);                                           \
        seds_router_log_string_ex((router), (datatype), _s, (_s?strlen(_s):0), NULL, 0);\
    }))

#define seds_router_log_cstr_queue(router, datatype, cstr)                              \
    (__extension__({                                                                    \
        const char *_s = (const char*)(cstr);                                           \
        seds_router_log_string_ex((router), (datatype), _s, (_s?strlen(_s):0), NULL, 1);\
    }))

#define seds_router_log_cstr_ts(router, datatype, ts_ms, cstr)                          \
    (__extension__({                                                                    \
        const char *_s = (const char*)(cstr);                                           \
        const uint64_t _s_ts = (uint64_t)(ts_ms);                                       \
        seds_router_log_string_ex((router), (datatype), _s, (_s?strlen(_s):0), &_s_ts, 0);\
    }))

#define seds_router_log_cstr_queue_ts(router, datatype, ts_ms, cstr)                    \
    (__extension__({                                                                    \
        const char *_s = (const char*)(cstr);                                           \
        const uint64_t _s_ts = (uint64_t)(ts_ms);                                       \
        seds_router_log_string_ex((router), (datatype), _s, (_s?strlen(_s):0), &_s_ts, 1);\
    }))

/* Typed extractor unchanged */
#define SEDS__PKT_KIND_SIZE(x, KIND_OUT, SIZE_OUT) SEDS__KIND_SIZE(x, KIND_OUT, SIZE_OUT)

#define seds_pkt_get(pkt, out, count)                                                   \
    (__extension__({                                                                    \
        void        *_s_out   = (void*)(out);                                           \
        size_t       _s_count = (size_t)(count);                                        \
        size_t       _s_esize;                                                          \
        SedsElemKind _s_kind;                                                           \
        SEDS__PKT_KIND_SIZE((out), _s_kind, _s_esize);                                   \
        seds_pkt_get_typed((pkt), _s_out, _s_count, _s_esize, _s_kind);                 \
    }))
#endif /* C11 generic */

#endif /* SEDSPRINTF_C_H */
