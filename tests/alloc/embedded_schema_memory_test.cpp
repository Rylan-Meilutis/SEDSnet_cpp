// Port of upstream tests/embedded_schema_memory.rs.
//
// Upstream runs this file (no_std, `#![cfg(not(feature = "std"))]`) with
// SEDSNET_EMBEDDED_SCHEMA_PATH=telemetry_config.test.json so the flash
// catalog it inspects (GPS_DATA, ...) is compiled in. The tests that need
// that catalog skip, saying why, when the library was built without one.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "alloc_reexec.hpp"
#include "alloc_side_chunk.hpp"
#include "alloc_support.hpp"
#include "config.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream counts this thread's allocations of at least `threshold` bytes
// while LARGE is Some((threshold, count)).
namespace {
thread_local std::optional<std::pair<size_t, size_t>> LARGE;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (LARGE && size >= LARGE->first) LARGE->second += 1;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if !SEDSNET_FEATURE_STD
// Upstream's no-op application lock hooks.
extern "C" void telemetry_lock(void) {}
extern "C" void telemetry_unlock(void) {}

namespace {

using namespace sedsnet;

size_t take_large() {
    size_t n = LARGE->second;
    LARGE.reset();
    return n;
}

// These cases intentionally inspect a process-global no_std schema overlay.
// Keep each in a fresh process: a concurrent metadata-replacement case must
// not invalidate another case's initial zero-RAM assertion. Returns true in
// the parent (after checking the child), false in the child.
bool isolated_schema_case(const std::string& name) {
    const char* child = std::getenv("SEDSNET_SCHEMA_CASE_CHILD");
    if (child != nullptr && name == child) return false;
    auto run = sedsnet_alloc_test::run_self("EmbeddedSchemaMemory." + name, "SEDSNET_SCHEMA_CASE_CHILD", name);
    EXPECT_TRUE(run.success) << "isolated schema case " << name << " failed:\n" << run.output;
    return true;
}

bool has_test_catalog() { return DataType::try_named("GPS_DATA").has_value(); }
#define SKIP_WITHOUT_TEST_CATALOG()                                                                          \
    if (!has_test_catalog())                                                                                 \
    GTEST_SKIP() << "needs the flash catalog of telemetry_config.test.json (GPS_DATA); this library was built " \
                    "without an embedded schema catalog"

std::vector<uint8_t> to_vec(std::span<const uint8_t> b) { return std::vector<uint8_t>(b.begin(), b.end()); }

void append_crc(std::vector<uint8_t>& frame) {
    uint32_t crc = crc32::crc32(frame);
    for (int i = 0; i < 4; ++i) frame.push_back(static_cast<uint8_t>(crc >> (8 * i)));
}

bool is_memory_pressure(const Result<void>& r) {
    return r.is_err() && r.error() == TelemetryError::Io("memory pressure");
}

bool deny(size_t, size_t) { return false; }

// An already-known schema requires no full decoder workspace. Reject that
// headroom while still permitting small control bookkeeping on both paths.
std::atomic<size_t> LARGE_ADMISSIONS{0};
bool control_only(size_t additional, size_t) {
    if (additional > 1024) {
        // An unrelated periodic announcement may probe its fixed 8 KiB
        // workspace; only the payload-sized schema decoder is forbidden.
        if (additional > 8192) LARGE_ADMISSIONS.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

TEST(EmbeddedSchemaMemory, EmbeddedSchemaEncodesDirectlyIntoOneLargeAllocation) {
    SKIP_WITHOUT_TEST_CATALOG();
    if (isolated_schema_case("EmbeddedSchemaEncodesDirectlyIntoOneLargeAllocation")) return;
    // Exercise the actual no_std decoder, not hosted sender/schema caches.
    // Only the retained numeric sender alias and final endpoints need storage;
    // the small payload and absent frozen targets need no allocations.
    const DataType ty = DataType::named("GPS_DATA");
    auto meta = config::data_type_definition(ty);
    ASSERT_TRUE(meta.has_value());
    const float values[] = {1.0f, 2.0f, 3.0f};
    auto scalar = Packet::from_f32_slice(ty, values, meta->endpoints, 123);
    ASSERT_TRUE(scalar.is_ok());
    auto wire = wire_format::pack_packet(scalar.value());
    ASSERT_TRUE(wire_format::unpack_packet(wire).is_ok());
    LARGE = std::pair<size_t, size_t>(0, 0);
    auto decoded = wire_format::unpack_packet(wire);
    size_t allocations = take_large();
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(allocations, 2u) << "embedded small decoder allocated temporary metadata/payload storage";
    EXPECT_EQ(to_vec(decoded.value().payload()), to_vec(scalar.value().payload()));
    EXPECT_EQ(decoded.value().packet_id(), scalar.value().packet_id());
    auto first_r = discovery::build_discovery_schema("GB", 1);
    ASSERT_TRUE(first_r.is_ok());
    const Packet first = first_r.value();
    const size_t payload_len = first.payload().size();
    ASSERT_GT(payload_len, 256u);
    LARGE = std::pair<size_t, size_t>(payload_len, 0);
    auto packet = discovery::build_discovery_schema("GB", 2);
    size_t large = take_large();
    ASSERT_TRUE(packet.is_ok());
    EXPECT_EQ(large, 1u) << "schema retained duplicate full-size payload buffers";
    EXPECT_EQ(to_vec(packet.value().payload()), to_vec(first.payload()));
    auto decoded_schema = discovery::decode_discovery_schema(packet.value());
    ASSERT_TRUE(decoded_schema.is_ok());
    auto expected = config::export_schema();
    EXPECT_EQ(decoded_schema.value().endpoints.size(), expected.endpoints.size());
    EXPECT_EQ(decoded_schema.value().types.size(), expected.types.size());
    // Deny headroom before any schema-sized allocation, then recover without
    // damaging the retained registry or leaving partial output behind.
    memory_admission::set_probe(&deny);
    auto rejected = discovery::build_discovery_schema("GB", 3);
    memory_admission::set_probe(nullptr);
    ASSERT_TRUE(rejected.is_err());
    EXPECT_EQ(rejected.error(), TelemetryError::Io("memory pressure"));
    auto again = discovery::build_discovery_schema("GB", 4);
    ASSERT_TRUE(again.is_ok());
    EXPECT_EQ(to_vec(again.value().payload()), to_vec(first.payload()));
    for (const auto& t : expected.types) {
        const auto& types = decoded_schema.value().types;
        auto actual = std::find_if(types.begin(), types.end(), [&](const auto& e) { return e.id == t.id; });
        ASSERT_NE(actual, types.end());
        EXPECT_EQ(actual->name, t.name);
        EXPECT_TRUE(actual->element == t.element);
        EXPECT_EQ(actual->endpoints, t.endpoints);
        EXPECT_EQ(actual->reliable, t.reliable);
    }
    auto router = router::Router::new_with_clock(router::RouterConfig::make({}),
                                                 router::make_fn_clock([] { return uint64_t{0}; }));
    auto ok_packet = ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); });
    auto ok_packed = ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> {
        return Ok();
    });
    auto router_side = router->add_side_packet("known-schema", ok_packet);
    relay::Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    auto relay_side = relay.add_side_packet("known-schema", ok_packet);
    ASSERT_TRUE(relay.rx_from_side(relay_side, first).is_ok());
    memory_admission::set_probe(&control_only);
    auto router_result = router->rx_from_side(first, router_side);
    auto relay_result = relay.process_rx_queue();
    memory_admission::set_probe(nullptr);
    EXPECT_TRUE(router_result.is_ok());
    EXPECT_TRUE(relay_result.is_ok());
    EXPECT_EQ(LARGE_ADMISSIONS.load(std::memory_order_relaxed), 0u)
        << "known schema unnecessarily required full decoder headroom";
    // The hardware capture refused a packed schema before reaching the
    // decoded-Packet fast path. Exercise raw and actual full side wrappers
    // with no payload-sized headroom; neither may clone the known snapshot.
    auto tuning = config::runtime_tuning_config();
    auto no_compress = tuning;
    no_compress.payload_compress_threshold = SIZE_MAX;
    ASSERT_TRUE(config::set_runtime_tuning_config(no_compress).is_ok());
    auto raw = wire_format::pack_packet(first);
    auto sequenced = wire_format::pack_packet_with_reliable(first, wire_format::ReliableHeader{0, 1, 0});
    auto piggyback = wire_format::pack_packet_with_reliable(
        first, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 1});
    std::vector<uint8_t> unknown_payload = to_vec(first.payload());
    ASSERT_TRUE(unknown_payload.size() > 12 && !expected.endpoints.empty());
    const uint32_t bogus = UINT32_MAX - 7;
    for (int i = 0; i < 4; ++i) unknown_payload[8 + i] = static_cast<uint8_t>(bogus >> (8 * i));
    auto unknown_packet = Packet::make(first.data_type(), first.endpoints(), "GB", 9,
                                       SharedSlice<uint8_t>::copy_from(unknown_payload));
    ASSERT_TRUE(unknown_packet.is_ok());
    auto unknown = wire_format::pack_packet(unknown_packet.value());
    ASSERT_TRUE(config::set_runtime_tuning_config(tuning).is_ok());
    router::RouterSideOptions router_opts;
    router_opts.header_template_enabled = true;
    auto wrapped_router_side = router->add_side_packed_with_options("known-full-schema", ok_packed, router_opts);
    relay::RelaySideOptions relay_opts;
    relay_opts.header_template_enabled = true;
    auto wrapped_relay_side = relay.add_side_packed_with_options("known-full-schema", ok_packed, relay_opts);
    // FULL frame: kind, template id 1 generation 0 (ULEB128 of 1 << 3),
    // base delta 0, the canonical frame without its CRC, then a CRC32 of
    // the whole FULL frame.
    std::vector<uint8_t> full{0x60, 1 << 3, 0};
    full.insert(full.end(), raw.begin(), raw.end() - 4);
    append_crc(full);
    std::vector<uint8_t> corrupt = to_vec(raw);
    corrupt.back() ^= 1;
    std::vector<uint8_t> truncated(raw.begin(), raw.end() - 5);
    append_crc(truncated);
    std::vector<uint8_t> compressed(raw.begin(), raw.end() - 4);
    compressed[0] |= 1;
    append_crc(compressed);
    LARGE = std::pair<size_t, size_t>(payload_len, 0);
    memory_admission::set_probe(&control_only);
    // Reliable sequencing and piggyback receipts must never be bypassed.
    bool bypass_refused = true;
    for (const auto* frame : {&sequenced, &piggyback}) {
        bypass_refused &= is_memory_pressure(router->rx_packed_from_side(*frame, router_side));
        bypass_refused &= is_memory_pressure(relay.rx_packed_from_side(relay_side, *frame));
    }
    auto raw_router = router->rx_packed_from_side(raw, router_side);
    auto raw_relay = relay.rx_packed_from_side(relay_side, raw);
    auto full_router = router->rx_packed_from_side(full, wrapped_router_side);
    auto full_relay = relay.rx_packed_from_side(wrapped_relay_side, full);
    bool bad_rejected = router->rx_packed_from_side(corrupt, router_side).is_err() &&
                        relay.rx_packed_from_side(relay_side, corrupt).is_err() &&
                        router->rx_packed_from_side(truncated, router_side).is_err() &&
                        relay.rx_packed_from_side(relay_side, truncated).is_err();
    // A compression flag must not interpret compressed bytes as a no-op
    // schema. It retains ordinary allocation admission and decode semantics.
    bool compressed_refused = is_memory_pressure(router->rx_packed_from_side(compressed, router_side)) &&
                              is_memory_pressure(relay.rx_packed_from_side(relay_side, compressed));
    // A genuinely new definition still needs merge/decode headroom. The
    // optimization must never falsely acknowledge an unknown schema.
    bool unknown_refused = is_memory_pressure(router->rx_packed_from_side(unknown, router_side)) &&
                           is_memory_pressure(relay.rx_packed_from_side(relay_side, unknown));
    memory_admission::set_probe(nullptr);
    size_t packed_copies = take_large();
    EXPECT_TRUE(bypass_refused);
    EXPECT_TRUE(bad_rejected);
    EXPECT_TRUE(compressed_refused);
    EXPECT_TRUE(unknown_refused);
    EXPECT_TRUE(raw_router.is_ok());
    EXPECT_TRUE(raw_relay.is_ok());
    EXPECT_TRUE(full_router.is_ok());
    EXPECT_TRUE(full_relay.is_ok());
    EXPECT_EQ(packed_copies, 0u) << "known packed schema cloned its payload before admission";
    // Duplicate fragments must reuse their retained payload rather than copy
    // it into another allocation and immediately discard that copy.
    const std::vector<uint8_t> fill(128, 0x5a);
    auto chunk = sedsnet_alloc_test::side_chunk::chunk_frame(123, 0, 2, fill);
    ASSERT_TRUE(router->rx_packed_from_side(chunk, router_side).is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(relay_side, chunk).is_ok());
    LARGE = std::pair<size_t, size_t>(128, 0);
    auto router_duplicate = router->rx_packed_from_side(chunk, router_side);
    auto relay_duplicate = relay.rx_packed_from_side(relay_side, chunk);
    size_t copies = take_large();
    EXPECT_TRUE(router_duplicate.is_ok());
    EXPECT_TRUE(relay_duplicate.is_ok());
    EXPECT_EQ(copies, 0u) << "duplicate chunks allocated another payload copy";
}

TEST(EmbeddedSchemaMemory, EmbeddedNamedIdLookupUsesRetainedSchemaStorage) {
    SKIP_WITHOUT_TEST_CATALOG();
    if (isolated_schema_case("EmbeddedNamedIdLookupUsesRetainedSchemaStorage")) return;
    // Exercise every compiled ID, including reserved endpoint IDs 200–202.
    // Generated endpoint IDs start at 100; they do not share the built-in
    // type-ID range. Unknown IDs must not alias a neighboring table entry.
    auto schema = config::export_schema();
    for (const auto& def : schema.endpoints) {
        EXPECT_TRUE(config::endpoint_exists(def.id)) << "missing " << def.name;
        EXPECT_TRUE(config::endpoint_definition(def.id) == std::optional(def));
    }
    for (const auto& def : schema.types) {
        EXPECT_TRUE(config::data_type_exists(def.id)) << "missing " << def.name;
        EXPECT_TRUE(config::data_type_definition(def.id) == std::optional(def));
    }
    EXPECT_FALSE(config::endpoint_exists(DataEndpoint(UINT32_MAX)));
    EXPECT_FALSE(config::data_type_exists(DataType(UINT32_MAX)));
    EXPECT_EQ(config::schema_bytes_used(), 0u) << "flash schema must not consume the runtime RAM budget";
    const DataType ty = DataType::named("GPS_DATA");
    auto def = config::data_type_definition(ty);
    ASSERT_TRUE(def.has_value());
    const DataEndpoint ep = def->endpoints[0];
    auto endpoint = config::endpoint_definition(ep);
    ASSERT_TRUE(endpoint.has_value());
    bool ok = true;
    LARGE = std::pair<size_t, size_t>(0, 0);
    for (int i = 0; i < 1000; ++i) {
        ok &= DataType::try_named("GPS_DATA") == std::optional<DataType>(ty);
        ok &= DataEndpoint::try_named(endpoint->name) == std::optional<DataEndpoint>(ep);
        ok &= !DataType::try_named("ID_LOOKUP_MISSING").has_value();
    }
    size_t allocations = take_large();
    EXPECT_TRUE(ok);
    EXPECT_EQ(allocations, 0u) << "embedded ID lookup copied static schema definitions";
}

TEST(EmbeddedSchemaMemory, EmbeddedSchedulingMetadataFollowsReplacedRuntimeDefinitions) {
    if (isolated_schema_case("EmbeddedSchedulingMetadataFollowsReplacedRuntimeDefinitions")) return;
    using config::OwnedDataTypeDefinition;
    using config::OwnedRuntimeSchemaSnapshot;
    const DataType ty = DataType::identity("LIVE_EMBEDDED_DELIVERY_META");
    EXPECT_EQ(message_priority(ty), 0);
    EXPECT_EQ(reliable_mode(ty), ReliableMode::None);
    OwnedDataTypeDefinition initial;
    initial.id = ty;
    initial.name = "LIVE_EMBEDDED_DELIVERY_META";
    initial.description = "";
    initial.element = MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data);
    initial.endpoints = {DataEndpoint::DISCOVERY};
    initial.reliable = ReliableMode::Unordered;
    initial.priority = 123;
    initial.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    OwnedRuntimeSchemaSnapshot first;
    first.types.push_back(initial);
    ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(first, SIZE_MAX).is_ok());
    EXPECT_EQ(message_priority(ty), 123);
    EXPECT_EQ(reliable_mode(ty), ReliableMode::Unordered);

    for (auto [mode, priority] : {std::pair<ReliableMode, uint8_t>{ReliableMode::Unordered, 231},
                                  {ReliableMode::Ordered, 241},
                                  {ReliableMode::None, 0}}) {
        auto definition = config::data_type_definition(ty);
        ASSERT_TRUE(definition.has_value());
        definition->reliable = mode;
        definition->priority = priority;
        OwnedRuntimeSchemaSnapshot update;
        update.types.push_back(*definition);
        ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(update, SIZE_MAX).is_ok());
        // Conflicting wire contracts use the deterministic merge winner.
        // The fast accessors must reflect that current winner, never a cache.
        auto current = config::data_type_definition(ty);
        ASSERT_TRUE(current.has_value());
        EXPECT_EQ(reliable_mode(ty), current->reliable);
        EXPECT_EQ(is_reliable_type(ty), current->reliable != ReliableMode::None);
        EXPECT_EQ(message_priority(ty), current->priority);
        if (mode == ReliableMode::Unordered && priority == 231) EXPECT_EQ(current->priority, 231);
    }
}

}  // namespace
#endif
