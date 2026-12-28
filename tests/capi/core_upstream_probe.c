/* Differential probe of the router-free core C API (schema, packets,
 * strings, compact-bundle helpers, the standalone FEC codec). Build it
 * against upstream sedsnet (cargo, default features) and against this port,
 * run both and diff the outputs: they must be identical. Example:
 *   cc -IC-Headers tests/capi/core_upstream_probe.c <upstream>/libsedsnet.a -o probe_up
 *   c++ -x c ... build/x/libsedsnet.a -lzstd -o probe_cpp
 * Both start from a fresh process (packet nonces are process-global). */
#define SEDS_ENABLE_COMPACT_BUNDLE 1
#define SEDS_ENABLE_FEC 1
#define SEDS_ENABLE_FEC_DECODE 1
#include "sedsnet.h"
#include <stdio.h>
#include <string.h>

static void hex(const char* tag, const uint8_t* b, size_t n) {
    printf("%s %zu ", tag, n);
    for (size_t i = 0; i < n; ++i) printf("%02x", b[i]);
    printf("\n");
}
static void pview(const char* tag, const SedsPacketView* v) {
    printf("%s ty=%u ds=%zu sender=%.*s neps=%zu ts=%llu plen=%zu epoch=%u payload_null=%d\n", tag, v->ty, v->data_size,
           (int)v->sender_len, v->sender ? v->sender : "", v->num_endpoints, (unsigned long long)v->timestamp,
           v->payload_len, v->time_epoch, v->payload == NULL);
}
static uint8_t frames[16][300];
static size_t frame_lens[16];
static int nframes;
static SedsResult keep(const uint8_t* b, size_t n, void* u) {
    (void)u;
    if (nframes < 16) { memcpy(frames[nframes], b, n); frame_lens[nframes++] = n; }
    return SEDS_OK;
}
static SedsResult refuse(const uint8_t* b, size_t n, void* u) { (void)b; (void)n; (void)u; return SEDS_IO; }

int main(void) {
    char buf[512];
    int32_t r;
    /* schema */
    const char ep_name[] = "PROBE_EP";
    r = seds_endpoint_register(230, ep_name, strlen(ep_name), false); printf("ep_reg %d\n", r);
    r = seds_endpoint_register(230, ep_name, strlen(ep_name), false); printf("ep_reg_again %d\n", r);
    r = seds_endpoint_register(231, ep_name, strlen(ep_name), false); printf("ep_reg_dup_name %d\n", r);
    uint32_t ep = 230;
    r = seds_dtype_register(231, "PROBE_F32", 9, true, 3, 1, 0, 0, 5, &ep, 1); printf("ty_reg %d\n", r);
    r = seds_dtype_register(232, "PROBE_STR", 9, false, 0, 13, 0, 0, 5, &ep, 1); printf("ty_reg_str %d\n", r);
    r = seds_dtype_register(233, "PROBE_U8S", 9, true, 5, 2, 0, 1, 5, &ep, 1); printf("ty_reg_u8 %d\n", r);
    r = seds_dtype_register(234, "PROBE_BAD", 9, true, 0, 1, 0, 0, 5, &ep, 1); printf("ty_reg_zero_static %d\n", r);
    r = seds_dtype_register(235, "PROBE_NOEP", 10, false, 0, 14, 0, 0, 5, NULL, 0); printf("ty_reg_noep %d\n", r);
    printf("expected %d %d %d %d\n", seds_dtype_expected_size(231), seds_dtype_expected_size(232), seds_dtype_expected_size(233), seds_dtype_expected_size(99999));
    SedsDataTypeInfo ti; uint32_t eps[4];
    r = seds_dtype_get_info(231, eps, 4, &ti);
    printf("tinfo %d ex=%d id=%u st=%d cnt=%zu mdt=%u mc=%u rel=%u pri=%u e2e=%u fs=%zu neps=%zu name=%.*s\n", r, ti.exists, ti.id, ti.is_static, ti.element_count, ti.message_data_type, ti.message_class, ti.reliable, ti.priority, ti.e2e_encryption, ti.fixed_size, ti.num_endpoints, (int)ti.name_len, ti.name);
    r = seds_dtype_set_e2e_encryption_policy(231, 2); printf("e2e %d\n", r);
    r = seds_dtype_get_info(231, NULL, 0, &ti); printf("tinfo2 %d e2e=%u\n", r, ti.e2e_encryption);
    SedsEndpointInfo ei;
    r = seds_endpoint_get_info(230, &ei); printf("einfo %d ex=%d id=%u ll=%d name=%.*s dlen=%zu\n", r, ei.exists, ei.id, ei.link_local_only, (int)ei.name_len, ei.name, ei.description_len);
    r = seds_endpoint_get_info(200, &ei); printf("einfo200 %d ex=%d id=%u ll=%d name=%.*s\n", r, ei.exists, ei.id, ei.link_local_only, (int)ei.name_len, ei.name);
    uint32_t idv; r = seds_endpoint_identity("RADIO", 5, &idv); printf("epid %d %u\n", r, idv);
    r = seds_dtype_identity("GPS_DATA", 8, &idv); printf("tyid %d %u\n", r, idv);
    printf("sched %d %d\n", seds_dtype_set_scheduling_class(231, -1), seds_dtype_set_scheduling_class(231, 0));
    const char* json = "{\"endpoints\":[{\"rust\":\"PJ_EP\",\"name\":\"PJ_EP\",\"id\":236}],\"types\":[]}";
    printf("json %d\n", seds_schema_register_json_bytes((const uint8_t*)json, strlen(json)));
    printf("json_bad %d\n", seds_schema_register_json_bytes((const uint8_t*)"{", 1));
    printf("json_file %d\n", seds_schema_register_json_file("/nonexistent.json", 17));

    /* packets */
    float vals[3] = {1.5f, -2.0f, 3.25f};
    SedsPacketView v; memset(&v, 0, sizeof v);
    v.ty = 231; v.data_size = 12; v.sender = "PROBE"; v.sender_len = 5; v.endpoints = &ep; v.num_endpoints = 1;
    v.timestamp = 1000; v.payload = (const uint8_t*)vals; v.payload_len = 12;
    printf("hdrlen %d\n", seds_pkt_header_string_len(&v));
    r = seds_pkt_header_string(&v, buf, sizeof buf); printf("hdr %d %s\n", r, buf);
    printf("strlen %d\n", seds_pkt_to_string_len(&v));
    r = seds_pkt_to_string(&v, buf, sizeof buf); printf("str %d %s\n", r, buf);
    r = seds_pkt_to_string(&v, buf, 10); printf("str_small %d %s\n", r, buf);
    printf("packlen %d\n", seds_pkt_pack_len(&v));
    uint8_t wire[256];
    r = seds_pkt_pack(&v, wire, sizeof wire); hex("pack", wire, r > 0 ? (size_t)r : 0);
    int32_t r2 = seds_pkt_pack(&v, wire, sizeof wire); printf("pack2 %d\n", r2);
    printf("validate %d %d\n", seds_pkt_validate_packed(wire, (size_t)r2), seds_pkt_validate_packed(wire, 5));
    SedsOwnedPacket* op = seds_pkt_unpack_owned(wire, (size_t)r2);
    SedsPacketView ov; seds_owned_pkt_view(op, &ov); pview("owned", &ov);
    float got[3]; printf("getf32 %d %g %g %g\n", seds_pkt_get_f32(&ov, got, 3), got[0], got[1], got[2]);
    printf("getu8 %d\n", seds_pkt_get_u8(&ov, NULL, 0));
    seds_owned_pkt_free(op);
    SedsOwnedHeader* oh = seds_pkt_unpack_header_owned(wire, (size_t)r2);
    SedsPacketView hv; seds_owned_header_view(oh, &hv); pview("header", &hv);
    seds_owned_header_free(oh);
    /* string type */
    const char* text = "hello\nworld";
    SedsPacketView sv = v; sv.ty = 232; sv.data_size = strlen(text); sv.payload = (const uint8_t*)text; sv.payload_len = strlen(text);
    printf("getstrlen %d\n", seds_pkt_get_string_len(&sv));
    r = seds_pkt_get_string(&sv, buf, sizeof buf); printf("getstr %d [%s]\n", r, buf);
    r = seds_pkt_to_string(&sv, buf, sizeof buf); printf("tostr %d %s\n", r, buf);
    r = seds_pkt_pack(&sv, wire, sizeof wire); hex("pack_str", wire, r > 0 ? (size_t)r : 0);
    uint8_t u8s[5] = {1, 2, 3, 4, 250};
    SedsPacketView uv = v; uv.ty = 233; uv.data_size = 5; uv.payload = u8s; uv.payload_len = 5;
    r = seds_pkt_to_string(&uv, buf, sizeof buf); printf("tostr_u8 %d %s\n", r, buf);
    r = seds_pkt_pack(&uv, wire, sizeof wire); hex("pack_u8", wire, r > 0 ? (size_t)r : 0);
    uv.time_epoch = 7; r = seds_pkt_pack(&uv, wire, sizeof wire); hex("pack_u8_epoch", wire, r > 0 ? (size_t)r : 0);
    SedsPacketView bad = v; bad.payload_len = 8; bad.data_size = 8;
    printf("bad_size %d %d\n", seds_pkt_pack_len(&bad), seds_pkt_to_string_len(&bad));
    /* errors */
    for (int c = -19; c <= 2; ++c) { r = seds_error_to_string(c, buf, sizeof buf); printf("err %d %d %d %s\n", c, r, seds_error_to_string_len(c), buf); }
    r = seds_runtime_device_identifier(buf, sizeof buf); printf("devid %d %s\n", r, buf);
    SedsRuntimeTuningConfig tc; r = seds_get_runtime_tuning_config(&tc);
    printf("tuning %d %zu %zu %zu %zu %zu %u %u %zu %zu %zu %zu %u %u %zu %zu\n", r, tc.payload_compress_threshold, tc.static_string_length, tc.static_hex_length, tc.string_precision, tc.max_handler_retries, tc.reliable_retransmit_ms, tc.reliable_max_retries, tc.reliable_max_pending, tc.reliable_max_return_routes, tc.reliable_max_end_to_end_pending, tc.reliable_max_end_to_end_ack_cache, tc.batch_max_delay_ms, tc.batch_bypass_priority, tc.batch_max_bytes, tc.batch_zstd_min_items);
    tc.string_precision = 0; printf("set_tuning_bad %d\n", seds_set_runtime_tuning_config(&tc));

    /* compact bundle */
    nframes = 0;
    SedsPacketView pv = v;
    uint8_t base[600]; size_t off = 0; uint16_t offs[3], lens[3];
    for (int i = 0; i < 3; ++i) { pv.timestamp = 2000 + i; r = seds_pkt_pack(&pv, base + off, sizeof base - off); offs[i] = (uint16_t)off; lens[i] = (uint16_t)r; off += (size_t)r; }
    printf("frame_ok %d prio %d\n", seds_compact_bundle_frame_ok(base, lens[0]), seds_frame_priority(base, lens[0]));
    uint8_t bundle[600];
    r = seds_compact_bundle_pack(base, offs, lens, 3, bundle, sizeof bundle); hex("bundle", bundle, r > 0 ? (size_t)r : 0);
    printf("bundle_small %d\n", seds_compact_bundle_pack(base, offs, lens, 3, bundle, 5));
    int32_t nb = r;
    printf("unpack %d nframes=%d\n", seds_compact_bundle_unpack(bundle, (size_t)nb, keep, NULL), nframes);
    for (int i = 0; i < nframes; ++i) printf("unpacked %d same=%d\n", i, frame_lens[i] == lens[i] && memcmp(frames[i], base + offs[i], lens[i]) == 0);
    printf("unpack_refuse %d\n", seds_compact_bundle_unpack(bundle, (size_t)nb, refuse, NULL));
    size_t packed = 99;
    r = seds_compact_bundle_pack_budget(base, offs, lens, 3, 60, true, bundle, sizeof bundle, &packed); printf("budget %d packed=%zu\n", r, packed);
    hex("budget_bytes", bundle, r > 0 ? (size_t)r : 0);
    r = seds_compact_bundle_pack_budget(base, offs, lens, 3, 10, false, bundle, sizeof bundle, &packed); printf("budget_tiny %d packed=%zu\n", r, packed);

    /* fec codec */
    nframes = 0;
    SedsFecParams fp = {3, 1, 0, false, 0};
    SedsFecEncoder* enc = seds_fec_encoder_new(&fp);
    for (int i = 0; i < 3; ++i) printf("protect %d\n", seds_fec_encoder_protect(enc, base + offs[i], lens[i], 0));
    printf("emit %d\n", seds_fec_encoder_emit_repairs(enc, 0, keep, NULL));
    SedsFecStats st; seds_fec_encoder_stats(enc, &st);
    printf("encstats %u %u %u %u %u %u %u %u\n", st.protected_frames, st.repair_frames_sent, st.repair_bytes_sent, st.repair_frames_received, st.recovered_frames, st.unrecoverable_blocks, st.loss_permille, st.active_repairs);
    seds_fec_encoder_free(enc);
    hex("repair", frames[0], frame_lens[0]);
    printf("is_repair %d %d max %d adapt %d %d %d\n", seds_fec_is_repair(frames[0], frame_lens[0]), seds_fec_is_repair(base, lens[0]), seds_fec_max_repairs(), seds_fec_adapt_repairs(1, 1, -1), seds_fec_adapt_repairs(1, 1, 5), seds_fec_adapt_repairs(1, 1, 400));
    SedsFecDecoder* dec = seds_fec_decoder_new(0);
    seds_fec_decoder_accept_source(dec, base + offs[0], lens[0]);
    seds_fec_decoder_accept_source(dec, base + offs[2], lens[2]);
    int before = nframes;
    printf("repair_rebuilt %d\n", seds_fec_decoder_accept_repair(dec, frames[0], frame_lens[0], keep, NULL));
    printf("rebuilt_same %d\n", nframes > before && frame_lens[before] == lens[1] && memcmp(frames[before], base + offs[1], lens[1]) == 0);
    seds_fec_decoder_stats(dec, &st); printf("decstats %u %u %u\n", st.repair_frames_received, st.recovered_frames, st.loss_permille);
    seds_fec_decoder_free(dec);
    SedsFecParams lp;
    for (size_t mf = 0; mf <= 70; mf += 10) { seds_fec_params_for_link(mf, false, &lp); printf("link %zu %u %u %u %d %u\n", mf, lp.k, lp.r, lp.window, lp.adaptive, lp.flush_ms); }
    seds_fec_params_for_link(0, true, &lp); printf("link radio %u %u %u %d %u\n", lp.k, lp.r, lp.window, lp.adaptive, lp.flush_ms);
    return 0;
}
