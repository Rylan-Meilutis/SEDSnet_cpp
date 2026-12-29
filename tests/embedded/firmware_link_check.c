/* A firmware-shaped C program that links SEDSnet for a bare-metal target and
 * provides only what upstream's embedded staticlib needs from a board:
 *
 *   telemetryMalloc / telemetryFree   allocator (src/embedded_alloc.rs)
 *   telemetry_panic_hook              panic report, then SEDSnet halts
 *   telemetry_lock / telemetry_unlock critical section (src/lock.rs)
 *   seds_error_msg                    error text sink (src/router/logging.rs)
 *
 * plus the C runtime (newlib with --specs=nosys.specs syscall stubs). Any
 * other undefined symbol fails the link. Like upstream's
 * tests/c-link/feature_link_check.c it also calls the C functions each
 * optional feature declares, so a declaration without a built definition
 * fails too. scripts/check_embedded.sh links this same file against the C++
 * library and against upstream's Rust staticlib to compare their size.
 *
 * It is a link check, not a test: nothing here runs on the build machine. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sedsnet.h"

/* ---- board hooks ------------------------------------------------------ */

static volatile uint32_t g_lock_depth;
static volatile size_t g_heap_live;

void *telemetryMalloc(size_t size) {
    void *p = malloc(size);
    if (p != NULL) g_heap_live += 1;
    return p;
}

void telemetryFree(void *ptr) {
    if (ptr != NULL) g_heap_live -= 1;
    free(ptr);
}

void telemetry_panic_hook(const uint8_t *msg, size_t len) {
    (void)msg;
    (void)len;
    for (;;) {
    }
}

void telemetry_lock(void) { g_lock_depth += 1; }
void telemetry_unlock(void) { g_lock_depth -= 1; }

void seds_error_msg(const uint8_t *msg, size_t len) {
    (void)msg;
    (void)len;
}

/* ---- application ------------------------------------------------------ */

static volatile uint64_t g_now_ms;
static uint8_t g_last_frame[256];
static volatile size_t g_last_len;

static uint64_t now_ms(void *user) {
    (void)user;
    return g_now_ms;
}

static SedsResult radio_tx(const uint8_t *bytes, size_t len, void *user) {
    (void)user;
    if (len > sizeof(g_last_frame)) len = sizeof(g_last_frame);
    memcpy(g_last_frame, bytes, len);
    g_last_len = len;
    return SEDS_OK;
}

static volatile uint32_t g_rx_count;

static SedsResult on_packet(const SedsPacketView *pkt, void *user) {
    (void)pkt;
    (void)user;
    g_rx_count += 1;
    return SEDS_OK;
}

int main(void) {
    uint32_t endpoint = 0, ty = 0;
    if (seds_endpoint_identity("GROUND_STATION", 14, &endpoint) != SEDS_OK) return 1;
    if (seds_dtype_identity("GPS_DATA", 8, &ty) != SEDS_OK) return 1;
    if (seds_endpoint_register(endpoint, "GROUND_STATION", 14, false) != SEDS_OK) return 1;
    /* Static 3 x Float32 (data type 1), class Data (0), unreliable, priority 10. */
    if (seds_dtype_register(ty, "GPS_DATA", 8, true, 3, 1, 0, 0, 10, &endpoint, 1) != SEDS_OK) return 1;

    SedsLocalEndpointDesc handlers[1] = {{endpoint, on_packet, NULL, NULL}};
    SedsRouter *router = seds_router_new(now_ms, NULL, handlers, 1);
    if (router == NULL) return 1;
    int32_t side = seds_router_add_side_packed(router, "RADIO", 5, radio_tx, NULL, true);
    if (side < 0) return 1;

    const float fix[3] = {41.0f, -87.5f, 180.25f};
    (void)seds_router_log_typed_ex(router, ty, fix, 3, sizeof(float), SEDS_EK_FLOAT, NULL, 0);
    (void)seds_router_log_f32(router, ty, fix, 3);
    for (int i = 0; i < 10; ++i) {
        g_now_ms += 100;
        (void)seds_router_periodic(router, 5);
        (void)seds_router_process_all_queues_with_timeout(router, 5);
    }
    if (g_last_len > 0) {
        (void)seds_router_receive_packed_from_side(router, (uint32_t)side, g_last_frame, g_last_len);
    }

#if defined(SEDS_ENABLE_FEC)
    SedsFecParams fec;
    if (seds_fec_params_for_link(64, false, &fec) == SEDS_OK) (void)seds_router_set_side_fec(router, (uint32_t)side, &fec);
    SedsFecDecoder *dec = seds_fec_decoder_new(4);
    if (dec != NULL) seds_fec_decoder_free(dec);
#endif
#if defined(SEDS_ENABLE_COMPACT_BUNDLE)
    (void)seds_compact_bundle_frame_ok(g_last_frame, g_last_len);
#endif
#if defined(SEDS_ENABLE_BATCH_DELTA)
    (void)seds_router_flush_side_batches(router);
    (void)seds_router_next_batch_deadline_ms(router);
#endif
#if defined(SEDS_ENABLE_ZSTD_WORKSPACE)
    size_t zdec = 0, zenc = 0;
    if (seds_zstd_workspace_sizes(true, true, 11, &zdec, &zenc) == 0) (void)seds_init_zstd_workspace(true, false, 11);
    seds_release_zstd_workspace();
#endif

    seds_router_free(router);
    return (int)g_rx_count;
}
