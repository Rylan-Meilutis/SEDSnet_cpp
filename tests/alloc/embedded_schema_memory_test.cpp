// Port of upstream tests/embedded_schema_memory.rs (`#![cfg(not(feature = "std"))]`).
//
// Upstream installs a `#[global_allocator]` that, while a thread-local
// `LARGE` window is open (`Some((threshold, count))`), counts that thread's
// allocations of at least `threshold` bytes. This executable replaces every
// `operator new` variant the same way (deallocation is not counted).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace {

// `thread_local! { static LARGE: Cell<Option<(usize, usize)>> }`.
thread_local bool LARGE_OPEN = false;
thread_local size_t LARGE_THRESHOLD = 0;
thread_local size_t LARGE_COUNT = 0;

void note_allocation(size_t size) noexcept {
    if (LARGE_OPEN && size >= LARGE_THRESHOLD) LARGE_COUNT += 1;
}

void* counted_alloc(size_t size) {
    note_allocation(size);
    void* p = std::malloc(size == 0 ? 1 : size);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}

void* counted_alloc_nothrow(size_t size) noexcept {
    note_allocation(size);
    return std::malloc(size == 0 ? 1 : size);
}

void* counted_aligned_alloc(size_t size, std::align_val_t align) {
    note_allocation(size);
    size_t a = static_cast<size_t>(align);
    if (a < sizeof(void*)) a = sizeof(void*);
    void* p = nullptr;
    if (posix_memalign(&p, a, size == 0 ? 1 : size) != 0) throw std::bad_alloc();
    return p;
}

void* counted_aligned_alloc_nothrow(size_t size, std::align_val_t align) noexcept {
    note_allocation(size);
    size_t a = static_cast<size_t>(align);
    if (a < sizeof(void*)) a = sizeof(void*);
    void* p = nullptr;
    if (posix_memalign(&p, a, size == 0 ? 1 : size) != 0) return nullptr;
    return p;
}

/// `LARGE.with(|v| v.set(Some((threshold, 0))))`.
void open_window(size_t threshold) {
    LARGE_THRESHOLD = threshold;
    LARGE_COUNT = 0;
    LARGE_OPEN = true;
}

/// `LARGE.with(|v| v.replace(None).unwrap().1)`.
size_t close_window() {
    LARGE_OPEN = false;
    return LARGE_COUNT;
}

}  // namespace

void* operator new(size_t size) { return counted_alloc(size); }
void* operator new[](size_t size) { return counted_alloc(size); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return counted_alloc_nothrow(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return counted_alloc_nothrow(size); }
void* operator new(size_t size, std::align_val_t align) { return counted_aligned_alloc(size, align); }
void* operator new[](size_t size, std::align_val_t align) { return counted_aligned_alloc(size, align); }
void* operator new(size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return counted_aligned_alloc_nothrow(size, align);
}
void* operator new[](size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return counted_aligned_alloc_nothrow(size, align);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

#if !SEDSNET_FEATURE_STD

extern "C" void telemetry_lock(void) {}
extern "C" void telemetry_unlock(void) {}

namespace {

using namespace sedsnet;
using packet::Packet;
using Bytes = std::vector<uint8_t>;

// These cases intentionally inspect a process-global no_std schema overlay.
// Keep each in a fresh process: a concurrent metadata-replacement case must
// not invalidate another case's initial zero-RAM assertion
// (`isolated_schema_case`: the test binary re-runs only this test).
template <class Body>
void isolated_schema_case(Body body) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            body();
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

/// tests/support/side_chunk.rs `chunk_frame`: `0x61 | transfer u16 LE |
/// ULEB128 position | bytes | CRC32 LE`, position = total * (total - 1) / 2 + index.
Bytes chunk_frame(uint32_t transfer, uint16_t index, uint16_t total, std::span<const uint8_t> payload) {
    Bytes out{0x61};
    out.push_back(static_cast<uint8_t>(transfer));
    out.push_back(static_cast<uint8_t>(transfer >> 8));
    uint64_t position = uint64_t{total} * (uint64_t{total} - 1) / 2 + uint64_t{index};
    for (;;) {
        uint8_t byte = static_cast<uint8_t>(position & 0x7f);
        position >>= 7;
        if (position == 0) {
            out.push_back(byte);
            break;
        }
        out.push_back(byte | 0x80);
    }
    out.insert(out.end(), payload.begin(), payload.end());
    uint8_t crc[4];
    write_le<uint32_t>(crc32::crc32(out), crc);
    out.insert(out.end(), crc, crc + 4);
    return out;
}

void append_crc(Bytes& frame) {
    uint8_t crc[4];
    write_le<uint32_t>(crc32::crc32(frame), crc);
    frame.insert(frame.end(), crc, crc + 4);
}

bool is_memory_pressure(const Result<void>& r) {
    return r.is_err() && r.error() == TelemetryError::Io("memory pressure");
}

std::atomic<size_t> LARGE_ADMISSIONS{0};

bool deny(size_t, size_t) { return false; }

// An already-known schema requires no full decoder workspace. Reject that
// headroom while still permitting small control bookkeeping on both paths.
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
    if (!DataType::try_named("GPS_DATA").has_value()) {
        // Upstream's no_std build compiles telemetry_config.test.json into the
        // flash catalog; this build has no generated catalog
        // (SEDSNET_EMBEDDED_SCHEMA_HEADER unset), so the compiled entries the
        // test inspects do not exist.
        GTEST_SKIP() << "no generated flash schema catalog in this build";
    }
    isolated_schema_case([] {
        // Exercise the actual no_std decoder, not hosted sender/schema caches.
        // Only the retained numeric sender alias and final endpoints need storage;
        // the small payload and absent frozen targets need no allocations.
        DataType ty = DataType::named("GPS_DATA");
        auto meta = config::data_type_definition(ty).value();
        const float values[] = {1.0f, 2.0f, 3.0f};
        Packet scalar = Packet::from_f32_slice(ty, values, meta.endpoints, 123).value();
        auto wire = wire_format::pack_packet(scalar);
        ASSERT_TRUE(wire_format::unpack_packet(wire.span()).is_ok());
        open_window(0);
        auto decoded = wire_format::unpack_packet(wire.span());
        size_t allocations = close_window();
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_EQ(allocations, 2u) << "embedded small decoder allocated temporary metadata/payload storage";
        EXPECT_TRUE(std::ranges::equal(decoded.value().payload(), scalar.payload()));
        EXPECT_EQ(decoded.value().packet_id(), scalar.packet_id());
        Packet first = discovery::build_discovery_schema("GB", 1).value();
        const size_t payload_len = first.payload().size();
        EXPECT_GT(payload_len, 256u);
        open_window(payload_len);
        auto packet = discovery::build_discovery_schema("GB", 2);
        size_t large = close_window();
        ASSERT_TRUE(packet.is_ok());
        EXPECT_EQ(large, 1u) << "schema retained duplicate full-size payload buffers";
        EXPECT_TRUE(std::ranges::equal(packet.value().payload(), first.payload()));
        auto decoded_schema = discovery::decode_discovery_schema(packet.value()).value();
        auto expected = config::export_schema();
        EXPECT_EQ(decoded_schema.endpoints.size(), expected.endpoints.size());
        EXPECT_EQ(decoded_schema.types.size(), expected.types.size());
        // Deny headroom before any schema-sized allocation, then recover without
        // damaging the retained registry or leaving partial output behind.
        memory_admission::set_probe(&deny);
        auto rejected = discovery::build_discovery_schema("GB", 3);
        memory_admission::set_probe(nullptr);
        ASSERT_TRUE(rejected.is_err());
        EXPECT_EQ(rejected.error(), TelemetryError::Io("memory pressure"));
        EXPECT_TRUE(std::ranges::equal(discovery::build_discovery_schema("GB", 4).value().payload(), first.payload()));
        for (const auto& t : expected.types) {
            auto actual = std::find_if(decoded_schema.types.begin(), decoded_schema.types.end(),
                                       [&](const auto& entry) { return entry.id == t.id; });
            ASSERT_NE(actual, decoded_schema.types.end());
            EXPECT_EQ(actual->name, t.name);
            EXPECT_EQ(actual->element, t.element);
            EXPECT_EQ(actual->endpoints, t.endpoints);
            EXPECT_EQ(actual->reliable, t.reliable);
        }
        auto router = router::Router::new_with_clock(router::RouterConfig::make({}),
                                                     router::make_fn_clock([]() -> uint64_t { return 0; }));
        auto router_side =
            router->add_side_packet("known-schema", [](const Packet&) -> Result<void> { return Ok(); });
        auto relay = std::make_shared<relay::Relay>(router::make_fn_clock([]() -> uint64_t { return 0; }));
        auto relay_side = relay->add_side_packet("known-schema", [](const Packet&) -> Result<void> { return Ok(); });
        ASSERT_TRUE(relay->rx_from_side(relay_side, first).is_ok());
        memory_admission::set_probe(&control_only);
        auto router_result = router->rx_from_side(first, router_side);
        auto relay_result = relay->process_rx_queue();
        memory_admission::set_probe(nullptr);
        ASSERT_TRUE(router_result.is_ok());
        ASSERT_TRUE(relay_result.is_ok());
        EXPECT_EQ(LARGE_ADMISSIONS.load(std::memory_order_relaxed), 0u)
            << "known schema unnecessarily required full decoder headroom";
        // The hardware capture refused a packed schema before reaching the
        // decoded-Packet fast path. Exercise raw and actual full side wrappers
        // with no payload-sized headroom; neither may clone the known snapshot.
        auto tuning = config::runtime_tuning_config();
        auto uncompressed = tuning;
        uncompressed.payload_compress_threshold = SIZE_MAX;
        ASSERT_TRUE(config::set_runtime_tuning_config(uncompressed).is_ok());
        auto raw = wire_format::pack_packet(first).to_vec();
        auto sequenced = wire_format::pack_packet_with_reliable(first, wire_format::ReliableHeader{0, 1, 0}).to_vec();
        auto piggyback = wire_format::pack_packet_with_reliable(
                             first, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 1})
                             .to_vec();
        Bytes unknown_payload(first.payload().begin(), first.payload().end());
        ASSERT_TRUE(unknown_payload.size() > 12 && !expected.endpoints.empty());
        write_le<uint32_t>(UINT32_MAX - 7, unknown_payload.data() + 8);
        Packet unknown_packet = Packet::make(first.data_type(), first.endpoints(), "GB", 9,
                                             SharedSlice<uint8_t>::from_vector(unknown_payload))
                                    .value();
        auto unknown = wire_format::pack_packet(unknown_packet).to_vec();
        ASSERT_TRUE(config::set_runtime_tuning_config(tuning).is_ok());
        router::RouterSideOptions router_opts;
        router_opts.header_template_enabled = true;
        auto wrapped_router_side = router->add_side_packed_with_options(
            "known-full-schema", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, router_opts);
        relay::RelaySideOptions relay_opts;
        relay_opts.header_template_enabled = true;
        auto wrapped_relay_side = relay->add_side_packed_with_options(
            "known-full-schema", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, relay_opts);
        // FULL frame: kind, template id 1 generation 0 (ULEB128 of 1 << 3),
        // base delta 0, the canonical frame without its CRC, then a CRC32 of
        // the whole FULL frame.
        Bytes full{0x60, 1 << 3, 0};
        full.insert(full.end(), raw.begin(), raw.end() - 4);
        append_crc(full);
        Bytes corrupt = raw;
        corrupt.back() ^= 1;
        Bytes truncated(raw.begin(), raw.end() - 5);
        append_crc(truncated);
        Bytes compressed(raw.begin(), raw.end() - 4);
        compressed[0] |= 1;
        append_crc(compressed);
        open_window(payload_len);
        memory_admission::set_probe(&control_only);
        // Reliable sequencing and piggyback receipts must never be bypassed.
        for (const Bytes* frame : {&sequenced, &piggyback}) {
            EXPECT_TRUE(is_memory_pressure(router->rx_packed_from_side(*frame, router_side)));
            EXPECT_TRUE(is_memory_pressure(relay->rx_packed_from_side(relay_side, *frame)));
        }
        auto raw_router = router->rx_packed_from_side(raw, router_side);
        auto raw_relay = relay->rx_packed_from_side(relay_side, raw);
        auto full_router = router->rx_packed_from_side(full, wrapped_router_side);
        auto full_relay = relay->rx_packed_from_side(wrapped_relay_side, full);
        EXPECT_TRUE(router->rx_packed_from_side(corrupt, router_side).is_err());
        EXPECT_TRUE(relay->rx_packed_from_side(relay_side, corrupt).is_err());
        EXPECT_TRUE(router->rx_packed_from_side(truncated, router_side).is_err());
        EXPECT_TRUE(relay->rx_packed_from_side(relay_side, truncated).is_err());
        // A compression flag must not interpret compressed bytes as a no-op
        // schema. It retains ordinary allocation admission and decode semantics.
        EXPECT_TRUE(is_memory_pressure(router->rx_packed_from_side(compressed, router_side)));
        EXPECT_TRUE(is_memory_pressure(relay->rx_packed_from_side(relay_side, compressed)));
        // A genuinely new definition still needs merge/decode headroom. The
        // optimization must never falsely acknowledge an unknown schema.
        EXPECT_TRUE(is_memory_pressure(router->rx_packed_from_side(unknown, router_side)));
        EXPECT_TRUE(is_memory_pressure(relay->rx_packed_from_side(relay_side, unknown)));
        memory_admission::set_probe(nullptr);
        size_t packed_copies = close_window();
        EXPECT_TRUE(raw_router.is_ok());
        EXPECT_TRUE(raw_relay.is_ok());
        EXPECT_TRUE(full_router.is_ok());
        EXPECT_TRUE(full_relay.is_ok());
        EXPECT_EQ(packed_copies, 0u) << "known packed schema cloned its payload before admission";
        // Duplicate fragments must reuse their retained payload rather than copy
        // it into another allocation and immediately discard that copy.
        const Bytes fragment(128, 0x5a);
        Bytes chunk = chunk_frame(123, 0, 2, fragment);
        ASSERT_TRUE(router->rx_packed_from_side(chunk, router_side).is_ok());
        ASSERT_TRUE(relay->rx_packed_from_side(relay_side, chunk).is_ok());
        open_window(128);
        auto router_duplicate = router->rx_packed_from_side(chunk, router_side);
        auto relay_duplicate = relay->rx_packed_from_side(relay_side, chunk);
        size_t copies = close_window();
        EXPECT_TRUE(router_duplicate.is_ok());
        EXPECT_TRUE(relay_duplicate.is_ok());
        EXPECT_EQ(copies, 0u) << "duplicate chunks allocated another payload copy";
    });
}

TEST(EmbeddedSchemaMemory, EmbeddedNamedIdLookupUsesRetainedSchemaStorage) {
    if (!DataType::try_named("GPS_DATA").has_value()) {
        // Upstream's no_std build compiles telemetry_config.test.json into the
        // flash catalog; this build has no generated catalog
        // (SEDSNET_EMBEDDED_SCHEMA_HEADER unset), so the compiled entries the
        // test inspects do not exist.
        GTEST_SKIP() << "no generated flash schema catalog in this build";
    }
    isolated_schema_case([] {
        // Exercise every compiled ID, including reserved endpoint IDs 200–202.
        // Generated endpoint IDs start at 100; they do not share the built-in
        // type-ID range. Unknown IDs must not alias a neighboring table entry.
        auto schema = config::export_schema();
        for (const auto& def : schema.endpoints) {
            EXPECT_TRUE(config::endpoint_exists(def.id)) << "missing " << def.name;
            EXPECT_EQ(config::endpoint_definition(def.id).value(), def);
        }
        for (const auto& def : schema.types) {
            EXPECT_TRUE(config::data_type_exists(def.id)) << "missing " << def.name;
            EXPECT_EQ(config::data_type_definition(def.id).value(), def);
        }
        EXPECT_FALSE(config::endpoint_exists(DataEndpoint(UINT32_MAX)));
        EXPECT_FALSE(config::data_type_exists(DataType(UINT32_MAX)));
        EXPECT_EQ(config::schema_bytes_used(), 0u) << "flash schema must not consume the runtime RAM budget";
        DataType ty = DataType::named("GPS_DATA");
        auto def = config::data_type_definition(ty).value();
        DataEndpoint ep = def.endpoints[0];
        auto endpoint = config::endpoint_definition(ep).value();
        open_window(0);
        bool all_ok = true;
        for (int i = 0; i < 1000; ++i) {
            all_ok &= DataType::try_named("GPS_DATA") == std::optional<DataType>(ty);
            all_ok &= DataEndpoint::try_named(endpoint.name) == std::optional<DataEndpoint>(ep);
            all_ok &= DataType::try_named("ID_LOOKUP_MISSING") == std::nullopt;
        }
        size_t allocations = close_window();
        EXPECT_TRUE(all_ok);
        EXPECT_EQ(allocations, 0u) << "embedded ID lookup copied static schema definitions";
    });
}

TEST(EmbeddedSchemaMemory, EmbeddedSchedulingMetadataFollowsReplacedRuntimeDefinitions) {
    isolated_schema_case([] {
        using config::OwnedDataTypeDefinition;
        using config::OwnedRuntimeSchemaSnapshot;
        DataType ty = DataType::identity("LIVE_EMBEDDED_DELIVERY_META");
        EXPECT_EQ(message_priority(ty), 0);
        EXPECT_EQ(reliable_mode(ty), ReliableMode::None);
        OwnedRuntimeSchemaSnapshot first;
        OwnedDataTypeDefinition d;
        d.id = ty;
        d.name = "LIVE_EMBEDDED_DELIVERY_META";
        d.element = MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data);
        d.endpoints = {DataEndpoint::DISCOVERY};
        d.reliable = ReliableMode::Unordered;
        d.priority = 123;
        d.e2e_encryption = E2eEncryptionPolicy::PreferOff;
        first.types.push_back(d);
        ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(first, SIZE_MAX).is_ok());
        EXPECT_EQ(message_priority(ty), 123);
        EXPECT_EQ(reliable_mode(ty), ReliableMode::Unordered);
        const std::pair<ReliableMode, uint8_t> cases[] = {
            {ReliableMode::Unordered, 231}, {ReliableMode::Ordered, 241}, {ReliableMode::None, 0}};
        for (const auto& [mode, priority] : cases) {
            auto definition = config::data_type_definition(ty).value();
            definition.reliable = mode;
            definition.priority = priority;
            OwnedRuntimeSchemaSnapshot update;
            update.types.push_back(definition);
            ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(update, SIZE_MAX).is_ok());
            // Conflicting wire contracts use the deterministic merge winner.
            // The fast accessors must reflect that current winner, never a cache.
            auto current = config::data_type_definition(ty).value();
            EXPECT_EQ(reliable_mode(ty), current.reliable);
            EXPECT_EQ(is_reliable_type(ty), current.reliable != ReliableMode::None);
            EXPECT_EQ(message_priority(ty), current.priority);
            if (mode == ReliableMode::Unordered && priority == 231) EXPECT_EQ(current.priority, 231);
        }
    });
}

}  // namespace

#endif  // !SEDSNET_FEATURE_STD
