// Port of upstream src/tests/dedupe_tests/router_dedupe.rs.
//
// Router packed-frame de-duplication.
#include "dedupe_support.hpp"

namespace sedsnet::dedupe_test {
namespace {

/// Repeatedly calling `rx_packed` with the *same* wire frame must only
/// deliver it once to local handlers.
TEST(RxRouterDedupe, RouterRxPackedDeduplicatesIdenticalFrames) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = counting_handler(sd_card(), hits);

    // Router with no TX; only RX + local fan-out.
    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());

    // Build a single wire frame we will reuse.
    const Packet pkt = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 0);
    const auto wire = wire_format::pack_packet(pkt);

    // Feed the identical frame many times.
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(r->rx_packed(wire).is_ok());
    }

    EXPECT_EQ(hits->load(), 1u) << "rx_packed should deliver identical frames only once";
}

/// Even if time advances between deliveries, the same frame must still be
/// deduped (i.e. dedupe is not time-window based).
TEST(RxRouterDedupe, RouterRxPackedDedupPersistsAcrossTimeAdvance) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = counting_handler(sd_card(), hits);

    // Step clock that advances every time we look at it.
    auto r = Router::new_with_clock(RouterConfig::make({handler}), StepClock::new_box(0, 1));

    const Packet pkt = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 0);
    const auto wire = wire_format::pack_packet(pkt);

    // First time -> delivered.
    ASSERT_TRUE(r->rx_packed(wire).is_ok());
    // Time advances inside router via Clock, but dedupe should still drop it.
    ASSERT_TRUE(r->rx_packed(wire).is_ok());

    EXPECT_EQ(hits->load(), 1u) << "dedupe should persist even as clock advances";
}

/// Two *different* frames must both be delivered, never deduped against
/// each other.
TEST(RxRouterDedupe, RouterRxPackedDoesNotDedupeDifferentFrames) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = counting_handler(sd_card(), hits);

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());

    // Frame A
    const auto wire_a = wire_format::pack_packet(f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 0));
    // Frame B (different payload)
    const auto wire_b = wire_format::pack_packet(f32_packet(best_effort_type(), {4.0f, 5.0f, 6.0f}, {sd_card()}, 0));

    ASSERT_TRUE(r->rx_packed(wire_a).is_ok());
    ASSERT_TRUE(r->rx_packed(wire_b).is_ok());

    EXPECT_EQ(hits->load(), 2u) << "different frames must never be deduplicated";
}

TEST(RxRouterDedupe, RouterRxPackedDoesNotDedupeSamePayloadSameMsWhenNonceDiffers) {
    ensure_common_test_schema();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = counting_handler(sd_card(), hits);

    auto r = Router::new_with_clock(RouterConfig::make({handler}), zero_clock());

    const Packet pkt_a = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 0);
    const Packet pkt_b = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 0);

    const auto wire_a = wire_format::pack_packet(pkt_a);
    const auto wire_b = wire_format::pack_packet(pkt_b);

    ASSERT_TRUE(r->rx_packed(wire_a).is_ok());
    ASSERT_TRUE(r->rx_packed(wire_b).is_ok());

    EXPECT_NE(pkt_a.nonce(), pkt_b.nonce());
    EXPECT_EQ(hits->load(), 2u);
}

}  // namespace
}  // namespace sedsnet::dedupe_test
