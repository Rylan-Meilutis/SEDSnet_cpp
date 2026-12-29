// Port of upstream tests/rust-system-test/reliable_drop_tests/multidrop_forwarding.rs:
// shared-side forwarding, mixed hop modes, delayed and reflected frames.
#include "system_reliable_drop_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>

namespace sedsnet::system_reliable_drop {
namespace {

TEST(SystemReliableDropMultidropForwarding, ReliableMultidropForwardingDisablesHopReliableOnSharedSide) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const SharedBus gw_bus;
    const FrameQueue src_to_gw = new_queue();
    const FrameQueue gw_to_src = new_queue();

    const Hits actuator_hits;

    auto source = Router::new_with_clock(RouterConfig().with_sender("GS"), shared_clock(now));
    Relay gateway(shared_clock(now));
    auto actuator = Router::new_with_clock(
        RouterConfig::make({actuator_hits.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"),
        shared_clock(now));
    auto valve = Router::new_with_clock(
        RouterConfig::make({accept_all(DataEndpoint::named("SD_CARD"))}).with_sender("VB"), shared_clock(now));
    auto daq = Router::new_with_clock(RouterConfig().with_sender("DAQ"), shared_clock(now));

    const RelaySideOptions relay_side_opts = side_options(true);
    const RouterSideOptions side_opts = side_options(true);

    const RouterSideId source_uplink = source->add_side_packed_with_options("gw", push_to(src_to_gw), side_opts);
    const RelaySideId uplink = gateway.add_side_packed_with_options("uplink", push_to(gw_to_src), relay_side_opts);
    const RelaySideId gw_child = gateway.add_side_packed_with_options("gw_bus", gw_bus.tx_handler(0), relay_side_opts);
    const RouterSideId actuator_side = actuator->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(1), side_opts);
    const RouterSideId valve_side = valve->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(2), side_opts);
    const RouterSideId daq_side = daq->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(3), side_opts);

    unwrap(gateway.rx_from_side(gw_child, announce("AB", 0, {DataEndpoint::named("RADIO")})));
    unwrap(gateway.rx_from_side(gw_child, announce("VB", 0, {DataEndpoint::named("SD_CARD")})));
    unwrap(gateway.rx_from_side(gw_child, announce("DAQ", 0, {})));
    for (int i = 0; i < 6; ++i) {
        unwrap(gateway.process_all_queues());
        unwrap(gateway.announce_discovery());
        unwrap(gateway.process_all_queues());
        for (const auto& frame : drain_queue(gw_to_src)) unwrap(source->rx_packed_queue_from_side(frame, source_uplink));
        unwrap(source->process_all_queues_with_timeout(0));
        now->fetch_add(25, std::memory_order_seq_cst);
    }
    ASSERT_TRUE(topology_has(source->export_topology(), "AB"))
        << "source should learn that AB is reachable behind GW before the command is sent";

    unwrap(source->tx(gps_packet({11.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 11)));

    bool saw_reliable_source_frame = false;
    bool saw_shared_side_data_frame = false;
    std::optional<uint8_t> shared_side_frame_flags;
    bool saw_shared_side_control_frame = false;
    for (int i = 0; i < 24; ++i) {
        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(gateway.process_all_queues());
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(src_to_gw)) {
            const auto info = peek_info(frame);
            if (info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only()) {
                saw_reliable_source_frame = info.reliable.has_value();
            }
            unwrap(gateway.rx_packed_from_side(uplink, frame));
        }

        for (const auto& [src, frame] : gw_bus.drain()) {
            const auto info = peek_info(frame);
            if (src == 0 &&
                (info.envelope.ty == DataType::RELIABLE_ACK || info.envelope.ty == DataType::RELIABLE_PACKET_REQUEST)) {
                saw_shared_side_control_frame = true;
            }
            if (src == 0 && info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only()) {
                saw_shared_side_data_frame = true;
                shared_side_frame_flags =
                    info.reliable ? std::optional<uint8_t>(info.reliable->flags) : std::optional<uint8_t>();
            }
            if (src != 0) unwrap(gateway.rx_packed_from_side(gw_child, frame));
            if (src != 1) unwrap(actuator->rx_packed_queue_from_side(frame, actuator_side));
            if (src != 2) unwrap(valve->rx_packed_queue_from_side(frame, valve_side));
            if (src != 3) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
        }

        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));

        if (actuator_hits.snapshot() == std::vector<uint32_t>({11})) break;

        now->fetch_add(RELIABLE_RETRANSMIT_MS / 2, std::memory_order_seq_cst);
    }

    EXPECT_TRUE(saw_reliable_source_frame) << "source->gateway hop should still use reliable framing";
    EXPECT_TRUE(saw_shared_side_data_frame)
        << "gateway never forwarded the application packet onto the shared child side";
    EXPECT_FALSE(saw_shared_side_control_frame) << "gateway should not emit hop-level reliable control frames onto a "
                                                   "shared packed side with multiple announcers";
    EXPECT_EQ(shared_side_frame_flags, std::optional<uint8_t>(wire_format::RELIABLE_FLAG_UNSEQUENCED))
        << "gateway should rewrite the forwarded shared-side application frame as unsequenced instead of using "
           "hop-level ACK sequencing";
    EXPECT_EQ(actuator_hits.snapshot(), std::vector<uint32_t>({11}));
}

TEST(SystemReliableDropMultidropForwarding, MixedFirstHopReliableModesStillReachFinalNode) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const Hits delivered;

    auto source = Router::new_with_clock(RouterConfig().with_sender("GS"), shared_clock(now));
    Relay relay(shared_clock(now));
    auto dest = Router::new_with_clock(
        RouterConfig::make({delivered.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"), shared_clock(now));

    const FrameQueue s_to_r = new_queue();
    const FrameQueue r_to_s = new_queue();
    const FrameQueue r_to_d = new_queue();
    const FrameQueue d_to_r = new_queue();

    const RouterSideId source_side = source->add_side_packed_with_options("relay", push_to(s_to_r), side_options(true));
    const RelaySideId relay_source_side =
        relay.add_side_packed_with_options("source_old_fw", push_to(r_to_s), side_options(false));
    const RelaySideId relay_dest_side = relay.add_side_packed_with_options("dest", push_to(r_to_d), side_options(true));
    const RouterSideId dest_side = dest->add_side_packed_with_options("relay", push_to(d_to_r), side_options(true));

    unwrap(relay.rx_from_side(relay_dest_side, announce("AB", 0, {DataEndpoint::named("RADIO")})));
    // Process queued discovery before taking the relay's aggregate
    // snapshot. Far-side announcements are not direct-neighbor adverts.
    unwrap(relay.process_all_queues());
    unwrap(relay.announce_discovery());
    unwrap(relay.process_all_queues());
    for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));
    unwrap(source->process_all_queues_with_timeout(0));

    unwrap(source->tx(gps_packet({21.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 21)));

    for (int i = 0; i < 32; ++i) {
        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(relay.process_all_queues());
        unwrap(dest->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(s_to_r)) unwrap(relay.rx_packed_from_side(relay_source_side, frame));
        for (const auto& frame : drain_queue(r_to_d)) unwrap(dest->rx_packed_queue_from_side(frame, dest_side));
        for (const auto& frame : drain_queue(d_to_r)) unwrap(relay.rx_packed_from_side(relay_dest_side, frame));
        for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));

        if (delivered.snapshot() == std::vector<uint32_t>({21})) break;
        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    EXPECT_EQ(delivered.snapshot(), std::vector<uint32_t>({21}))
        << "mixed reliable/non-reliable first hop should still deliver the command";
}

TEST(SystemReliableDropMultidropForwarding, DelayedIntermediateRxProcessingOnlyDelaysReliableDelivery) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const Hits delivered;

    auto source = Router::new_with_clock(RouterConfig().with_sender("GS"), shared_clock(now));
    Relay relay(shared_clock(now));
    auto dest = Router::new_with_clock(
        RouterConfig::make({delivered.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"), shared_clock(now));

    const FrameQueue s_to_r = new_queue();
    const FrameQueue r_to_s = new_queue();
    const FrameQueue r_to_d = new_queue();
    const FrameQueue d_to_r = new_queue();

    const RouterSideId source_side = source->add_side_packed_with_options("relay", push_to(s_to_r), side_options(true));
    const RelaySideId relay_source_side =
        relay.add_side_packed_with_options("source", push_to(r_to_s), side_options(true));
    const RelaySideId relay_dest_side = relay.add_side_packed_with_options("dest", push_to(r_to_d), side_options(true));
    const RouterSideId dest_side = dest->add_side_packed_with_options("relay", push_to(d_to_r), side_options(true));

    unwrap(relay.rx_from_side(relay_dest_side, announce("AB", 0, {DataEndpoint::named("RADIO")})));
    unwrap(relay.process_all_queues());
    unwrap(relay.announce_discovery());
    unwrap(relay.process_all_queues());
    for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));
    unwrap(source->process_all_queues_with_timeout(0));

    unwrap(source->tx(gps_packet({33.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 33)));

    std::vector<std::vector<uint8_t>> delayed_first_hop_frames;
    for (int tick = 0; tick < 40; ++tick) {
        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(relay.process_all_queues());
        unwrap(dest->process_all_queues_with_timeout(0));

        for (auto& frame : drain_queue(s_to_r)) delayed_first_hop_frames.push_back(std::move(frame));

        if (tick >= 4) {
            std::vector<std::vector<uint8_t>> drained;
            drained.swap(delayed_first_hop_frames);
            for (const auto& frame : drained) unwrap(relay.rx_packed_from_side(relay_source_side, frame));
        }

        for (const auto& frame : drain_queue(r_to_d)) unwrap(dest->rx_packed_queue_from_side(frame, dest_side));
        for (const auto& frame : drain_queue(d_to_r)) unwrap(relay.rx_packed_from_side(relay_dest_side, frame));
        for (const auto& frame : drain_queue(r_to_s)) unwrap(source->rx_packed_queue_from_side(frame, source_side));

        if (delivered.snapshot() == std::vector<uint32_t>({33})) break;
        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    EXPECT_EQ(delivered.snapshot(), std::vector<uint32_t>({33}))
        << "slow intermediate RX processing should delay but not prevent delivery";
}

TEST(SystemReliableDropMultidropForwarding, ReflectedDuplicateOrderedFramesDoNotConfuseFinalReceiver) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const Hits received;

    auto receiver = Router::new_with_clock(
        RouterConfig::make({received.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"), shared_clock(now));
    const FrameQueue echoed_frames = new_queue();
    const RouterSideId side =
        receiver->add_side_packed_with_options("echoed_bus", push_to(echoed_frames), side_options(true));

    const Packet pkt1 = gps_packet({1.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 1);
    const Packet pkt2 = gps_packet({2.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 2);
    const auto seq1 = wire_format::pack_packet_with_reliable(pkt1, wire_format::ReliableHeader{0, 1, 0});
    const auto seq2 = wire_format::pack_packet_with_reliable(pkt2, wire_format::ReliableHeader{0, 2, 0});

    unwrap(receiver->rx_packed_queue_from_side(seq1.span(), side));
    unwrap(receiver->process_all_queues_with_timeout(0));
    unwrap(receiver->rx_packed_queue_from_side(seq1.span(), side));
    unwrap(receiver->process_all_queues_with_timeout(0));
    unwrap(receiver->rx_packed_queue_from_side(seq2.span(), side));
    unwrap(receiver->process_all_queues_with_timeout(0));
    unwrap(receiver->rx_packed_queue_from_side(seq1.span(), side));
    unwrap(receiver->process_all_queues_with_timeout(0));
    unwrap(receiver->rx_packed_queue_from_side(seq2.span(), side));
    unwrap(receiver->process_all_queues_with_timeout(0));

    EXPECT_EQ(received.snapshot(), std::vector<uint32_t>({1, 2}))
        << "reflected duplicates should not break ordered reliable delivery";
    EXPECT_FALSE(drain_queue(echoed_frames).empty())
        << "receiver should still emit ACK/control traffic for the ordered stream";
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
