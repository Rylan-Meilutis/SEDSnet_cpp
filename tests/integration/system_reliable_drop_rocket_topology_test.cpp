// Port of upstream tests/rust-system-test/reliable_drop_tests/rocket_topology.rs:
// reliable delivery across the rocket topology and multidrop buses.
#include "system_reliable_drop_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <set>
#include <sstream>

namespace sedsnet::system_reliable_drop {
namespace {

TEST(SystemReliableDropRocketTopology, ReliableRocketTopologyExportsMissingBoardsAndReachesActuator) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    auto gs = Router::new_with_clock(RouterConfig().with_sender("GS"), shared_clock(now));
    Relay gw(shared_clock(now));

    const Hits actuator_hits;
    auto actuator = Router::new_with_clock(
        RouterConfig::make({actuator_hits.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"),
        shared_clock(now));
    auto daq = Router::new_with_clock(RouterConfig().with_sender("DAQ"), shared_clock(now));
    auto flight = Router::new_with_clock(RouterConfig().with_sender("FC"), shared_clock(now));

    const FrameQueue gs_to_gw = new_queue();
    const FrameQueue gw_to_gs = new_queue();
    const FrameQueue gw_to_ab = new_queue();
    const FrameQueue ab_to_gw = new_queue();
    const FrameQueue gw_to_daq = new_queue();
    const FrameQueue daq_to_gw = new_queue();
    const FrameQueue gw_to_fc = new_queue();
    const FrameQueue fc_to_gw = new_queue();

    const RouterSideOptions reliable_side_opts = side_options(false);
    const RelaySideOptions reliable_relay_opts = side_options(false);
    const RouterSideOptions topo_side_opts = side_options(false);
    const RelaySideOptions topo_relay_opts = side_options(false);

    const RouterSideId gs_side = gs->add_side_packed_with_options("gw", push_to(gs_to_gw), reliable_side_opts);
    const RelaySideId gw_gs_side = gw.add_side_packed_with_options("gs", push_to(gw_to_gs), reliable_relay_opts);
    const RelaySideId gw_ab_side = gw.add_side_packed_with_options("ab", push_to(gw_to_ab), reliable_relay_opts);
    const RouterSideId ab_side = actuator->add_side_packed_with_options("gw", push_to(ab_to_gw), reliable_side_opts);
    const RelaySideId gw_daq_side = gw.add_side_packed_with_options("daq", push_to(gw_to_daq), topo_relay_opts);
    const RouterSideId daq_side = daq->add_side_packed_with_options("gw", push_to(daq_to_gw), topo_side_opts);
    const RelaySideId gw_fc_side = gw.add_side_packed_with_options("fc", push_to(gw_to_fc), topo_relay_opts);
    const RouterSideId fc_side = flight->add_side_packed_with_options("gw", push_to(fc_to_gw), topo_side_opts);

    auto pump_once = [&] {
        unwrap(gs->process_all_queues_with_timeout(0));
        unwrap(gw.process_all_queues_with_timeout(0));
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));
        unwrap(flight->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(gs_to_gw)) unwrap(gw.rx_packed_from_side(gw_gs_side, frame));
        for (const auto& frame : drain_queue(gw_to_gs)) unwrap(gs->rx_packed_queue_from_side(frame, gs_side));
        for (const auto& frame : drain_queue(gw_to_ab)) unwrap(actuator->rx_packed_queue_from_side(frame, ab_side));
        for (const auto& frame : drain_queue(ab_to_gw)) unwrap(gw.rx_packed_from_side(gw_ab_side, frame));
        for (const auto& frame : drain_queue(gw_to_daq)) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
        for (const auto& frame : drain_queue(daq_to_gw)) unwrap(gw.rx_packed_from_side(gw_daq_side, frame));
        for (const auto& frame : drain_queue(gw_to_fc)) unwrap(flight->rx_packed_queue_from_side(frame, fc_side));
        for (const auto& frame : drain_queue(fc_to_gw)) unwrap(gw.rx_packed_from_side(gw_fc_side, frame));

        unwrap(gs->process_all_queues_with_timeout(0));
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));
        unwrap(flight->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(gs_to_gw)) unwrap(gw.rx_packed_from_side(gw_gs_side, frame));
        for (const auto& frame : drain_queue(ab_to_gw)) unwrap(gw.rx_packed_from_side(gw_ab_side, frame));
        for (const auto& frame : drain_queue(daq_to_gw)) unwrap(gw.rx_packed_from_side(gw_daq_side, frame));
        for (const auto& frame : drain_queue(fc_to_gw)) unwrap(gw.rx_packed_from_side(gw_fc_side, frame));
        for (const auto& frame : drain_queue(gw_to_gs)) unwrap(gs->rx_packed_queue_from_side(frame, gs_side));
    };

    unwrap(gs->rx_from_side(announce("AB", 0, {DataEndpoint::named("RADIO")}), gs_side));
    unwrap(gs->rx_from_side(announce("DAQ", 0, {}), gs_side));
    unwrap(gs->rx_from_side(announce("FC", 0, {}), gs_side));

    unwrap(gw.rx_from_side(gw_ab_side, announce("AB", 0, {DataEndpoint::named("RADIO")})));
    unwrap(gw.rx_from_side(gw_daq_side, announce("DAQ", 0, {})));
    unwrap(gw.rx_from_side(gw_fc_side, announce("FC", 0, {})));

    for (int i = 0; i < 4; ++i) pump_once();

    const auto gs_topology = gs->export_topology();
    EXPECT_TRUE(topology_has(gs_topology, "DAQ")) << "DAQ should appear in GS topology export";
    EXPECT_TRUE(topology_has(gs_topology, "FC")) << "FC should appear in GS topology export";
    EXPECT_TRUE(topology_has(gs_topology, "AB")) << "AB should appear in GS topology export";

    unwrap(gs->tx(gps_packet({42.0f, 1.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 42)));

    for (int i = 0; i < 8; ++i) {
        pump_once();
        if (actuator_hits.snapshot() == std::vector<uint32_t>({42})) break;
        now->fetch_add(10, std::memory_order_seq_cst);
    }

    EXPECT_EQ(actuator_hits.snapshot(), std::vector<uint32_t>({42}));
}

TEST(SystemReliableDropRocketTopology, ReliableMultidropRocketBusReachesActuatorAndExportsFullTopology) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const SharedBus trunk_bus;
    const SharedBus gw_bus;
    const SharedBus rf_bus;

    const Hits actuator_hits;

    auto gs = Router::new_with_clock(RouterConfig().with_sender("GS"), shared_clock(now));
    Relay gw(shared_clock(now));
    Relay rf(shared_clock(now));
    gw.set_sender("GB");
    rf.set_sender("RF");
    auto actuator = Router::new_with_clock(
        RouterConfig::make({actuator_hits.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"),
        shared_clock(now));
    auto valve = Router::new_with_clock(
        RouterConfig::make({accept_all(DataEndpoint::named("SD_CARD"))}).with_sender("VB"), shared_clock(now));
    auto daq = Router::new_with_clock(RouterConfig().with_sender("DAQ"), shared_clock(now));
    auto power = Router::new_with_clock(RouterConfig().with_sender("PB"), shared_clock(now));
    auto flight = Router::new_with_clock(RouterConfig().with_sender("FC"), shared_clock(now));

    const RouterSideOptions side_opts = side_options(true);
    const RelaySideOptions relay_side_opts = side_options(true);

    const RouterSideId gs_trunk = gs->add_side_packed_with_options("trunk", trunk_bus.tx_handler(0), side_opts);
    const RelaySideId gw_trunk = gw.add_side_packed_with_options("trunk", trunk_bus.tx_handler(1), relay_side_opts);
    const RelaySideId rf_trunk = rf.add_side_packed_with_options("trunk", trunk_bus.tx_handler(2), relay_side_opts);

    const RelaySideId gw_child = gw.add_side_packed_with_options("gw_bus", gw_bus.tx_handler(0), relay_side_opts);
    const RouterSideId actuator_side = actuator->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(1), side_opts);
    const RouterSideId valve_side = valve->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(2), side_opts);
    const RouterSideId daq_side = daq->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(3), side_opts);

    const RelaySideId rf_child = rf.add_side_packed_with_options("rf_bus", rf_bus.tx_handler(0), relay_side_opts);
    const RouterSideId power_side = power->add_side_packed_with_options("rf_bus", rf_bus.tx_handler(1), side_opts);
    const RouterSideId flight_side = flight->add_side_packed_with_options("rf_bus", rf_bus.tx_handler(2), side_opts);

    unwrap(gs->announce_discovery());
    unwrap(gw.announce_discovery());
    unwrap(rf.announce_discovery());
    unwrap(actuator->announce_discovery());
    unwrap(valve->announce_discovery());
    unwrap(daq->announce_discovery());
    unwrap(power->announce_discovery());
    unwrap(flight->announce_discovery());

    auto process_all = [&] {
        unwrap(gs->process_all_queues_with_timeout(0));
        unwrap(gw.process_all_queues_with_timeout(0));
        unwrap(rf.process_all_queues_with_timeout(0));
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));
        unwrap(power->process_all_queues_with_timeout(0));
        unwrap(flight->process_all_queues_with_timeout(0));
    };
    auto deliver_buses = [&] {
        for (const auto& [src, frame] : trunk_bus.drain()) {
            if (src != 0) unwrap(gs->rx_packed_queue_from_side(frame, gs_trunk));
            if (src != 1) unwrap(gw.rx_packed_from_side(gw_trunk, frame));
            if (src != 2) unwrap(rf.rx_packed_from_side(rf_trunk, frame));
        }
        for (const auto& [src, frame] : gw_bus.drain()) {
            if (src != 0) unwrap(gw.rx_packed_from_side(gw_child, frame));
            if (src != 1) unwrap(actuator->rx_packed_queue_from_side(frame, actuator_side));
            if (src != 2) unwrap(valve->rx_packed_queue_from_side(frame, valve_side));
            if (src != 3) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
        }
        for (const auto& [src, frame] : rf_bus.drain()) {
            if (src != 0) unwrap(rf.rx_packed_from_side(rf_child, frame));
            if (src != 1) unwrap(power->rx_packed_queue_from_side(frame, power_side));
            if (src != 2) unwrap(flight->rx_packed_queue_from_side(frame, flight_side));
        }
    };

    for (int i = 0; i < 32; ++i) {
        process_all();
        deliver_buses();

        now->fetch_add(25, std::memory_order_seq_cst);
        unwrap(gs->poll_discovery());
        unwrap(gw.poll_discovery());
        unwrap(rf.poll_discovery());
        unwrap(actuator->poll_discovery());
        unwrap(valve->poll_discovery());
        unwrap(daq->poll_discovery());
        unwrap(power->poll_discovery());
        unwrap(flight->poll_discovery());
    }

    const auto gs_topology = gs->export_topology();
    EXPECT_TRUE(topology_has(gs_topology, "DAQ")) << "DAQ should appear in GS topology export";
    EXPECT_TRUE(topology_has(gs_topology, "FC")) << "FC should appear in GS topology export";

    unwrap(gs->tx(gps_packet({99.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 99)));

    for (int i = 0; i < 96; ++i) {
        process_all();
        deliver_buses();

        if (actuator_hits.snapshot() == std::vector<uint32_t>({99})) break;

        now->fetch_add(RELIABLE_RETRANSMIT_MS / 2, std::memory_order_seq_cst);
    }

    EXPECT_EQ(actuator_hits.snapshot(), std::vector<uint32_t>({99}));
}

TEST(SystemReliableDropRocketTopology, ReliableMultidropBusRetriesUntilMissedListenerReceivesFrame) {
    ensure_common_test_schema();
    const SharedNow now = new_now();
    const SharedBus gw_bus;
    const FrameQueue src_to_gw = new_queue();
    const FrameQueue gw_to_src = new_queue();

    const Hits actuator_hits;

    auto source = Router::new_with_clock(
        RouterConfig::make({accept_all(DataEndpoint::named("GROUND_STATION"))}).with_sender("GS"), shared_clock(now));
    Relay gateway(shared_clock(now));
    auto actuator = Router::new_with_clock(
        RouterConfig::make({actuator_hits.handler(DataEndpoint::named("RADIO"))}).with_sender("AB"),
        shared_clock(now));
    auto valve = Router::new_with_clock(
        RouterConfig::make({accept_all(DataEndpoint::named("SD_CARD"))}).with_sender("VB"), shared_clock(now));
    auto daq = Router::new_with_clock(RouterConfig().with_sender("DAQ"), shared_clock(now));

    const RelaySideOptions relay_side_opts = side_options(true);
    const RouterSideOptions side_opts = side_options(true);

    RouterSideOptions uplink_opts = RouterSideOptions().with_ipv6_like_compact_header_target();
    uplink_opts.reliable_enabled = true;
    uplink_opts.link_local_enabled = false;
    uplink_opts.max_frame_bytes = 96;
    const RouterSideId source_uplink = source->add_side_packed_with_options("gw", push_to(src_to_gw), uplink_opts);
    RelaySideOptions relay_uplink_opts = RelaySideOptions().with_ipv6_like_compact_header_target();
    relay_uplink_opts.reliable_enabled = true;
    relay_uplink_opts.link_local_enabled = false;
    relay_uplink_opts.max_frame_bytes = 96;
    const RelaySideId uplink = gateway.add_side_packed_with_options("uplink", push_to(gw_to_src), relay_uplink_opts);
    const RelaySideId gw_child = gateway.add_side_packed_with_options("gw_bus", gw_bus.tx_handler(0), relay_side_opts);
    const RouterSideId actuator_side = actuator->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(1), side_opts);
    const RouterSideId valve_side = valve->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(2), side_opts);
    const RouterSideId daq_side = daq->add_side_packed_with_options("gw_bus", gw_bus.tx_handler(3), side_opts);

    unwrap(gateway.rx_from_side(gw_child, announce("AB", 0, {DataEndpoint::named("RADIO")})));
    unwrap(gateway.rx_from_side(gw_child, announce("VB", 0, {DataEndpoint::named("SD_CARD")})));
    unwrap(gateway.rx_from_side(gw_child, announce("DAQ", 0, {})));
    unwrap(gateway.process_all_queues());
    unwrap(gateway.announce_discovery());
    for (int i = 0; i < 4; ++i) {
        unwrap(gateway.process_all_queues());
        for (const auto& frame : drain_queue(gw_to_src)) unwrap(source->rx_packed_queue_from_side(frame, source_uplink));
        unwrap(source->process_all_queues_with_timeout(0));
        if (topology_has(source->export_topology(), "AB")) break;
        now->fetch_add(25, std::memory_order_seq_cst);
    }
    ASSERT_TRUE(topology_has(source->export_topology(), "AB"))
        << "source should learn that AB is reachable behind GW before the command is sent";

    unwrap(source->tx(gps_packet({7.0f, 0.0f, 0.0f},
                                 {DataEndpoint::named("GROUND_STATION"), DataEndpoint::named("RADIO")}, 7)));

    bool dropped_actuator_first_delivery = false;
    size_t source_to_gateway_data_frames = 0;
    size_t gateway_to_bus_data_frames = 0;
    std::set<uint32_t> source_to_gateway_seqs;
    for (int i = 0; i < 12; ++i) {
        unwrap(source->process_all_queues_with_timeout(0));
        unwrap(gateway.process_all_queues());
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(src_to_gw)) {
            const auto info = wire_format::peek_frame_info(frame);
            if (info.is_ok() && info.value().envelope.ty == DataType::named("GPS_DATA") && !info.value().ack_only()) {
                source_to_gateway_data_frames += 1;
                if (info.value().reliable) source_to_gateway_seqs.insert(info.value().reliable->seq);
            }
            unwrap(gateway.rx_packed_from_side(uplink, frame));
        }
        for (const auto& frame : drain_queue(gw_to_src)) unwrap(source->rx_packed_queue_from_side(frame, source_uplink));

        for (const auto& [src, frame] : gw_bus.drain()) {
            const auto info = peek_info(frame);
            if (src == 0 && info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only()) {
                gateway_to_bus_data_frames += 1;
            }
            if (src != 0) unwrap(gateway.rx_packed_from_side(gw_child, frame));

            const bool drop_for_actuator = src == 0 && info.envelope.ty == DataType::named("GPS_DATA") &&
                                           !info.ack_only() && !dropped_actuator_first_delivery;

            if (src != 1 && !drop_for_actuator) unwrap(actuator->rx_packed_queue_from_side(frame, actuator_side));
            if (src != 2) unwrap(valve->rx_packed_queue_from_side(frame, valve_side));
            if (src != 3) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
            if (drop_for_actuator) dropped_actuator_first_delivery = true;
        }

        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));

        for (const auto& [src, frame] : gw_bus.drain()) {
            if (src != 0) unwrap(gateway.rx_packed_from_side(gw_child, frame));
            if (src != 1) unwrap(actuator->rx_packed_queue_from_side(frame, actuator_side));
            if (src != 2) unwrap(valve->rx_packed_queue_from_side(frame, valve_side));
            if (src != 3) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
        }

        unwrap(gateway.process_all_queues());
        unwrap(source->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(gw_to_src)) unwrap(source->rx_packed_queue_from_side(frame, source_uplink));
        unwrap(source->process_all_queues_with_timeout(0));

        if (actuator_hits.snapshot() == std::vector<uint32_t>({7})) break;

        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    EXPECT_TRUE(dropped_actuator_first_delivery) << "test never dropped the first actuator-bound frame";
    std::ostringstream seqs;
    seqs << "{";
    bool first = true;
    for (uint32_t s : source_to_gateway_seqs) {
        seqs << (first ? "" : ", ") << s;
        first = false;
    }
    seqs << "}";
    EXPECT_EQ(actuator_hits.snapshot(), std::vector<uint32_t>({7}))
        << "shared-bus reliable forwarding should retry until the missed listener receives the frame; src->gw data "
           "frames="
        << source_to_gateway_data_frames << ", src->gw seqs=" << seqs.str()
        << ", gw->bus data frames=" << gateway_to_bus_data_frames;
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
