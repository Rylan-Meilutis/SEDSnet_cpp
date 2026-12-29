// Port of upstream tests/compact_packet_no_alloc.rs.
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "alloc_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

// Upstream counts this thread's allocations while COUNT is Some.
namespace {
thread_local std::optional<size_t> COUNT;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (COUNT) ++*COUNT;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_PACKET_STORE
namespace {

using namespace sedsnet::packet_store;

size_t take_count() {
    size_t n = COUNT.value_or(0);
    COUNT.reset();
    return n;
}

TEST(CompactPacketNoAlloc, StorePinCloneReadCompactAndReleaseAllocateNothing) {
    auto made = PacketStore::make(4096, 32, 4096);
    ASSERT_TRUE(made.is_ok());
    auto store = made.value();
    bool ok = true;
    COUNT = 0;
    for (int value = 0; value < 100; ++value) {
        const auto byte = static_cast<uint8_t>(value);
        std::array<uint8_t, 128> data;
        data.fill(byte);
        auto a = store->store(data);
        auto b = store->store(data);
        ok &= a.is_ok() && b.is_ok();
        if (!ok) break;
        std::optional<StoredBytes> shared(b.value());
        { auto drop_a = std::move(a); }
        auto pin = shared->pin();
        ok &= pin.is_ok();
        if (!ok) break;
        store->compact();
        auto view = pin.value().as_slice();
        ok &= view.size() == 128 && std::equal(view.begin(), view.end(), data.begin());
        { auto drop_pin = std::move(pin); }
        std::array<uint8_t, 4> field{};
        ok &= shared->read_range(12, field).is_ok();
        ok &= field == std::array<uint8_t, 4>{byte, byte, byte, byte};
        shared.reset();
        { auto drop_b = std::move(b); }
    }
    size_t count = take_count();
    ASSERT_TRUE(ok);
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
TEST(CompactPacketNoAlloc, FixedCodecAndChunkScratchNeverAllocateAfterStartup) {
    auto required = PacketCodec::memory_requirements(128);
    ASSERT_TRUE(required.is_ok());
    COUNT = 0;
    bool rejected = BoundedPacketCodec::make(128, required.value().total_bytes - 1).is_err();
    size_t rejection_count = take_count();
    EXPECT_TRUE(rejected);
    EXPECT_EQ(rejection_count, 0u) << "budget rejection must happen before allocation";
    auto made_codec = BoundedPacketCodec::make(128, required.value().total_bytes);
    ASSERT_TRUE(made_codec.is_ok());
    auto codec = std::move(made_codec).value();
    size_t reserved = codec.reserved_bytes();
    auto made_store = PacketStore::make(8192, 16, 8192);
    ASSERT_TRUE(made_store.is_ok());
    auto store = made_store.value();
    // Packet size is much larger than both scratch buffers; reads cross chunks.
    std::array<uint8_t, 4096> data{};
    bool ok = true;
    COUNT = 0;
    for (size_t len : {1, 127, 128, 129, 255, 256, 511, 1024, 4096}) {
        for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i / 128);
        std::span<const uint8_t> input(data.data(), len);
        std::array<uint8_t, 12> field{};
        size_t offset = len > field.size() ? len - field.size() : 0;
        size_t n = len < field.size() ? len : field.size();
        {
            auto h = codec.store(store, input);
            ok &= h.is_ok();
            if (!ok) break;
            ok &= codec.read_range(h.value(), offset, std::span<uint8_t>(field.data(), n)).is_ok();
            ok &= std::equal(field.begin(), field.begin() + n, data.begin() + offset);
            ok &= codec.reserved_bytes() == reserved;
            ok &= h.value().stored_len() <= len;
        }
        // Poorly compressible content must also leave the fixed buffers alone.
        uint32_t state = 0x12345678u;
        for (auto& x : data) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            x = static_cast<uint8_t>(state);
        }
        auto h = codec.store(store, std::span<const uint8_t>(data.data(), len));
        ok &= h.is_ok();
        if (!ok) break;
        ok &= codec.read_range(h.value(), offset, std::span<uint8_t>(field.data(), n)).is_ok();
        ok &= std::equal(field.begin(), field.begin() + n, data.begin() + offset);
        ok &= codec.reserved_bytes() == reserved;
        ok &= h.value().stored_len() <= len;
    }
    size_t count = take_count();
    ASSERT_TRUE(ok);
    EXPECT_EQ(count, 0u);
    EXPECT_EQ(store->stats().live_bytes, 0u);
}
#endif

}  // namespace
#endif
