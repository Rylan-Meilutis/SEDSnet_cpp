/* Scriptable SEDSnet node for live interoperability tests.
 *
 * Written only against C-Headers/sedsnet.h (plain C11 plus POSIX getline),
 * so the same source links against the upstream Rust static library or the
 * C++ port. One process is one node: the schema registry, keyring, boot epoch
 * and runtime tuning are process-wide in the C ABI, so nodes never share a
 * process.
 *
 * Protocol: one command per stdin line, whitespace-separated tokens. Every
 * command ends with exactly one status line ". <code>" (0 = SEDS_OK, negative
 * = SedsResult, positive = a command-specific count). Before it, the command
 * may print event lines:
 *
 *   tx <side> <hex> [p=<prio>]          a frame the node transmitted
 *   deliver <ep> <type> <sender> <host> <ts> <epoch> <payload-hex>
 *   p2p <src-host> <src-addr> <sport> <dport> <hex>
 *   stream <kind> <id> <peer-id> <seq> <host> <addr> <lport> <pport> <hex>
 *   nvupdate <type> <sender> <host> <ts> <epoch> <hex>
 *   val <key> <value...>                 query results
 *
 * Time is virtual: the router clock (SedsNowMsFn) and the microsecond clock
 * (seds_set_clock_us) both read `now_ms`, which only `advance`/`time` move.
 * See tests/interop/README.md for the command list. */
#define _POSIX_C_SOURCE 200809L

#include "sedsnet.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(SEDS_ENABLE_COMPACT_BUNDLE) && SEDS_ENABLE_COMPACT_BUNDLE
#define NODE_HAVE_BUNDLE 1
#else
#define NODE_HAVE_BUNDLE 0
#endif
#if defined(SEDS_ENABLE_BATCH_DELTA) && SEDS_ENABLE_BATCH_DELTA
#define NODE_HAVE_BATCH 1
#else
#define NODE_HAVE_BATCH 0
#endif
#if defined(SEDS_ENABLE_FEC) && SEDS_ENABLE_FEC
#define NODE_HAVE_FEC 1
#else
#define NODE_HAVE_FEC 0
#endif
#if (defined(SEDS_ENABLE_FEC) && SEDS_ENABLE_FEC) || (defined(SEDS_ENABLE_FEC_DECODE) && SEDS_ENABLE_FEC_DECODE)
#define NODE_HAVE_FEC_DECODE 1
#else
#define NODE_HAVE_FEC_DECODE 0
#endif

#define MAX_TOKENS 64
#define MAX_SIDES 16
#define MAX_HANDLERS 16
#define MAX_NAME 64
#define MAX_NODE_TABLE 32
#define BUNDLE_BUF 16384
#define BUNDLE_MAX_FRAMES 128

/* ------------------------------------------------------------------ state */

static uint64_t now_ms = 0;

static SedsRouter *router = NULL;
static SedsRelay *relay = NULL;
static char node_name[MAX_NAME] = "NODE";

typedef struct Side {
    bool used;
    char name[MAX_NAME];
    int32_t id;
    bool blocked; /* TX callback refuses with SEDS_IO */
#if NODE_HAVE_BUNDLE
    /* Compact-bundle writer: frames handed to the side wait here until the
     * end of the command (one "radio turn"), then go out packed in bundles of
     * at most bundle_budget bytes. */
    size_t bundle_budget;
    bool record_crc;
    uint8_t pend[BUNDLE_BUF];
    size_t pend_len;
    uint16_t offs[BUNDLE_MAX_FRAMES];
    uint16_t lens[BUNDLE_MAX_FRAMES];
    size_t npend;
#endif
} Side;

static Side sides[MAX_SIDES];

typedef struct Handler {
    uint32_t endpoint;
    char name[MAX_NAME];
} Handler;

static Handler handlers[MAX_HANDLERS];
static size_t handler_count = 0;

#if NODE_HAVE_BUNDLE
static char *node_table_storage[MAX_NODE_TABLE];
static size_t node_table_count = 0;
#endif

/* --------------------------------------------------------------- helpers */

static uint64_t node_clock(void *user)
{
    (void)user;
    return now_ms;
}

static uint64_t node_clock_us(void)
{
    return now_ms * 1000ULL;
}

static void print_hex(const uint8_t *bytes, size_t len)
{
    static const char digits[] = "0123456789abcdef";
    if (len == 0) {
        fputc('-', stdout);
        return;
    }
    for (size_t i = 0; i < len; ++i) {
        fputc(digits[bytes[i] >> 4], stdout);
        fputc(digits[bytes[i] & 0xF], stdout);
    }
}

static void print_text(const char *text, size_t len)
{
    /* Names never contain whitespace in the tests; guard anyway. */
    if (len == 0 || text == NULL) {
        fputc('-', stdout);
        return;
    }
    for (size_t i = 0; i < len; ++i) {
        char c = text[i];
        fputc((c == ' ' || c == '\n' || c == '\t' || c == '\r') ? '_' : c, stdout);
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode hex ("-" = empty) into a malloc'd buffer. Returns false if malformed. */
static bool unhex(const char *text, uint8_t **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    if (text == NULL) return false;
    if (strcmp(text, "-") == 0) {
        *out = (uint8_t *)malloc(1);
        return *out != NULL;
    }
    size_t n = strlen(text);
    if (n % 2 != 0) return false;
    uint8_t *buf = (uint8_t *)malloc(n / 2 ? n / 2 : 1);
    if (!buf) return false;
    for (size_t i = 0; i < n / 2; ++i) {
        int hi = hexval(text[2 * i]), lo = hexval(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            free(buf);
            return false;
        }
        buf[i] = (uint8_t)((hi << 4) | lo);
    }
    *out = buf;
    *out_len = n / 2;
    return true;
}

static uint64_t parse_u64(const char *s)
{
    return s ? strtoull(s, NULL, 0) : 0;
}

static int64_t parse_i64(const char *s)
{
    return s ? strtoll(s, NULL, 0) : 0;
}

/* "key=value" option lookup among tokens[from..]. */
static const char *opt(char **tok, int ntok, int from, const char *key)
{
    size_t klen = strlen(key);
    for (int i = from; i < ntok; ++i) {
        if (strncmp(tok[i], key, klen) == 0 && tok[i][klen] == '=') {
            return tok[i] + klen + 1;
        }
    }
    return NULL;
}

static uint64_t opt_u64(char **tok, int ntok, int from, const char *key, uint64_t dflt)
{
    const char *v = opt(tok, ntok, from, key);
    return v ? parse_u64(v) : dflt;
}

static Side *side_by_name(const char *name)
{
    for (int i = 0; i < MAX_SIDES; ++i) {
        if (sides[i].used && strcmp(sides[i].name, name) == 0) return &sides[i];
    }
    return NULL;
}

/* Side id from a side name (or a decimal id). -1 when unknown. */
static int32_t side_id(const char *name)
{
    if (!name) return -1;
    if (strcmp(name, "local") == 0) return -1;
    Side *s = side_by_name(name);
    if (s) return s->id;
    char *end = NULL;
    long v = strtol(name, &end, 10);
    return (end && *end == '\0') ? (int32_t)v : -1;
}

static bool type_id(const char *name, uint32_t *out)
{
    if (!name) return false;
    SedsDataTypeInfo info;
    memset(&info, 0, sizeof info);
    if (seds_dtype_get_info_by_name(name, strlen(name), NULL, 0, &info) == SEDS_OK && info.exists) {
        *out = info.id;
        return true;
    }
    char *end = NULL;
    unsigned long v = strtoul(name, &end, 0);
    if (end && *end == '\0') {
        *out = (uint32_t)v;
        return true;
    }
    return false;
}

static bool endpoint_id(const char *name, uint32_t *out)
{
    if (!name) return false;
    SedsEndpointInfo info;
    memset(&info, 0, sizeof info);
    if (seds_endpoint_get_info_by_name(name, strlen(name), &info) == SEDS_OK && info.exists) {
        *out = info.id;
        return true;
    }
    char *end = NULL;
    unsigned long v = strtoul(name, &end, 0);
    if (end && *end == '\0') {
        *out = (uint32_t)v;
        return true;
    }
    return false;
}

static const char *type_label(uint32_t ty, char *buf, size_t cap)
{
    SedsDataTypeInfo info;
    memset(&info, 0, sizeof info);
    if (seds_dtype_get_info(ty, NULL, 0, &info) == SEDS_OK && info.exists && info.name_len > 0 &&
        info.name_len < cap) {
        memcpy(buf, info.name, info.name_len);
        buf[info.name_len] = '\0';
    } else {
        snprintf(buf, cap, "%" PRIu32, ty);
    }
    return buf;
}

static void print_packet(const char *tag, const char *extra, const SedsPacketView *pkt)
{
    char tybuf[MAX_NAME];
    fputs(tag, stdout);
    if (extra) {
        fputc(' ', stdout);
        fputs(extra, stdout);
    }
    fprintf(stdout, " %s ", type_label(pkt->ty, tybuf, sizeof tybuf));
    print_text(pkt->sender, pkt->sender_len);
    /* Remote senders may arrive as a compact address ("@addr:N"); resolve it
     * through discovery so tests can name the origin. */
    char host[MAX_NAME];
    host[0] = '\0';
    static const char prefix[] = "@addr:";
    if (router && pkt->sender_len > sizeof prefix - 1 && memcmp(pkt->sender, prefix, sizeof prefix - 1) == 0) {
        char num[24];
        size_t n = pkt->sender_len - (sizeof prefix - 1);
        if (n < sizeof num) {
            memcpy(num, pkt->sender + sizeof prefix - 1, n);
            num[n] = '\0';
            int32_t rc = seds_router_resolve_address_hostname(router, (uint32_t)strtoul(num, NULL, 10), host,
                                                              sizeof host);
            if (rc < 0 || rc > (int32_t)sizeof host) host[0] = '\0';
        }
    } else if (pkt->sender_len < sizeof host) {
        memcpy(host, pkt->sender, pkt->sender_len);
        host[pkt->sender_len] = '\0';
    }
    fputc(' ', stdout);
    print_text(host, strlen(host));
    fprintf(stdout, " %" PRIu64 " %u ", pkt->timestamp, (unsigned)pkt->time_epoch);
    print_hex(pkt->payload, pkt->payload_len);
    fputc('\n', stdout);
}

/* JSON exports are one line on stdout. */
static void print_json_line(const char *key, const char *json)
{
    fprintf(stdout, "val %s ", key);
    for (const char *p = json; *p; ++p) {
        fputc((*p == '\n' || *p == '\r') ? ' ' : *p, stdout);
    }
    fputc('\n', stdout);
}

/* ------------------------------------------------------------- callbacks */

static void emit_frame(const Side *s, const uint8_t *bytes, size_t len)
{
    fprintf(stdout, "tx %s ", s->name);
    print_hex(bytes, len);
    fputc('\n', stdout);
}

#if NODE_HAVE_BUNDLE
static void flush_bundle_side(Side *s);
#endif

static SedsResult side_tx(const uint8_t *bytes, size_t len, void *user)
{
    Side *s = (Side *)user;
    if (s->blocked) return SEDS_IO;
#if NODE_HAVE_BUNDLE
    if (s->bundle_budget > 0) {
        if (s->npend == BUNDLE_MAX_FRAMES || s->pend_len + len > sizeof s->pend) flush_bundle_side(s);
        if (len <= sizeof s->pend) {
            memcpy(s->pend + s->pend_len, bytes, len);
            s->offs[s->npend] = (uint16_t)s->pend_len;
            s->lens[s->npend] = (uint16_t)len;
            s->pend_len += len;
            s->npend++;
            return SEDS_OK;
        }
    }
#endif
    emit_frame(s, bytes, len);
    return SEDS_OK;
}

static SedsResult side_tx_prio(const uint8_t *bytes, size_t len, uint8_t priority, void *user)
{
    Side *s = (Side *)user;
    if (s->blocked) return SEDS_IO;
    fprintf(stdout, "tx %s ", s->name);
    print_hex(bytes, len);
    fprintf(stdout, " p=%u\n", (unsigned)priority);
    return SEDS_OK;
}

static SedsResult on_deliver(const SedsPacketView *pkt, void *user)
{
    const Handler *h = (const Handler *)user;
    print_packet("deliver", h->name, pkt);
    return SEDS_OK;
}

static SedsResult on_nv_update(const SedsPacketView *pkt, void *user)
{
    (void)user;
    print_packet("nvupdate", NULL, pkt);
    return SEDS_OK;
}

static SedsResult on_p2p(const SedsP2pMessageView *msg, void *user)
{
    (void)user;
    fputs("p2p ", stdout);
    print_text(msg->source_hostname, msg->source_hostname_len);
    fprintf(stdout, " %" PRIu32 " %u %u ", msg->source_address, (unsigned)msg->source_port,
            (unsigned)msg->destination_port);
    print_hex(msg->payload, msg->payload_len);
    fputc('\n', stdout);
    return SEDS_OK;
}

static SedsResult on_stream(const SedsP2pStreamEventView *ev, void *user)
{
    (void)user;
    fprintf(stdout, "stream %u %" PRIu32 " %" PRIu32 " %" PRIu32 " ", (unsigned)ev->kind, ev->stream_id,
            ev->peer_stream_id, ev->sequence);
    print_text(ev->peer_hostname, ev->peer_hostname_len);
    fprintf(stdout, " %" PRIu32 " %u %u ", ev->peer_address, (unsigned)ev->local_port, (unsigned)ev->peer_port);
    print_hex(ev->payload, ev->payload_len);
    fputc('\n', stdout);
    return SEDS_OK;
}

#if NODE_HAVE_BUNDLE
static SedsResult print_frame_cb(const uint8_t *bytes, size_t len, void *user)
{
    fprintf(stdout, "val %s ", (const char *)user);
    print_hex(bytes, len);
    fputc('\n', stdout);
    return SEDS_OK;
}
#endif

#if NODE_HAVE_BUNDLE
#if NODE_HAVE_FEC
static SedsResult emit_repair_cb(const uint8_t *bytes, size_t len, void *user)
{
    emit_frame((const Side *)user, bytes, len);
    return SEDS_OK;
}
#endif

/* Write one on-air frame of a bundle side and FEC-protect it (the router does
 * not protect what a bundle writer sends; the writer does). */
static void write_turn_frame(Side *s, const uint8_t *bytes, size_t len)
{
    emit_frame(s, bytes, len);
#if NODE_HAVE_FEC
    if (router) (void)seds_router_fec_protect_frame(router, (uint32_t)s->id, bytes, len, emit_repair_cb, s);
#endif
}

/* End of a radio turn: pack waiting frames, most urgent first. */
static void flush_bundle_side(Side *s)
{
    if (s->npend == 0) return;
    size_t n = s->npend;
    int32_t prio[BUNDLE_MAX_FRAMES];
    uint16_t offs[BUNDLE_MAX_FRAMES], lens[BUNDLE_MAX_FRAMES];
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t *f = s->pend + s->offs[i];
        if (seds_compact_bundle_frame_ok(f, s->lens[i]) != 1) {
            write_turn_frame(s, f, s->lens[i]); /* not bundleable: standalone */
            continue;
        }
        int32_t p = seds_frame_priority(f, s->lens[i]);
        size_t j = m;
        while (j > 0 && prio[j - 1] < p) { /* stable, descending priority */
            prio[j] = prio[j - 1];
            offs[j] = offs[j - 1];
            lens[j] = lens[j - 1];
            --j;
        }
        prio[j] = p;
        offs[j] = s->offs[i];
        lens[j] = s->lens[i];
        ++m;
    }
    uint8_t out[BUNDLE_BUF];
    for (size_t i = 0; i < m;) {
        size_t packed = 0;
        int32_t len = seds_compact_bundle_pack_budget(s->pend, offs + i, lens + i, m - i, s->bundle_budget,
                                                      s->record_crc, out, sizeof out, &packed);
        if (len > 0 && packed > 0) {
            write_turn_frame(s, out, (size_t)len);
            i += packed;
        } else {
            write_turn_frame(s, s->pend + offs[i], lens[i]); /* larger than the budget */
            i += 1;
        }
    }
    s->npend = 0;
    s->pend_len = 0;
#if NODE_HAVE_FEC
    if (router) (void)seds_router_fec_flush_side(router, (uint32_t)s->id, false, emit_repair_cb, s);
#endif
}
#endif

static void end_of_turn(void)
{
#if NODE_HAVE_BUNDLE
    for (int i = 0; i < MAX_SIDES; ++i) {
        if (sides[i].used && sides[i].bundle_budget > 0) flush_bundle_side(&sides[i]);
    }
#endif
}

/* -------------------------------------------------------------- commands */

#define NEED_ROUTER()                         \
    do {                                      \
        if (!router) return SEDS_BAD_ARG;     \
    } while (0)
#define NEED_ARGS(n)                          \
    do {                                      \
        if (ntok < (n)) return SEDS_BAD_ARG;  \
    } while (0)

static Side *alloc_side(const char *name)
{
    if (side_by_name(name)) return NULL;
    for (int i = 0; i < MAX_SIDES; ++i) {
        if (!sides[i].used) {
            memset(&sides[i], 0, sizeof sides[i]);
            sides[i].used = true;
            snprintf(sides[i].name, sizeof sides[i].name, "%s", name);
            sides[i].id = -1;
            return &sides[i];
        }
    }
    return NULL;
}

/* side NAME [kind=packed|small|profile] [reliable=0|1] [mfb=N] [profile=0..3]
 *      [target=N] [templates=N] [prio=0|1] */
static int64_t cmd_side(char **tok, int ntok)
{
    NEED_ARGS(2);
    if (!router && !relay) return SEDS_BAD_ARG;
    Side *s = alloc_side(tok[1]);
    if (!s) return SEDS_BAD_ARG;
    const char *kind = opt(tok, ntok, 2, "kind");
    bool reliable = opt_u64(tok, ntok, 2, "reliable", 0) != 0;
    size_t mfb = (size_t)opt_u64(tok, ntok, 2, "mfb", 0);
    SedsSideTransportProfile profile = (SedsSideTransportProfile)opt_u64(tok, ntok, 2, "profile", 0);
    size_t target = (size_t)opt_u64(tok, ntok, 2, "target", 0);
    size_t templates = (size_t)opt_u64(tok, ntok, 2, "templates", 0);
    bool with_prio = opt_u64(tok, ntok, 2, "prio", 0) != 0;
    size_t nlen = strlen(s->name);
    int32_t id;
    if (!kind || strcmp(kind, "packed") == 0) {
        id = router ? seds_router_add_side_packed(router, s->name, nlen, side_tx, s, reliable)
                    : seds_relay_add_side_packed(relay, s->name, nlen, side_tx, s, reliable);
    } else if (strcmp(kind, "small") == 0) {
        id = router ? seds_router_add_side_packed_small_packets(router, s->name, nlen, side_tx, s, reliable, mfb)
                    : seds_relay_add_side_packed_small_packets(relay, s->name, nlen, side_tx, s, reliable, mfb);
    } else if (strcmp(kind, "profile") == 0) {
        if (router && with_prio) {
            id = seds_router_add_side_packed_profile_with_priority(router, s->name, nlen, side_tx_prio, s, reliable,
                                                                   profile, mfb, target, templates);
        } else if (router) {
            id = seds_router_add_side_packed_profile(router, s->name, nlen, side_tx, s, reliable, profile, mfb,
                                                     target, templates);
        } else {
            id = seds_relay_add_side_packed_profile(relay, s->name, nlen, side_tx, s, reliable, profile, mfb, target,
                                                    templates);
        }
    } else {
        id = SEDS_BAD_ARG;
    }
    if (id < 0) {
        s->used = false;
        return id;
    }
    s->id = id;
    return id;
}

static int64_t cmd_router(char **tok, int ntok)
{
    if (router || relay) return SEDS_BAD_ARG;
    const char *name = opt(tok, ntok, 1, "name");
    if (name) snprintf(node_name, sizeof node_name, "%s", name);
    uint8_t e2e = (uint8_t)opt_u64(tok, ntok, 1, "e2e", SEDS_ROUTER_E2E_DISABLED);
    uint32_t key = (uint32_t)opt_u64(tok, ntok, 1, "key", 0);
    const char *eps = opt(tok, ntok, 1, "eps");
    SedsLocalEndpointDesc descs[MAX_HANDLERS];
    handler_count = 0;
    if (eps && *eps) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", eps);
        for (char *save = NULL, *p = strtok_r(buf, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
            if (handler_count >= MAX_HANDLERS) return SEDS_BAD_ARG;
            Handler *h = &handlers[handler_count];
            if (!endpoint_id(p, &h->endpoint)) return SEDS_INVALID_TYPE;
            snprintf(h->name, sizeof h->name, "%s", p);
            handler_count++;
        }
    }
    for (size_t i = 0; i < handler_count; ++i) {
        descs[i].endpoint = handlers[i].endpoint;
        descs[i].packet_handler = on_deliver;
        descs[i].packed_handler = NULL;
        descs[i].user = &handlers[i];
    }
    if (opt(tok, ntok, 1, "budget")) {
        SedsRuntimeMemoryConfig mem;
        memset(&mem, 0, sizeof mem);
        mem.max_queue_budget = (size_t)opt_u64(tok, ntok, 1, "budget", 0);
        mem.max_recent_rx_ids = (size_t)opt_u64(tok, ntok, 1, "recent", 256);
        mem.starting_queue_size = (size_t)opt_u64(tok, ntok, 1, "start", 64);
        mem.queue_grow_step = 2.0;
        router = seds_router_new_with_memory(node_clock, NULL, descs, handler_count, e2e, key, &mem);
    } else if (e2e != SEDS_ROUTER_E2E_DISABLED || key != 0) {
        router = seds_router_new_ex(node_clock, NULL, descs, handler_count, e2e, key);
    } else {
        router = seds_router_new(node_clock, NULL, descs, handler_count);
    }
    if (!router) return SEDS_ERR;
    return seds_router_set_sender_id(router, node_name, strlen(node_name));
}

static int64_t cmd_relay(char **tok, int ntok)
{
    if (router || relay) return SEDS_BAD_ARG;
    const char *name = opt(tok, ntok, 1, "name");
    if (name) snprintf(node_name, sizeof node_name, "%s", name);
    relay = seds_relay_new(node_clock, NULL);
    if (!relay) return SEDS_ERR;
    return seds_relay_set_sender_id(relay, node_name, strlen(node_name));
}

static int64_t cmd_endpoint(char **tok, int ntok)
{
    NEED_ARGS(2);
    uint32_t id = 0;
    SedsResult rc = seds_endpoint_identity(tok[1], strlen(tok[1]), &id);
    if (rc != SEDS_OK) return rc;
    const char *given = opt(tok, ntok, 2, "id");
    if (given) id = (uint32_t)parse_u64(given);
    bool link_local = opt_u64(tok, ntok, 2, "link_local", 0) != 0;
    const char *desc = opt(tok, ntok, 2, "desc");
    rc = seds_endpoint_register_ex(id, tok[1], strlen(tok[1]), desc, desc ? strlen(desc) : 0, link_local);
    return rc == SEDS_OK ? (int64_t)id : rc;
}

/* dtype NAME eps=A,B [static=1] [count=N] [mdt=N] [class=N] [reliable=N]
 *       [prio=N] [e2e=N] [id=N] */
static int64_t cmd_dtype(char **tok, int ntok)
{
    NEED_ARGS(2);
    uint32_t id = 0;
    SedsResult rc = seds_dtype_identity(tok[1], strlen(tok[1]), &id);
    if (rc != SEDS_OK) return rc;
    const char *given = opt(tok, ntok, 2, "id");
    if (given) id = (uint32_t)parse_u64(given);
    uint32_t eps[16];
    size_t neps = 0;
    const char *eplist = opt(tok, ntok, 2, "eps");
    if (eplist && *eplist) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", eplist);
        for (char *save = NULL, *p = strtok_r(buf, ",", &save); p && neps < 16; p = strtok_r(NULL, ",", &save)) {
            if (!endpoint_id(p, &eps[neps])) return SEDS_INVALID_TYPE;
            neps++;
        }
    }
    rc = seds_dtype_register(id, tok[1], strlen(tok[1]), opt_u64(tok, ntok, 2, "static", 1) != 0,
                             (size_t)opt_u64(tok, ntok, 2, "count", 1), (uint8_t)opt_u64(tok, ntok, 2, "mdt", 2),
                             (uint8_t)opt_u64(tok, ntok, 2, "class", 0), (uint8_t)opt_u64(tok, ntok, 2, "reliable", 0),
                             (uint8_t)opt_u64(tok, ntok, 2, "prio", 0), eps, neps);
    if (rc != SEDS_OK) return rc;
    if (opt(tok, ntok, 2, "e2e")) {
        rc = seds_dtype_set_e2e_encryption_policy(id, (uint8_t)opt_u64(tok, ntok, 2, "e2e", 0));
        if (rc != SEDS_OK) return rc;
    }
    return (int64_t)id;
}

static int64_t cmd_schema(char **tok, int ntok)
{
    NEED_ARGS(2);
    return seds_schema_register_json_file(tok[1], strlen(tok[1]));
}

static int64_t cmd_typeinfo(char **tok, int ntok)
{
    NEED_ARGS(2);
    uint32_t eps[16];
    SedsDataTypeInfo info;
    memset(&info, 0, sizeof info);
    SedsResult rc = seds_dtype_get_info_by_name(tok[1], strlen(tok[1]), eps, 16, &info);
    if (rc != SEDS_OK) return rc;
    if (!info.exists) return SEDS_INVALID_TYPE;
    fprintf(stdout, "val typeinfo id=%" PRIu32 " static=%d count=%zu mdt=%u class=%u reliable=%u prio=%u e2e=%u "
                    "size=%zu eps=",
            info.id, info.is_static ? 1 : 0, info.element_count, info.message_data_type, info.message_class,
            info.reliable, info.priority, info.e2e_encryption, info.fixed_size);
    for (size_t i = 0; i < info.num_endpoints && i < 16; ++i) {
        fprintf(stdout, "%s%" PRIu32, i ? "," : "", eps[i]);
    }
    fputc('\n', stdout);
    return (int64_t)info.id;
}

static int64_t cmd_identity(char **tok, int ntok)
{
    NEED_ARGS(3);
    uint32_t id = 0;
    SedsResult rc = strcmp(tok[1], "endpoint") == 0 ? seds_endpoint_identity(tok[2], strlen(tok[2]), &id)
                                                    : seds_dtype_identity(tok[2], strlen(tok[2]), &id);
    if (rc != SEDS_OK) return rc;
    fprintf(stdout, "val identity %" PRIu32 "\n", id);
    return (int64_t)id;
}

/* tuning key=value ...; prints the resulting config. */
static int64_t cmd_tuning(char **tok, int ntok)
{
    SedsRuntimeTuningConfig t;
    SedsResult rc = seds_get_runtime_tuning_config(&t);
    if (rc != SEDS_OK) return rc;
#define TUNE(field, type)                                         \
    do {                                                          \
        const char *v_ = opt(tok, ntok, 1, #field);               \
        if (v_) t.field = (type)parse_u64(v_);                    \
    } while (0)
    TUNE(payload_compress_threshold, size_t);
    TUNE(static_string_length, size_t);
    TUNE(static_hex_length, size_t);
    TUNE(string_precision, size_t);
    TUNE(max_handler_retries, size_t);
    TUNE(reliable_retransmit_ms, uint32_t);
    TUNE(reliable_max_retries, uint32_t);
    TUNE(reliable_max_pending, size_t);
    TUNE(reliable_max_return_routes, size_t);
    TUNE(reliable_max_end_to_end_pending, size_t);
    TUNE(reliable_max_end_to_end_ack_cache, size_t);
    TUNE(batch_max_delay_ms, uint32_t);
    TUNE(batch_bypass_priority, uint32_t);
    TUNE(batch_max_bytes, size_t);
    TUNE(batch_zstd_min_items, size_t);
#undef TUNE
    if (ntok > 1) {
        rc = seds_set_runtime_tuning_config(&t);
        if (rc != SEDS_OK) return rc;
        rc = seds_get_runtime_tuning_config(&t);
        if (rc != SEDS_OK) return rc;
    }
    fprintf(stdout,
            "val tuning compress=%zu retransmit_ms=%" PRIu32 " max_retries=%" PRIu32 " batch_delay=%" PRIu32
            " batch_bypass=%" PRIu32 " batch_bytes=%zu batch_zstd=%zu\n",
            t.payload_compress_threshold, t.reliable_retransmit_ms, t.reliable_max_retries, t.batch_max_delay_ms,
            t.batch_bypass_priority, t.batch_max_bytes, t.batch_zstd_min_items);
    return SEDS_OK;
}

static int64_t cmd_key(char **tok, int ntok)
{
    NEED_ARGS(3);
    uint8_t *key = NULL;
    size_t len = 0;
    if (!unhex(tok[2], &key, &len)) return SEDS_BAD_ARG;
    SedsResult rc = seds_crypto_register_software_key((uint32_t)parse_u64(tok[1]), key, len);
    free(key);
    return rc;
}

static int64_t cmd_node_table(char **tok, int ntok)
{
#if NODE_HAVE_BUNDLE
    for (size_t i = 0; i < node_table_count; ++i) free(node_table_storage[i]);
    node_table_count = 0;
    for (int i = 1; i < ntok && node_table_count < MAX_NODE_TABLE; ++i) {
        node_table_storage[node_table_count++] = strdup(tok[i]);
    }
    return seds_set_node_table((const char *const *)node_table_storage, node_table_count);
#else
    (void)tok;
    (void)ntok;
    return SEDS_INVALID_TYPE;
#endif
}

/* Log bytes: log TYPE HEX [ts=N] [queue=1] */
static int64_t cmd_log(char **tok, int ntok)
{
    NEED_ROUTER();
    NEED_ARGS(3);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    uint8_t *data = NULL;
    size_t len = 0;
    if (!unhex(tok[2], &data, &len)) return SEDS_BAD_ARG;
    const char *ts = opt(tok, ntok, 3, "ts");
    uint64_t tsv = ts ? parse_u64(ts) : 0;
    int queue = (int)opt_u64(tok, ntok, 3, "queue", 0);
    SedsResult rc = seds_router_log_bytes_ex(router, ty, data, len, ts ? &tsv : NULL, queue);
    free(data);
    return rc;
}

/* log_typed TYPE u8|u16|u32|u64|i8|i16|i32|i64|f32|f64 v1,v2,... [ts=N] [queue=1] */
static int64_t cmd_log_typed(char **tok, int ntok)
{
    NEED_ROUTER();
    NEED_ARGS(4);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    const char *k = tok[2];
    SedsElemKind kind = k[0] == 'f' ? SEDS_EK_FLOAT : (k[0] == 'i' ? SEDS_EK_SIGNED : SEDS_EK_UNSIGNED);
    size_t bits = (size_t)strtoul(k + 1, NULL, 10);
    size_t esz = bits / 8;
    if (esz == 0 || esz > 8) return SEDS_BAD_ARG;
    uint8_t buf[512];
    size_t count = 0;
    char vals[1024];
    snprintf(vals, sizeof vals, "%s", tok[3]);
    for (char *save = NULL, *p = strtok_r(vals, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        if ((count + 1) * esz > sizeof buf) return SEDS_BAD_ARG;
        uint8_t *dst = buf + count * esz;
        if (kind == SEDS_EK_FLOAT && esz == 4) {
            float f = strtof(p, NULL);
            memcpy(dst, &f, 4);
        } else if (kind == SEDS_EK_FLOAT && esz == 8) {
            double d = strtod(p, NULL);
            memcpy(dst, &d, 8);
        } else if (kind == SEDS_EK_SIGNED) {
            int64_t v = strtoll(p, NULL, 0);
            int8_t v8 = (int8_t)v;
            int16_t v16 = (int16_t)v;
            int32_t v32 = (int32_t)v;
            if (esz == 1) memcpy(dst, &v8, 1);
            else if (esz == 2) memcpy(dst, &v16, 2);
            else if (esz == 4) memcpy(dst, &v32, 4);
            else memcpy(dst, &v, 8);
        } else {
            uint64_t v = strtoull(p, NULL, 0);
            uint8_t v8 = (uint8_t)v;
            uint16_t v16 = (uint16_t)v;
            uint32_t v32 = (uint32_t)v;
            if (esz == 1) memcpy(dst, &v8, 1);
            else if (esz == 2) memcpy(dst, &v16, 2);
            else if (esz == 4) memcpy(dst, &v32, 4);
            else memcpy(dst, &v, 8);
        }
        count++;
    }
    const char *ts = opt(tok, ntok, 4, "ts");
    uint64_t tsv = ts ? parse_u64(ts) : 0;
    int queue = (int)opt_u64(tok, ntok, 4, "queue", 0);
    return seds_router_log_typed_ex(router, ty, buf, count, esz, kind, ts ? &tsv : NULL, queue);
}

/* log_string TYPE TEXT [ts=N] */
static int64_t cmd_log_string(char **tok, int ntok)
{
    NEED_ROUTER();
    NEED_ARGS(3);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    const char *ts = opt(tok, ntok, 3, "ts");
    uint64_t tsv = ts ? parse_u64(ts) : 0;
    return seds_router_log_string_ex(router, ty, tok[2], strlen(tok[2]), ts ? &tsv : NULL,
                                     (int)opt_u64(tok, ntok, 3, "queue", 0));
}

/* Build a packed packet of TYPE carrying HEX from this node (schema endpoints). */
static int32_t pack_packet(uint32_t ty, const uint8_t *payload, size_t len, uint64_t ts, uint8_t **out)
{
    uint32_t eps[16];
    SedsDataTypeInfo info;
    memset(&info, 0, sizeof info);
    SedsResult rc = seds_dtype_get_info(ty, eps, 16, &info);
    if (rc != SEDS_OK) return rc;
    if (!info.exists) return SEDS_INVALID_TYPE;
    SedsPacketView view;
    memset(&view, 0, sizeof view);
    view.ty = ty;
    view.data_size = len;
    view.sender = node_name;
    view.sender_len = strlen(node_name);
    view.endpoints = eps;
    view.num_endpoints = info.num_endpoints < 16 ? info.num_endpoints : 16;
    view.timestamp = ts;
    view.payload = payload;
    view.payload_len = len;
    /* seds_pkt_pack_len predicts the size without a packet nonce; packing
     * decides whether one is needed (timestamp not newer than an earlier
     * packet of the process), so the frame can be longer. seds_pkt_pack
     * returns the needed size without copying when the buffer is short:
     * leave headroom and check. */
    int32_t need = seds_pkt_pack_len(&view);
    if (need <= 0) return need < 0 ? need : SEDS_ERR;
    size_t cap = (size_t)need + 32U;
    *out = (uint8_t *)malloc(cap);
    if (!*out) return SEDS_ERR;
    int32_t got = seds_pkt_pack(&view, *out, cap);
    if (got < 0 || (size_t)got > cap) {
        free(*out);
        *out = NULL;
        return got < 0 ? got : SEDS_SIZE_MISMATCH;
    }
    return got;
}

/* transmit TYPE HEX [ts=N] [queue=1]: send a packet view built here. */
static int64_t cmd_transmit(char **tok, int ntok)
{
    NEED_ROUTER();
    NEED_ARGS(3);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    uint8_t *data = NULL, *packed = NULL;
    size_t len = 0;
    if (!unhex(tok[2], &data, &len)) return SEDS_BAD_ARG;
    int32_t plen = pack_packet(ty, data, len, opt_u64(tok, ntok, 3, "ts", now_ms), &packed);
    free(data);
    if (plen < 0) return plen;
    SedsResult rc = opt_u64(tok, ntok, 3, "queue", 0)
                        ? seds_router_transmit_packed_message_queue(router, packed, (size_t)plen)
                        : seds_router_transmit_packed_message(router, packed, (size_t)plen);
    free(packed);
    return rc;
}

static int64_t cmd_rx(char **tok, int ntok, bool queued)
{
    NEED_ARGS(3);
    int32_t sid = side_id(tok[1]);
    if (sid < 0) return SEDS_INVALID_LINK_ID;
    uint8_t *bytes = NULL;
    size_t len = 0;
    if (!unhex(tok[2], &bytes, &len)) return SEDS_BAD_ARG;
    SedsResult rc;
    if (relay) {
        rc = seds_relay_rx_packed_from_side(relay, (uint32_t)sid, bytes, len);
    } else if (router) {
        rc = queued ? seds_router_rx_packed_packet_to_queue_from_side(router, (uint32_t)sid, bytes, len)
                    : seds_router_receive_packed_from_side(router, (uint32_t)sid, bytes, len);
    } else {
        rc = SEDS_BAD_ARG;
    }
    free(bytes);
    return rc;
}

static int64_t cmd_export(char **tok, int ntok)
{
    NEED_ARGS(2);
    const char *what = tok[1];
    int32_t need;
    if (strcmp(what, "topology") == 0) {
        need = router ? seds_router_export_topology_len(router) : seds_relay_export_topology_len(relay);
    } else if (strcmp(what, "stats") == 0) {
        need = router ? seds_router_export_runtime_stats_len(router) : seds_relay_export_runtime_stats_len(relay);
    } else if (strcmp(what, "memory") == 0) {
        need = router ? seds_router_export_memory_layout_len(router) : seds_relay_export_memory_layout_len(relay);
    } else if (strcmp(what, "paths") == 0) {
        need = router ? seds_router_export_destination_paths_len(router)
                      : seds_relay_export_destination_paths_len(relay);
    } else if (strcmp(what, "client") == 0) {
        NEED_ARGS(3);
        need = router ? seds_router_export_client_stats_len(router, tok[2], strlen(tok[2]))
                      : seds_relay_export_client_stats_len(relay, tok[2], strlen(tok[2]));
    } else {
        return SEDS_BAD_ARG;
    }
    if (need <= 0) return need < 0 ? need : SEDS_ERR;
    size_t cap = (size_t)need + 4096U;
    for (int attempt = 0; attempt < 4; ++attempt) {
        char *buf = (char *)calloc(cap, 1);
        if (!buf) return SEDS_ERR;
        int32_t rc;
        if (strcmp(what, "topology") == 0) {
            rc = router ? seds_router_export_topology(router, buf, cap) : seds_relay_export_topology(relay, buf, cap);
        } else if (strcmp(what, "stats") == 0) {
            rc = router ? seds_router_export_runtime_stats(router, buf, cap)
                        : seds_relay_export_runtime_stats(relay, buf, cap);
        } else if (strcmp(what, "memory") == 0) {
            rc = router ? seds_router_export_memory_layout(router, buf, cap)
                        : seds_relay_export_memory_layout(relay, buf, cap);
        } else if (strcmp(what, "paths") == 0) {
            rc = router ? seds_router_export_destination_paths(router, buf, cap)
                        : seds_relay_export_destination_paths(relay, buf, cap);
        } else {
            rc = router ? seds_router_export_client_stats(router, tok[2], strlen(tok[2]), buf, cap)
                        : seds_relay_export_client_stats(relay, tok[2], strlen(tok[2]), buf, cap);
        }
        if (rc == SEDS_OK) {
            print_json_line(what, buf);
            free(buf);
            return SEDS_OK;
        }
        free(buf);
        if (rc < 0) return rc;
        cap = (size_t)rc + 4096U;
    }
    return SEDS_ERR;
}

static int64_t cmd_timesync(char **tok, int ntok)
{
    NEED_ROUTER();
    return seds_router_configure_timesync_ex(
        router, opt_u64(tok, ntok, 1, "enabled", 1) != 0, (uint32_t)opt_u64(tok, ntok, 1, "role", 2),
        opt_u64(tok, ntok, 1, "priority", 100), opt_u64(tok, ntok, 1, "timeout", 5000),
        opt_u64(tok, ntok, 1, "announce", 1000), opt_u64(tok, ntok, 1, "request", 1000),
        opt_u64(tok, ntok, 1, "promotion", 1) != 0, (uint32_t)opt_u64(tok, ntok, 1, "slew_ppm", 0),
        opt_u64(tok, ntok, 1, "step_ms", 0), (uint32_t)opt_u64(tok, ntok, 1, "ref_slew_ppm", 0));
}

static int64_t cmd_tsstatus(void)
{
    NEED_ROUTER();
    SedsTimeSyncStatus st;
    memset(&st, 0, sizeof st);
    SedsResult rc = seds_router_get_timesync_status(router, &st);
    if (rc != SEDS_OK) return rc;
    fprintf(stdout,
            "val tsstatus state=%u stratum=%u reference=%u health=%u error_us=%" PRIu32 " epoch=%u steps=%" PRIu32
            "\n",
            st.state, st.stratum, st.is_reference, st.health_byte, st.error_bound_us, (unsigned)st.epoch, st.steps);
    return SEDS_OK;
}

static int64_t cmd_nettime(void)
{
    NEED_ROUTER();
    uint64_t ms = 0;
    uint16_t epoch = 0;
    SedsResult rc = seds_router_get_network_time_ms_with_epoch(router, &ms, &epoch);
    if (rc != SEDS_OK) {
        fprintf(stdout, "val nettime none\n");
        return rc;
    }
    SedsNetworkTime nt;
    memset(&nt, 0, sizeof nt);
    (void)seds_router_get_network_time(router, &nt);
    fprintf(stdout, "val nettime %" PRIu64 " epoch=%u ymd=%d-%u-%u\n", ms, (unsigned)epoch,
            nt.has_year ? (int)nt.year : 0, nt.has_month ? nt.month : 0, nt.has_day ? nt.day : 0);
    return SEDS_OK;
}

static int64_t cmd_fec(char **tok, int ntok)
{
#if NODE_HAVE_FEC
    NEED_ARGS(3);
    int32_t sid = side_id(tok[1]);
    if (sid < 0) return SEDS_INVALID_LINK_ID;
    SedsFecParams p;
    const SedsFecParams autop = SEDS_FEC_PARAMS_AUTO_INIT, radio = SEDS_FEC_PARAMS_RADIO_INIT;
    if (strcmp(tok[2], "off") == 0) {
        return router ? seds_router_set_side_fec(router, (uint32_t)sid, NULL)
                      : seds_relay_set_side_fec(relay, (uint32_t)sid, NULL);
    } else if (strcmp(tok[2], "auto") == 0) {
        p = autop;
    } else if (strcmp(tok[2], "radio") == 0) {
        p = radio;
    } else {
        memset(&p, 0, sizeof p);
        p.k = (uint8_t)opt_u64(tok, ntok, 2, "k", 4);
        p.r = (uint8_t)opt_u64(tok, ntok, 2, "r", 1);
        p.window = (uint8_t)opt_u64(tok, ntok, 2, "window", 0);
        p.adaptive = opt_u64(tok, ntok, 2, "adaptive", 0) != 0;
        p.flush_ms = (uint32_t)opt_u64(tok, ntok, 2, "flush", 0);
    }
    return router ? seds_router_set_side_fec(router, (uint32_t)sid, &p) : seds_relay_set_side_fec(relay, (uint32_t)sid, &p);
#else
    (void)tok;
    (void)ntok;
    return SEDS_INVALID_TYPE;
#endif
}

static int64_t cmd_fec_stats(char **tok, int ntok)
{
#if NODE_HAVE_FEC_DECODE
    NEED_ARGS(2);
    int32_t sid = side_id(tok[1]);
    if (sid < 0) return SEDS_INVALID_LINK_ID;
    SedsFecStats st;
    memset(&st, 0, sizeof st);
    int32_t rc = router ? seds_router_fec_side_stats(router, (uint32_t)sid, &st)
                        : seds_relay_fec_side_stats(relay, (uint32_t)sid, &st);
    if (rc != SEDS_OK) return rc;
    fprintf(stdout,
            "val fec protected=%" PRIu32 " repairs_sent=%" PRIu32 " repair_bytes=%" PRIu32 " repairs_rx=%" PRIu32
            " recovered=%" PRIu32 " unrecoverable=%" PRIu32 " loss=%u active=%u\n",
            st.protected_frames, st.repair_frames_sent, st.repair_bytes_sent, st.repair_frames_received,
            st.recovered_frames, st.unrecoverable_blocks, (unsigned)st.loss_permille, (unsigned)st.active_repairs);
    return SEDS_OK;
#else
    (void)tok;
    (void)ntok;
    return SEDS_INVALID_TYPE;
#endif
}

static int64_t cmd_nv_set(char **tok, int ntok, bool seed)
{
    NEED_ROUTER();
    NEED_ARGS(3);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    uint8_t *data = NULL, *packed = NULL;
    size_t len = 0;
    if (!unhex(tok[2], &data, &len)) return SEDS_BAD_ARG;
    int32_t plen = pack_packet(ty, data, len, opt_u64(tok, ntok, 3, "ts", now_ms), &packed);
    free(data);
    if (plen < 0) return plen;
    SedsResult rc = seed ? seds_router_seed_managed_variable_packed(router, packed, (size_t)plen)
                         : seds_router_set_network_variable_packed(router, packed, (size_t)plen);
    free(packed);
    return rc;
}

/* Print a cached managed-variable packet: nv_get TYPE [stale=N] | mv_cached TYPE */
static int64_t cmd_nv_get(char **tok, int ntok, bool cached_only)
{
    NEED_ROUTER();
    NEED_ARGS(2);
    uint32_t ty;
    if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
    uint32_t stale = (uint32_t)opt_u64(tok, ntok, 2, "stale", 0);
    int32_t need = cached_only ? seds_router_cached_managed_variable_packed_len(router, ty)
                               : seds_router_get_network_variable_packed_len(router, ty, stale);
    if (need <= 0) {
        fprintf(stdout, "val nv none\n");
        return need;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)need);
    if (!buf) return SEDS_ERR;
    int32_t got = cached_only ? seds_router_cached_managed_variable_packed(router, ty, buf, (size_t)need)
                              : seds_router_get_network_variable_packed(router, ty, stale, buf, (size_t)need);
    if (got <= 0) {
        free(buf);
        fprintf(stdout, "val nv none\n");
        return got;
    }
    SedsOwnedPacket *pkt = seds_pkt_unpack_owned(buf, (size_t)got);
    free(buf);
    if (!pkt) return SEDS_DESERIALIZE;
    SedsPacketView view;
    SedsResult rc = seds_owned_pkt_view(pkt, &view);
    if (rc == SEDS_OK) print_packet("val nv", NULL, &view);
    seds_owned_pkt_free(pkt);
    return rc;
}

/* decode HEX: unpack a canonical frame and print its fields. */
static int64_t cmd_decode(char **tok, int ntok)
{
    NEED_ARGS(2);
    uint8_t *bytes = NULL;
    size_t len = 0;
    if (!unhex(tok[1], &bytes, &len)) return SEDS_BAD_ARG;
    SedsResult rc = seds_pkt_validate_packed(bytes, len);
    if (rc == SEDS_OK) {
        SedsOwnedPacket *pkt = seds_pkt_unpack_owned(bytes, len);
        if (!pkt) {
            rc = SEDS_DESERIALIZE;
        } else {
            SedsPacketView view;
            rc = seds_owned_pkt_view(pkt, &view);
            if (rc == SEDS_OK) print_packet("val packet", NULL, &view);
            seds_owned_pkt_free(pkt);
        }
    }
    free(bytes);
    return rc;
}

static int64_t cmd_bundle_unpack(char **tok, int ntok)
{
#if NODE_HAVE_BUNDLE
    NEED_ARGS(2);
    uint8_t *bytes = NULL;
    size_t len = 0;
    if (!unhex(tok[1], &bytes, &len)) return SEDS_BAD_ARG;
    int32_t rc = seds_compact_bundle_unpack(bytes, len, print_frame_cb, (void *)"frame");
    free(bytes);
    return rc;
#else
    (void)tok;
    (void)ntok;
    return SEDS_INVALID_TYPE;
#endif
}

static int64_t cmd_set_time(char **tok, int ntok)
{
    NEED_ROUTER();
    NEED_ARGS(8);
    return seds_router_set_local_network_datetime_millis(router, (int32_t)parse_i64(tok[1]), (uint8_t)parse_u64(tok[2]),
                                                         (uint8_t)parse_u64(tok[3]), (uint8_t)parse_u64(tok[4]),
                                                         (uint8_t)parse_u64(tok[5]), (uint8_t)parse_u64(tok[6]),
                                                         (uint16_t)parse_u64(tok[7]));
}

static int64_t cmd_bool_side(char **tok, int ntok, int which)
{
    NEED_ARGS(3);
    int32_t sid = side_id(tok[1]);
    if (sid < 0) return SEDS_INVALID_LINK_ID;
    bool on = parse_u64(tok[2]) != 0;
    switch (which) {
    case 0:
        return router ? seds_router_set_side_ingress_enabled(router, sid, on)
                      : seds_relay_set_side_ingress_enabled(relay, sid, on);
    case 1:
        return router ? seds_router_set_side_egress_enabled(router, sid, on)
                      : seds_relay_set_side_egress_enabled(relay, sid, on);
    case 2:
        NEED_ROUTER();
        return seds_router_set_side_point_to_point(router, (uint32_t)sid, on);
    case 3: {
#if NODE_HAVE_BUNDLE
        NEED_ROUTER();
        Side *s = side_by_name(tok[1]);
        if (!s) return SEDS_INVALID_LINK_ID;
        SedsResult rc = seds_router_set_side_compact_bundle(router, (uint32_t)sid, on);
        if (rc != SEDS_OK) return rc;
        end_of_turn();
        s->bundle_budget = on ? (size_t)opt_u64(tok, ntok, 3, "budget", 160) : 0;
        s->record_crc = opt_u64(tok, ntok, 3, "record_crc", 0) != 0;
        return SEDS_OK;
#else
        return SEDS_INVALID_TYPE;
#endif
    }
    default:
        return SEDS_BAD_ARG;
    }
}

static int64_t dispatch(char **tok, int ntok)
{
    const char *c = tok[0];

    /* ---- process-wide setup ---- */
    if (strcmp(c, "features") == 0) {
        fprintf(stdout, "val features bundle=%d batch=%d fec=%d fec_decode=%d\n", NODE_HAVE_BUNDLE, NODE_HAVE_BATCH,
                NODE_HAVE_FEC, NODE_HAVE_FEC_DECODE);
        return SEDS_OK;
    }
    if (strcmp(c, "boot_epoch") == 0) {
        NEED_ARGS(2);
        seds_set_boot_epoch((uint16_t)parse_u64(tok[1]));
        return SEDS_OK;
    }
    if (strcmp(c, "boot_entropy") == 0) {
        NEED_ARGS(2);
        seds_set_boot_entropy((uint32_t)parse_u64(tok[1]));
        return SEDS_OK;
    }
    if (strcmp(c, "device_id") == 0) {
        NEED_ARGS(2);
        return seds_set_runtime_device_identifier(tok[1], strlen(tok[1]));
    }
    if (strcmp(c, "schema") == 0) return cmd_schema(tok, ntok);
    if (strcmp(c, "endpoint") == 0) return cmd_endpoint(tok, ntok);
    if (strcmp(c, "dtype") == 0) return cmd_dtype(tok, ntok);
    if (strcmp(c, "typeinfo") == 0) return cmd_typeinfo(tok, ntok);
    if (strcmp(c, "identity") == 0) return cmd_identity(tok, ntok);
    if (strcmp(c, "e2e_policy") == 0) {
        NEED_ARGS(3);
        uint32_t ty;
        if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
        return seds_dtype_set_e2e_encryption_policy(ty, (uint8_t)parse_u64(tok[2]));
    }
    if (strcmp(c, "tuning") == 0) return cmd_tuning(tok, ntok);
    if (strcmp(c, "key") == 0) return cmd_key(tok, ntok);
    if (strcmp(c, "key_remove") == 0) {
        NEED_ARGS(2);
        return seds_crypto_remove_software_key((uint32_t)parse_u64(tok[1])) ? 1 : 0;
    }
    if (strcmp(c, "keys_clear") == 0) {
        seds_crypto_clear_software_keys();
        return SEDS_OK;
    }
    if (strcmp(c, "crypto_available") == 0) return seds_crypto_available() ? 1 : 0;
    if (strcmp(c, "node_table") == 0) return cmd_node_table(tok, ntok);
    if (strcmp(c, "decode") == 0) return cmd_decode(tok, ntok);
    if (strcmp(c, "bundle_unpack") == 0) return cmd_bundle_unpack(tok, ntok);
#if NODE_HAVE_FEC_DECODE
    if (strcmp(c, "fec_is_repair") == 0) {
        NEED_ARGS(2);
        uint8_t *b = NULL;
        size_t n = 0;
        if (!unhex(tok[1], &b, &n)) return SEDS_BAD_ARG;
        int32_t rc = seds_fec_is_repair(b, n);
        free(b);
        return rc;
    }
#endif

    /* ---- clock ---- */
    if (strcmp(c, "advance") == 0) {
        NEED_ARGS(2);
        now_ms += parse_u64(tok[1]);
        return SEDS_OK;
    }
    if (strcmp(c, "time") == 0) {
        if (ntok > 1) now_ms = parse_u64(tok[1]);
        fprintf(stdout, "val time %" PRIu64 "\n", now_ms);
        return SEDS_OK;
    }

    /* ---- instance lifecycle ---- */
    if (strcmp(c, "router") == 0) return cmd_router(tok, ntok);
    if (strcmp(c, "relay") == 0) return cmd_relay(tok, ntok);
    if (strcmp(c, "side") == 0) return cmd_side(tok, ntok);
    if (strcmp(c, "remove_side") == 0) {
        NEED_ARGS(2);
        Side *s = side_by_name(tok[1]);
        if (!s) return SEDS_INVALID_LINK_ID;
        SedsResult rc = router ? seds_router_remove_side(router, s->id) : seds_relay_remove_side(relay, s->id);
        if (rc == SEDS_OK) s->used = false;
        return rc;
    }
    if (strcmp(c, "block") == 0) {
        NEED_ARGS(3);
        Side *s = side_by_name(tok[1]);
        if (!s) return SEDS_INVALID_LINK_ID;
        s->blocked = parse_u64(tok[2]) != 0;
        return SEDS_OK;
    }
    if (strcmp(c, "ingress") == 0) return cmd_bool_side(tok, ntok, 0);
    if (strcmp(c, "egress") == 0) return cmd_bool_side(tok, ntok, 1);
    if (strcmp(c, "p2p_side") == 0) return cmd_bool_side(tok, ntok, 2);
    if (strcmp(c, "bundle") == 0) return cmd_bool_side(tok, ntok, 3);
    if (strcmp(c, "bundle_active") == 0) {
#if NODE_HAVE_BUNDLE
        NEED_ROUTER();
        NEED_ARGS(2);
        int32_t sid = side_id(tok[1]);
        if (sid < 0) return SEDS_INVALID_LINK_ID;
        return seds_router_side_compact_bundle_active(router, (uint32_t)sid);
#else
        return SEDS_INVALID_TYPE;
#endif
    }
    if (strcmp(c, "route") == 0) {
        NEED_ARGS(4);
        int32_t src = side_id(tok[1]), dst = side_id(tok[2]);
        bool on = parse_u64(tok[3]) != 0;
        return router ? seds_router_set_route(router, src, dst, on) : seds_relay_set_route(relay, src, dst, on);
    }
    if (strcmp(c, "link_estimate") == 0) {
        NEED_ARGS(4);
        int32_t sid = side_id(tok[1]);
        return router ? seds_router_set_side_link_estimate(router, sid, parse_u64(tok[2]), (uint32_t)parse_u64(tok[3]))
                      : seds_relay_set_side_link_estimate(relay, sid, parse_u64(tok[2]), (uint32_t)parse_u64(tok[3]));
    }
    if (strcmp(c, "fec") == 0) return cmd_fec(tok, ntok);
    if (strcmp(c, "fec_stats") == 0) return cmd_fec_stats(tok, ntok);
    if (strcmp(c, "fec_enabled") == 0) {
#if NODE_HAVE_FEC
        NEED_ARGS(2);
        bool on = parse_u64(tok[1]) != 0;
        return router ? seds_router_set_fec_enabled(router, on) : seds_relay_set_fec_enabled(relay, on);
#else
        return SEDS_INVALID_TYPE;
#endif
    }
    if (strcmp(c, "fec_loss_hint") == 0) {
#if NODE_HAVE_FEC
        NEED_ARGS(3);
        int32_t sid = side_id(tok[1]);
        if (sid < 0) return SEDS_INVALID_LINK_ID;
        int32_t loss = (int32_t)parse_i64(tok[2]);
        return router ? seds_router_set_side_fec_loss_hint(router, (uint32_t)sid, loss)
                      : seds_relay_set_side_fec_loss_hint(relay, (uint32_t)sid, loss);
#else
        return SEDS_INVALID_TYPE;
#endif
    }
#if NODE_HAVE_BATCH
    if (strcmp(c, "batch_flush") == 0) {
        NEED_ROUTER();
        return seds_router_flush_side_batches(router);
    }
    if (strcmp(c, "batch_pending") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        int32_t sid = side_id(tok[1]);
        if (sid < 0) return SEDS_INVALID_LINK_ID;
        return seds_router_side_batch_pending(router, (uint32_t)sid);
    }
    if (strcmp(c, "batch_deadline") == 0) {
        NEED_ROUTER();
        return seds_router_next_batch_deadline_ms(router);
    }
#endif

    /* ---- traffic ---- */
    if (strcmp(c, "rx") == 0) return cmd_rx(tok, ntok, false);
    if (strcmp(c, "rxq") == 0) return cmd_rx(tok, ntok, true);
    if (strcmp(c, "log") == 0) return cmd_log(tok, ntok);
    if (strcmp(c, "log_typed") == 0) return cmd_log_typed(tok, ntok);
    if (strcmp(c, "log_string") == 0) return cmd_log_string(tok, ntok);
    if (strcmp(c, "transmit") == 0) return cmd_transmit(tok, ntok);

    /* ---- processing ---- */
    if (strcmp(c, "periodic") == 0) {
        uint32_t timeout = ntok > 1 ? (uint32_t)parse_u64(tok[1]) : 0;
        if (relay) return seds_relay_periodic(relay, timeout);
        NEED_ROUTER();
        return seds_router_periodic(router, timeout);
    }
    if (strcmp(c, "periodic_no_ts") == 0) {
        NEED_ROUTER();
        return seds_router_periodic_no_timesync(router, 0);
    }
    if (strcmp(c, "process") == 0) {
        if (relay) return seds_relay_process_all_queues(relay);
        NEED_ROUTER();
        return seds_router_process_all_queues(router);
    }
    if (strcmp(c, "drain") == 0) {
        if (relay) return seds_relay_drain_queues_with_timeout(relay, 0);
        NEED_ROUTER();
        return seds_router_drain_queues_with_timeout(router, 0);
    }
    if (strcmp(c, "poll_discovery") == 0) {
        bool did = false;
        SedsResult rc = relay ? seds_relay_poll_discovery(relay, &did) : (router ? seds_router_poll_discovery(router, &did) : SEDS_BAD_ARG);
        return rc == SEDS_OK ? (did ? 1 : 0) : rc;
    }
    if (strcmp(c, "poll_timesync") == 0) {
        NEED_ROUTER();
        bool did = false;
        SedsResult rc = seds_router_poll_timesync(router, &did);
        return rc == SEDS_OK ? (did ? 1 : 0) : rc;
    }
    if (strcmp(c, "work") == 0) {
        NEED_ROUTER();
        return seds_router_has_queued_work(router);
    }

    /* ---- discovery / addressing ---- */
    if (strcmp(c, "announce") == 0) {
        return relay ? seds_relay_announce_discovery(relay) : (router ? seds_router_announce_discovery(router) : SEDS_BAD_ARG);
    }
    if (strcmp(c, "leave") == 0) {
        return relay ? seds_relay_announce_leave(relay) : (router ? seds_router_announce_leave(router) : SEDS_BAD_ARG);
    }
    if (strcmp(c, "request_topology") == 0) {
        NEED_ROUTER();
        return seds_router_request_topology(router);
    }
    if (strcmp(c, "request_schema") == 0) {
        NEED_ROUTER();
        return seds_router_request_schema(router);
    }
    if (strcmp(c, "export") == 0) {
        if (!router && !relay) return SEDS_BAD_ARG;
        return cmd_export(tok, ntok);
    }
    if (strcmp(c, "address") == 0) {
        NEED_ROUTER();
        NEED_ARGS(3);
        return seds_router_configure_address(router, (uint8_t)parse_u64(tok[1]), (uint32_t)parse_u64(tok[2]));
    }
    if (strcmp(c, "my_address") == 0) {
        NEED_ROUTER();
        uint32_t a = 0;
        SedsResult rc = seds_router_current_address(router, &a);
        if (rc == SEDS_OK) fprintf(stdout, "val address %" PRIu32 "\n", a);
        return rc;
    }
    if (strcmp(c, "resolve") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        uint32_t a = 0;
        SedsResult rc = seds_router_resolve_hostname_address(router, tok[1], strlen(tok[1]), &a);
        if (rc == SEDS_OK) fprintf(stdout, "val address %" PRIu32 "\n", a);
        return rc;
    }
    if (strcmp(c, "hostname") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        char buf[MAX_NAME];
        int32_t rc = seds_router_resolve_address_hostname(router, (uint32_t)parse_u64(tok[1]), buf, sizeof buf);
        if (rc < 0) return rc;
        if (rc > (int32_t)sizeof buf) return SEDS_SIZE_MISMATCH;
        fprintf(stdout, "val hostname %s\n", buf);
        return SEDS_OK;
    }
    if (strcmp(c, "sender_id") == 0) {
        char buf[MAX_NAME];
        int32_t rc = router ? seds_router_sender_id(router, buf, sizeof buf)
                            : (relay ? seds_relay_sender_id(relay, buf, sizeof buf) : SEDS_BAD_ARG);
        if (rc < 0) return rc;
        fprintf(stdout, "val sender_id %s\n", buf);
        return SEDS_OK;
    }
    if (strcmp(c, "matches") == 0) {
        NEED_ROUTER();
        NEED_ARGS(3);
        return seds_router_sender_matches_hostname(router, tok[1], strlen(tok[1]), tok[2], strlen(tok[2])) ? 1 : 0;
    }
    if (strcmp(c, "forget_peer") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        return seds_router_forget_peer(router, tok[1], strlen(tok[1]));
    }

    /* ---- time sync ---- */
    if (strcmp(c, "timesync") == 0) return cmd_timesync(tok, ntok);
    if (strcmp(c, "set_time") == 0) return cmd_set_time(tok, ntok);
    if (strcmp(c, "nettime") == 0) return cmd_nettime();
    if (strcmp(c, "tsstatus") == 0) return cmd_tsstatus();

    /* ---- reliable ---- */
    if (strcmp(c, "pending") == 0) {
        NEED_ROUTER();
        return seds_router_copy_reliable_pending(router, 0, NULL, 0);
    }

    /* ---- managed / network variables ---- */
    if (strcmp(c, "mv_enable") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        uint32_t ty;
        if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
        return seds_router_enable_managed_variable(router, ty);
    }
    if (strcmp(c, "nv_enable") == 0) {
        NEED_ROUTER();
        NEED_ARGS(4);
        uint32_t ty;
        if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
        SedsResult rc = seds_router_enable_network_variable(router, ty, parse_u64(tok[2]) != 0, parse_u64(tok[3]) != 0);
        if (rc != SEDS_OK) return rc;
        return seds_router_on_network_variable_update(router, ty, on_nv_update, NULL);
    }
    if (strcmp(c, "pack") == 0) {
        NEED_ARGS(3);
        uint32_t ty;
        if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
        uint8_t *data = NULL, *packed = NULL;
        size_t len = 0;
        if (!unhex(tok[2], &data, &len)) return SEDS_BAD_ARG;
        int32_t plen = pack_packet(ty, data, len, opt_u64(tok, ntok, 3, "ts", now_ms), &packed);
        free(data);
        if (plen < 0) return plen;
        fputs("val packed ", stdout);
        print_hex(packed, (size_t)plen);
        fputc('\n', stdout);
        free(packed);
        return plen;
    }
    if (strcmp(c, "nv_set") == 0) return cmd_nv_set(tok, ntok, false);
    if (strcmp(c, "mv_seed") == 0) return cmd_nv_set(tok, ntok, true);
    if (strcmp(c, "nv_get") == 0) return cmd_nv_get(tok, ntok, false);
    if (strcmp(c, "mv_cached") == 0) return cmd_nv_get(tok, ntok, true);
    if (strcmp(c, "mv_request") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        uint32_t ty;
        if (!type_id(tok[1], &ty)) return SEDS_INVALID_TYPE;
        return seds_router_request_managed_variable(router, ty);
    }

    /* ---- p2p ---- */
    if (strcmp(c, "p2p_bind") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        return seds_router_bind_p2p_port(router, (uint16_t)parse_u64(tok[1]), on_p2p, NULL);
    }
    if (strcmp(c, "p2p_send") == 0) {
        NEED_ROUTER();
        NEED_ARGS(5);
        uint8_t *b = NULL;
        size_t n = 0;
        if (!unhex(tok[4], &b, &n)) return SEDS_BAD_ARG;
        SedsResult rc = seds_router_send_p2p_to_hostname(router, tok[1], strlen(tok[1]), (uint16_t)parse_u64(tok[2]),
                                                         (uint16_t)parse_u64(tok[3]), b, n);
        free(b);
        return rc;
    }
    if (strcmp(c, "p2p_send_addr") == 0) {
        NEED_ROUTER();
        NEED_ARGS(5);
        uint8_t *b = NULL;
        size_t n = 0;
        if (!unhex(tok[4], &b, &n)) return SEDS_BAD_ARG;
        SedsResult rc = seds_router_send_p2p_to_address(router, (uint32_t)parse_u64(tok[1]), (uint16_t)parse_u64(tok[2]),
                                                        (uint16_t)parse_u64(tok[3]), b, n);
        free(b);
        return rc;
    }
    if (strcmp(c, "stream_bind") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        return seds_router_bind_p2p_stream_port(router, (uint16_t)parse_u64(tok[1]), on_stream, NULL);
    }
    if (strcmp(c, "stream_open") == 0) {
        NEED_ROUTER();
        NEED_ARGS(4);
        uint32_t id = 0;
        SedsResult rc = seds_router_open_p2p_stream_to_hostname(router, tok[1], strlen(tok[1]),
                                                                (uint16_t)parse_u64(tok[2]), (uint16_t)parse_u64(tok[3]), &id);
        if (rc != SEDS_OK) return rc;
        fprintf(stdout, "val stream_id %" PRIu32 "\n", id);
        return (int64_t)id;
    }
    if (strcmp(c, "stream_send") == 0) {
        NEED_ROUTER();
        NEED_ARGS(3);
        uint8_t *b = NULL;
        size_t n = 0;
        if (!unhex(tok[2], &b, &n)) return SEDS_BAD_ARG;
        SedsResult rc = seds_router_send_p2p_stream(router, (uint32_t)parse_u64(tok[1]), b, n);
        free(b);
        return rc;
    }
    if (strcmp(c, "stream_close") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        return seds_router_close_p2p_stream(router, (uint32_t)parse_u64(tok[1]));
    }
    if (strcmp(c, "stream_reset") == 0) {
        NEED_ROUTER();
        NEED_ARGS(2);
        return seds_router_reset_p2p_stream(router, (uint32_t)parse_u64(tok[1]));
    }

    if (strcmp(c, "free") == 0) {
        if (router) seds_router_free(router);
        if (relay) seds_relay_free(relay);
        router = NULL;
        relay = NULL;
        return SEDS_OK;
    }
    return SEDS_BAD_ARG - 1000; /* unknown command */
}

int main(void)
{
    seds_set_clock_us(node_clock_us);
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    char *tok[MAX_TOKENS];
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        int ntok = 0;
        for (char *save = NULL, *p = strtok_r(line, " \t\r\n", &save); p && ntok < MAX_TOKENS;
             p = strtok_r(NULL, " \t\r\n", &save)) {
            tok[ntok++] = p;
        }
        if (ntok == 0 || tok[0][0] == '#') {
            continue;
        }
        if (strcmp(tok[0], "quit") == 0) {
            fputs(". 0\n", stdout);
            fflush(stdout);
            break;
        }
        int64_t rc = dispatch(tok, ntok);
        end_of_turn();
        fprintf(stdout, ". %" PRId64 "\n", rc);
        fflush(stdout);
    }
    free(line);
    /* Leave the router alive at exit on purpose: freeing it sends a leave
     * announcement nobody reads. The OS reclaims the memory. */
    return 0;
}
