// Core-group C API tests that need a router (src/c_api/{runtime,identity,
// stats,logging,batch,compact_bundle,fec}.cpp). Ports of upstream
// src/c_api.rs `pending_copy_contract_tests`, src/c_api/fec.rs tests,
// src/c_api/tests.rs (`fixed_unsigned_bytes_*`, `zstd_workspace_*`),
// src/c_api/tests/config.rs (runtime tuning / device identifier),
// src/c_api/tests/logging_topology.rs and src/c_api/tests/stats_profiles.rs
// (router-only tests; those driving a router and a relay together are in
// router_relay_combined_test.cpp).
#include "c_api.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../unit/test_support.hpp"
#include "crc32.hpp"
#include "fec.hpp"
#include "relay_test_support.hpp"
#include "router_test_support.hpp"

using namespace sedsnet;
using namespace sedsnet::capi_test;

namespace {

#include "../unit/c_api_core_golden.inc"

constexpr int32_t BAD_ARG = -10;

std::string export_json(SedsRouter* r, int32_t (*len_fn)(SedsRouter*), SedsResult (*export_fn)(SedsRouter*, char*, size_t)) {
    const int32_t len = len_fn(r);
    EXPECT_GT(len, 0);
    std::vector<char> buf(static_cast<size_t>(len), '\0');
    EXPECT_EQ(export_fn(r, buf.data(), buf.size()), SEDS_OK);
    return std::string(buf.data());
}

bool has_key(const std::string& json, const char* key) { return json.find(std::string("\"") + key + "\":") != std::string::npos; }

SedsRouter* plain_router() {
    SedsRouter* r = seds_router_new(nullptr, nullptr, nullptr, 0);
    EXPECT_NE(r, nullptr);
    return r;
}

std::mutex FRAMES_MU;
std::vector<std::vector<uint8_t>> FRAMES;

SedsResult keep(const uint8_t* bytes, size_t len, void*) {
    std::lock_guard<std::mutex> g(FRAMES_MU);
    FRAMES.emplace_back(bytes, bytes + len);
    return SEDS_OK;
}

}  // namespace

// ---------------------------------------------------------------------------
// runtime.rs
// ---------------------------------------------------------------------------

TEST(CApiCoreRuntime, ErrorStringsMatchUpstream) {
    for (const auto& g : GOLDEN_ERRORS) {
        char buf[64];
        EXPECT_EQ(static_cast<int32_t>(seds_error_to_string(g.code, buf, sizeof(buf))), g.status) << g.code;
        EXPECT_STREQ(buf, g.text);
        EXPECT_EQ(seds_error_to_string_len(g.code), g.len);
    }
    char small[4];
    EXPECT_EQ(seds_error_to_string(0, small, sizeof(small)), 8);
    EXPECT_STREQ(small, "SED");
    EXPECT_EQ(seds_error_to_string(0, nullptr, 0), 8);
    EXPECT_EQ(seds_error_to_string(0, nullptr, 4), SEDS_BAD_ARG);
}

// Upstream c_api/tests/config.rs `c_abi_runtime_tuning_config_roundtrips_current_values`.
TEST(CApiCoreRuntime, TuningConfigRoundtripsCurrentValues) {
    SedsRuntimeTuningConfig cfg{};
    ASSERT_EQ(seds_get_runtime_tuning_config(&cfg), 0);
    EXPECT_GT(cfg.static_string_length, 0u);
    EXPECT_GT(cfg.reliable_max_pending, 0u);
    EXPECT_EQ(cfg.batch_max_bytes, config::BATCH_MAX_BYTES);
    EXPECT_EQ(seds_set_runtime_tuning_config(&cfg), 0);
    EXPECT_EQ(seds_get_runtime_tuning_config(nullptr), BAD_ARG);
    EXPECT_EQ(seds_set_runtime_tuning_config(nullptr), BAD_ARG);
}

// Upstream c_api/tests/config.rs `c_abi_runtime_device_identifier_roundtrips`.
TEST(CApiCoreRuntime, DeviceIdentifierRoundtrips) {
    const std::string before = config::runtime_device_identifier();
    const char value[] = "C_ABI_RUNTIME_NODE";
    ASSERT_EQ(seds_set_runtime_device_identifier(value, sizeof(value) - 1), 0);
    char buf[64];
    ASSERT_EQ(seds_runtime_device_identifier(buf, sizeof(buf)), 0);
    EXPECT_STREQ(buf, "C_ABI_RUNTIME_NODE");
    ASSERT_EQ(seds_set_runtime_device_identifier(before.data(), before.size()), 0);
    EXPECT_EQ(seds_set_runtime_device_identifier(nullptr, 0), BAD_ARG);
}

namespace {
std::atomic<uint64_t> FAKE_US{0};
uint64_t fake_us() { return FAKE_US.load(); }
uint64_t fake_ms(void* user) { return *static_cast<uint64_t*>(user); }
}  // namespace

TEST(CApiCoreRuntime, FfiClockPrefersTheMicrosecondClock) {
    uint64_t ms = 42;
    c_api::FfiClock clock(fake_ms, &ms);
    EXPECT_EQ(clock.now_ms(), 42u);
    EXPECT_EQ(clock.now_ns(), 42'000'000u);
    FAKE_US = 5'123'456;
    seds_set_clock_us(fake_us);
    EXPECT_EQ(clock.now_ms(), 5'123u);
    EXPECT_EQ(clock.now_ns(), 5'123'456'000u);
    seds_set_clock_us(nullptr);
    EXPECT_FALSE(c_api::clock_us().has_value());
    c_api::FfiClock none(nullptr, nullptr);
    EXPECT_EQ(none.now_ms(), 0u);
}

// ---------------------------------------------------------------------------
// stats.rs / identity.rs
// ---------------------------------------------------------------------------

// Upstream c_api.rs `caller_storage_contract_rejects_null_misaligned_and_oversized_arrays`.
TEST(CApiCoreStats, CallerStorageContractRejectsNullMisalignedAndOversizedArrays) {
    static_assert(sizeof(SedsReliablePendingRow) == 64);
    SedsRouter* r = plain_router();
    SedsReliablePendingRow row{};
    row.packet_id = 42;
    EXPECT_EQ(seds_router_copy_reliable_pending(nullptr, 0, &row, 1), BAD_ARG);
    EXPECT_EQ(seds_router_copy_reliable_pending(r, 0, nullptr, 1), BAD_ARG);
    auto* misaligned = reinterpret_cast<SedsReliablePendingRow*>(reinterpret_cast<uint8_t*>(&row) + 1);
    EXPECT_EQ(seds_router_copy_reliable_pending(r, 0, misaligned, 1), BAD_ARG);
    EXPECT_EQ(seds_router_copy_reliable_pending(r, 0, &row, static_cast<size_t>(PTRDIFF_MAX) / 64 + 1), BAD_ARG);
    EXPECT_EQ(seds_router_copy_reliable_pending(r, 0, nullptr, 0), 0);
    EXPECT_EQ(seds_router_copy_reliable_pending(r, SIZE_MAX, &row, 1), 0);
    const SedsReliablePendingRow zero{};
    EXPECT_EQ(std::memcmp(&row, &zero, sizeof(row)), 0);
    seds_router_free(r);
}

namespace {
// Body shared by the two upstream counter tests (identical but for the
// function under test).
void counters_validate_buffers_and_keep_output_bounds(int32_t (*copy)(SedsRouter*, uint32_t*, size_t)) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    EXPECT_EQ(copy(router, nullptr, 0), 16);
    EXPECT_LT(copy(nullptr, nullptr, 0), 0);
    EXPECT_LT(copy(router, nullptr, 1), 0);
    uint32_t words[18];
    std::fill(std::begin(words), std::end(words), UINT32_MAX);
    EXPECT_EQ(copy(router, words, 2), 16);
    EXPECT_EQ(words[0], 1u);
    EXPECT_NE(words[1], UINT32_MAX);
    for (size_t i = 2; i < 18; ++i) EXPECT_EQ(words[i], UINT32_MAX);
    EXPECT_EQ(copy(router, words, 18), 16);
    EXPECT_EQ(words[16], UINT32_MAX);
    EXPECT_EQ(words[17], UINT32_MAX);
    auto* misaligned = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(words) + 1);
    EXPECT_LT(copy(router, misaligned, 1), 0);
    seds_router_free(router);
}
}  // namespace

// Upstream c_api/tests/stats_profiles.rs.
TEST(CApiCoreStats, CAbiMemoryCountersValidateBuffersAndKeepOutputBounds) {
    counters_validate_buffers_and_keep_output_bounds(seds_router_copy_memory_counters);
}

// Upstream c_api/tests/logging_topology.rs.
TEST(CApiCoreStats, CAbiQueueCountersValidateBuffersAndKeepOutputBounds) {
    counters_validate_buffers_and_keep_output_bounds(seds_router_copy_queue_counters);
}

// Not an upstream test.
TEST(CApiCoreStats, HasQueuedWorkValidatesTheHandle) {
    SedsRouter* r = plain_router();
    EXPECT_EQ(seds_router_has_queued_work(r), 0);
    EXPECT_LT(seds_router_has_queued_work(nullptr), 0);
    seds_router_free(r);
}

// Upstream c_api/tests/stats_profiles.rs.
TEST(CApiCoreStats, RouterCAbiRuntimeStatsJsonHasExpectedSchema) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    const char side_name[] = "UPLINK";
    const int32_t side_id =
        seds_router_add_side_packed(router, side_name, sizeof(side_name) - 1, packed_ok_cb, nullptr, false);
    ASSERT_GE(side_id, 0);
    const DataEndpoint ep(101);
    auto discovery = discovery::build_discovery_announce("REMOTE_A", 0, std::span<const DataEndpoint>(&ep, 1));
    ASSERT_TRUE(discovery.is_ok());
    EXPECT_TRUE(router->inner->rx_from_side(discovery.value(), static_cast<size_t>(side_id)).is_ok());
    const auto topology =
        parse_json(export_json(router, seds_router_export_topology_len, seds_router_export_topology));
    assert_topology_json_shape(topology, "TEST_PLATFORM");
    const auto runtime =
        parse_json(export_json(router, seds_router_export_runtime_stats_len, seds_router_export_runtime_stats));
    assert_runtime_json_shape(runtime, "UPLINK");
    seds_router_free(router);
}

// Upstream c_api/tests/stats_profiles.rs.
TEST(CApiCoreStats, RouterCAbiPackedProfileSetsCompactSideOptions) {
    SedsRouter* router = seds_router_new(nullptr, nullptr, nullptr, 0);
    ASSERT_NE(router, nullptr);
    const char name[] = "PROFILE_UPLINK";
    const int32_t side_id = seds_router_add_side_packed_profile(router, name, sizeof(name) - 1, packed_ok_cb, nullptr,
                                                                false, SEDS_SIDE_TRANSPORT_PROFILE_IPV4_LIKE, 0, 0, 2);
    ASSERT_GE(side_id, 0);
    EXPECT_EQ(seds_router_add_side_packed_profile(router, name, sizeof(name) - 1, packed_ok_cb, nullptr, false,
                                                  static_cast<SedsSideTransportProfile>(99), 0, 0, 2),
              status(TelemetryError::BadArg()));
    const auto runtime =
        parse_json(export_json(router, seds_router_export_runtime_stats_len, seds_router_export_runtime_stats));
    const auto* side = find_by_str(jget(runtime, "sides"), "side_name", "PROFILE_UPLINK");
    ASSERT_NE(side, nullptr);
    const auto* profile = jget(*side, "side_transport_profile");
    ASSERT_TRUE(is_str(profile));
    EXPECT_EQ(profile->s, "ipv4_like");
    const auto* target = jget(*side, "compact_header_target_bytes");
    ASSERT_TRUE(is_u64(target));
    EXPECT_EQ(target->u, router::IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES);
    const auto* templates = jget(*side, "max_side_transport_templates");
    ASSERT_TRUE(is_u64(templates));
    EXPECT_EQ(templates->u, 2u);
    const auto* header = jget(*side, "header_template_enabled");
    ASSERT_TRUE(is_bool(header));
    EXPECT_TRUE(header->b);
    seds_router_free(router);
}

// Not an upstream test: key-presence checks of the router JSON exports and
// the sender / discovery-master / client-stats entry points.
TEST(CApiCoreStats, RuntimeAndTopologyJsonHaveExpectedSchema) {
    SedsRouter* r = plain_router();
    const char side_name[] = "UPLINK";
    const int32_t side = seds_router_add_side_packed(r, side_name, 6, packed_ok_cb, nullptr, false);
    ASSERT_GE(side, 0);
    const DataEndpoint ep(101);
    auto discovery = discovery::build_discovery_announce("REMOTE_A", 0, std::span<const DataEndpoint>(&ep, 1));
    ASSERT_TRUE(discovery.is_ok());
    ASSERT_TRUE(r->inner->rx_from_side(discovery.value(), static_cast<size_t>(side)).is_ok());

    const std::string topo = export_json(r, seds_router_export_topology_len, seds_router_export_topology);
    for (const char* key : {"advertised_endpoints", "advertised_endpoint_ids", "advertised_timesync_sources", "routers",
                            "links", "routes", "current_announce_interval_ms", "next_announce_ms", "announcers",
                            "side_name", "reachable_network_variables"}) {
        EXPECT_TRUE(has_key(topo, key)) << key << " in " << topo;
    }
    EXPECT_NE(topo.find("\"REMOTE_A\""), std::string::npos);
    EXPECT_NE(topo.find("\"UPLINK\""), std::string::npos);

    const std::string runtime = export_json(r, seds_router_export_runtime_stats_len, seds_router_export_runtime_stats);
    for (const char* key : {"sides", "route_modes", "route_overrides", "typed_route_overrides", "route_weights",
                            "route_priorities", "queues", "reliable", "exhausted", "anti_replay", "discovery",
                            "total_handler_failures", "total_handler_retries", "timesync_sub_minimum_rejects",
                            "adaptive", "side_transport_profile", "data_types"}) {
        EXPECT_TRUE(has_key(runtime, key)) << key;
    }
    EXPECT_NE(runtime.find("\"side_name\":\"UPLINK\""), std::string::npos);

    const char sender[] = "ROUTER_RUNTIME";
    ASSERT_EQ(seds_router_set_sender_id(r, sender, sizeof(sender) - 1), 0);
    char buf[32];
    EXPECT_EQ(seds_router_sender_id(r, nullptr, 0), static_cast<int32_t>(sizeof(sender)));
    ASSERT_EQ(seds_router_sender_id(r, buf, sizeof(buf)), 0);
    EXPECT_STREQ(buf, "ROUTER_RUNTIME");
    const std::string topo2 = export_json(r, seds_router_export_topology_len, seds_router_export_topology);
    EXPECT_NE(topo2.find("ROUTER_RUNTIME"), std::string::npos);

    const char gs[] = "GS";
    ASSERT_EQ(seds_router_set_preferred_discovery_master(r, gs, 2), 0);
    ASSERT_EQ(seds_router_preferred_discovery_master(r, buf, sizeof(buf)), 0);
    EXPECT_STREQ(buf, "GS");
    ASSERT_EQ(seds_router_set_preferred_discovery_master(r, nullptr, 0), 0);
    EXPECT_EQ(seds_router_preferred_discovery_master(r, nullptr, 0), 1);

    // Client stats: a known peer, and "null" for an unknown one.
    EXPECT_GT(seds_router_export_client_stats_len(r, "REMOTE_A", 8), 5);
    EXPECT_EQ(seds_router_export_client_stats_len(r, "NOPE", 4), 5);
    ASSERT_EQ(seds_router_export_client_stats(r, "NOPE", 4, buf, sizeof(buf)), SEDS_OK);
    EXPECT_STREQ(buf, "null");
    EXPECT_EQ(seds_router_export_client_stats_len(r, nullptr, 3), BAD_ARG);
    EXPECT_EQ(seds_router_export_client_stats_len(r, "\xff", 1), BAD_ARG);

    EXPECT_EQ(seds_router_forget_peer(r, nullptr, 0), BAD_ARG);
    EXPECT_GE(seds_router_forget_peer(r, "REMOTE_A", 8), 0);
    EXPECT_EQ(seds_router_resolve_address_hostname(r, 0xDEAD'BEEF, buf, sizeof(buf)), BAD_ARG);
    EXPECT_EQ(seds_router_request_topology(nullptr), SEDS_BAD_ARG);
    EXPECT_EQ(seds_router_request_schema(nullptr), SEDS_BAD_ARG);
    EXPECT_GT(seds_router_export_memory_layout_len(r), 2);
    seds_router_free(r);
}

// ---------------------------------------------------------------------------
// logging.rs
// ---------------------------------------------------------------------------

// Upstream c_api/tests.rs `fixed_unsigned_bytes_preserve_all_bits_through_queue_and_wire`.
TEST(CApiCoreLogging, FixedUnsignedBytesPreserveAllBitsThroughQueueAndWire) {
    test::ensure_common_test_schema();
    const DataEndpoint endpoint = config::register_endpoint("C_ABI_UNSIGNED_BYTES_SINK", false).value();
    const DataType ty = config::register_data_type_with_description(
                            "C_ABI_UNSIGNED_BYTES", "",
                            MessageElement::Static(24, MessageDataType::UInt32, MessageClass::Data),
                            std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 0)
                            .value();
    auto captured = std::make_shared<std::vector<uint32_t>>();
    std::vector<router::EndpointHandler> handlers;
    handlers.push_back(router::EndpointHandler::new_packet_handler(endpoint, [captured](const Packet& packet) -> Result<void> {
        auto frame = wire_format::pack_packet(packet);
        SEDS_TRY_ASSIGN(auto back, wire_format::unpack_packet(frame.span()));
        SEDS_TRY_ASSIGN(*captured, back.data_as_u32());
        return Ok();
    }));
    SedsRouter* r = wrap(router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                                       router::make_fn_clock([] { return uint64_t{0}; })));
    uint32_t words[24];
    for (uint32_t i = 0; i < 24; ++i) words[i] = (i * 0x9e3779b1u) ^ 0xf00d1234u;
    words[0] = UINT32_MAX;
    uint8_t bytes[96];
    std::memcpy(bytes, words, sizeof(bytes));
    ASSERT_EQ(seds_router_log_bytes_ex(r, ty.as_u32(), bytes, sizeof(bytes), nullptr, 1), SEDS_OK);
    std::memset(bytes, 0, sizeof(bytes));  // The caller may immediately reuse its buffer.
    ASSERT_TRUE(r->inner->process_all_queues().is_ok());
    EXPECT_EQ(*captured, std::vector<uint32_t>(std::begin(words), std::end(words)));
    seds_router_free(r);
}

// Upstream c_api/tests/logging_topology.rs
// `typed_native_logging_keeps_bytes_padding_unaligned_inputs_and_queue_ownership`.
TEST(CApiCoreLogging, TypedNativeLoggingKeepsBytesPaddingUnalignedInputsAndQueueOwnership) {
    const DataEndpoint endpoint = config::register_endpoint_with_description("TYPED_NATIVE_SINK", "", false).value();
    auto reg = [&](const char* name, size_t count, MessageDataType kind) {
        return config::register_data_type_with_description(name, "",
                                                            MessageElement::Static(count, kind, MessageClass::Data),
                                                            std::span<const DataEndpoint>(&endpoint, 1),
                                                            ReliableMode::None, 16)
            .value();
    };
    const DataType ty = reg("TYPED_NATIVE_16", 16, MessageDataType::UInt8);
    const DataType odd = reg("TYPED_NATIVE_ODD", 3, MessageDataType::UInt8);
    const DataType empty = reg("TYPED_NATIVE_EMPTY", 0, MessageDataType::NoData);
    const DataType dynamic = config::register_data_type_with_description(
                                 "TYPED_NATIVE_DYNAMIC", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                                 std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, 16)
                                 .value();
    for (int queued : {0, 1}) {
        using Seen = std::vector<std::pair<DataType, std::vector<uint8_t>>>;
        auto seen = std::make_shared<Seen>();
        std::vector<router::EndpointHandler> handlers;
        handlers.push_back(router::EndpointHandler::new_packet_handler(endpoint, [seen](const Packet& p) -> Result<void> {
            seen->emplace_back(p.data_type(), std::vector<uint8_t>(p.payload().begin(), p.payload().end()));
            return Ok();
        }));
        SedsRouter* r = wrap(router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                                           router::make_fn_clock([] { return uint64_t{0}; })));
        uint64_t stamp = 0;
        const std::pair<uint32_t, size_t> combos[] = {{0, 1}, {0, 2}, {0, 4}, {0, 8}, {0, 16}, {1, 1},
                                                      {1, 2}, {1, 4}, {1, 8}, {1, 16}, {2, 4}, {2, 8}};
        std::vector<uint8_t> sixteen(16);
        for (uint8_t i = 0; i < 16; ++i) sixteen[i] = i;
        for (auto [kind, width] : combos) {
            std::vector<uint8_t> input{0x55};
            for (uint8_t i = 0; i < 24; ++i) input.push_back(i);
            ++stamp;
            ASSERT_EQ(seds_router_log_typed_ex(r, ty.as_u32(), input.data() + 1, 16 / width, width,
                                               static_cast<SedsElemKind>(kind), &stamp, queued),
                      SEDS_OK);
            std::fill(input.begin(), input.end(), 0xff);
            ASSERT_TRUE(r->inner->drain_queues_with_timeout(0).is_ok());
            EXPECT_EQ(seen->back().second, sixteen);
        }
        for (size_t count : {size_t{0}, size_t{8}, size_t{24}}) {
            std::vector<uint8_t> input(24);
            for (uint8_t i = 0; i < 24; ++i) input[i] = i;
            ++stamp;
            ASSERT_EQ(seds_router_log_typed_ex(r, ty.as_u32(), count == 0 ? nullptr : input.data(), count, 1,
                                               SEDS_EK_UNSIGNED, &stamp, queued),
                      SEDS_OK);
            ASSERT_TRUE(r->inner->drain_queues_with_timeout(0).is_ok());
            std::vector<uint8_t> expected(16, 0);
            std::copy_n(input.begin(), std::min<size_t>(count, 16), expected.begin());
            EXPECT_EQ(seen->back().second, expected);
        }
        ++stamp;
        ASSERT_EQ(seds_router_log_typed_ex(r, empty.as_u32(), nullptr, 0, 4, SEDS_EK_FLOAT, &stamp, queued), SEDS_OK);
        ASSERT_TRUE(r->inner->drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(seen->back().first, empty);
        EXPECT_TRUE(seen->back().second.empty());
        EXPECT_LT(seds_router_log_typed_ex(r, dynamic.as_u32(), nullptr, 0, 1, SEDS_EK_UNSIGNED, &stamp, queued), 0);
        const uint8_t zeros[32] = {};
        struct Bad {
            DataType ty;
            size_t count, width;
            uint32_t kind;
        };
        for (const Bad& b : {Bad{odd, 1, 4, 0}, Bad{ty, SIZE_MAX, 16, 0}, Bad{ty, 4, 4, 3}, Bad{ty, 16, 1, 2}}) {
            EXPECT_LT(seds_router_log_typed_ex(r, b.ty.as_u32(), zeros, b.count, b.width,
                                               static_cast<SedsElemKind>(b.kind), &stamp, queued),
                      0);
        }
        seds_router_free(r);
    }
}

namespace sedsnet::c_api::test_hooks {
int32_t log_typed_big_endian_path(SedsRouter* r, uint32_t ty_u32, const void* data, size_t count, size_t elem_size,
                                  uint32_t kind, const uint64_t* ts, bool queue);
}

// Port check (no upstream test): the `cfg(target_endian = "big")` body of
// seds_router_log_typed_ex decodes native values and re-encodes them
// little-endian. On this little-endian host native memory already is the
// wire form, so both bodies must log the same payloads and statuses.
TEST(CApiCoreLogging, BigEndianTypedPathMatchesLittleEndianPath) {
    const DataEndpoint endpoint = config::register_endpoint_with_description("TYPED_BE_SINK", "", false).value();
    auto reg = [&](const char* name, MessageElement el) {
        return config::register_data_type_with_description(name, "", el, std::span<const DataEndpoint>(&endpoint, 1),
                                                            ReliableMode::None, 16)
            .value();
    };
    struct Case {
        DataType ty;
        uint32_t kind;
        size_t width;
        size_t count;
    };
    const DataType u16s = reg("TYPED_BE_U16", MessageElement::Static(4, MessageDataType::UInt16, MessageClass::Data));
    const DataType i32s = reg("TYPED_BE_I32", MessageElement::Static(3, MessageDataType::Int32, MessageClass::Data));
    const DataType u64s = reg("TYPED_BE_U64", MessageElement::Static(2, MessageDataType::UInt64, MessageClass::Data));
    const DataType u128s = reg("TYPED_BE_U128", MessageElement::Static(2, MessageDataType::UInt128, MessageClass::Data));
    const DataType i128s = reg("TYPED_BE_I128", MessageElement::Static(1, MessageDataType::Int128, MessageClass::Data));
    const DataType f32s = reg("TYPED_BE_F32", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data));
    const DataType f64d = reg("TYPED_BE_F64", MessageElement::Dynamic(MessageDataType::Float64, MessageClass::Data));
    const DataType u16d = reg("TYPED_BE_U16D", MessageElement::Dynamic(MessageDataType::UInt16, MessageClass::Data));
    const DataType none = reg("TYPED_BE_NONE", MessageElement::Static(0, MessageDataType::NoData, MessageClass::Data));
    const Case cases[] = {
        {u16s, SEDS_EK_UNSIGNED, 2, 4}, {u16s, SEDS_EK_UNSIGNED, 2, 2},  // short input: zero padded
        {u16s, SEDS_EK_UNSIGNED, 2, 9},                                   // long input: truncated
        {i32s, SEDS_EK_SIGNED, 4, 3},   {u64s, SEDS_EK_UNSIGNED, 8, 2},  {u128s, SEDS_EK_UNSIGNED, 16, 2},
        {i128s, SEDS_EK_SIGNED, 16, 1}, {f32s, SEDS_EK_FLOAT, 4, 3},     {f64d, SEDS_EK_FLOAT, 8, 5},
        {u16d, SEDS_EK_UNSIGNED, 2, 7}, {u16d, SEDS_EK_UNSIGNED, 2, 0},  // dynamic, empty: error
        {none, SEDS_EK_FLOAT, 4, 0},    {i32s, SEDS_EK_SIGNED, 8, 1},    // width not dividing the schema
    };
    uint8_t input[160];
    for (size_t i = 0; i < sizeof(input); ++i) input[i] = static_cast<uint8_t>(i * 37 + 11);
    for (int queued : {0, 1}) {
        auto seen = std::make_shared<std::vector<std::vector<uint8_t>>>();
        std::vector<router::EndpointHandler> handlers;
        handlers.push_back(router::EndpointHandler::new_packet_handler(endpoint, [seen](const Packet& p) -> Result<void> {
            seen->emplace_back(p.payload().begin(), p.payload().end());
            return Ok();
        }));
        SedsRouter* r = wrap(router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                                           router::make_fn_clock([] { return uint64_t{0}; })));
        uint64_t stamp = 7;
        for (const Case& c : cases) {
            const void* data = c.count == 0 ? nullptr : static_cast<const void*>(input + 1);
            seen->clear();
            const int32_t le = seds_router_log_typed_ex(r, c.ty.as_u32(), data, c.count, c.width,
                                                        static_cast<SedsElemKind>(c.kind), &stamp, queued);
            ASSERT_TRUE(r->inner->drain_queues_with_timeout(0).is_ok());
            const auto le_seen = *seen;
            seen->clear();
            const int32_t be = sedsnet::c_api::test_hooks::log_typed_big_endian_path(r, c.ty.as_u32(), data, c.count, c.width, c.kind,
                                                                     &stamp, queued != 0);
            ASSERT_TRUE(r->inner->drain_queues_with_timeout(0).is_ok());
            EXPECT_EQ(le, be) << c.ty.as_u32() << " count " << c.count;
            EXPECT_EQ(le_seen, *seen) << c.ty.as_u32() << " count " << c.count;
        }
        seds_router_free(r);
    }
}

// ---------------------------------------------------------------------------
// batch.rs / compact_bundle.rs
// ---------------------------------------------------------------------------

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
// Upstream c_api/tests.rs `zstd_workspace_c_functions_build_without_compact_bundle`.
TEST(CApiCoreBatch, ZstdWorkspaceCFunctionsBuildWithoutCompactBundle) {
    size_t dec = 0, enc = 0;
    ASSERT_EQ(seds_zstd_workspace_sizes(true, true, 11, &dec, &enc), 0);
    EXPECT_TRUE(dec > 0 && enc > 0);
    EXPECT_EQ(seds_zstd_workspace_sizes(true, false, 11, nullptr, nullptr), 0);
    int32_t (*init)(bool, bool, uint32_t) = seds_init_zstd_workspace;
    void (*release)(void) = seds_release_zstd_workspace;
    (void)init;
    (void)release;
}
#endif

#if SEDSNET_FEATURE_BATCH_DELTA
TEST(CApiCoreBatch, RouterBatchControlsValidateTheHandle) {
    EXPECT_EQ(seds_router_flush_side_batches(nullptr), BAD_ARG);
    EXPECT_EQ(seds_router_side_batch_pending(nullptr, 0), BAD_ARG);
    EXPECT_EQ(seds_router_next_batch_deadline_ms(nullptr), BAD_ARG);
    SedsRouter* r = plain_router();
    EXPECT_EQ(seds_router_flush_side_batches(r), 0);
    EXPECT_EQ(seds_router_side_batch_pending(r, 0), 0);
    EXPECT_EQ(seds_router_next_batch_deadline_ms(r), -1);
    seds_router_free(r);
}
#endif

#if SEDSNET_FEATURE_COMPACT_BUNDLE
TEST(CApiCoreBundle, RouterSideSwitchAndFrameHelpers) {
    SedsRouter* r = plain_router();
    const int32_t side = seds_router_add_side_packed(r, "RADIO", 5, packed_ok_cb, nullptr, false);
    ASSERT_GE(side, 0);
    EXPECT_EQ(seds_router_side_compact_bundle_active(r, static_cast<uint32_t>(side)), 0);
    ASSERT_EQ(seds_router_set_side_compact_bundle(r, static_cast<uint32_t>(side), true), 0);
    EXPECT_EQ(seds_router_side_compact_bundle_active(r, static_cast<uint32_t>(side)), 1);
    EXPECT_LT(seds_router_set_side_compact_bundle(r, 99, true), 0);
    EXPECT_EQ(seds_router_set_side_compact_bundle(nullptr, 0, true), BAD_ARG);
    EXPECT_EQ(seds_router_side_compact_bundle_active(nullptr, 0), BAD_ARG);
    seds_router_free(r);

    EXPECT_EQ(seds_compact_bundle_frame_ok(nullptr, 3), 0);
    EXPECT_EQ(seds_frame_priority(nullptr, 3), BAD_ARG);
    EXPECT_EQ(seds_compact_bundle_unpack(nullptr, 3, keep, nullptr), BAD_ARG);
    EXPECT_EQ(seds_compact_bundle_unpack(reinterpret_cast<const uint8_t*>("x"), 1, nullptr, nullptr), BAD_ARG);
    const uint16_t offs[1] = {0}, lens[1] = {1};
    uint8_t out[8];
    size_t packed = 0;
    EXPECT_EQ(seds_compact_bundle_pack(out, offs, lens, 0, out, sizeof(out)), BAD_ARG);
    EXPECT_EQ(seds_compact_bundle_pack(out, offs, lens, 65, out, sizeof(out)), BAD_ARG);
    EXPECT_EQ(seds_compact_bundle_pack_budget(out, offs, lens, 1, 8, false, out, sizeof(out), nullptr), BAD_ARG);
    EXPECT_EQ(seds_compact_bundle_pack_budget(out, offs, lens, 0, 8, false, out, sizeof(out), &packed), 0);
    EXPECT_EQ(packed, 0u);
    EXPECT_EQ(seds_set_node_table(nullptr, 1), BAD_ARG);
    const char* too_many[65] = {};
    EXPECT_EQ(seds_set_node_table(too_many, 65), BAD_ARG);
    const char* with_null[2] = {"A", nullptr};
    EXPECT_EQ(seds_set_node_table(with_null, 2), BAD_ARG);
}
#endif

// ---------------------------------------------------------------------------
// fec.rs
// ---------------------------------------------------------------------------

#if SEDSNET_FEATURE_FEC
namespace {
std::vector<uint8_t> fec_frame(uint8_t seed, size_t len) {
    std::vector<uint8_t> f(len);
    for (size_t i = 0; i < len; ++i) f[i] = static_cast<uint8_t>(static_cast<uint8_t>(seed * 7) ^ static_cast<uint8_t>(i));
    f[0] &= 0x1F;
    const uint32_t crc = crc32::crc32(f);
    for (int i = 0; i < 4; ++i) f.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    return f;
}
}  // namespace

// Upstream c_api/fec.rs `c_codec_round_trip_and_side_settings`.
TEST(CApiCoreFec, CCodecRoundTripAndSideSettings) {
    {
        std::lock_guard<std::mutex> g(FRAMES_MU);
        FRAMES.clear();
    }
    const SedsFecParams params{3, 1, 0, false, 0};
    EXPECT_EQ(seds_fec_encoder_new(nullptr), nullptr);
    SedsFecParams bad = params;
    bad.k = 99;
    EXPECT_EQ(seds_fec_encoder_new(&bad), nullptr);
    SedsFecEncoder* enc = seds_fec_encoder_new(&params);
    ASSERT_NE(enc, nullptr);
    std::vector<std::vector<uint8_t>> sources;
    for (uint8_t i = 0; i < 3; ++i) sources.push_back(fec_frame(i, 10 + i));
    for (size_t i = 0; i < sources.size(); ++i) {
        EXPECT_EQ(seds_fec_encoder_protect(enc, sources[i].data(), sources[i].size(), 0), i == 2 ? 1 : 0);
    }
    EXPECT_EQ(seds_fec_encoder_emit_repairs(enc, 0, keep, nullptr), 1);
    SedsFecStats stats{};
    ASSERT_EQ(seds_fec_encoder_stats(enc, &stats), 0);
    EXPECT_EQ(stats.protected_frames, 3u);
    EXPECT_EQ(stats.repair_frames_sent, 1u);
    seds_fec_encoder_free(enc);
    std::vector<uint8_t> repair;
    {
        std::lock_guard<std::mutex> g(FRAMES_MU);
        repair = FRAMES.back();
        FRAMES.pop_back();
    }
    EXPECT_EQ(seds_fec_is_repair(repair.data(), repair.size()), 1);
    EXPECT_EQ(seds_fec_is_repair(sources[0].data(), sources[0].size()), 0);

    SedsFecDecoder* dec = seds_fec_decoder_new(0);
    for (const auto* f : {&sources[0], &sources[2]}) EXPECT_EQ(seds_fec_decoder_accept_source(dec, f->data(), f->size()), 0);
    EXPECT_EQ(seds_fec_decoder_accept_repair(dec, repair.data(), repair.size(), keep, nullptr), 1);
    {
        std::lock_guard<std::mutex> g(FRAMES_MU);
        EXPECT_EQ(FRAMES.back(), sources[1]);
        FRAMES.pop_back();
    }
    ASSERT_EQ(seds_fec_decoder_stats(dec, &stats), 0);
    EXPECT_EQ(stats.recovered_frames, 1u);
    seds_fec_decoder_free(dec);

    EXPECT_EQ(seds_fec_adapt_repairs(1, 1, -1), 1);
    EXPECT_EQ(seds_fec_adapt_repairs(1, 1, 5), 0);
    EXPECT_GE(seds_fec_max_repairs(), 1);

    SedsRouter* r = seds_router_new(nullptr, nullptr, nullptr, 0);
    const int32_t side_i = seds_router_add_side_packed(r, nullptr, 0, keep, nullptr, false);
    ASSERT_GE(side_i, 0);
    const auto side = static_cast<uint32_t>(side_i);
    EXPECT_EQ(seds_router_set_side_fec(r, side, &params), 0);
    SedsFecParams got = params;
    got.k = 0;
    EXPECT_EQ(seds_router_side_fec(r, side, &got), 0);
    EXPECT_EQ(got.k, 3);
    EXPECT_EQ(got.r, 1);
    EXPECT_LT(seds_router_set_side_fec(r, side, &bad), 0);
    EXPECT_LT(seds_router_set_side_fec(r, 77, &params), 0);
    EXPECT_EQ(seds_router_set_side_fec_loss_hint(r, side, 40), 0);
    EXPECT_EQ(seds_router_fec_side_stats(r, side, &stats), 0);
    EXPECT_EQ(stats.loss_permille, 40);
    EXPECT_EQ(stats.active_repairs, 1);
    EXPECT_EQ(seds_router_set_side_fec_loss_hint(r, side, -1), 0);
    // An application-written frame (a bundle) is protected by the side.
    for (const auto& f : sources) {
        EXPECT_EQ(seds_router_fec_protect_frame(r, side, f.data(), f.size(), keep, nullptr), 0);
    }
    EXPECT_EQ(seds_router_fec_flush_side(r, side, true, keep, nullptr), 0);
    {
        std::lock_guard<std::mutex> g(FRAMES_MU);
        bool any = false;
        for (const auto& f : FRAMES) any = any || fec::is_repair(f);
        EXPECT_TRUE(any);
    }
    EXPECT_EQ(seds_router_set_side_fec(r, side, nullptr), 0);
    EXPECT_EQ(seds_router_side_fec(r, side, &got), 0);
    EXPECT_EQ(got.r, 0);
    EXPECT_EQ(seds_router_set_fec_enabled(r, false), 0);
    EXPECT_EQ(seds_router_fec_enabled(r), 0);
    EXPECT_EQ(seds_router_fec_enabled(nullptr), BAD_ARG);
    seds_router_free(r);
}

namespace {
std::atomic<size_t> HITS{0};
std::mutex WIRE_MU;
std::vector<std::vector<uint8_t>> WIRE;
SedsResult count_cb(const uint8_t*, size_t, void*) {
    HITS.fetch_add(1);
    return SEDS_OK;
}
SedsResult capture_cb(const uint8_t* bytes, size_t len, void*) {
    std::lock_guard<std::mutex> g(WIRE_MU);
    WIRE.emplace_back(bytes, bytes + len);
    return SEDS_OK;
}
}  // namespace

// Upstream c_api/fec.rs `c_isr_path_rebuilds_a_lost_frame`.
TEST(CApiCoreFec, CIsrPathRebuildsALostFrame) {
    test::ensure_common_test_schema();
    HITS = 0;
    {
        std::lock_guard<std::mutex> g(WIRE_MU);
        WIRE.clear();
    }
    const DataEndpoint sd = DataEndpoint::named("SD_CARD");
    SedsLocalEndpointDesc desc{};
    desc.endpoint = sd.as_u32();
    desc.packed_handler = count_cb;
    SedsRouter* rx = seds_router_new(nullptr, nullptr, &desc, 1);
    const int32_t rx_side = seds_router_add_side_packed(rx, nullptr, 0, capture_cb, nullptr, false);
    SedsRouter* tx = seds_router_new(nullptr, nullptr, nullptr, 0);
    const int32_t tx_side = seds_router_add_side_packed(tx, nullptr, 0, capture_cb, nullptr, false);
    const SedsFecParams params{4, 1, 0, false, 0};
    ASSERT_EQ(seds_router_set_side_fec(tx, static_cast<uint32_t>(tx_side), &params), 0);
    for (uint32_t i = 0; i < 8; ++i) {
        const float vals[3] = {static_cast<float>(i), 2.0f, 3.0f};
        auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, std::span<const DataEndpoint>(&sd, 1), i);
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(tx->inner->tx(std::move(pkt).value()).is_ok());
    }
    std::vector<std::vector<uint8_t>> wire;
    {
        std::lock_guard<std::mutex> g(WIRE_MU);
        wire.swap(WIRE);
    }
    size_t repairs = 0;
    for (const auto& f : wire) repairs += fec::is_repair(f) ? 1 : 0;
    EXPECT_EQ(repairs, 2u);
    int sources = 0;
    for (const auto& f : wire) {
        if (!fec::is_repair(f)) {
            if (++sources == 6) continue;  // lost on the link
        }
        ASSERT_EQ(seds_router_rx_packed_packet_to_queue_from_side_isr(rx, static_cast<uint32_t>(rx_side), f.data(),
                                                                      f.size()),
                  0);
        ASSERT_EQ(seds_router_process_rx_queue(rx), 0);
    }
    EXPECT_EQ(HITS.load(), 8u);
    SedsFecStats stats{};
    ASSERT_EQ(seds_router_fec_side_stats(rx, static_cast<uint32_t>(rx_side), &stats), 0);
    EXPECT_EQ(stats.recovered_frames, 1u);
    seds_router_free(rx);
    seds_router_free(tx);
}
#endif
