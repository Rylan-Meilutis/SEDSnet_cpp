// Port of upstream tests/packet_packing_memory.rs.
//
// Allocation bounds for packing and chunking INCOMPRESSIBLE payloads.
// Compression is always built in; for these payloads the packer keeps the
// uncompressed form, so the frame must still be built without extra
// full-size copies.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "shared_slice.hpp"
#include "wire_format.hpp"

// Upstream's allocator, per thread: LARGE counts allocations of at least
// 3000 bytes and LARGE_LIVE tracks how many are live (and the peak); CHUNK
// and CHUNK_LIVE do the same for 1000..=1050-byte blocks (one side chunk).
//
// That window is one 1024-byte chunk frame in an `Arc<[u8]>`, whose
// allocation carries Rust's 16-byte strong/weak header (1040 bytes). A
// `SharedSlice` is one allocation too, but the standard library's shared
// array header differs (32 bytes in libc++), so the window is shifted by the
// difference, measured once at startup: it still selects exactly the
// allocations holding one chunk frame.
namespace {
thread_local std::optional<size_t> CHUNK;
thread_local std::optional<std::pair<size_t, size_t>> CHUNK_LIVE;
thread_local std::optional<size_t> LARGE;
thread_local std::optional<std::pair<size_t, size_t>> LARGE_LIVE;
thread_local std::optional<size_t> MEASURED;

constexpr size_t RUST_ARC_HEADER = 16;

size_t shared_slice_header() {
    static const size_t header = [] {
        MEASURED = 0;
        { auto probe = sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(1024, 0)); }
        size_t largest = *MEASURED;
        MEASURED.reset();
        return largest > 1024 ? largest - 1024 : size_t{0};
    }();
    return header;
}

size_t chunk_shift() {
    size_t header = shared_slice_header();
    return header > RUST_ARC_HEADER ? header - RUST_ARC_HEADER : 0;
}

bool in_chunk_window(size_t size) {
    static const size_t shift = chunk_shift();
    return size >= 1000 + shift && size <= 1050 + shift;
}
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    if (MEASURED && size >= 1024 && size < 1024 + 256) *MEASURED = std::max(*MEASURED, size);
    if (size >= 3000) {
        if (LARGE) ++*LARGE;
        if (LARGE_LIVE) {
            auto [live, peak] = *LARGE_LIVE;
            LARGE_LIVE = std::pair<size_t, size_t>(live + 1, std::max(peak, live + 1));
        }
    }
    if ((CHUNK || CHUNK_LIVE) && in_chunk_window(size)) {
        if (CHUNK_LIVE) {
            auto [live, peak] = *CHUNK_LIVE;
            CHUNK_LIVE = std::pair<size_t, size_t>(live + 1, std::max(peak, live + 1));
        }
        if (CHUNK) ++*CHUNK;
    }
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) {
    if (size >= 3000 && LARGE_LIVE) {
        auto [live, peak] = *LARGE_LIVE;
        LARGE_LIVE = std::pair<size_t, size_t>(live == 0 ? 0 : live - 1, peak);
    }
    if (CHUNK_LIVE && in_chunk_window(size)) {
        auto [live, peak] = *CHUNK_LIVE;
        CHUNK_LIVE = std::pair<size_t, size_t>(live - 1, peak);
    }
}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

template <class T>
T take(std::optional<T>& slot) {
    T value = *slot;
    slot.reset();
    return value;
}

std::vector<uint8_t> to_vec(std::span<const uint8_t> b) { return std::vector<uint8_t>(b.begin(), b.end()); }

/// Xorshift bytes: zstd cannot shrink them, so packing keeps them raw.
SharedSlice<uint8_t> incompressible(size_t len, uint32_t state) {
    std::vector<uint8_t> out(len);
    for (auto& b : out) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        b = static_cast<uint8_t>(state);
    }
    return SharedSlice<uint8_t>::copy_from(out);
}

const DataEndpoint DISCOVERY_EPS[] = {DataEndpoint::DISCOVERY};

/// A frame that kept its payload raw is longer than the payload itself.
void assert_stays_uncompressed(const SharedSlice<uint8_t>& payload) {
    auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, DISCOVERY_EPS, "GB", 1, payload);
    ASSERT_TRUE(packet.is_ok());
    auto packed = wire_format::pack_packet(packet.value());
    ASSERT_GT(packed.size(), payload.size()) << "fixture payload must be incompressible";
}

TEST(PacketPackingMemory, SchemaPackingAllocatesOnlyOneFrameSizedBuffer) {
    // Incompressible, schema-sized data reproduces the failed embedded allocation.
    auto payload = incompressible(3600, 0x12345678);
    assert_stays_uncompressed(payload);
    auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, DISCOVERY_EPS, "GB", 1'790'705'000'000ull, payload);
    ASSERT_TRUE(packet.is_ok());
    LARGE = 0;
    auto packed = wire_format::pack_packet(packet.value());
    size_t allocations = take(LARGE);
    EXPECT_EQ(allocations, 1u) << "packing retained duplicate full-frame buffers";
    auto decoded = wire_format::unpack_packet(packed);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(to_vec(decoded.value().payload()), to_vec(payload));
}

TEST(PacketPackingMemory, SchemaChunksDoNotAllocateBodyAndWrapperCopies) {
    auto router = Router::new_with_clock(RouterConfig(), router::make_fn_clock([] { return uint64_t{0}; }));
    RouterSideOptions opts;
    opts.header_template_enabled = false;
    opts.max_frame_bytes = 1024;
    auto bad_frames = std::make_shared<std::atomic<size_t>>(0);
    router->add_side_packed_with_options(
        "uart",
        ArcFn<Result<void>(std::span<const uint8_t>)>([bad_frames](std::span<const uint8_t> frame) -> Result<void> {
            // Chunks carry no CRC: the reassembled frame is checked.
            if (frame.size() > 1024 || frame[0] != 0x61) bad_frames->fetch_add(1);
            return Ok();
        }),
        opts);
    auto payload = incompressible(3600, 0x5a5a'1234);
    assert_stays_uncompressed(payload);
    auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, DISCOVERY_EPS, "GB", 1, payload);
    ASSERT_TRUE(packet.is_ok());
    LARGE = 0;
    (void)in_chunk_window(0);  // measure the window before counting starts
    CHUNK = 0;
    CHUNK_LIVE = std::pair<size_t, size_t>(0, 0);
    auto sent = router->tx(std::move(packet).value());
    size_t large = take(LARGE);
    size_t count = take(CHUNK);
    auto [live, peak] = take(CHUNK_LIVE);
    ASSERT_TRUE(sent.is_ok());
    EXPECT_EQ(bad_frames->load(), 0u);
    EXPECT_EQ(large, 0u) << "chunked schema allocated a duplicate full frame";
    EXPECT_EQ(live, 0u);
    EXPECT_EQ(peak, 1u) << "all outgoing chunks were retained at once";
    EXPECT_EQ(count, 3u) << "each full chunk must allocate only its final shared frame";
}

/// A compression-eligible user type: the packer tries zstd, finds no gain and
/// keeps the raw payload. Discovery types above skip the attempt entirely.
std::pair<DataType, DataEndpoint> user_binary_type(const std::string& name) {
    auto ep = config::register_endpoint_with_description(name + "_SINK", "", false);
    if (ep.is_err()) std::abort();
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        name, "", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps, ReliableMode::None, 0);
    if (ty.is_err()) std::abort();
    return {ty.value(), ep.value()};
}

TEST(PacketPackingMemory, IncompressibleUserPayloadPackingAllocatesOnlyOneFrameSizedBuffer) {
    auto [ty, ep] = user_binary_type("INCOMPRESSIBLE_PACK");
    const DataEndpoint eps[] = {ep};
    auto payload = incompressible(3600, 0x7777'1234);
    auto packet = Packet::make(ty, eps, "GB", 1'790'705'000'000ull, payload);
    ASSERT_TRUE(packet.is_ok());
    LARGE = 0;
    LARGE_LIVE = std::pair<size_t, size_t>(0, 0);
    auto packed = wire_format::pack_packet(packet.value());
    size_t allocations = take(LARGE);
    auto [live, peak] = take(LARGE_LIVE);
    EXPECT_GT(packed.size(), payload.size()) << "fixture payload must be incompressible";
    // Measured: the compression attempt borrows one payload-sized output
    // buffer and frees it when zstd finds no gain, then the frame is built.
    // Discovery types (above) skip the attempt and allocate only the frame.
    EXPECT_EQ(allocations, 2u) << "compression attempt scratch plus the frame";
    EXPECT_EQ(peak, 1u) << "the failed compression scratch outlived the attempt";
    EXPECT_EQ(live, 1u) << "only the packed frame stays allocated";
    auto decoded = wire_format::unpack_packet(packed);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(to_vec(decoded.value().payload()), to_vec(payload));
}

TEST(PacketPackingMemory, IncompressibleUserPayloadChunksDoNotAllocateBodyAndWrapperCopies) {
    auto [ty, ep] = user_binary_type("INCOMPRESSIBLE_CHUNK");
    auto router = Router::new_with_clock(RouterConfig(), router::make_fn_clock([] { return uint64_t{0}; }));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto oversized = std::make_shared<std::atomic<size_t>>(0);
    RouterSideOptions opts;
    opts.header_template_enabled = false;
    opts.max_frame_bytes = 1024;
    router->add_side_packed_with_options(
        "uart",
        ArcFn<Result<void>(std::span<const uint8_t>)>([sent, oversized](std::span<const uint8_t> frame) -> Result<void> {
            if (frame.size() > 1024) oversized->fetch_add(1);
            sent->fetch_add(1, std::memory_order_relaxed);
            return Ok();
        }),
        opts);
    const DataEndpoint eps[] = {ep};
    auto packet = Packet::make(ty, eps, "GB", 1, incompressible(3600, 0x5151'2468));
    ASSERT_TRUE(packet.is_ok());
    LARGE = 0;
    (void)in_chunk_window(0);  // measure the window before counting starts
    CHUNK = 0;
    CHUNK_LIVE = std::pair<size_t, size_t>(0, 0);
    auto result = router->tx(std::move(packet).value());
    size_t large = take(LARGE);
    size_t count = take(CHUNK);
    auto [live, peak] = take(CHUNK_LIVE);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(oversized->load(), 0u);
    EXPECT_GE(sent->load(std::memory_order_relaxed), 4u) << "frame was not chunked out";
    EXPECT_EQ(live, 0u);
    EXPECT_EQ(peak, 1u) << "all outgoing chunks were retained at once";
    EXPECT_EQ(count, 3u) << "each full chunk must allocate only its final shared frame";
    EXPECT_LE(large, 1u) << "chunked payload allocated duplicate full frames: " << large;
}

}  // namespace
#endif
