// Port of upstream tests/compact_packet_store.rs: the two tests not in
// tests/unit/packet_store_test.cpp, which holds the rest of the file
// (suites PacketStore and PacketStoreCodec).
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "packet.hpp"
#include "packet_store.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace compact_packet_store {

using namespace sedsnet;
using packet_store::PacketStore;
using packet_store::set_default_store;

TEST(PacketStore, RouterRawQueueUsesArenaAndDispatchesAfterDefaultReplacement) {
    using router::Router;
    using router::RouterConfig;
    auto ep = config::register_endpoint_with_description("ARENA_SINK", "", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "ARENA_VALUE", "", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
        ReliableMode::None, 50);
    ASSERT_TRUE(ty.is_ok());
    auto made = PacketStore::make(65536, 128, 65536);
    ASSERT_TRUE(made.is_ok());
    std::shared_ptr<PacketStore> store = made.value();
    set_default_store(store);
    auto lock = std::make_shared<std::mutex>();
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto router = Router::new_with_clock(RouterConfig{}, router::make_fn_clock([] { return uint64_t{0}; }));
    router->add_side_packed("wire", [lock, frames](std::span<const uint8_t> bytes) -> Result<void> {
        std::lock_guard<std::mutex> g(*lock);
        frames->emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });
    const std::vector<uint8_t> nines(1000, 9);
    auto packet = Packet::make(ty.value(), eps, "ARENA", 1, SharedSlice<uint8_t>::copy_from(nines));
    ASSERT_TRUE(packet.is_ok());
    auto raw = wire_format::pack_packet(packet.value());
    ASSERT_TRUE(router->tx_packed_queue(SharedSlice<uint8_t>::copy_from(raw.span())).is_ok());
    EXPECT_GE(store->stats().live_bytes, raw.span().size());
    set_default_store(nullptr);
    store->compact();
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    {
        std::lock_guard<std::mutex> g(*lock);
        std::optional<Packet> delivered;
        for (const auto& bytes : *frames) {
            auto p = wire_format::unpack_packet(bytes);
            if (p.is_ok() && p.value().data_type() == ty.value()) {
                delivered = p.value();
                break;
            }
        }
        ASSERT_TRUE(delivered.has_value()) << "queued application packet delivered";
        auto payload = delivered->payload();
        EXPECT_TRUE(std::equal(payload.begin(), payload.end(), nines.begin(), nines.end()));
    }
    frames.reset();
    router.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
TEST(PacketStoreCodec, DISABLED_BoundedCodecPressureSoak) {
    // #[ignore = "ten-minute wall-clock codec/arena pressure soak; run explicitly"]
    using packet_store::BoundedPacketCodec;
    using packet_store::PacketCodec;
    using packet_store::StoredBytes;
    using Clock = std::chrono::steady_clock;
    uint64_t seconds = 600;
    if (const char* v = std::getenv("SEDSNET_CODEC_SOAK_SECONDS")) {
        char* end = nullptr;
        seconds = std::strtoull(v, &end, 10);
        ASSERT_TRUE(end != v && *end == '\0') << "valid soak seconds";
    }
    ASSERT_GT(seconds, 0u);
    auto required = PacketCodec::memory_requirements(128);
    ASSERT_TRUE(required.is_ok());
    auto codec_made = BoundedPacketCodec::make(128, required.value().total_bytes);
    ASSERT_TRUE(codec_made.is_ok());
    BoundedPacketCodec codec = std::move(codec_made).value();
    auto store_made = PacketStore::make(131072, 128, 512);
    ASSERT_TRUE(store_made.is_ok());
    std::shared_ptr<PacketStore> store = store_made.value();
    const std::vector<uint8_t> anchor_bytes(256, 0xa5);
    std::optional<StoredBytes> anchor;
    {
        auto a = store->store(anchor_bytes);
        ASSERT_TRUE(a.is_ok());
        anchor.emplace(std::move(a).value());
    }
    auto pin_made = anchor->pin();
    ASSERT_TRUE(pin_made.is_ok());
    std::optional<packet_store::PinnedBytes> pin;
    pin.emplace(std::move(pin_made).value());
    const uint8_t* address = pin->data();
    std::deque<std::pair<StoredBytes, uint64_t>> pending;
    std::vector<uint8_t> input(4096, 0);
    uint8_t field[12] = {};
    auto byte_at = [](uint64_t seed, size_t offset) -> uint8_t {
        if (seed % 4 != 0 && (offset / 128) % 2 == 0) {
            return static_cast<uint8_t>(seed + static_cast<uint64_t>(offset / 128));
        }
        uint64_t x = (seed + static_cast<uint64_t>(offset)) * 0x9e3779b97f4a7c15ull;
        x ^= x >> 29;
        x *= 0xbf58476d1ce4e5b9ull;
        return static_cast<uint8_t>(x >> 32);
    };
    const auto started = Clock::now();
    auto elapsed = [&] { return Clock::now() - started; };
    uint64_t rounds = 0;
    auto report_at = std::chrono::seconds(30);
    while (elapsed() < std::chrono::seconds(seconds)) {
        if (pending.size() == 32) pending.pop_front();
        for (size_t i = 0; i < input.size(); ++i) input[i] = byte_at(rounds, i);
        auto h = codec.store(store, input);
        ASSERT_TRUE(h.is_ok());
        ASSERT_LE(h.value().stored_len(), input.size()) << "compression expanded retained memory";
        pending.emplace_back(std::move(h).value(), rounds);
        for (const auto& [handle, seed] : pending) {
            const size_t span = input.size() - sizeof(field);
            const size_t offset = std::min(static_cast<size_t>(seed * 127) % span, span);
            const size_t before = store->stats().live_bytes;
            ASSERT_TRUE(codec.read_range(handle, offset, field).is_ok());
            for (size_t i = 0; i < sizeof(field); ++i) ASSERT_EQ(field[i], byte_at(seed, offset + i));
            ASSERT_EQ(store->stats().live_bytes, before) << "field read retained a full decode";
        }
        if (rounds % 64 == 0) {
            // Refuse a request larger than the whole arena without corrupting
            // retained payloads or losing a pinned address, then keep draining.
            ASSERT_TRUE(store->store(std::vector<uint8_t>(131073, 0)).is_err());
            store->compact();
        }
        ASSERT_EQ(pin->data(), address);
        ASSERT_TRUE(std::equal(pin->as_slice().begin(), pin->as_slice().end(), anchor_bytes.begin(),
                               anchor_bytes.end()));
        ASSERT_EQ(codec.reserved_bytes(), required.value().total_bytes);
        rounds += 1;
        if (elapsed() >= report_at) {
            std::fprintf(stderr, "codec soak: %lld seconds, %llu rounds, stats=%s\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(elapsed()).count()),
                         static_cast<unsigned long long>(rounds), store->stats().debug_string().c_str());
            report_at += std::chrono::seconds(30);
        }
    }
    pending.clear();
    pin.reset();
    anchor.reset();
    EXPECT_EQ(store->stats().live_bytes, 0u);
    EXPECT_EQ(store->stats().live_handles, 0u);
    std::fprintf(stderr, "codec soak PASS: %lld seconds, %llu rounds, workspace=%zu bytes, stats=%s\n",
                 static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(elapsed()).count()),
                 static_cast<unsigned long long>(rounds), required.value().total_bytes,
                 store->stats().debug_string().c_str());
}
#endif  // SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

}  // namespace compact_packet_store

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_STORE
