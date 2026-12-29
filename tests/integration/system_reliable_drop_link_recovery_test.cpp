// Port of upstream tests/rust-system-test/reliable_drop_tests/link_recovery.rs:
// hop-reliable recovery, ordered delivery and receipt handoff under pressure.
#include "system_reliable_drop_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>

namespace sedsnet::system_reliable_drop {
namespace {

Packet bytes_packet(DataType ty, DataEndpoint ep, uint64_t timestamp, std::vector<uint8_t> payload) {
    const DataEndpoint eps[] = {ep};
    return unwrap(Packet::make(ty, eps, "SOURCE", timestamp, SharedSlice<uint8_t>::from_vector(std::move(payload))));
}

/// The SOURCE -> GATEWAY -> DEST chain over unsequenced packed links that
/// the last three tests of the file build identically.
struct GatewayChain {
    std::shared_ptr<Router> dest;
    std::shared_ptr<Router> source;
    std::shared_ptr<Router> gateway;
    FrameQueue up = new_queue();
    FrameQueue down = new_queue();
    FrameQueue back = new_queue();
    FrameQueue ack = new_queue();
    RouterSideId ss = 0;
    RouterSideId gs = 0;
    RouterSideId gd = 0;
    RouterSideId ds = 0;

    GatewayChain(const SharedNow& now, EndpointHandler handler, DataEndpoint ep) {
        dest = Router::new_with_clock(RouterConfig::make({std::move(handler)}).with_sender("DEST"), shared_clock(now));
        source = Router::new_with_clock(RouterConfig::make({}).with_sender("SOURCE"), shared_clock(now));
        gateway = Router::new_with_clock(RouterConfig::make({}).with_sender("GATEWAY"), shared_clock(now));
        const RouterSideOptions opts = side_options(false);
        ss = source->add_side_packed_with_options("can", push_to(up), opts);
        gs = gateway->add_side_packed_with_options("can", push_to(back), opts);
        gd = gateway->add_side_packed_with_options("uart", push_to(down), opts);
        ds = dest->add_side_packed_with_options("uart", push_to(ack), opts);
        const Packet discovery = announce("DEST", 0, {ep});
        unwrap(source->rx_from_side(discovery, ss));
        unwrap(gateway->rx_from_side(discovery, gd));
        for (const FrameQueue* q : {&up, &down, &back, &ack}) drain_queue(*q);
    }
};

TEST(SystemReliableDropLinkRecovery, ReliableLinkRecoversFromDroppedFrames) {
    ensure_common_test_schema();
    const SharedNow now = new_now();

    const Hits received;
    const EndpointHandler handler = received.handler(DataEndpoint::named("RADIO"));

    auto router_a = Router::new_with_clock(RouterConfig(), shared_clock(now));
    auto router_b = Router::new_with_clock(RouterConfig::make({handler}), shared_clock(now));

    const FrameQueue a_to_b = new_queue();
    const FrameQueue b_to_a = new_queue();

    const RouterSideId a_side = router_a->add_side_packed_with_options("link", push_to(a_to_b), side_options(true));
    const RouterSideId b_side = router_b->add_side_packed_with_options("link", push_to(b_to_a), side_options(true));

    constexpr uint32_t TOTAL = 6;
    for (uint32_t i = 0; i < TOTAL; ++i) {
        Packet pkt = gps_packet({static_cast<float>(i), 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, i);
        unwrap(router_a->tx(std::move(pkt)), "tx failed");
    }

    bool dropped_data_once = false;
    bool dropped_control_once = false;

    for (int round = 0; round < 200; ++round) {
        unwrap(router_a->process_all_queues_with_timeout(0), "router_a process failed");
        unwrap(router_b->process_all_queues_with_timeout(0), "router_b process failed");

        for (const auto& frame : drain_queue(a_to_b)) {
            const auto info = unwrap(wire_format::peek_frame_info(frame), "peek frame failed");
            if (info.envelope.ty == DataType::named("GPS_DATA") && !info.ack_only() && info.reliable &&
                info.reliable->seq == 1 && !dropped_data_once) {
                dropped_data_once = true;
                continue;  // drop first data frame for seq=1
            }
            unwrap(router_b->rx_packed_queue_from_side(frame, b_side), "router_b rx failed");
        }

        for (const auto& frame : drain_queue(b_to_a)) {
            const auto info = unwrap(wire_format::peek_frame_info(frame), "peek ack failed");
            if ((info.envelope.ty == DataType::RELIABLE_ACK || info.envelope.ty == DataType::RELIABLE_PACKET_REQUEST) &&
                !dropped_control_once) {
                const Packet pkt = unwrap(wire_format::unpack_packet(frame), "decode control failed");
                const auto vals = unwrap(pkt.data_as_u32(), "control payload decode failed");
                if (!vals.empty() && vals.front() == DataType::named("GPS_DATA").as_u32()) {
                    dropped_control_once = true;
                    continue;  // drop first control packet for the reliable stream
                }
            }
            unwrap(router_a->rx_packed_queue_from_side(frame, a_side), "router_a rx failed");
        }

        unwrap(router_a->process_all_queues_with_timeout(0), "router_a process failed");
        unwrap(router_b->process_all_queues_with_timeout(0), "router_b process failed");

        if (received.len() == TOTAL) break;

        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
    }

    const std::vector<uint32_t> got = received.snapshot();
    std::vector<uint32_t> expected;
    for (uint32_t i = 0; i < TOTAL; ++i) expected.push_back(i);

    EXPECT_TRUE(dropped_data_once) << "test did not drop a data frame";
    EXPECT_TRUE(dropped_control_once) << "test did not drop a reliable control frame";
    EXPECT_EQ(got, expected) << "reliable delivery should recover from drops";
}

TEST(SystemReliableDropLinkRecovery, ReliableOrderedDeliversInOrder) {
    ensure_common_test_schema();
    const SharedNow now = new_now();

    const Hits received;
    const EndpointHandler handler = received.handler(DataEndpoint::named("RADIO"));

    auto router = Router::new_with_clock(RouterConfig::make({handler}), shared_clock(now));

    const RouterSideId side =
        router->add_side_packed_with_options("SRC", [](std::span<const uint8_t>) -> Result<void> { return Ok(); },
                                             side_options(true));

    const Packet pkt1 = gps_packet({1.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 1);
    const Packet pkt2 = gps_packet({2.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 2);

    const auto seq1 = wire_format::pack_packet_with_reliable(pkt1, wire_format::ReliableHeader{0, 1, 0});
    const auto seq2 = wire_format::pack_packet_with_reliable(pkt2, wire_format::ReliableHeader{0, 2, 0});

    unwrap(router->rx_packed_from_side(seq2.span(), side), "rx seq2 failed");
    EXPECT_TRUE(received.snapshot().empty())
        << "ordered status must be held until the missing earlier packet arrives";
    unwrap(router->rx_packed_from_side(seq1.span(), side), "rx seq1 failed");
    EXPECT_EQ(received.snapshot(), (std::vector<uint32_t>{1, 2}))
        << "arrival of the missing packet must immediately release both in order";
    unwrap(router->rx_packed_from_side(seq2.span(), side), "rx seq2 retransmit failed");

    const std::vector<uint32_t> got = received.snapshot();
    EXPECT_EQ(got, (std::vector<uint32_t>{1, 2})) << "ordered reliable delivery must reorder";
}

TEST(SystemReliableDropLinkRecovery, OrderedEndToEndWaitsForAckAcrossUnsequencedGateway) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataEndpoint eps[] = {ep};
    const DataType ty = unwrap(config::register_data_type_with_description(
        "ORDERED_VALVE_REGRESSION", "ordered valve transitions",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::Ordered, 200));
    const SharedNow now = new_now();
    auto received_lock = std::make_shared<std::mutex>();
    auto received = std::make_shared<std::vector<uint8_t>>();
    auto snapshot = [&] {
        std::lock_guard<std::mutex> guard(*received_lock);
        return *received;
    };
    GatewayChain chain(now,
                       EndpointHandler::new_packet_handler(ep,
                                                           [ty, received_lock, received](const Packet& pkt) -> Result<void> {
                                                               if (pkt.data_type() == ty) {
                                                                   std::lock_guard<std::mutex> guard(*received_lock);
                                                                   received->push_back(pkt.payload()[0]);
                                                               }
                                                               return Ok();
                                                           }),
                       ep);
    const auto& source = chain.source;
    const auto& gateway = chain.gateway;
    const auto& dest = chain.dest;

    const uint8_t values[] = {1, 0, 1};
    for (size_t index = 0; index < 3; ++index) {
        unwrap(source->tx(bytes_packet(ty, ep, index + 1, {values[index]})));
    }
    const auto initial = drain_queue(chain.up);
    ASSERT_EQ(std::count_if(initial.begin(), initial.end(), [&](const auto& b) { return envelope_type(b) == ty; }), 1)
        << "later ordered transitions must not leave the source before the first final ACK";
    for (const auto& b : initial) unwrap(gateway->rx_packed_from_side(b, chain.gs));
    bool dropped_ack = false;
    std::vector<uint8_t> wire_transitions;
    for (int round = 0; round < 40; ++round) {
        unwrap(source->process_all_queues());
        unwrap(gateway->process_all_queues());
        unwrap(dest->process_all_queues());
        for (const auto& b : drain_queue(chain.up)) unwrap(gateway->rx_packed_from_side(b, chain.gs));
        for (const auto& b : drain_queue(chain.down)) {
            if (envelope_type(b) == ty) wire_transitions.push_back(unwrap(wire_format::unpack_packet(b)).payload()[0]);
            unwrap(dest->rx_packed_from_side(b, chain.ds));
        }
        for (const auto& b : drain_queue(chain.ack)) {
            if (envelope_type(b) == DataType::RELIABLE_ACK && !dropped_ack) {
                dropped_ack = true;
                ASSERT_EQ(snapshot(), std::vector<uint8_t>({1}));
                continue;
            }
            unwrap(gateway->rx_packed_from_side(b, chain.gd));
        }
        for (const auto& b : drain_queue(chain.back)) unwrap(source->rx_packed_from_side(b, chain.ss));
        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
        if (snapshot().size() == 3) break;
    }
    EXPECT_TRUE(dropped_ack);
    EXPECT_EQ(snapshot(), std::vector<uint8_t>({1, 0, 1}));
    EXPECT_TRUE(wire_transitions.size() >= 2 && wire_transitions[0] == 1 && wire_transitions[1] == 1)
        << "lost ACK must retransmit the predecessor, not advance to close";
}

TEST(SystemReliableDropLinkRecovery, UnorderedPressureBatchesRecoverLostDataAndReceiptWithoutDuplicates) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataEndpoint eps[] = {ep};
    const DataType ty = unwrap(config::register_data_type_with_description(
        "UNORDERED_PRESSURE_SD_REGRESSION", "44-byte source-timed pressure batches",
        MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::Unordered, 200));
    const SharedNow now = new_now();
    auto received_lock = std::make_shared<std::mutex>();
    auto received = std::make_shared<std::vector<uint8_t>>();
    auto snapshot = [&] {
        std::lock_guard<std::mutex> guard(*received_lock);
        return *received;
    };
    GatewayChain chain(
        now,
        EndpointHandler::new_packet_handler(ep,
                                            [ty, received_lock, received](const Packet& pkt) -> Result<void> {
                                                if (pkt.data_type() == ty) {
                                                    const auto payload = pkt.payload();
                                                    EXPECT_EQ(payload.size(), 44u);
                                                    EXPECT_TRUE(std::all_of(payload.begin(), payload.end(),
                                                                            [&](uint8_t b) { return b == payload[0]; }));
                                                    std::lock_guard<std::mutex> guard(*received_lock);
                                                    received->push_back(payload[0]);
                                                }
                                                return Ok();
                                            }),
        ep);
    const auto& source = chain.source;
    const auto& gateway = chain.gateway;
    const auto& dest = chain.dest;

    const uint8_t values[] = {1, 2, 3};
    for (size_t index = 0; index < 3; ++index) {
        unwrap(source->tx(bytes_packet(ty, ep, index + 1, std::vector<uint8_t>(44, values[index]))));
    }
    const auto initial = drain_queue(chain.up);
    for (const auto& b : initial) unwrap(gateway->rx_packed_from_side(b, chain.gs));
    bool dropped_ack = false;
    bool dropped_data = false;
    std::vector<uint8_t> wire_transitions;
    for (int round = 0; round < 40; ++round) {
        unwrap(source->process_all_queues());
        unwrap(gateway->process_all_queues());
        unwrap(dest->process_all_queues());
        for (const auto& b : drain_queue(chain.up)) unwrap(gateway->rx_packed_from_side(b, chain.gs));
        for (const auto& b : drain_queue(chain.down)) {
            if (envelope_type(b) == ty) {
                const uint8_t value = unwrap(wire_format::unpack_packet(b)).payload()[0];
                wire_transitions.push_back(value);
                if (value == 1 && !dropped_data) {
                    dropped_data = true;
                    continue;
                }
            }
            unwrap(dest->rx_packed_from_side(b, chain.ds));
        }
        for (const auto& b : drain_queue(chain.ack)) {
            if (envelope_type(b) == DataType::RELIABLE_ACK && !dropped_ack) {
                dropped_ack = true;
                continue;
            }
            unwrap(gateway->rx_packed_from_side(b, chain.gd));
        }
        for (const auto& b : drain_queue(chain.back)) unwrap(source->rx_packed_from_side(b, chain.ss));
        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
        if (snapshot().size() == 3 && source->export_runtime_stats().reliable.end_to_end_pending_count == 0) break;
    }
    EXPECT_TRUE(dropped_data && dropped_ack);
    std::vector<uint8_t> sorted = snapshot();
    std::sort(sorted.begin(), sorted.end());
    EXPECT_EQ(sorted, std::vector<uint8_t>({1, 2, 3})) << "each accepted batch must reach the SD handler exactly once";
    EXPECT_GE(std::count(wire_transitions.begin(), wire_transitions.end(), uint8_t{1}), 2);
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_count, 0u);
}

void pressure_sd_busy_case(bool decoded, bool packed_handler) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataEndpoint eps[] = {ep};
    const DataType ty = unwrap(config::register_data_type_with_description(
        "PRESSURE_SD_BUSY_HANDOFF_REGRESSION", "44-byte source-timed pressure batches",
        MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::Unordered, 200));
    const SharedNow now = new_now();
    auto received_lock = std::make_shared<std::mutex>();
    auto received = std::make_shared<std::vector<uint8_t>>();
    auto snapshot = [&] {
        std::lock_guard<std::mutex> guard(*received_lock);
        return *received;
    };
    auto handler_calls = std::make_shared<std::atomic<size_t>>(0);
    auto attempts = handler_calls;
    auto handle_packet = [ty, attempts, received_lock, received](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == ty) {
            if (attempts->fetch_add(1, std::memory_order_seq_cst) < 3) {
                return Err(TelemetryError::Io("SD batch queue full"));
            }
            const auto payload = pkt.payload();
            EXPECT_EQ(payload.size(), 44u);
            EXPECT_TRUE(std::all_of(payload.begin(), payload.end(), [&](uint8_t b) { return b == payload[0]; }));
            std::lock_guard<std::mutex> guard(*received_lock);
            received->push_back(payload[0]);
        }
        return Ok();
    };
    EndpointHandler handler =
        packed_handler ? EndpointHandler::new_packed_handler(ep,
                                                             [handle_packet](std::span<const uint8_t> bytes) -> Result<void> {
                                                                 SEDS_TRY_ASSIGN(Packet pkt, wire_format::unpack_packet(bytes));
                                                                 return handle_packet(pkt);
                                                             })
                       : EndpointHandler::new_packet_handler(ep, handle_packet);
    GatewayChain chain(now, std::move(handler), ep);
    const auto& source = chain.source;
    const auto& gateway = chain.gateway;
    const auto& dest = chain.dest;

    const uint8_t values[] = {1, 2, 3};
    for (size_t index = 0; index < 3; ++index) {
        unwrap(source->tx(bytes_packet(ty, ep, index + 1, std::vector<uint8_t>(44, values[index]))));
    }
    const auto initial = drain_queue(chain.up);
    for (const auto& b : initial) unwrap(gateway->rx_packed_from_side(b, chain.gs));
    bool dropped_ack = false;
    bool dropped_data = false;
    std::vector<uint8_t> wire_transitions;
    for (int round = 0; round < 40; ++round) {
        unwrap(source->process_all_queues());
        unwrap(gateway->process_all_queues());
        unwrap(dest->process_all_queues());
        for (const auto& b : drain_queue(chain.up)) unwrap(gateway->rx_packed_from_side(b, chain.gs));
        for (const auto& b : drain_queue(chain.down)) {
            if (envelope_type(b) == ty) {
                const uint8_t value = unwrap(wire_format::unpack_packet(b)).payload()[0];
                wire_transitions.push_back(value);
                if (value == 1 && !dropped_data) {
                    dropped_data = true;
                    continue;
                }
            }
            const Result<void> outcome = decoded ? dest->rx_from_side(unwrap(wire_format::unpack_packet(b)), chain.ds)
                                                 : dest->rx_packed_from_side(b, chain.ds);
            if (outcome.is_err()) {
                EXPECT_TRUE(outcome.error().is(TelemetryError::Kind::HandlerError, "local handler failed"))
                    << outcome.error().to_string();
            }
        }
        for (const auto& b : drain_queue(chain.ack)) {
            if (envelope_type(b) == DataType::RELIABLE_ACK && !dropped_ack) {
                dropped_ack = true;
                continue;
            }
            unwrap(gateway->rx_packed_from_side(b, chain.gd));
        }
        for (const auto& b : drain_queue(chain.back)) unwrap(source->rx_packed_from_side(b, chain.ss));
        now->fetch_add(RELIABLE_RETRANSMIT_MS, std::memory_order_seq_cst);
        if (snapshot().size() == 3 && source->export_runtime_stats().reliable.end_to_end_pending_count == 0) break;
    }
    EXPECT_TRUE(dropped_data && dropped_ack);
    EXPECT_GT(handler_calls->load(std::memory_order_seq_cst), 3u);
    std::vector<uint8_t> sorted = snapshot();
    std::sort(sorted.begin(), sorted.end());
    EXPECT_EQ(sorted, std::vector<uint8_t>({1, 2, 3})) << "each accepted batch must reach the SD handler exactly once";
    EXPECT_GE(std::count(wire_transitions.begin(), wire_transitions.end(), uint8_t{1}), 2);
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_count, 0u);
}

TEST(SystemReliableDropLinkRecovery, PressureSdBusyHandlerWithholdsReceiptUntilAtomicHandoffSucceeds) {
    for (bool decoded : {false, true}) {
        for (bool packed_handler : {false, true}) {
            SCOPED_TRACE(testing::Message() << "decoded=" << decoded << " packed_handler=" << packed_handler);
            pressure_sd_busy_case(decoded, packed_handler);
        }
    }
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
