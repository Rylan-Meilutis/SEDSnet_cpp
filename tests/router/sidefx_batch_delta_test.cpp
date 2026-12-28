// Port of the router tests of upstream src/tests/batch_delta.rs
// (`#[cfg(feature = "batch-delta")] mod batch_delta`):
// router_receives_every_frame_of_a_batch and
// router_ingress_refuses_group_check_batches. The router-free tests of that
// file are in tests/unit/wire_bundle_test.cpp (TEST(BatchDelta, ...)).
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_BATCH_DELTA

#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "router.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle/batch.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::wire_bundle::batch;
using sedsnet::test::Bytes;
using sedsnet::test::f32_payload;

DataType imu() { return test::radio_type("BD_TEST_IMU", test::f32s(6), ReliableMode::None); }

Bytes frame(DataType t, std::string_view src, uint64_t ts, const Bytes& payload, uint16_t origin,
            std::optional<uint32_t> rel) {
    Packet p = test::radio_packet(t, src, ts, payload);
    if (origin != 0) p.set_reliable_origin(wire_format::ReliableOrigin{0x1234, origin});
    if (rel) return wire_format::pack_packet_with_reliable(p, {0, *rel, 0}).to_vec();
    return wire_format::pack_packet(p).to_vec();
}

Bytes f32_fill(float v, size_t n) {
    Bytes out;
    for (size_t i = 0; i < n; ++i) {
        Bytes one = f32_payload({v});
        out.insert(out.end(), one.begin(), one.end());
    }
    return out;
}

struct Seen {
    std::mutex mu;
    std::vector<uint64_t> ts;
    std::vector<uint64_t> get() {
        std::lock_guard<std::mutex> lock(mu);
        return ts;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        ts.clear();
    }
};

/// A router "GS" delivering RADIO packets into `seen`, with one
/// point-to-point packed side.
std::pair<std::shared_ptr<Router>, RouterSideId> station(const std::shared_ptr<Seen>& seen) {
    std::vector<EndpointHandler> handlers;
    handlers.push_back(
        EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"), [seen](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> lock(seen->mu);
            seen->ts.push_back(pkt.timestamp());
            return Ok();
        }));
    RouterConfig cfg = RouterConfig::make(std::move(handlers)).with_sender("GS");
    auto router = Router::new_with_clock(cfg, make_fn_clock([] { return uint64_t{100}; }));
    const RouterSideId side = router->add_side_packed_with_options(
        "radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); },
        RouterSideOptions{}.with_point_to_point());
    return {router, side};
}

TEST(SidefxBatchDelta, router_receives_every_frame_of_a_batch) {
    test::ensure_common_test_schema();
    auto seen = std::make_shared<Seen>();
    auto [router, side] = station(seen);
    const uint64_t ts0 = 1'767'225'607'518ULL;
    std::vector<Bytes> frames;
    for (uint64_t i = 0; i < 8; ++i) {
        frames.push_back(frame(imu(), "FC", ts0 + i * 10, f32_fill(static_cast<float>(i), 6),
                               static_cast<uint16_t>(1 + i), std::nullopt));
    }
    const auto refs = test::spans(frames);
    for (OuterCodec codec : {OuterCodec::None, OuterCodec::LzLite, OuterCodec::Zstd}) {
        seen->clear();
        BatchOptions opts;
        opts.codec = codec;
        auto batch = pack_batch(refs, opts);
        ASSERT_TRUE(batch.is_ok());
        ASSERT_TRUE(router->rx_packed_from_side(batch.value(), side).is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        const auto got = seen->get();
        // The first batch delivers all 8; later ones carry the same frames
        // (same origins) and are suppressed: batching is transparent to dedupe.
        if (codec == OuterCodec::None) {
            std::vector<uint64_t> want;
            for (uint64_t i = 0; i < 8; ++i) want.push_back(ts0 + i * 10);
            EXPECT_EQ(got, want);
        } else {
            EXPECT_TRUE(got.empty()) << "duplicates suppressed: " << got.size();
        }
    }
}

/// Routers never write group-check batches, and a damaged one would make the
/// receiver buffer rebuilt frames: router ingress refuses them whole.
TEST(SidefxBatchDelta, router_ingress_refuses_group_check_batches) {
    test::ensure_common_test_schema();
    auto seen = std::make_shared<Seen>();
    auto [router, side] = station(seen);
    const uint64_t ts0 = 1'767'225'607'518ULL;
    std::vector<Bytes> frames;
    for (uint64_t i = 0; i < 4; ++i) {
        frames.push_back(frame(imu(), "FC", ts0 + i * 10, f32_fill(static_cast<float>(i), 6), 0, std::nullopt));
    }
    const auto refs = test::spans(frames);
    BatchOptions opts;
    opts.group_crc = true;
    opts.node_table = false;
    auto packed = pack_batch(refs, opts);
    ASSERT_TRUE(packed.is_ok());
    const Bytes batch = packed.value();
    EXPECT_NE(batch[1] & BATCH_GROUP_CRC, 0);
    EXPECT_TRUE(router->rx_packed_from_side(batch, side).is_err());
    (void)router->rx_packed_queue_from_side(batch, side);
    ASSERT_TRUE(router->process_all_queues().is_ok());
    // Damaged too: still refused, nothing buffered or delivered.
    Bytes damaged = batch;
    damaged[damaged.size() / 2] ^= 0xFF;
    EXPECT_TRUE(router->rx_packed_from_side(damaged, side).is_err());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    EXPECT_TRUE(seen->get().empty());
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_BATCH_DELTA
