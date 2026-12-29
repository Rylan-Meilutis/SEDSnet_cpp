// C API (group "core") tests that need no router: schema, packets,
// cryptography, JSON rendering and the shared helpers of c_api.hpp.
// Router-backed C functions are tested in tests/capi/core_*.cpp.
#include "c_api.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "crypto.hpp"
#include "json_value.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

#include "c_api_core_golden.inc"

constexpr int32_t BAD_ARG = static_cast<int32_t>(TelemetryErrorCode::BadArg);

}  // namespace

// ---------------------------------------------------------------------------
// types.rs / util.rs helpers
// ---------------------------------------------------------------------------

// Upstream c_api/tests.rs `side_callback_permanent_errors_are_not_backpressure`.
TEST(CApiCoreHelpers, SideCallbackPermanentErrorsAreNotBackpressure) {
    auto busy = side_callback_result(-14, "failed");
    ASSERT_TRUE(busy.is_err());
    EXPECT_TRUE(busy.error().is(TelemetryError::Kind::Io, "side tx busy"));
    auto failed = side_callback_result(-1, "failed");
    ASSERT_TRUE(failed.is_err());
    EXPECT_TRUE(failed.error().is(TelemetryError::Kind::Io, "failed"));
    EXPECT_TRUE(side_callback_result(0, "failed").is_ok());
}

TEST(CApiCoreHelpers, WriteStrToBufQueryTruncateAndBadArg) {
    EXPECT_EQ(write_str_to_buf("hello", nullptr, 0), 6);
    EXPECT_EQ(write_str_to_buf("hello", nullptr, 3), BAD_ARG);
    char buf[8];
    std::memset(buf, 'x', sizeof(buf));
    EXPECT_EQ(write_str_to_buf("hello", buf, 0), 6);
    EXPECT_EQ(buf[0], 'x');
    EXPECT_EQ(write_str_to_buf("hello", buf, 3), 6);
    EXPECT_STREQ(buf, "he");
    EXPECT_EQ(write_str_to_buf("hello", buf, 6), 0);
    EXPECT_STREQ(buf, "hello");
    EXPECT_EQ(write_str_to_buf("", buf, 1), 0);
    EXPECT_STREQ(buf, "");
}

TEST(CApiCoreHelpers, CodeConversions) {
    EXPECT_TRUE(c_api::route_selection_mode_from_i32(0).is_ok());
    EXPECT_EQ(c_api::route_selection_mode_from_i32(2).value(), RouteSelectionMode::Failover);
    EXPECT_TRUE(c_api::route_selection_mode_from_i32(3).is_err());
    EXPECT_TRUE(c_api::route_selection_mode_from_i32(-1).is_err());
    EXPECT_EQ(side_transport_profile_from_code(3).value(), router::SideTransportProfile::Ipv4Like);
    EXPECT_TRUE(side_transport_profile_from_code(4).error().is(TelemetryError::Kind::BadArg));
    EXPECT_TRUE(dtype_from_u32(0xFFFF'FFFF).error().is(TelemetryError::Kind::InvalidType));
    EXPECT_TRUE(width_is_valid(0) && width_is_valid(16) && !width_is_valid(3) && !width_is_valid(32));
    auto mem = runtime_memory_from_ffi(nullptr);
    ASSERT_TRUE(mem.is_ok());
    EXPECT_EQ(mem.value(), config::RuntimeMemoryConfig{});
    const auto tuning = config::runtime_tuning_config();
    EXPECT_EQ(tuning_from_ffi(tuning_to_ffi(tuning)), tuning);
}

TEST(CApiCoreHelpers, ViewToPacketRejectsInconsistentViews) {
    test::ensure_common_test_schema();
    const uint32_t ty = DataType::named("GPS_DATA").as_u32();
    const uint32_t eps[] = {DataEndpoint::named("SD_CARD").as_u32()};
    const float vals[] = {1.0f, 2.0f, 3.0f};
    SedsPacketView view{};
    view.ty = ty;
    view.data_size = sizeof(vals);
    view.sender = "NODE";
    view.sender_len = 4;
    view.endpoints = eps;
    view.num_endpoints = 1;
    view.timestamp = 9;
    view.payload = reinterpret_cast<const uint8_t*>(vals);
    view.payload_len = sizeof(vals);
    auto pkt = view_to_packet(view);
    ASSERT_TRUE(pkt.has_value());
    EXPECT_EQ(pkt->sender(), "NODE");
    EXPECT_FALSE(pkt->time_epoch_stated());
    view.time_epoch = 3;
    EXPECT_EQ(view_to_packet(view)->time_epoch(), 3);

    SedsPacketView bad = view;
    bad.data_size = 4;
    EXPECT_FALSE(view_to_packet(bad).has_value());
    bad = view;
    bad.ty = 0xFFFF'FF00;
    EXPECT_FALSE(view_to_packet(bad).has_value());
    const uint32_t bad_eps[] = {0xFFFF'FF00};
    bad = view;
    bad.endpoints = bad_eps;
    EXPECT_FALSE(view_to_packet(bad).has_value());
    bad = view;
    bad.sender = "\xff\xfe";
    bad.sender_len = 2;
    EXPECT_FALSE(view_to_packet(bad).has_value());
    // NULL sender with a length is the empty sender (upstream).
    bad = view;
    bad.sender = nullptr;
    EXPECT_TRUE(view_to_packet(bad).has_value());
}

// ---------------------------------------------------------------------------
// schema.rs
// ---------------------------------------------------------------------------

// Upstream c_api/tests/config.rs `c_abi_dtype_info_allows_metadata_only_lookup_for_endpoint_types`.
TEST(CApiCoreSchema, DtypeInfoAllowsMetadataOnlyLookupForEndpointTypes) {
    const char ep_name[] = "C_ABI_META_ONLY_EP";
    const char ty_name[] = "C_ABI_META_ONLY_TYPE";
    const uint32_t ep = 224;
    const uint32_t ty = 225;
    (void)seds_dtype_remove_by_name(ty_name, sizeof(ty_name) - 1);
    (void)seds_endpoint_remove_by_name(ep_name, sizeof(ep_name) - 1);

    ASSERT_EQ(seds_endpoint_register(ep, ep_name, sizeof(ep_name) - 1, false), 0);
    ASSERT_EQ(seds_dtype_register(ty, ty_name, sizeof(ty_name) - 1, true, 4, 2, 1, 0, 12, &ep, 1), 0);

    SedsDataTypeInfo info{};
    ASSERT_EQ(seds_dtype_get_info_by_name(ty_name, sizeof(ty_name) - 1, nullptr, 0, &info), 0);
    EXPECT_TRUE(info.exists);
    EXPECT_EQ(info.id, ty);
    EXPECT_EQ(info.num_endpoints, 1u);
    EXPECT_EQ(info.endpoints, nullptr);

    uint32_t endpoints[1] = {0};
    ASSERT_EQ(seds_dtype_get_info_by_name(ty_name, sizeof(ty_name) - 1, endpoints, 1, &info), 0);
    EXPECT_EQ(endpoints[0], ep);
    EXPECT_EQ(info.endpoints, endpoints);
    EXPECT_TRUE(info.is_static);
    EXPECT_EQ(info.element_count, 4u);
    EXPECT_EQ(info.message_data_type, 2);
    EXPECT_EQ(info.message_class, 1);
    EXPECT_EQ(info.reliable, 0);
    EXPECT_EQ(info.priority, 12);
    EXPECT_EQ(info.fixed_size, 4u);
    EXPECT_EQ(std::string(info.name, info.name_len), ty_name);
    EXPECT_EQ(seds_dtype_expected_size(ty), 4);

    // An endpoint buffer too small for the type's endpoints is BAD_ARG.
    const uint32_t two_eps[2] = {ep, ep};
    (void)two_eps;
    EXPECT_EQ(seds_dtype_get_info(ty, endpoints, 0, &info), BAD_ARG);

#if SEDSNET_FEATURE_STD
    // Embedded builds cannot remove schema entries (SEDS_BAD_ARG there).
    ASSERT_EQ(seds_dtype_remove(ty), 0);
    ASSERT_EQ(seds_endpoint_remove(ep), 0);
#endif
}

TEST(CApiCoreSchema, IdentitiesAndArgumentValidation) {
    uint32_t out = 0;
    EXPECT_EQ(seds_endpoint_identity("RADIO", 5, &out), 0);
    EXPECT_EQ(out, DataEndpoint::identity("RADIO").value);
    EXPECT_EQ(seds_dtype_identity("GPS_DATA", 8, &out), 0);
    EXPECT_EQ(out, DataType::identity("GPS_DATA").value);
    EXPECT_EQ(seds_endpoint_identity(nullptr, 5, &out), BAD_ARG);
    EXPECT_EQ(seds_endpoint_identity("RADIO", 0, &out), BAD_ARG);
    EXPECT_EQ(seds_dtype_identity("X", 1, nullptr), BAD_ARG);
    EXPECT_EQ(seds_dtype_identity("\xff", 1, &out), static_cast<int32_t>(TelemetryErrorCode::InvalidUtf8));

    EXPECT_EQ(seds_endpoint_register(240, nullptr, 0, false), BAD_ARG);
    EXPECT_EQ(seds_endpoint_register(240, "\xff", 1, false), static_cast<int32_t>(TelemetryErrorCode::Unpack));
    EXPECT_EQ(seds_endpoint_register_ex(240, "N", 1, nullptr, 3, false), BAD_ARG);
    EXPECT_EQ(seds_dtype_register_ex(240, "N", 1, nullptr, 0, false, 0, 0, 0, 0, 0, nullptr, 1), BAD_ARG);
    EXPECT_EQ(seds_dtype_register_ex(240, "N", 1, nullptr, 0, false, 0, 16, 0, 0, 0, nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_dtype_register_ex(240, "N", 1, nullptr, 0, false, 0, 0, 3, 0, 0, nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_dtype_register_ex(240, "N", 1, nullptr, 0, false, 0, 0, 0, 3, 0, nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_dtype_set_e2e_encryption_policy(240, 3), BAD_ARG);
    EXPECT_EQ(seds_schema_register_json_bytes(nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_schema_register_json_file(nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_dtype_expected_size(0xFFFF'FF00), static_cast<int32_t>(TelemetryErrorCode::InvalidType));
    EXPECT_EQ(seds_endpoint_remove_by_name(nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_dtype_remove_by_name("\xff", 1), static_cast<int32_t>(TelemetryErrorCode::Unpack));
}

TEST(CApiCoreSchema, InfoOfMissingEntriesAndDescriptions) {
    SedsEndpointInfo ep{};
    ep.exists = true;
    ASSERT_EQ(seds_endpoint_get_info(239, &ep), 0);
    EXPECT_FALSE(ep.exists);
    EXPECT_EQ(ep.id, 239u);
    EXPECT_EQ(ep.name, nullptr);
    ASSERT_EQ(seds_endpoint_get_info_by_name("NO_SUCH_EP_X", 12, &ep), 0);
    EXPECT_FALSE(ep.exists);
    EXPECT_EQ(ep.id, 0u);
    EXPECT_EQ(seds_endpoint_get_info(1, nullptr), BAD_ARG);

    SedsDataTypeInfo ty{};
    ty.exists = true;
    ASSERT_EQ(seds_dtype_get_info(4000, nullptr, 0, &ty), 0);
    EXPECT_FALSE(ty.exists);
    EXPECT_EQ(ty.id, 4000u);
    ASSERT_EQ(seds_dtype_get_info_by_name("NO_SUCH_TYPE_X", 14, nullptr, 0, &ty), 0);
    EXPECT_FALSE(ty.exists);
    EXPECT_EQ(ty.id, 0u);

    const char name[] = "C_ABI_DESC_EP";
    const char desc[] = "described";
    (void)seds_endpoint_remove(238);
    if (seds_endpoint_exists(238)) GTEST_SKIP() << "embedded: entry from an earlier run of this test remains";
    ASSERT_EQ(seds_endpoint_register_ex(238, name, sizeof(name) - 1, desc, sizeof(desc) - 1, true), 0);
    EXPECT_TRUE(seds_endpoint_exists(238));
    ASSERT_EQ(seds_endpoint_get_info_by_name(name, sizeof(name) - 1, &ep), 0);
    EXPECT_TRUE(ep.exists);
    EXPECT_EQ(ep.id, 238u);
    EXPECT_TRUE(ep.link_local_only);
    EXPECT_EQ(std::string(ep.name, ep.name_len), name);
    EXPECT_EQ(std::string(ep.description, ep.description_len), desc);
#if SEDSNET_FEATURE_STD
    // Embedded builds cannot remove schema entries (SEDS_BAD_ARG there).
    ASSERT_EQ(seds_endpoint_remove_by_name(name, sizeof(name) - 1), 0);
    EXPECT_FALSE(seds_endpoint_exists(238));
#endif
    EXPECT_FALSE(seds_dtype_exists(4000));
}

// ---------------------------------------------------------------------------
// packet.rs
// ---------------------------------------------------------------------------

namespace {

struct ViewFixture {
    std::vector<uint32_t> eps;
    std::vector<uint8_t> payload;
    SedsPacketView view{};
    ViewFixture(uint32_t ty, std::vector<uint8_t> bytes) : payload(std::move(bytes)) {
        eps = {DataEndpoint::named("SD_CARD").as_u32(), DataEndpoint::named("RADIO").as_u32()};
        view.ty = ty;
        view.data_size = payload.size();
        view.sender = "BOARD";
        view.sender_len = 5;
        view.endpoints = eps.data();
        view.num_endpoints = eps.size();
        view.timestamp = 1234;
        view.payload = payload.data();
        view.payload_len = payload.size();
    }
};

std::vector<uint8_t> f32_bytes(std::initializer_list<float> vals) {
    std::vector<uint8_t> out(vals.size() * 4);
    size_t i = 0;
    for (float v : vals) std::memcpy(out.data() + 4 * i++, &v, 4);
    return out;
}

}  // namespace

TEST(CApiCorePacket, PackUnpackOwnedRoundTrip) {
    test::ensure_common_test_schema();
    ViewFixture f(DataType::named("GPS_DATA").as_u32(), f32_bytes({1.5f, -2.0f, 3.25f}));
    // Every call builds a fresh packet from the view, with the process nonce
    // sequence (as upstream): a nonzero nonce can make a later encoding
    // longer, so size the buffer from the call that writes it.
    ASSERT_GT(seds_pkt_pack_len(&f.view), 0);
    std::vector<uint8_t> wire(64);
    const int32_t len = seds_pkt_pack(&f.view, wire.data(), wire.size());
    ASSERT_GT(len, 0);
    ASSERT_LE(static_cast<size_t>(len), wire.size());
    wire.resize(static_cast<size_t>(len));
    EXPECT_GE(seds_pkt_pack(&f.view, nullptr, 0), len);
    EXPECT_GE(seds_pkt_pack(&f.view, wire.data(), 1), len);
    EXPECT_EQ(seds_pkt_validate_packed(wire.data(), wire.size()), 0);
    EXPECT_EQ(seds_pkt_validate_packed(wire.data(), 3), static_cast<int32_t>(TelemetryErrorCode::Unpack));
    EXPECT_EQ(seds_pkt_validate_packed(nullptr, 3), BAD_ARG);

    SedsOwnedPacket* owned = seds_pkt_unpack_owned(wire.data(), wire.size());
    ASSERT_NE(owned, nullptr);
    SedsPacketView v{};
    ASSERT_EQ(seds_owned_pkt_view(owned, &v), 0);
    EXPECT_EQ(v.ty, f.view.ty);
    EXPECT_EQ(v.data_size, 12u);
#if SEDSNET_FEATURE_STD
    // Embedded wire frames carry the sender as a compact address.
    EXPECT_EQ(std::string(v.sender, v.sender_len), "BOARD");
#endif
    ASSERT_EQ(v.num_endpoints, 2u);
    EXPECT_EQ(v.endpoints[0], f.eps[0]);
    EXPECT_EQ(v.endpoints[1], f.eps[1]);
    EXPECT_EQ(v.timestamp, 1234u);
    EXPECT_EQ(std::vector<uint8_t>(v.payload, v.payload + v.payload_len), f.payload);
    EXPECT_EQ(seds_owned_pkt_view(owned, nullptr), BAD_ARG);
    EXPECT_EQ(seds_owned_pkt_view(nullptr, &v), BAD_ARG);

    float vals[3] = {};
    EXPECT_EQ(seds_pkt_get_f32(&v, nullptr, 0), 3);
    EXPECT_EQ(seds_pkt_get_f32(&v, vals, 2), 3);
    EXPECT_EQ(vals[0], 0.0f);
    ASSERT_EQ(seds_pkt_get_f32(&v, vals, 3), 3);
    EXPECT_EQ(vals[0], 1.5f);
    EXPECT_EQ(vals[1], -2.0f);
    EXPECT_EQ(vals[2], 3.25f);
    double d[3];
    EXPECT_EQ(seds_pkt_get_f64(&v, d, 3), static_cast<int32_t>(TelemetryErrorCode::TypeMismatch));
    seds_owned_pkt_free(owned);
    seds_owned_pkt_free(nullptr);

    SedsOwnedHeader* hdr = seds_pkt_unpack_header_owned(wire.data(), wire.size());
    ASSERT_NE(hdr, nullptr);
    SedsPacketView hv{};
    ASSERT_EQ(seds_owned_header_view(hdr, &hv), 0);
    EXPECT_EQ(hv.ty, f.view.ty);
    EXPECT_EQ(hv.data_size, 0u);
    EXPECT_EQ(hv.payload, nullptr);
    EXPECT_EQ(hv.payload_len, 0u);
#if SEDSNET_FEATURE_STD
    EXPECT_EQ(std::string(hv.sender, hv.sender_len), "BOARD");
#endif
    EXPECT_EQ(hv.num_endpoints, 2u);
    EXPECT_EQ(hv.timestamp, 1234u);
    seds_owned_header_free(hdr);
    EXPECT_EQ(seds_pkt_unpack_header_owned(nullptr, 1), nullptr);
    EXPECT_EQ(seds_pkt_unpack_owned(wire.data(), 2), nullptr);
}

TEST(CApiCorePacket, RawAccessorsAndTypedExtraction) {
    test::ensure_common_test_schema();
    ViewFixture f(DataType::named("GPS_DATA").as_u32(), f32_bytes({1.0f, 2.0f, 3.0f}));
    size_t n = 99;
    EXPECT_EQ(seds_pkt_bytes_ptr(&f.view, &n), f.payload.data());
    EXPECT_EQ(n, 12u);
    EXPECT_EQ(seds_pkt_bytes_ptr(nullptr, &n), nullptr);
    EXPECT_EQ(seds_pkt_data_ptr(&f.view, 4, &n), f.payload.data());
    EXPECT_EQ(n, 3u);
    n = 99;
    EXPECT_EQ(seds_pkt_data_ptr(&f.view, 8, &n), nullptr);
    EXPECT_EQ(n, 0u);
    n = 99;
    EXPECT_EQ(seds_pkt_data_ptr(&f.view, 3, &n), nullptr);
    EXPECT_EQ(n, 99u);  // invalid width: out_count untouched

    uint8_t raw[12];
    EXPECT_EQ(seds_pkt_copy_bytes(&f.view, nullptr, 0), 12);
    EXPECT_EQ(seds_pkt_copy_bytes(&f.view, raw, 11), 12);
    EXPECT_EQ(seds_pkt_copy_bytes(&f.view, raw, 12), 12);
    EXPECT_EQ(std::memcmp(raw, f.payload.data(), 12), 0);

    uint16_t halves[6];
    EXPECT_EQ(seds_pkt_copy_data(&f.view, 2, halves, 5), 6);
    EXPECT_EQ(seds_pkt_copy_data(&f.view, 2, halves, 6), 6);
    EXPECT_EQ(seds_pkt_copy_data(&f.view, 8, halves, 6), BAD_ARG);
    EXPECT_EQ(seds_pkt_copy_data(&f.view, 0, halves, 6), BAD_ARG);

    float out[3];
    EXPECT_EQ(seds_pkt_get_typed(&f.view, out, 3, 4, SEDS_EK_FLOAT), 3);
    EXPECT_EQ(out[2], 3.0f);
    EXPECT_EQ(seds_pkt_get_typed(&f.view, out, 2, 4, SEDS_EK_FLOAT), 3);
    uint32_t u[3];
    EXPECT_EQ(seds_pkt_get_typed(&f.view, u, 3, 4, SEDS_EK_UNSIGNED), 3);
    uint32_t one;
    std::memcpy(&one, f.payload.data(), 4);
    EXPECT_EQ(u[0], one);
    EXPECT_EQ(seds_pkt_get_typed(&f.view, u, 6, 2, SEDS_EK_FLOAT), BAD_ARG);
    EXPECT_EQ(seds_pkt_get_typed(&f.view, u, 3, 4, static_cast<SedsElemKind>(7)), BAD_ARG);
    EXPECT_EQ(seds_pkt_get_typed(&f.view, u, 3, 5, SEDS_EK_UNSIGNED), BAD_ARG);
    SedsPacketView empty = f.view;
    empty.payload_len = 0;
    EXPECT_EQ(seds_pkt_get_typed(&empty, u, 3, 0, SEDS_EK_UNSIGNED), 0);
    EXPECT_EQ(seds_pkt_copy_bytes(&empty, nullptr, 0), 0);

    // String payloads: invalid view is BAD_ARG; non-string type mismatch.
    char sbuf[8];
    EXPECT_LT(seds_pkt_get_string(&f.view, sbuf, sizeof(sbuf)), 0);
    SedsPacketView bad = f.view;
    bad.data_size = 1;
    EXPECT_EQ(seds_pkt_get_string_len(&bad), BAD_ARG);
    EXPECT_EQ(seds_pkt_pack_len(&bad), BAD_ARG);
    EXPECT_EQ(seds_pkt_pack(nullptr, nullptr, 0), BAD_ARG);
}

// ---------------------------------------------------------------------------
// crypto.rs
// ---------------------------------------------------------------------------

namespace {

SedsResult fake_seal(uint32_t, const uint8_t*, size_t, const uint8_t*, size_t, const uint8_t* pt, size_t pt_len,
                     uint8_t* ct, size_t ct_cap, size_t* ct_len, uint8_t* tag, size_t tag_cap, size_t* tag_len,
                     void*) {
    if (ct_cap < pt_len || tag_cap < 1) return SEDS_SIZE_MISMATCH;
    for (size_t i = 0; i < pt_len; ++i) ct[i] = pt[i] ^ 0x5A;
    *ct_len = pt_len;
    tag[0] = 0xAA;
    *tag_len = 1;
    return SEDS_OK;
}

SedsResult fake_open(uint32_t, const uint8_t*, size_t, const uint8_t*, size_t, const uint8_t* ct, size_t ct_len,
                     const uint8_t* tag, size_t tag_len, uint8_t* pt, size_t pt_cap, size_t* pt_len, void*) {
    if (tag_len != 1 || tag[0] != 0xAA) return SEDS_PERMISSION_DENIED;
    if (pt_cap < ct_len) return SEDS_SIZE_MISMATCH;
    for (size_t i = 0; i < ct_len; ++i) pt[i] = ct[i] ^ 0x5A;
    *pt_len = ct_len;
    return SEDS_OK;
}

}  // namespace

TEST(CApiCoreCrypto, SoftwareKeysProviderAndCredentials) {
    seds_crypto_clear_provider();
    seds_crypto_clear_software_keys();
    EXPECT_FALSE(seds_crypto_available());
    EXPECT_EQ(seds_crypto_register_provider(nullptr, fake_open, nullptr), SEDS_BAD_ARG);
    EXPECT_EQ(seds_crypto_register_software_key(1, nullptr, 0), SEDS_BAD_ARG);

    std::array<uint8_t, 32> key{};
    for (size_t i = 0; i < key.size(); ++i) key[i] = static_cast<uint8_t>(i);
    ASSERT_EQ(seds_crypto_register_software_key(7, key.data(), key.size()), SEDS_OK);
    EXPECT_TRUE(seds_crypto_software_key_registered(7));
    EXPECT_TRUE(seds_crypto_software_available());
    EXPECT_TRUE(seds_crypto_available());
    EXPECT_FALSE(seds_crypto_provider_registered());

    const uint8_t nonce[12] = {1, 2, 3};
    const uint8_t aad[3] = {9, 9, 9};
    const uint8_t pt[5] = {'h', 'e', 'l', 'l', 'o'};
    uint8_t ct[16];
    uint8_t tag[16];
    size_t ct_len = 0;
    size_t tag_len = 0;
    ASSERT_EQ(seds_crypto_seal(7, nonce, sizeof(nonce), aad, sizeof(aad), pt, sizeof(pt), ct, sizeof(ct), &ct_len, tag,
                               sizeof(tag), &tag_len),
              SEDS_OK);
    EXPECT_EQ(ct_len, sizeof(pt));
    EXPECT_EQ(tag_len, 16u);
    uint8_t back[16];
    size_t back_len = 0;
    ASSERT_EQ(seds_crypto_open(7, nonce, sizeof(nonce), aad, sizeof(aad), ct, ct_len, tag, tag_len, back, sizeof(back),
                               &back_len),
              SEDS_OK);
    EXPECT_EQ(back_len, sizeof(pt));
    EXPECT_EQ(std::memcmp(back, pt, sizeof(pt)), 0);
    tag[0] ^= 1;
    EXPECT_LT(seds_crypto_open(7, nonce, sizeof(nonce), aad, sizeof(aad), ct, ct_len, tag, tag_len, back, sizeof(back),
                               &back_len),
              0);
    EXPECT_EQ(seds_crypto_seal(7, nullptr, 1, aad, 0, pt, 0, ct, 0, &ct_len, tag, 0, &tag_len), SEDS_BAD_ARG);
    EXPECT_EQ(seds_crypto_open(7, nonce, 0, aad, 0, ct, 0, tag, 0, nullptr, 0, &back_len), SEDS_BAD_ARG);
    EXPECT_TRUE(seds_crypto_remove_software_key(7));
    EXPECT_FALSE(seds_crypto_remove_software_key(7));

    ASSERT_EQ(seds_crypto_register_provider(fake_seal, fake_open, nullptr), SEDS_OK);
    EXPECT_TRUE(seds_crypto_provider_registered());
    ASSERT_EQ(seds_crypto_seal(3, nonce, sizeof(nonce), nullptr, 0, pt, sizeof(pt), ct, sizeof(ct), &ct_len, tag,
                               sizeof(tag), &tag_len),
              SEDS_OK);
    EXPECT_EQ(tag_len, 1u);
    EXPECT_EQ(ct[0], 'h' ^ 0x5A);
    seds_crypto_clear_provider();
    EXPECT_FALSE(seds_crypto_provider_registered());

    uint8_t cred[SEDS_MANAGED_CREDENTIAL_LEN];
    size_t cred_len = 0;
    ASSERT_EQ(seds_crypto_issue_managed_credential(key.data(), key.size(), 42, 5, 6, 100, 200, 0x3, cred, sizeof(cred),
                                                   &cred_len),
              SEDS_OK);
    EXPECT_EQ(cred_len, static_cast<size_t>(SEDS_MANAGED_CREDENTIAL_LEN));
    SedsManagedCredentialInfo info{};
    ASSERT_EQ(seds_crypto_verify_managed_credential(key.data(), key.size(), cred, cred_len, 150, &info), SEDS_OK);
    EXPECT_EQ(info.subject_id, 42u);
    EXPECT_EQ(info.key_id, 5u);
    EXPECT_EQ(info.epoch, 6u);
    EXPECT_EQ(info.not_before_ms, 100u);
    EXPECT_EQ(info.not_after_ms, 200u);
    EXPECT_EQ(info.permissions, 3u);
    EXPECT_LT(seds_crypto_verify_managed_credential(key.data(), key.size(), cred, cred_len, 500, &info), 0);
    EXPECT_EQ(seds_crypto_verify_managed_credential(key.data(), key.size(), cred, cred_len - 1, 150, &info),
              SEDS_BAD_ARG);
    EXPECT_EQ(seds_crypto_issue_managed_credential(nullptr, 1, 0, 0, 0, 0, 0, 0, cred, sizeof(cred), &cred_len),
              SEDS_BAD_ARG);
}

// ---------------------------------------------------------------------------
// json.rs (golden strings from upstream's own renderers)
// ---------------------------------------------------------------------------

namespace {

discovery::TopologyBoardNode board(const std::string& tag) {
    discovery::TopologyBoardNode b;
    b.sender_id = tag + "\"\\\n\r\t\x01\xC2\x85\x7F\xC3\xA9";
    b.reachable_endpoints = {DataEndpoint(200), DataEndpoint(250), DataEndpoint(202)};
    b.reachable_timesync_sources = {"ts_a", "ts\xC2\x9F" "b"};
    b.connections = {"c1"};
    return b;
}

}  // namespace

TEST(CApiCoreJson, TopologyMatchesUpstream) {
    discovery::TopologySnapshot topo;
    topo.advertised_endpoints = {DataEndpoint(201), DataEndpoint(251)};
    topo.advertised_timesync_sources = {"src"};
    topo.routers = {board("R1"), board("R2")};
    topo.links = {discovery::TopologyLink{"a", std::string("b\0", 2)}};
    discovery::TopologySideRoute route;
    route.side_id = 3;
    route.side_name = "UART";
    route.reachable_endpoints = {DataEndpoint(200)};
    route.reachable_network_variables = {DataType(14), DataType(4000)};
    discovery::TopologyAnnouncerRoute a1;
    a1.sender_id = "ANN";
    a1.reachable_network_variables = {DataType(7)};
    a1.reachable_timesync_sources = {"x"};
    a1.routers = {board("B")};
    a1.last_seen_ms = 11;
    a1.age_ms = 12;
    discovery::TopologyAnnouncerRoute a2;
    a2.sender_id = "ANN2";
    a2.reachable_endpoints = {DataEndpoint(201)};
    a2.last_seen_ms = UINT64_MAX;
    a2.age_ms = 0;
    route.announcers = {a1, a2};
    route.last_seen_ms = 21;
    route.age_ms = 22;
    topo.routes = {route};
    topo.current_announce_interval_ms = 31;
    topo.next_announce_ms = 32;
    EXPECT_EQ(topology_snapshot_to_json(topo), GOLDEN_TOPOLOGY);
    EXPECT_EQ(topology_snapshot_to_json(discovery::TopologySnapshot{}), GOLDEN_TOPOLOGY_EMPTY);
}

TEST(CApiCoreJson, ClientStatsMatchesUpstream) {
    discovery::ClientStatsSnapshot c;
    c.sender_id = "CLIENT\x02";
    c.connected = true;
    c.side_ids = {0, 5};
    c.side_names = {"s0", "s\"5"};
    c.last_seen_ms = 41;
    c.age_ms = std::nullopt;
    c.reachable_endpoints = {DataEndpoint(202), DataEndpoint(252)};
    c.reachable_timesync_sources = {"t"};
    c.packets_sent = 1;
    c.packets_received = 2;
    c.bytes_sent = 3;
    c.bytes_received = UINT64_MAX;
    EXPECT_EQ(client_stats_snapshot_to_json(c), GOLDEN_CLIENT);
}

TEST(CApiCoreJson, RuntimeStatsMatchesUpstream) {
    uint64_t n = 100;
    auto next = [&] { return ++n; };
    diagnostics::RuntimeSideStats side;
    side.side_id = next();
    side.side_name = "SIDE\\1";
    side.reliable_enabled = true;
    side.link_local_enabled = false;
    side.header_template_enabled = true;
    side.max_frame_bytes = next();
    side.compact_header_target_bytes = next();
    side.side_transport_profile = "ipv6_like";
    side.ingress_enabled = false;
    side.egress_enabled = true;
    side.tx_packets = next();
    side.tx_bytes = next();
    side.rx_packets = next();
    side.rx_bytes = next();
    side.relayed_tx_packets = next();
    side.relayed_tx_bytes = next();
    side.relayed_rx_packets = next();
    side.relayed_rx_bytes = next();
    side.local_delivery_packets = next();
    side.tx_retries = next();
    side.tx_handler_failures = next();
    side.local_handler_failures = next();
    side.total_handler_retries = next();
    side.side_transport_full_frames = next();
    side.side_transport_compact_frames = next();
    side.side_transport_compact_delta_frames = next();
    side.side_transport_compact_omitted_timestamp_frames = next();
    side.side_transport_chunk_frames = next();
    side.side_transport_chunk_reclaims = next();
    side.side_transport_raw_bytes = next();
    side.side_transport_wire_bytes = next();
    side.side_transport_bytes_saved = next();
    side.side_transport_min_compact_overhead_bytes = next();
    side.side_transport_max_compact_overhead_bytes = std::nullopt;
    side.side_transport_compact_target_misses = next();
    side.side_transport_template_evictions = next();
    side.side_transport_tx_template_count = next();
    side.side_transport_rx_template_count = next();
    side.max_side_transport_templates = next();
    auto& a = side.adaptive;
    a.auto_balancing_enabled = true;
    a.estimated_capacity_bps = next();
    a.peak_capacity_bps = next();
    a.current_usage_bps = next();
    a.peak_usage_bps = next();
    a.available_headroom_bps = next();
    a.effective_weight = next();
    a.last_observed_ms = next();
    a.sample_count = next();
    a.capacity_source = 250;
    a.latency_us = next();
    a.latency_samples = next();
    a.loss_per_1024 = 65535;
    a.backlog_us = next();
    a.rx_gap_ms = next();
    a.last_rx_ms = next();
    a.health = "degraded";
    diagnostics::RuntimeTypeStats t1;
    t1.data_type = DataType(9);
    t1.tx_packets = next();
    t1.tx_bytes = next();
    t1.rx_packets = next();
    t1.rx_bytes = next();
    t1.relayed_tx_packets = next();
    t1.relayed_tx_bytes = next();
    t1.relayed_rx_packets = next();
    t1.relayed_rx_bytes = next();
    t1.tx_retries = next();
    t1.handler_failures = next();
    diagnostics::RuntimeTypeStats t2;
    t2.data_type = DataType(4095);
    t2.handler_failures = UINT64_MAX;
    side.data_types = {t1, t2};
    auto side2 = side;
    side2.side_id = 0;
    side2.data_types.clear();
    side2.side_transport_min_compact_overhead_bytes = std::nullopt;
    side2.side_transport_max_compact_overhead_bytes = 7;

    diagnostics::RuntimeStatsSnapshot snap;
    snap.sides = {side, side2};
    snap.route_modes = {{std::nullopt, RouteSelectionMode::Weighted, 5},
                        {2, std::nullopt, 0},
                        {1, RouteSelectionMode::Failover, 1},
                        {3, RouteSelectionMode::Fanout, 2}};
    snap.route_overrides = {{std::nullopt, 1, false}, {4, 2, true}};
    snap.typed_route_overrides = {{0, DataType(33), 9, true}};
    snap.route_weights = {{std::nullopt, 3, UINT32_MAX}};
    snap.route_priorities = {{8, 4, 77}};
    snap.queues = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    snap.reliable.reliable_return_route_count = 12;
    snap.reliable.end_to_end_pending_count = 13;
    snap.reliable.end_to_end_pending_destination_count = 14;
    snap.reliable.end_to_end_acked_cache_count = 15;
    snap.reliable.exhausted = {16, 17, 18, 19, 20, 21, 22, 23};
    snap.reliable.anti_replay = {65535, 24, 25, 26, 27, 28, 29, 30, 31};
    snap.discovery = {32, 33, 34, std::nullopt};
    snap.total_handler_failures = 35;
    snap.total_handler_retries = 36;
    snap.timesync_sub_minimum_rejects = 37;
    EXPECT_EQ(runtime_stats_snapshot_to_json(snap), GOLDEN_RUNTIME);

    diagnostics::RuntimeStatsSnapshot empty;
    empty.discovery.next_announce_ms = 0;
    EXPECT_EQ(runtime_stats_snapshot_to_json(empty), GOLDEN_RUNTIME_EMPTY);
}

#if SEDSNET_FEATURE_STD
// Upstream c_api/tests/stats_profiles.rs `destination_paths_json_rows_have_every_field`
// (exact bytes instead of a serde_json parse).
TEST(CApiCoreJson, DestinationPathsMatchUpstream) {
    std::vector<diagnostics::DestinationPathStats> rows(2);
    rows[0].destination = 7;
    rows[0].sender_id = "BOARD \"A\"";
    rows[0].side_id = 1;
    rows[0].side_name = "RADIO";
    rows[0].latency_us = 30'000;
    rows[0].samples = 3;
    rows[0].last_sample_ms = 1234;
    rows[0].first_hop_capacity_bps = 2'400;
    rows[0].source = "timesync";
    rows[1].destination = UINT64_MAX;
    rows[1].sender_id = std::nullopt;
    rows[1].side_id = 0;
    rows[1].side_name = "x\x1f\xC2\x80";
    rows[1].source = "receipt";
    EXPECT_EQ(destination_paths_to_json(rows), GOLDEN_PATHS);
    EXPECT_EQ(destination_paths_to_json({}), GOLDEN_PATHS_EMPTY);
}

// Port of upstream c_api/tests/stats_profiles.rs
// `destination_paths_json_rows_have_every_field`.
TEST(CApiCoreJson, DestinationPathsJsonRowsHaveEveryField) {
    std::vector<diagnostics::DestinationPathStats> rows(1);
    rows[0].destination = 7;
    rows[0].sender_id = "BOARD \"A\"";
    rows[0].side_id = 1;
    rows[0].side_name = "RADIO";
    rows[0].latency_us = 30'000;
    rows[0].samples = 3;
    rows[0].last_sample_ms = 1234;
    rows[0].first_hop_capacity_bps = 2'400;
    rows[0].source = "timesync";
    const std::string text = destination_paths_to_json(rows);
    sedsnet::json::JsonParser parser(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    sedsnet::json::JsonValue doc;
    ASSERT_TRUE(parser.parse_content(doc)) << text;
    ASSERT_TRUE(parser.at_end()) << text;
    ASSERT_EQ(doc.kind, sedsnet::json::JsonValue::Kind::Array);
    ASSERT_FALSE(doc.array.empty());
    const auto& row = doc.array[0];
    auto field = [&](std::string_view key) -> const sedsnet::json::JsonValue& {
        for (const auto& [k, v] : row.object) {
            if (k == key) return v;
        }
        ADD_FAILURE() << "missing " << key;
        static const sedsnet::json::JsonValue null_value;
        return null_value;
    };
    auto expect_u64 = [&](std::string_view key, uint64_t want) {
        const auto& v = field(key);
        EXPECT_EQ(v.kind, sedsnet::json::JsonValue::Kind::U64) << key;
        EXPECT_EQ(v.u, want) << key;
    };
    auto expect_str = [&](std::string_view key, std::string_view want) {
        const auto& v = field(key);
        EXPECT_EQ(v.kind, sedsnet::json::JsonValue::Kind::String) << key;
        EXPECT_EQ(v.s, want) << key;
    };
    expect_u64("destination", 7);
    expect_str("sender_id", "BOARD \"A\"");
    expect_u64("side_id", 1);
    expect_str("side_name", "RADIO");
    expect_u64("latency_us", 30'000);
    expect_u64("samples", 3);
    expect_u64("last_sample_ms", 1234);
    expect_u64("first_hop_capacity_bps", 2'400);
    expect_str("source", "timesync");
}
#endif
