// Port of upstream src/tests/router_tests/discovery_tests/relayed_receipts.rs:
// relayed-copy receipts once every owner acknowledged.
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;

using Wire = FrameLog;

bool is_gps_frame(std::span<const uint8_t> b) {
    auto pkt = wire_format::unpack_packet(b);
    return pkt.is_ok() && pkt.value().data_type() == DataType::named("GPS_DATA");
}

[[maybe_unused]] bool is_receipt_frame(std::span<const uint8_t> b) {
    auto pkt = wire_format::unpack_packet(b);
    return pkt.is_ok() && pkt.value().data_type() == DataType::RELIABLE_ACK;
}

Packet gps_packet() {
    const float vals[] = {7.0f, 0.0f, 0.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    return Packet::from_f32_slice(DataType::named("GPS_DATA"), vals, eps, 7).value();
}

RouterConfig radio_sink_config(std::string_view sender) {
    return RouterConfig::make({EndpointHandler::new_packet_handler(
                                   DataEndpoint::named("RADIO"), [](const Packet&) -> Result<void> { return Ok(); })})
        .with_sender(sender);
}

}  // namespace

TEST(RoutingDiscoveryRelayedReceipts, RelayedCopyHeldByADriverQueueIsKnownSatisfiedOnceEveryOwnerAcked) {
    // RF's radio or CAN driver queue still holds a relayed copy when the only
    // destination's receipt passes back through RF: the driver asks before the
    // physical write and drops it.
    ensure_common_test_schema();
    Wire to_dest;
    Wire to_relay;
    auto relay = Router::new_with_clock(RouterConfig{}.with_sender("RELAY"), zero_clock());
    auto dest = Router::new_with_clock(radio_sink_config("DEST_A"), zero_clock());
    const RouterSideId ingress =
        relay->add_side_packet("INGRESS", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId link = relay->add_side_packed("LINK", to_dest.handler());
    const RouterSideId up = dest->add_side_packed("UP", to_relay.handler());
    auto exchange = [&](bool hold) {
        std::vector<std::vector<uint8_t>> held;
        for (int i = 0; i < 4; ++i) {
            for (auto& b : to_dest.take()) {
                if (hold && wire_format::packet_id_from_wire(b).is_ok() && is_gps_frame(b)) {
                    held.push_back(std::move(b));
                    continue;
                }
                (void)dest->rx_packed_from_side(b, up);
            }
            for (auto& b : to_relay.take()) (void)relay->rx_packed_from_side(b, link);
            (void)dest->process_all_queues();
            (void)relay->process_all_queues();
        }
        return held;
    };
    ASSERT_TRUE(dest->announce_discovery().is_ok());
    ASSERT_TRUE(relay->announce_discovery().is_ok());
    exchange(false);
    // Two copies leave the relay (a first copy and, after the destination
    // receipt is delayed, a retry held in the driver). Deliver the first, keep
    // the second in the "driver queue".
    ASSERT_TRUE(relay->rx_from_side(gps_packet(), ingress).is_ok());
    auto held = exchange(true);
    ASSERT_FALSE(held.empty()) << "relayed copy handed to the driver";
    const std::vector<uint8_t> copy = held.front();
    held.erase(held.begin());
    EXPECT_FALSE(relay->relayed_frame_satisfied(link, copy)) << "owner has not acknowledged yet";
    (void)dest->rx_packed_from_side(copy, up);
    exchange(false);
    EXPECT_TRUE(relay->relayed_frame_satisfied(link, copy)) << "every owner acknowledged";
}

#if SEDSNET_FEATURE_STD
TEST(RoutingDiscoveryRelayedReceipts, RelayReplaysCachedReceiptForADuplicateEveryOwnerAlreadyAcked) {
    // confirm6 at boot: FC's receipt for FLIGHT_STATE=1 passed through RF and
    // was lost on air before the station heard it. RF had every receipt, so it
    // dropped the station's next copies and the station retried to exhaustion.
    // RF now answers such a duplicate with the cached receipt, rate-limited and
    // bounded so repeated copies cannot flood the link.
    ensure_common_test_schema();
    ManualClock now;
    Wire to_src;
    Wire to_relay_up;
    Wire to_dest;
    Wire to_relay_down;
    auto src = Router::new_with_clock(RouterConfig{}.with_sender("SRC"), now.boxed());
    auto relay = Router::new_with_clock(RouterConfig{}.with_sender("RELAY"), now.boxed());
    auto dest = Router::new_with_clock(radio_sink_config("DEST_A"), now.boxed());
    const RouterSideId src_down = src->add_side_packed("DOWN", to_relay_up.handler());
    const RouterSideId relay_up = relay->add_side_packed("UP", to_src.handler());
    const RouterSideId relay_down = relay->add_side_packed("DOWN", to_dest.handler());
    const RouterSideId dest_up = dest->add_side_packed("UP", to_relay_down.handler());
    // One pass of the wires. `lose_receipts_to_src` drops relay->SRC receipts
    // (lost on air); returns how many receipts the relay sent toward SRC.
    auto exchange = [&](bool lose_receipts_to_src) {
        size_t receipts = 0;
        for (int i = 0; i < 4; ++i) {
            for (auto& b : to_relay_up.take()) (void)relay->rx_packed_from_side(b, relay_up);
            for (auto& b : to_dest.take()) (void)dest->rx_packed_from_side(b, dest_up);
            for (auto& b : to_relay_down.take()) (void)relay->rx_packed_from_side(b, relay_down);
            for (auto& b : to_src.take()) {
                if (is_receipt_frame(b)) {
                    receipts += 1;
                    if (lose_receipts_to_src) continue;
                }
                (void)src->rx_packed_from_side(b, src_down);
            }
            (void)src->process_all_queues();
            (void)relay->process_all_queues();
            (void)dest->process_all_queues();
        }
        return receipts;
    };
    for (auto* r : {&src, &relay, &dest}) ASSERT_TRUE((*r)->announce_discovery().is_ok());
    exchange(false);
    exchange(false);
    ASSERT_TRUE(src->tx(gps_packet()).is_ok());
    // The destination receives it and acknowledges; the relay forwards the
    // receipt toward SRC, and that copy is lost.
    EXPECT_GE(exchange(true), 1u) << "the relay forwarded the destination's receipt";
    const DataType gps = DataType::named("GPS_DATA");
    EXPECT_TRUE(src->has_pending_reliable_tx_type(gps)) << "SRC never heard the receipt";
    auto dest_copies = [](const Wire& w) {
        size_t n = 0;
        for (const auto& b : w.snapshot()) n += is_gps_frame(b) ? 1 : 0;
        return n;
    };
    // SRC retries; the relay already holds every owner's receipt, so the copy
    // goes no further, but the relay answers it with the cached receipt.
    now.advance(config::runtime_reliable_retransmit_ms() + 1);
    (void)src->process_all_queues();
    const auto retry = to_relay_up.take();
    bool retried = false;
    for (const auto& b : retry) retried = retried || is_gps_frame(b);
    EXPECT_TRUE(retried) << "SRC retried";
    for (const auto& b : retry) (void)relay->rx_packed_from_side(b, relay_up);
    (void)relay->process_all_queues();
    EXPECT_EQ(dest_copies(to_dest), 0u) << "the satisfied copy is not forwarded again";
    const auto replayed = to_src.take();
    size_t replayed_receipts = 0;
    for (const auto& b : replayed) replayed_receipts += is_receipt_frame(b) ? 1 : 0;
    EXPECT_EQ(replayed_receipts, 1u) << "one cached receipt replayed";
    // Rate limit: more copies inside one retransmit interval replay nothing.
    for (int i = 0; i < 5; ++i) {
        for (const auto& b : retry) {
            if (is_gps_frame(b)) (void)relay->rx_packed_from_side(b, relay_up);
        }
        (void)relay->process_all_queues();
    }
    size_t again = 0;
    for (const auto& b : to_src.snapshot()) again += is_receipt_frame(b) ? 1 : 0;
    EXPECT_EQ(again, 0u) << "duplicates within one interval are not answered again";
    // Bound: across many intervals the relay answers at most a few times.
    size_t later = 0;
    for (int i = 0; i < 50; ++i) {
        now.advance(config::runtime_reliable_retransmit_ms() + 1);
        for (const auto& b : retry) {
            if (is_gps_frame(b)) (void)relay->rx_packed_from_side(b, relay_up);
        }
        (void)relay->process_all_queues();
        for (const auto& b : to_src.take()) later += is_receipt_frame(b) ? 1 : 0;
    }
    EXPECT_TRUE(later >= 1 && later <= 8) << "bounded replays, got " << later;
    // The replayed receipt completes SRC's send.
    for (const auto& b : replayed) (void)src->rx_packed_from_side(b, src_down);
    (void)src->process_all_queues();
    EXPECT_FALSE(src->has_pending_reliable_tx_type(gps)) << "SRC stops retrying";
}
#endif

}  // namespace sedsnet::routing_test
