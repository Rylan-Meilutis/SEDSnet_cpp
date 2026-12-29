// Port of upstream src/tests/router_tests/discovery_tests/queue_service.rs:
// re-entry, schema recovery, queue drains and slow-link clock allowances.
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "routing_discovery_fixtures.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::TopologyBoardNode;
using PacketSide = ArcFn<Result<void>(const Packet&)>;

// `AtomicUsize::try_update(.., |n| n.checked_sub(1)).is_err()`: whether the
// counter was already zero (otherwise it is decremented).
bool exhausted(std::atomic<size_t>& counter) {
    size_t n = counter.load(std::memory_order_seq_cst);
    while (true) {
        if (n == 0) return true;
        if (counter.compare_exchange_weak(n, n - 1, std::memory_order_seq_cst)) return false;
    }
}

PacketSide count_type_side(std::shared_ptr<std::atomic<size_t>> count, DataType ty) {
    return [count, ty](const Packet& p) -> Result<void> {
        if (p.data_type() == ty) count->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    };
}

discovery::LinkCapabilities canonical_caps() {
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = 0;
    caps.profile = discovery::LINK_PROFILE_CANONICAL;
    return caps;
}

TEST(RoutingDiscoveryQueueService, ImmediateCrossWiredRouterReentryFallsBackToQueue) {
    const auto ipc = datatype_by_name("IPC_MESSAGE");
    if (!ipc) return;
    const DataType ipc_message = *ipc;

    auto remaining = std::make_shared<std::atomic<size_t>>(6);
    auto sequence = std::make_shared<std::atomic<size_t>>(1);
    auto a_slot = std::make_shared<std::shared_ptr<Router>>();
    auto b_slot = std::make_shared<std::shared_ptr<Router>>();

    auto router_a = Router::new_with_clock(
        config_with({EndpointHandler::new_packet_handler(
                        DataEndpoint::named("RADIO"),
                        [remaining, sequence, a_slot, ipc_message](const Packet&) -> Result<void> {
                            if (exhausted(*remaining)) return Ok();
                            const uint64_t seq = sequence->fetch_add(1, std::memory_order_seq_cst);
                            const DataEndpoint ep = DataEndpoint::named("SD_CARD");
                            SEDS_TRY_ASSIGN(Packet pkt, Packet::make(ipc_message, std::span<const DataEndpoint>(&ep, 1),
                                                                     "A_NODE", seq, shared("bounce-a")));
                            // "router A initialized"
                            return (*a_slot)->tx(std::move(pkt));
                        })})
            .with_sender("A_NODE"),
        StepClock::new_default_box());

    auto router_b = Router::new_with_clock(
        config_with({EndpointHandler::new_packet_handler(
                        DataEndpoint::named("SD_CARD"),
                        [remaining, sequence, b_slot, ipc_message](const Packet&) -> Result<void> {
                            if (exhausted(*remaining)) return Ok();
                            const uint64_t seq = sequence->fetch_add(1, std::memory_order_seq_cst);
                            const DataEndpoint ep = DataEndpoint::named("RADIO");
                            SEDS_TRY_ASSIGN(Packet pkt, Packet::make(ipc_message, std::span<const DataEndpoint>(&ep, 1),
                                                                     "B_NODE", seq, shared("bounce-b")));
                            // "router B initialized"
                            return (*b_slot)->tx(std::move(pkt));
                        })})
            .with_sender("B_NODE"),
        StepClock::new_default_box());

    *a_slot = router_a;
    *b_slot = router_b;

    auto a_in_tx = std::make_shared<std::atomic<bool>>(false);
    auto a_reentered = std::make_shared<std::atomic<bool>>(false);
    auto b_in_tx = std::make_shared<std::atomic<bool>>(false);
    auto b_reentered = std::make_shared<std::atomic<bool>>(false);

    std::weak_ptr<Router> weak_b = router_b;
    const RouterSideId side_a =
        router_a->add_side_packet("A_TO_B", [weak_b, a_in_tx, a_reentered](const Packet& pkt) -> Result<void> {
            if (a_in_tx->exchange(true)) a_reentered->store(true);
            Result<void> result = weak_b.lock()->rx_from_side(pkt, 0);
            a_in_tx->store(false);
            return result;
        });
    std::weak_ptr<Router> weak_a = router_a;
    const RouterSideId side_b =
        router_b->add_side_packet("B_TO_A", [weak_a, b_in_tx, b_reentered](const Packet& pkt) -> Result<void> {
            if (b_in_tx->exchange(true)) b_reentered->store(true);
            Result<void> result = weak_a.lock()->rx_from_side(pkt, 0);
            b_in_tx->store(false);
            return result;
        });

    EXPECT_EQ(side_a, 0u);
    EXPECT_EQ(side_b, 0u);

    ASSERT_TRUE(router_a->tx(raw_packet(ipc_message, {DataEndpoint::named("SD_CARD")}, "START", 0, shared("start"))).is_ok());

    for (int i = 0; i < 8; ++i) {
        ASSERT_TRUE(router_a->process_all_queues().is_ok());
        ASSERT_TRUE(router_b->process_all_queues().is_ok());
    }

    EXPECT_FALSE(a_reentered->load());
    EXPECT_FALSE(b_reentered->load());
    EXPECT_LT(remaining->load(), 6u);

    // Break the router <-> handler cycles.
    a_slot->reset();
    b_slot->reset();
}

TEST(RoutingDiscoveryQueueService, MissingSchemaRecoveryRetriesUntilValidMergeWithoutFloodingOtherLinks) {
    ensure_topology_test_schema();
    ManualClock now;
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("SCHEMA_HOST"), now.boxed());
    auto relay = new_relay(now.boxed());
    auto router_requests = std::make_shared<std::atomic<size_t>>(0);
    auto relay_requests = std::make_shared<std::atomic<size_t>>(0);
    auto unrelated_requests = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId rs =
        router->add_side_packet("missing-schema", count_type_side(router_requests, DataType::DISCOVERY_SCHEMA_REQUEST));
    const RelaySideId ls =
        relay->add_side_packet("missing-schema", count_type_side(relay_requests, DataType::DISCOVERY_SCHEMA_REQUEST));
    router->add_side_packet("unrelated", count_type_side(unrelated_requests, DataType::DISCOVERY_SCHEMA_REQUEST));
    relay->add_side_packet("unrelated", count_type_side(unrelated_requests, DataType::DISCOVERY_SCHEMA_REQUEST));
    TopologyBoardNode peer;
    peer.sender_id = "SCHEMA_PEER";
    const Packet topology =
        discovery::build_discovery_topology("SCHEMA_PEER", 0, std::span<const TopologyBoardNode>(&peer, 1)).value();
    ASSERT_TRUE(router->rx_from_side(topology, rs).is_ok());
    ASSERT_TRUE(relay->rx_from_side(ls, topology).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(relay->poll_discovery().is_ok());
    // Lose both initial schema and the first repair reply. Frequent polls
    // must not duplicate requests, even though topology is already healthy.
    const std::array<std::pair<uint64_t, size_t>, 4> steps = {{{999, 0}, {1000, 1}, {5999, 1}, {6000, 2}}};
    for (const auto& [at, expected] : steps) {
        now.set(at);
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(router->poll_discovery().is_ok());
            ASSERT_TRUE(relay->poll_discovery().is_ok());
            ASSERT_TRUE(router->process_all_queues().is_ok());
            ASSERT_TRUE(relay->process_all_queues().is_ok());
        }
        EXPECT_EQ(router_requests->load(), expected) << "at " << at;
        EXPECT_EQ(relay_requests->load(), expected) << "at " << at;
        EXPECT_EQ(unrelated_requests->load(), 0u);
    }
    // An invalid snapshot must not mark synchronization complete.
    const Packet bad = raw_packet(DataType::DISCOVERY_SCHEMA, {DataEndpoint::DISCOVERY}, "SCHEMA_PEER", 6001,
                                  shared(std::vector<uint8_t>{255}));
    EXPECT_TRUE(router->rx_from_side(bad, rs).is_err());
    (void)relay->rx_from_side(ls, bad);
    (void)relay->process_all_queues();
    now.set(11000);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(relay->poll_discovery().is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(router_requests->load(), 3u);
    EXPECT_EQ(relay_requests->load(), 3u);
    const Packet schema = discovery::build_discovery_schema("SCHEMA_PEER", 11001).value();
    ASSERT_TRUE(router->rx_from_side(schema, rs).is_ok());
    ASSERT_TRUE(relay->rx_from_side(ls, schema).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    now.set(16000);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(relay->poll_discovery().is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    EXPECT_EQ(router_requests->load(), 3u);
    EXPECT_EQ(relay_requests->load(), 3u);
}

TEST(RoutingDiscoveryQueueService, IngressWithoutMatchingRouteDoesNotSpillToOnlyOtherLink) {
    ensure_topology_test_schema();
    PacketLog seen;
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId fill = router->add_side_packet("fill", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId radio = router->add_side_packet("radio", seen.handler());
    const DataEndpoint sd[] = {DataEndpoint::named("SD_CARD")};
    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_announce("AV_BAY", 0, sd).value(), radio).is_ok());
    seen.clear();
    const Packet packet = f32_packet(DataType::named("GPS_DATA"), {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 42);
    (void)router->rx_from_side(packet, fill);
    EXPECT_EQ(count_packets_of_type(seen.snapshot(), packet.data_type()), 0u)
        << "absence of a destination route is not permission to use the other link";
    // Learning the destination restores forwarding without a compiled route.
    const DataEndpoint radio_ep[] = {DataEndpoint::named("RADIO")};
    ASSERT_TRUE(router->rx_from_side(discovery::build_discovery_announce("AV_BAY", 1, radio_ep).value(), radio).is_ok());
    seen.clear();
    const Packet routed = f32_packet(DataType::named("GPS_DATA"), {4.0f, 5.0f, 6.0f}, {DataEndpoint::named("RADIO")}, 43);
    ASSERT_TRUE(router->rx_from_side(routed, fill).is_ok());
    EXPECT_GT(count_packets_of_type(seen.snapshot(), routed.data_type()), 0u);
}

TEST(RoutingDiscoveryQueueService, NonOwnerRelayTranslatesDownstreamAckToOriginalContract) {
    ensure_managed_variable_test_schema();
    const DataEndpoint ep = DataEndpoint::named("ACTUATOR_BOARD");
    auto registered = config::register_data_type_with_description(
        "RELAY_ONLY_ORDERED_VARIABLE", "owner behind a non-owning relay",
        MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
        ReliableMode::Ordered, 1);
    ASSERT_TRUE(registered.is_ok());
    const DataType ty = registered.value();
    ManualClock now;
    auto source = Router::new_with_clock(RouterConfig{}.with_sender("GS"), now.boxed());
    auto relay = Router::new_with_clock(RouterConfig{}.with_sender("RF"), now.boxed());
    auto child = Router::new_with_clock(RouterConfig{}.with_sender("FC"), now.boxed());
    ASSERT_TRUE(source->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    ASSERT_TRUE(child->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    FrameLog forward;
    FrameLog downstream;
    FrameLog child_acks;
    FrameLog upstream;
    const RouterSideId source_side = source->add_side_packed("radio", forward.handler());
    const RouterSideId relay_up = relay->add_side_packed("radio", upstream.handler());
    const RouterSideId relay_down = relay->add_side_packed("can", downstream.handler());
    const RouterSideId child_side = child->add_side_packed("can", child_acks.handler());
    auto advertisement = [&](std::string_view name, uint32_t address) {
        discovery::AddressAdvertisement ad;
        ad.hostname = std::string(name);
        ad.address = address;
        ad.requested_address = address;
        ad.mode = discovery::ADDRESS_MODE_STATIC;
        ad.state = discovery::ADDRESS_STATE_APPROVED;
        ad.birth_ms = 0;
        ad.owner_hash = address;
        ad.reachable_network_variables = {ty};
        ad.link_capabilities = canonical_caps();
        return discovery::build_discovery_address(name, 0, ad).value();
    };
    ASSERT_TRUE(source->rx_from_side(advertisement("RF", 1), source_side).is_ok());
    ASSERT_TRUE(relay->rx_from_side(advertisement("FC", 2), relay_down).is_ok());
    forward.clear();
    downstream.clear();
    child_acks.clear();
    upstream.clear();
    ASSERT_TRUE(source->set_network_variable(raw_packet(ty, {ep}, "GS", 100, f32_le({1.0f}))).is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_destination_count, 1u);
    const auto originals = forward.take();
    for (const auto& frame : originals) ASSERT_TRUE(relay->rx_packed_from_side(frame, relay_up).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    // Merely queuing a forwarded value must not acknowledge its delivery.
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_destination_count, 1u);
    for (const auto& frame : downstream.take()) ASSERT_TRUE(child->rx_packed_from_side(frame, child_side).is_ok());
    ASSERT_TRUE(child->process_all_queues().is_ok());
    {
        auto cached = child->cached_managed_variable(ty);
        ASSERT_TRUE(cached.has_value());
        EXPECT_EQ(f32s(*cached), std::vector<float>{1.0f});
    }
    for (const auto& frame : child_acks.take()) ASSERT_TRUE(relay->rx_packed_from_side(frame, relay_down).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    // Lose the first upstream receipt, then replay the publisher's packet.
    upstream.clear();
    now.set(1500);
    for (const auto& frame : originals) ASSERT_TRUE(relay->rx_packed_from_side(frame, relay_up).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    {
        const auto frames = downstream.snapshot();
        EXPECT_FALSE(std::any_of(frames.begin(), frames.end(), [&](const auto& wire) {
            auto packet = wire_format::unpack_packet(wire);
            return packet.is_ok() && packet->data_type() == ty;
        })) << "a completed proxy must replay its own receipt without retransmitting to children";
    }
    for (const auto& frame : downstream.take()) ASSERT_TRUE(child->rx_packed_from_side(frame, child_side).is_ok());
    ASSERT_TRUE(child->process_all_queues().is_ok());
    for (const auto& frame : child_acks.take()) ASSERT_TRUE(relay->rx_packed_from_side(frame, relay_down).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    for (const auto& frame : upstream.take()) ASSERT_TRUE(source->rx_packed_from_side(frame, source_side).is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_destination_count, 0u);
    // `debug_reliable_return_route_count`.
    EXPECT_LE(relay->state.lock()->reliable_return_routes.size(), config::runtime_reliable_max_return_routes());
    // A newer ordered value must proceed without waiting for another receipt
    // for the already completed value. No child is pumped during this check.
    downstream.clear();
    ASSERT_TRUE(source->set_network_variable(raw_packet(ty, {ep}, "GS", 1600, f32_le({2.0f}))).is_ok());
    ASSERT_TRUE(source->process_all_queues().is_ok());
    for (const auto& frame : forward.take()) ASSERT_TRUE(relay->rx_packed_from_side(frame, relay_up).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    {
        const auto frames = downstream.snapshot();
        EXPECT_TRUE(std::any_of(frames.begin(), frames.end(), [&](const auto& wire) {
            auto packet = wire_format::unpack_packet(wire);
            return packet.is_ok() && packet->data_type() == ty && packet->data_as_f32().value() == std::vector<float>{2.0f};
        })) << "the next ordered value must not wait on a resurrected child cohort";
    }
}

TEST(RoutingDiscoveryQueueService, ExplicitQueueDrainsDoNotGeneratePeriodicDiscovery) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    auto router_sent = std::make_shared<std::atomic<size_t>>(0);
    router->add_side_packet("wire", [router_sent](const Packet&) -> Result<void> {
        router_sent->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(router->drain_queues_with_timeout(1).is_ok());
    EXPECT_EQ(router_sent->load(), 0u);
    ASSERT_TRUE(router->periodic(1).is_ok());
    EXPECT_GT(router_sent->load(), 0u);

    auto relay = new_relay(zero_clock());
    auto relay_sent = std::make_shared<std::atomic<size_t>>(0);
    relay->add_side_packet("wire", [relay_sent](const Packet&) -> Result<void> {
        relay_sent->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(relay->drain_queues_with_timeout(1).is_ok());
    EXPECT_EQ(relay_sent->load(), 0u);
    ASSERT_TRUE(relay->periodic(1).is_ok());
    EXPECT_GT(relay_sent->load(), 0u);
}

TEST(RoutingDiscoveryQueueService, BoundedDiscoveryDrainYieldsBeforeRoutingRemainingAnnouncements) {
    ensure_topology_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, StepClock::new_box(0, 1));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = router->add_side_packet("wire", count_type_side(sent, DataType::named("GPS_DATA")));
    const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
    for (const char* sender : {"FIRST", "SECOND", "THIRD"}) {
        ASSERT_TRUE(router->rx_queue_from_side(discovery::build_discovery_announce(sender, 0, radio).value(), side).is_ok());
    }
    ASSERT_TRUE(router->tx_queue(f32_packet(DataType::named("GPS_DATA"), {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 1))
                    .is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(1).is_ok());
    EXPECT_EQ(router->export_topology().routes.at(0).announcers.size(), 1u);
    // One fair RX/TX pair is atomic: exhausting RX's budget must yield the
    // remaining discovery work, while still draining a ready telemetry item.
    EXPECT_EQ(sent->load(), 1u);
    // The remaining announcements finish without duplicating the data.
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(router->export_topology().routes.at(0).announcers.size(), 3u);
    EXPECT_EQ(sent->load(), 1u);
}

TEST(RoutingDiscoveryQueueService, QueuedSchemaRequestDefersResponseTransmissionToTxService) {
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    auto router = Router::new_with_clock(config_with({}).with_hostname("BRIDGE"), zero_clock());
    const RouterSideId side = router->add_side_packet("requester", [sent](const Packet&) -> Result<void> {
        sent->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    const Packet request = raw_packet(DataType::DISCOVERY_SCHEMA_REQUEST, {DataEndpoint::DISCOVERY}, "RECOVERING", 1,
                                      shared(std::vector<uint8_t>{}));
    const auto wire = wire_format::pack_packet(request);
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side).is_ok());
    ASSERT_TRUE(router->process_rx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(sent->load(), 0u) << "schema RX recursively sent a full response burst";
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_GT(sent->load(), 0u) << "deferring schema TX must not discard the recovery response";
}

TEST(RoutingDiscoveryQueueService, BusyTransportYieldsWithoutSpinningOrBlockingHealthySide) {
    ensure_topology_test_schema();
    ManualClock now;
    auto router = Router::new_with_clock(RouterConfig{}, now.boxed());
    auto blocked = std::make_shared<std::atomic<bool>>(true);
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    router->add_side_packet("busy", [blocked, attempts](const Packet& packet) -> Result<void> {
        if (packet.data_type() != DataType::DISCOVERY_SCHEMA_REQUEST) return Ok();
        const size_t count = attempts->fetch_add(1, std::memory_order_relaxed);
        // Fail the old spin deterministically, even when its clock is frozen.
        if (count > 32) return Err(TelemetryError::BadArg());
        if (blocked->load(std::memory_order_relaxed)) return Err(TelemetryError::Io("side tx busy"));
        return Ok();
    });
    auto healthy = std::make_shared<std::atomic<size_t>>(0);
    router->add_side_packet("healthy", count_type_side(healthy, DataType::DISCOVERY_SCHEMA_REQUEST));
    ASSERT_TRUE(router->tx_queue(discovery::build_discovery_schema_request("GS", 0).value()).is_ok());
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(healthy->load(), 1u);
    const size_t first_attempts = attempts->load();
    EXPECT_TRUE(first_attempts > 0 && first_attempts <= config::MAX_HANDLER_RETRIES + 1);
    // More drain calls in the same millisecond must not busy-spin either.
    for (int i = 0; i < 100; ++i) ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(attempts->load(), first_attempts);
    blocked->store(false, std::memory_order_relaxed);
    now.set(1);
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(attempts->load(), first_attempts + 1);
    EXPECT_EQ(healthy->load(), 1u) << "successful sides must not be replayed";
}

TEST(RoutingDiscoveryQueueService, OneBestEffortPublicationAdvancesWeightedRouteCursorOnce) {
    ensure_topology_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto registered = config::register_data_type_with_description(
        "SINGLE_TX_ROUTE_PLAN", "", MessageElement::Static(4, MessageDataType::Float32, MessageClass::Data),
        std::span<const DataEndpoint>(&radio, 1), ReliableMode::None, 16);
    ASSERT_TRUE(registered.is_ok());
    const DataType ty = registered.value();
    for (bool queued : {false, true}) {
        auto counts = std::make_shared<std::array<size_t, 4>>();
        auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
        const DataEndpoint ep = DataEndpoint::named("RADIO");
        for (size_t index = 0; index < 4; ++index) {
            const RouterSideId side =
                router->add_side_packet("PATH" + std::to_string(index), [counts, index, ty](const Packet& packet) -> Result<void> {
                    if (packet.data_type() == ty) (*counts)[index] += 1;
                    return Ok();
                });
            const Packet announce =
                discovery::build_discovery_announce("SINK" + std::to_string(index), 0, std::span<const DataEndpoint>(&ep, 1))
                    .value();
            ASSERT_TRUE(router->rx_from_side(announce, side).is_ok());
            ASSERT_TRUE(router->set_route_weight(std::nullopt, side, 1).is_ok());
        }
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(router->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted).is_ok());
        for (uint64_t seq = 0; seq < 4; ++seq) {
            Packet packet = f32_packet(ty, {0.0f, 0.0f, 0.0f, 0.0f}, {ep}, seq);
            if (queued) {
                ASSERT_TRUE(router->tx_queue(std::move(packet)).is_ok());
            } else {
                ASSERT_TRUE(router->tx(std::move(packet)).is_ok());
            }
        }
        ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(*counts, (std::array<size_t, 4>{1, 1, 1, 1}))
            << "one publication must not select and advance twice (queued=" << queued << ")";
    }
}

#if SEDSNET_FEATURE_TIMESYNC
// `crate::router::encode_slice_le(&[1u64, network_ms])` as the payload.
sedsnet::SharedSlice<uint8_t> announce_words(uint64_t network_ms) {
    const uint64_t words[] = {1, network_ms};
    return router::encode_slice_le<uint64_t>(std::span<const uint64_t>(words));
}

TEST(RoutingDiscoveryQueueService, ForwardingOneClockAnnouncementConsumesOneSlowLinkAllowance) {
    ensure_topology_test_schema();
    const std::array<std::pair<bool, bool>, 4> modes = {{{false, false}, {true, false}, {false, true}, {true, true}}};
    for (const auto& [packed, queued] : modes) {
        ManualClock now;
        now.set(5000);
        auto received = std::make_shared<std::atomic<size_t>>(0);
        auto bridge = Router::new_with_clock(RouterConfig{}, now.boxed());
        const RouterSideId incoming = bridge->add_side_packet("ETHERNET", [](const Packet&) -> Result<void> { return Ok(); });
        const RouterSideId outgoing =
            bridge->add_side_packet("RADIO", count_type_side(received, DataType::TIME_SYNC_ANNOUNCE));
        ASSERT_TRUE(bridge->note_side_link_probe_sample(outgoing, 250, 5000).is_ok());
        const std::array<std::pair<uint64_t, size_t>, 3> steps = {{{5000, 1}, {6000, 1}, {35000, 2}}};
        for (const auto& [stamp, expected] : steps) {
            now.set(stamp);
            ASSERT_TRUE(bridge->note_side_link_probe_sample(outgoing, 250, 5000).is_ok());
            Packet packet = raw_packet(DataType::TIME_SYNC_ANNOUNCE, {DataEndpoint::TIME_SYNC}, "GS", stamp,
                                       announce_words(1792640000000ull + stamp));
            Result<void> result = Ok();
            if (!packed && !queued) {
                result = bridge->rx_from_side(packet, incoming);
            } else if (packed && !queued) {
                result = bridge->rx_packed_from_side(wire_format::pack_packet(packet), incoming);
            } else if (!packed && queued) {
                result = bridge->rx_queue_from_side(std::move(packet), incoming);
            } else {
                result = bridge->rx_packed_queue_from_side(wire_format::pack_packet(packet), incoming);
            }
            ASSERT_TRUE(result.is_ok());
            ASSERT_TRUE(bridge->drain_queues_with_timeout(0).is_ok());
            EXPECT_EQ(received->load(), expected)
                << "the reachability check must not consume a transmission allowance (packed=" << packed
                << ", queued=" << queued << ", stamp=" << stamp << ")";
        }
    }
}

TEST(RoutingDiscoveryQueueService, FailedClockHandoffDoesNotSpendItsSlowLinkAllowance) {
    ensure_topology_test_schema();
    ManualClock now;
    now.set(5000);
    auto busy = std::make_shared<std::atomic<bool>>(true);
    auto received = std::make_shared<std::atomic<size_t>>(0);
    auto bridge = Router::new_with_clock(RouterConfig{}, now.boxed());
    const RouterSideId incoming = bridge->add_side_packet("ETHERNET", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId outgoing = bridge->add_side_packet("RADIO", [busy, received](const Packet& packet) -> Result<void> {
        if (packet.data_type() == DataType::TIME_SYNC_ANNOUNCE) {
            if (busy->load()) return Err(TelemetryError::Io("side tx busy"));
            received->fetch_add(1);
        }
        return Ok();
    });
    ASSERT_TRUE(bridge->note_side_link_probe_sample(outgoing, 250, 5000).is_ok());
    const Packet packet =
        raw_packet(DataType::TIME_SYNC_ANNOUNCE, {DataEndpoint::TIME_SYNC}, "GS", 5000, announce_words(1792640005000ull));
    ASSERT_TRUE(bridge->rx_from_side(packet, incoming).is_ok());
    EXPECT_EQ(received->load(), 0u);
    busy->store(false);
    now.set(5010);
    ASSERT_TRUE(bridge->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(received->load(), 1u) << "failed handoff must not block its retry for 30 seconds";
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test
