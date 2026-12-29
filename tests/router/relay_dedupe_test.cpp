// Port of upstream src/tests/dedupe_tests/relay_dedupe.rs: relay per-side
// de-duplication (with the dedupe_tests.rs helpers it uses).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>

#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;

/// `dedupe_tests::best_effort_type`: compression tests need explicitly
/// best-effort traffic.
DataType best_effort_type() {
    static const DataType ty = [] {
        ensure_common_test_schema();
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
        auto reg = config::register_data_type_with_description(
            "DEDUPE_BEST_EFFORT_DATA", "compact transport regression fixture",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None, 1);
        if (reg.is_ok()) return reg.value();
        auto existing = DataType::try_named("DEDUPE_BEST_EFFORT_DATA");
        if (!existing) std::abort();
        return *existing;
    }();
    return ty;
}

/// `dedupe_tests::wire_for_value`.
sedsnet::SharedSlice<uint8_t> wire_for_value(uint64_t v) {
    const float values[] = {static_cast<float>(v), 0.0f, 0.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = Packet::from_f32_slice(best_effort_type(), values, eps, v);
    if (pkt.is_err()) std::abort();
    return wire_format::pack_packet(pkt.value());
}

/// `dedupe_tests::advertise_side`.
void advertise_side(const Relay& relay, size_t side, std::string_view sender) {
    ensure_common_test_schema();
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = discovery::build_discovery_announce(sender, 0, eps);
    ASSERT_TRUE(pkt.is_ok());
    ASSERT_TRUE(relay.rx_from_side(side, std::move(pkt).value()).is_ok());
}

/// A packed handler that counts best-effort application frames.
relay::PackedHandlerFn counting_tx(std::shared_ptr<std::atomic<size_t>> count) {
    return [count](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        if (packed_frame_type(bytes) == best_effort_type()) count->fetch_add(1);
        return Ok();
    };
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

}  // namespace

/// For a single relay side, repeatedly injecting the *same* packed frame
/// should fan out exactly once to other sides.
TEST(RelayDedupe, RelayDeduplicatesIdenticalFramesPerSide) {
    ensure_common_test_schema();
    Relay relay(zero_clock());

    auto tx_count_b = std::make_shared<std::atomic<size_t>>(0);
    auto tx_count_c = std::make_shared<std::atomic<size_t>>(0);

    const auto id_src = relay.add_side_packed("SRC", ok_tx());
    const auto side_b = relay.add_side_packed("B", counting_tx(tx_count_b));
    const auto side_c = relay.add_side_packed("C", counting_tx(tx_count_c));
    ASSERT_TRUE(relay.set_source_route_mode(id_src, RouteSelectionMode::Fanout).is_ok());
    advertise_side(relay, side_b, "SIDE_B");
    advertise_side(relay, side_c, "SIDE_C");
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());

    const auto frame = wire_for_value(1);

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame.span()).is_ok()) << "rx_packed_from_side failed";
    }

    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok()) << "process_all_queues_with_timeout failed";

    const size_t forwarded_b = tx_count_b->load();
    const size_t forwarded_c = tx_count_c->load();
    EXPECT_EQ(forwarded_b + forwarded_c, 2u)
        << "deduplicated ingress should emit exactly one application frame per selected side";
    EXPECT_EQ(forwarded_b, 1u);
    EXPECT_EQ(forwarded_c, 1u);
}

/// Even when time advances, identical frames from the same side should still
/// be deduped (no time-based expiry).
TEST(RelayDedupe, RelayDedupPersistsAcrossTimeAdvance) {
    ManualClock now_ms;
    Relay relay(now_ms.boxed());

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);

    const auto id_src = relay.add_side_packed("SRC", ok_tx());
    const auto dst = relay.add_side_packed("DST", counting_tx(tx_count));
    advertise_side(relay, dst, "DST_SIDE");
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());

    const auto frame = wire_for_value(1);

    ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame.span()).is_ok()) << "first rx_packed_from_side failed";
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok()) << "first drain failed";

    now_ms.set(1'000);

    ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame.span()).is_ok()) << "second rx_packed_from_side failed";
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok()) << "second drain failed";

    EXPECT_EQ(tx_count->load(), 1u) << "identical frame from same side should still be deduped after time advance";
}

/// Two different frames from the same side must both be relayed.
TEST(RelayDedupe, RelayDoesNotDedupeDifferentFramesFromSameSide) {
    Relay relay(zero_clock());

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);

    const auto id_src = relay.add_side_packed("SRC", ok_tx());
    const auto dst = relay.add_side_packed("DST", counting_tx(tx_count));
    advertise_side(relay, dst, "DST_SIDE");
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());

    const auto frame_a = wire_for_value(1);
    const auto frame_b = wire_for_value(2);

    ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame_a.span()).is_ok()) << "rx_packed_from_side A failed";
    ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame_b.span()).is_ok()) << "rx_packed_from_side B failed";

    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok()) << "drain failed";

    EXPECT_EQ(tx_count->load(), 2u) << "relay must not dedupe different frames from the same side";
}
