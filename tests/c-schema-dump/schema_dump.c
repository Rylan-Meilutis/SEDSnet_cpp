/* Dump the compiled schema catalog and the discovery traffic it produces,
 * through the public C API (sedsnet.h) only, so the same program can be
 * linked against upstream's library and this port's and the outputs diffed
 * byte for byte. See README.md.
 *
 * usage: schema_dump <names.txt>
 *   names.txt: one "E <endpoint name>" or "T <type name>" per line (see
 *   names_from_schema.py). Protocol identities are always dumped.
 *
 * Output: every endpoint and data type definition (id, name, description,
 * link-local, element kind/count/data type/class, fixed size, endpoints,
 * reliable, priority, e2e), then the hex of every frame a router with a
 * fixed clock transmits for a discovery announcement and for the schema
 * advertisement it sends in answer to a peer's schema request. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sedsnet.h"

/* no_std builds take the application's lock; single-threaded here. */
void telemetry_lock(void) {}
void telemetry_unlock(void) {}

static uint64_t g_now = 1000;
static uint64_t now_ms(void *user) {
    (void)user;
    return g_now;
}

static void print_str(const char *p, size_t n) {
    putchar('"');
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)p[i];
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c >= 0x20 && c < 0x7f) putchar(c);
        else printf("\\x%02x", c);
    }
    putchar('"');
}

static void dump_endpoint(uint32_t id) {
    SedsEndpointInfo info;
    memset(&info, 0, sizeof info);
    SedsResult rc = seds_endpoint_get_info(id, &info);
    printf("E %u rc=%d exists=%d", id, (int)rc, (int)info.exists);
    if (rc == SEDS_OK && info.exists) {
        printf(" id=%u name=", info.id);
        print_str(info.name, info.name_len);
        printf(" desc=");
        print_str(info.description, info.description_len);
        printf(" link_local=%d", (int)info.link_local_only);
    }
    putchar('\n');
}

static void dump_type(uint32_t id) {
    uint32_t eps[64];
    SedsDataTypeInfo info;
    memset(&info, 0, sizeof info);
    SedsResult rc = seds_dtype_get_info(id, eps, 64, &info);
    printf("T %u rc=%d exists=%d", id, (int)rc, (int)info.exists);
    if (rc == SEDS_OK && info.exists) {
        printf(" id=%u name=", info.id);
        print_str(info.name, info.name_len);
        printf(" desc=");
        print_str(info.description, info.description_len);
        printf(" static=%d count=%zu dt=%u class=%u reliable=%u priority=%u e2e=%u fixed=%zu eps=[",
               (int)info.is_static, info.element_count, info.message_data_type, info.message_class,
               info.reliable, info.priority, info.e2e_encryption, info.fixed_size);
        for (size_t i = 0; i < info.num_endpoints; ++i) {
            printf("%s%u", i ? "," : "", info.endpoints ? info.endpoints[i] : (i < 64 ? eps[i] : 0));
        }
        printf("] exp_size=%d", (int)seds_dtype_expected_size((SedsDataType)id));
    }
    putchar('\n');
}

/* ---- captured transmissions ---- */

typedef struct {
    uint8_t *bytes;
    size_t len;
} Frame;

typedef struct {
    Frame frames[256];
    size_t count;
} Capture;

static SedsResult capture_tx(const uint8_t *bytes, size_t len, void *user) {
    Capture *cap = (Capture *)user;
    if (cap->count < 256) {
        cap->frames[cap->count].bytes = (uint8_t *)malloc(len ? len : 1);
        memcpy(cap->frames[cap->count].bytes, bytes, len);
        cap->frames[cap->count].len = len;
        cap->count++;
    }
    return SEDS_OK;
}

static void print_and_clear(const char *label, Capture *cap) {
    for (size_t i = 0; i < cap->count; ++i) {
        printf("%s[%zu] len=%zu ", label, i, cap->frames[i].len);
        for (size_t j = 0; j < cap->frames[i].len; ++j) printf("%02x", cap->frames[i].bytes[j]);
        putchar('\n');
        free(cap->frames[i].bytes);
    }
    cap->count = 0;
}

static SedsResult ignore_packet(const SedsPacketView *pkt, void *user) {
    (void)pkt;
    (void)user;
    return SEDS_OK;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <names.txt>\n", argv[0]);
        return 2;
    }
    FILE *names = fopen(argv[1], "r");
    if (!names) {
        perror(argv[1]);
        return 2;
    }

    printf("# protocol identities\n");
    for (uint32_t id = 200; id <= 202; ++id) dump_endpoint(id);
    for (uint32_t id = 0; id <= 18; ++id) dump_type(id);

    printf("# schema\n");
    uint32_t local_eps[64];
    size_t n_local = 0;
    char line[1024];
    while (fgets(line, sizeof line, names)) {
        size_t n = strcspn(line, "\r\n");
        line[n] = '\0';
        if (n < 3 || line[1] != ' ') continue;
        const char *name = line + 2;
        size_t name_len = n - 2;
        if (line[0] == 'E') {
            SedsEndpointInfo info;
            memset(&info, 0, sizeof info);
            SedsResult rc = seds_endpoint_get_info_by_name(name, name_len, &info);
            printf("name E %s rc=%d exists=%d id=%u\n", name, (int)rc, (int)info.exists, info.id);
            if (rc == SEDS_OK && info.exists) {
                dump_endpoint(info.id);
                if (!info.link_local_only && n_local < 64) local_eps[n_local++] = info.id;
            }
        } else if (line[0] == 'T') {
            SedsDataTypeInfo info;
            uint32_t eps[64];
            memset(&info, 0, sizeof info);
            SedsResult rc = seds_dtype_get_info_by_name(name, name_len, eps, 64, &info);
            printf("name T %s rc=%d exists=%d id=%u\n", name, (int)rc, (int)info.exists, info.id);
            if (rc == SEDS_OK && info.exists) dump_type(info.id);
        }
    }
    fclose(names);

    /* Router A owns every non-link-local schema endpoint; B is a bare peer. */
    SedsLocalEndpointDesc handlers[64];
    for (size_t i = 0; i < n_local; ++i) {
        handlers[i].endpoint = local_eps[i];
        handlers[i].packet_handler = ignore_packet;
        handlers[i].packed_handler = NULL;
        handlers[i].user = NULL;
    }
    Capture cap_a = {0}, cap_b = {0};
    SedsRouter *a = seds_router_new(now_ms, NULL, handlers, n_local);
    SedsRouter *b = seds_router_new(now_ms, NULL, NULL, 0);
    if (!a || !b) {
        printf("router_new failed\n");
        return 1;
    }
    printf("sender_a rc=%d\n", (int)seds_router_set_sender_id(a, "NODE_A", 6));
    printf("sender_b rc=%d\n", (int)seds_router_set_sender_id(b, "NODE_B", 6));
    int32_t side_a = seds_router_add_side_packed(a, "LINK", 4, capture_tx, &cap_a, false);
    int32_t side_b = seds_router_add_side_packed(b, "LINK", 4, capture_tx, &cap_b, false);
    printf("sides %d %d\n", (int)side_a, (int)side_b);

    printf("# announce\n");
    printf("announce rc=%d\n", (int)seds_router_announce_discovery(a));
    printf("process rc=%d\n", (int)seds_router_process_all_queues(a));
    print_and_clear("A", &cap_a);

    printf("# schema request\n");
    g_now += 10;
    printf("request rc=%d\n", (int)seds_router_request_schema(b));
    printf("process rc=%d\n", (int)seds_router_process_all_queues(b));
    /* Deliver B's frames to A, then let A answer. */
    for (int round = 0; round < 8; ++round) {
        size_t b_frames = cap_b.count;
        for (size_t i = 0; i < cap_b.count; ++i) {
            printf("rx_a rc=%d\n", (int)seds_router_receive_packed_from_side(a, (uint32_t)side_a,
                                                                             cap_b.frames[i].bytes,
                                                                             cap_b.frames[i].len));
        }
        print_and_clear("B", &cap_b);
        g_now += 10;
        printf("process rc=%d\n", (int)seds_router_process_all_queues(a));
        size_t a_frames = cap_a.count;
        for (size_t i = 0; i < cap_a.count; ++i) {
            printf("rx_b rc=%d\n", (int)seds_router_receive_packed_from_side(b, (uint32_t)side_b,
                                                                             cap_a.frames[i].bytes,
                                                                             cap_a.frames[i].len));
        }
        print_and_clear("A", &cap_a);
        printf("process rc=%d\n", (int)seds_router_process_all_queues(b));
        if (a_frames == 0 && b_frames == 0 && cap_b.count == 0) break;
    }

    seds_router_free(a);
    seds_router_free(b);
    return 0;
}
