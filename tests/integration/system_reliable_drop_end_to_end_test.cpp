// Port of upstream tests/rust-system-test/reliable_drop_tests/end_to_end.rs:
// end-to-end reliable acknowledgements across discovered holders.
#include "system_reliable_drop_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::system_reliable_drop {
namespace {

TEST(SystemReliableDropEndToEnd, EndToEndReliableAckRoutesBackWithoutFlooding) {
    ensure_common_test_schema();
    const SharedNow now = new_now();

    const Hits delivered;
    const EndpointHandler handler = delivered.handler(DataEndpoint::named("RADIO"));

    auto source = Router::new_with_clock(RouterConfig().with_hostname("SOURCE"), shared_clock(now));
    Relay relay(shared_clock(now));
    auto dest = Router::new_with_clock(RouterConfig::make({handler}).with_hostname("DEST"), shared_clock(now));

    const FrameQueue s_to_r = new_queue();
    const FrameQueue r_to_s = new_queue();
    const FrameQueue r_to_d = new_queue();
    const FrameQueue d_to_r = new_queue();
    const FrameQueue r_to_spur = new_queue();

    const RouterSideId source_side = source->add_side_packed_with_options("relay", push_to(s_to_r), side_options(true));
    const RelaySideId relay_source_side =
        relay.add_side_packed_with_options("source", push_to(r_to_s), side_options(true));
    const RelaySideId relay_dest_side = relay.add_side_packed_with_options("dest", push_to(r_to_d), side_options(true));
    const RouterSideId dest_side = dest->add_side_packed_with_options("relay", push_to(d_to_r), side_options(true));
    relay.add_side_packed_with_options("spur", push_to(r_to_spur), RelaySideOptions{});

    Packet discovery = announce("DEST", 0, {DataEndpoint::named("RADIO")});
    unwrap(relay.rx_from_side(relay_dest_side, std::move(discovery)));
    unwrap(relay.process_all_queues());
    (void)drain_queue(r_to_s);
    (void)drain_queue(r_to_spur);

    Packet pkt = gps_packet({42.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 42);
    unwrap(source->tx(std::move(pkt)), "source tx failed");

    bool dropped_end_to_end_ack = false;
    size_t forwarded_data_frames = 0;
    size_t spur_ack_frames = 0;

    for (int i = 0; i < 200; ++i) {
        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(relay.process_all_queues());
        unwrap(dest->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(s_to_r)) {
            const auto info = unwrap(wire_format::peek_frame_info(frame), "source->relay peek failed");
            if (info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only()) forwarded_data_frames += 1;
            unwrap(relay.rx_packed_from_side(relay_source_side, frame));
        }

        for (const auto& frame : drain_queue(r_to_d)) unwrap(dest->rx_packed_queue_from_side(frame, dest_side));

        for (const auto& frame : drain_queue(d_to_r)) {
            const auto info = unwrap(wire_format::peek_frame_info(frame), "dest->relay peek failed");
            if (info.envelope.ty == DataType::RELIABLE_ACK) {
                const Packet ack = unwrap(wire_format::unpack_packet(frame), "decode ack failed");
                if (ack.sender().starts_with("E2EACK:") && ack.payload().size() == 8 && !dropped_end_to_end_ack) {
                    dropped_end_to_end_ack = true;
                    continue;
                }
            }
            unwrap(relay.rx_packed_from_side(relay_dest_side, frame));
        }

        for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));

        for (const auto& frame : drain_queue(r_to_spur)) {
            const auto info = unwrap(wire_format::peek_frame_info(frame), "spur peek failed");
            if (info.envelope.ty == DataType::RELIABLE_ACK) spur_ack_frames += 1;
        }

        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(relay.process_all_queues());
        unwrap(dest->process_all_queues_with_timeout(0));

        if (dropped_end_to_end_ack && forwarded_data_frames >= 2 && delivered.len() == 1) break;

        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    EXPECT_TRUE(dropped_end_to_end_ack) << "test never dropped an end-to-end ACK";
    EXPECT_GE(forwarded_data_frames, 2u) << "source should retransmit when the end-to-end ACK is lost";
    EXPECT_EQ(delivered.snapshot(), std::vector<uint32_t>({42})) << "destination should only consume the packet once";
    EXPECT_EQ(spur_ack_frames, 0u) << "reliable ACKs should not flood to unrelated sides";
}

TEST(SystemReliableDropEndToEnd, EndToEndReliableWaitsForAllDiscoveredHolders) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const Hits delivered_a;
    const Hits delivered_b;

    const EndpointHandler handler_a = delivered_a.handler(DataEndpoint::named("RADIO"));
    const EndpointHandler handler_b = delivered_b.handler(DataEndpoint::named("RADIO"));

    auto source = Router::new_with_clock(RouterConfig().with_sender("SRC"), shared_clock(now));
    Relay relay(shared_clock(now));
    auto dest_a = Router::new_with_clock(RouterConfig::make({handler_a}).with_sender("DEST_A"), shared_clock(now));
    auto dest_b = Router::new_with_clock(RouterConfig::make({handler_b}).with_sender("DEST_B"), shared_clock(now));

    const FrameQueue s_to_r = new_queue();
    const FrameQueue r_to_s = new_queue();
    const FrameQueue r_to_a = new_queue();
    const FrameQueue a_to_r = new_queue();
    const FrameQueue r_to_b = new_queue();
    const FrameQueue b_to_r = new_queue();

    const RouterSideId source_side = source->add_side_packed_with_options("relay", push_to(s_to_r), side_options(true));
    const RelaySideId relay_source_side =
        relay.add_side_packed_with_options("source", push_to(r_to_s), side_options(true));
    const RelaySideId relay_a_side = relay.add_side_packed_with_options("dest_a", push_to(r_to_a), side_options(true));
    const RouterSideId dest_a_side = dest_a->add_side_packed_with_options("relay", push_to(a_to_r), side_options(true));
    const RelaySideId relay_b_side = relay.add_side_packed_with_options("dest_b", push_to(r_to_b), side_options(true));
    const RouterSideId dest_b_side = dest_b->add_side_packed_with_options("relay", push_to(b_to_r), side_options(true));

    unwrap(relay.rx_from_side(relay_a_side, announce("DEST_A", 0, {DataEndpoint::named("RADIO")})));
    unwrap(relay.rx_from_side(relay_b_side, announce("DEST_B", 0, {DataEndpoint::named("RADIO")})));
    unwrap(relay.process_all_queues());
    unwrap(relay.announce_discovery());
    for (int i = 0; i < 8; ++i) {
        unwrap(relay.process_all_queues());
        for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));
        unwrap(source->process_all_queues_with_timeout(0));
    }

    unwrap(source->tx(gps_packet({7.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 7)));
    unwrap(source->process_all_queues_with_timeout(0));

    bool dropped_b_first_delivery = false;
    size_t forwarded_b_frames = 0;
    for (int i = 0; i < 4; ++i) {
        unwrap(relay.process_all_queues());
        unwrap(dest_a->process_all_queues_with_timeout(0));
        unwrap(dest_b->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(s_to_r)) unwrap(relay.rx_packed_from_side(relay_source_side, frame));

        for (const auto& frame : drain_queue(r_to_a)) unwrap(dest_a->rx_packed_queue_from_side(frame, dest_a_side));

        for (const auto& frame : drain_queue(r_to_b)) {
            const auto info = peek_info(frame);
            if (info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only()) {
                forwarded_b_frames += 1;
                if (!dropped_b_first_delivery) {
                    dropped_b_first_delivery = true;
                    continue;
                }
            }
            unwrap(dest_b->rx_packed_queue_from_side(frame, dest_b_side));
        }

        for (const auto& frame : drain_queue(a_to_r)) unwrap(relay.rx_packed_from_side(relay_a_side, frame));

        for (const auto& frame : drain_queue(b_to_r)) unwrap(relay.rx_packed_from_side(relay_b_side, frame));

        for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));

        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(relay.process_all_queues());
        unwrap(dest_a->process_all_queues_with_timeout(0));
        unwrap(dest_b->process_all_queues_with_timeout(0));

        if (dropped_b_first_delivery && delivered_a.len() == 1 && delivered_b.len() == 1 && forwarded_b_frames >= 2) {
            break;
        }

        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    EXPECT_TRUE(dropped_b_first_delivery) << "test never dropped DEST_B's first delivery";
    EXPECT_EQ(delivered_a.snapshot(), std::vector<uint32_t>({7}));
    EXPECT_EQ(delivered_b.snapshot(), std::vector<uint32_t>({7}));
    EXPECT_GE(forwarded_b_frames, 2u)
        << "unacknowledged destination should keep receiving end-to-end retransmits";
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
