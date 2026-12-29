// Port of upstream src/tests/queued_schema_identity_tests.rs (router.rs,
// `#[cfg(all(test, feature = "std"))]`): queued schema identity, partial
// transfers, receipt service and template recovery.
#include <algorithm>

#include "../unit/side_transport_test_support.hpp"
#include "routing_schema_support.hpp"

#if SEDSNET_FEATURE_STD
namespace sedsnet::routing_test {
namespace {

using router::EndToEndReliableSent;
using std::memory_order_relaxed;

Packet catalog(uint64_t timestamp, uint8_t byte) {
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto p = Packet::make(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&ep, 1), "SCHEMA_PEER", timestamp,
                          arc_bytes(std::vector<uint8_t>(1024, byte)));
    if (p.is_err()) std::abort();
    return p.value();
}

DataType register_type(std::string_view name, MessageElement element, DataEndpoint ep, ReliableMode mode,
                       uint8_t priority) {
    auto ty = config::register_data_type_with_description(name, "", element, std::span<const DataEndpoint>(&ep, 1),
                                                          mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

Packet make_packet(DataType ty, DataEndpoint ep, std::string_view sender, uint64_t ts, std::vector<uint8_t> payload) {
    auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, ts, arc_bytes(payload));
    if (p.is_err()) std::abort();
    return p.value();
}

TEST(RoutingQueuedSchemaIdentity, InlineAndLargeTypedPublicationsShareHeadersAndKeepLeBytes) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("SD_CARD");
    const DataType ty = register_type("INLINE_TYPED_BOUNDARY",
                                      MessageElement::Dynamic(MessageDataType::UInt32, MessageClass::Data), endpoint,
                                      ReliableMode::None, 16);
    const SharedStr sender("DAQ_SOURCE");
    const MessageMeta endpoints = message_meta(ty);
    for (size_t count : {size_t{0}, size_t{1}, config::STACK_PAYLOAD_SIZE / 4, config::STACK_PAYLOAD_SIZE / 4 + 1,
                         size_t{64}}) {
        std::vector<uint32_t> values;
        for (size_t i = 0; i < count; ++i) values.push_back(0x1234'5678u + static_cast<uint32_t>(i));
        auto result = router::log_raw_with_origin<uint32_t>(
            sender, ty, values, 42, []() -> std::optional<wire_format::ReliableOrigin> { return std::nullopt; },
            [&](Packet packet) -> Result<void> {
                std::vector<uint8_t> bytes;
                for (uint32_t v : values) {
                    auto le = le_bytes_u32(v);
                    bytes.insert(bytes.end(), le.begin(), le.end());
                }
                EXPECT_TRUE(std::ranges::equal(packet.payload(), bytes));
                EXPECT_EQ(packet.sender().data(), sender.view().data());
                EXPECT_EQ(packet.endpoints().data(), endpoints.endpoints_ref().data());
                EXPECT_TRUE(packet.validate().is_ok());
                return Ok();
            });
        EXPECT_TRUE(result.is_ok());
    }
    // Upstream's test-local `LeBytes` impls are test hooks of the library
    // (router/logging.hpp), since the C++ `log_raw_with_origin` is
    // explicitly instantiated per `LeBytes` type.
    const router::TestLeBytesBadWidth bad_width[] = {router::TestLeBytesBadWidth{}};
    auto bad = router::log_raw_with_origin<router::TestLeBytesBadWidth>(
        sender, ty, bad_width, 42, []() -> std::optional<wire_format::ReliableOrigin> { return std::nullopt; },
        [](Packet) -> Result<void> { return Ok(); });
    ASSERT_TRUE(bad.is_err());
    EXPECT_EQ(bad.error(), TelemetryError::BadArg());
    const router::TestLeBytesHugeWidth huge_width[] = {router::TestLeBytesHugeWidth{}, router::TestLeBytesHugeWidth{}};
    auto huge = router::log_raw_with_origin<router::TestLeBytesHugeWidth>(
        sender, ty, huge_width, 42, []() -> std::optional<wire_format::ReliableOrigin> { return std::nullopt; },
        [](Packet) -> Result<void> { return Ok(); });
    ASSERT_TRUE(huge.is_err());
    EXPECT_EQ(huge.error().to_error_code(), TelemetryError::PacketTooLarge("").to_error_code());
}

TEST(RoutingQueuedSchemaIdentity, QueueAccountingReportsLiveCostWithoutDrainingOrPinning) {
    ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig{}, fixed_clock(42));
    const Packet packet = make_packet(DataType::named("IMU_DATA"), DataEndpoint::named("SD_CARD"), "SOURCE", 1,
                                      std::vector<uint8_t>(24, 0));
    ASSERT_TRUE(router->tx_queue(packet).is_ok());
    EXPECT_TRUE(router->has_queued_work());
    const auto expected = router->memory_counters();
    const auto a = router->queue_counters();
    EXPECT_EQ(a[0], 1u);
    EXPECT_EQ(a[1], 0u);
    EXPECT_EQ(a[2], 1u);
    EXPECT_EQ(a[3], expected[3]);
    EXPECT_EQ(a[4], expected[4]);
    EXPECT_EQ(a[5], DataType::named("IMU_DATA").as_u32());
    EXPECT_EQ(a[14], 42u);
    EXPECT_EQ(a[15], 0u);
    EXPECT_EQ(router->queue_counters(), a);
    EXPECT_EQ(router->memory_counters(), expected);
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    const auto empty = router->queue_counters();
    EXPECT_EQ(empty[2], 0u);
    EXPECT_EQ(empty[4], 0u);
    EXPECT_EQ(router->memory_counters()[4], 0u);
    EXPECT_FALSE(router->has_queued_work());
}

TEST(RoutingQueuedSchemaIdentity, RepeatedSchemaPreservesPartialTransferButUpdatesAndOtherSidesDoNotCoalesce) {
    auto router = Router::new_with_clock(RouterConfig{}, fixed_clock(0));
    const RouterSideId side = router->add_side_packed("A", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const RouterSideId other_side =
        router->add_side_packed("B", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const Packet original = catalog(1, 42);
    const Packet duplicate = catalog(2, 42);
    EXPECT_NE(original.packet_id(), duplicate.packet_id());
    auto st = router->state.lock();
    st->transmit_queue.clear();
    auto queued = [](RouterSideId dst, Packet pkt) {
        return to_side_queued(dst, RouterItem::from_packet(std::move(pkt)), 255, 123);
    };
    ASSERT_TRUE(st->push_transmit(queued(side, original)).is_ok());
    ASSERT_TRUE(st->push_transmit(queued(side, duplicate)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 1u);
    const TxQueued& pending = *st->transmit_queue.iter().front();
    EXPECT_EQ(pending.retry_after_ms, 123u);
    const auto* to_side = pending.item.as_to_side();
    ASSERT_NE(to_side, nullptr);
    ASSERT_NE(to_side->data.as_packet(), nullptr);
    EXPECT_EQ(to_side->data.as_packet()->packet_id(), original.packet_id());
    ASSERT_TRUE(st->push_transmit(queued(other_side, duplicate)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 2u);
    const Packet changed = catalog(3, 43);
    ASSERT_TRUE(st->push_transmit(queued(side, changed)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 2u);
    bool found = false;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        const auto* ts = q.item.as_to_side();
        found = found || (ts != nullptr && ts->dst == side && ts->data.as_packet() != nullptr &&
                          ts->data.as_packet()->packet_id() == changed.packet_id());
    }
    EXPECT_TRUE(found);
}

TEST(RoutingQueuedSchemaIdentity, RepeatedAnnouncementsCompleteOneFragmentPerDispatch) {
    auto allowance = std::make_shared<std::atomic<size_t>>(0);
    FrameLog accepted;
    auto emit = accepted.handler();
    auto node = Router::new_with_clock(RouterConfig{}, fixed_clock(1));
    const RouterSideId side = node->add_side_packed_with_options(
        "bounded CAN",
        [allowance, emit](std::span<const uint8_t> bytes) -> Result<void> {
            if (!take_credit(*allowance)) return Err(TelemetryError::Io("side tx busy"));
            return emit(bytes);
        },
        RouterSideOptions{}.with_small_packet_transport(128));
    const router::RouterTxHandlerFn handler = node->state.lock()->sides.get()[side]->tx_handler;
    bool complete = false;
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    for (uint64_t timestamp = 1; timestamp < 100; ++timestamp) {
        // Incompressible bytes ensure this really uses several chunks.
        uint32_t state = 0x517cc1b7u;
        std::vector<uint8_t> payload(3600);
        for (auto& b : payload) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            b = static_cast<uint8_t>(state);
        }
        const Packet packet = make_packet(DataType::DISCOVERY_SCHEMA, ep, "SCHEMA_PEER", timestamp, payload);
        ASSERT_TRUE(
            node->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(packet), 255)).is_ok());
        RouterItem data;
        {
            auto st = node->state.lock();
            const auto* to_side = st->transmit_queue.iter().front()->item.as_to_side();
            ASSERT_NE(to_side, nullptr) << "unexpected item";
            data = to_side->data;
        }
        allowance->store(1, memory_order_relaxed);
        Result<void> result = call_side_tx_handler(*node, side, handler, data, false);
        if (result.is_ok()) {
            complete = true;
            break;
        }
        ASSERT_EQ(result.error().kind(), TelemetryError::Kind::Io) << "unexpected result: " << result.error().to_string();
    }
    EXPECT_TRUE(complete) << "new announcement timestamps must not replay the prefix forever";
    const auto received = accepted.snapshot();
    // One transfer ID and consecutive fragment indices prove prefix reuse did
    // not create incomplete transfers or duplicate accepted fragments.
    ASSERT_GT(received.size(), 1u) << "fixture must exercise fragmentation, not a compressed single frame";
    auto first = test::test_parse_chunk_frame(received[0]);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(static_cast<size_t>(std::get<2>(*first)), received.size());
    for (size_t index = 0; index < received.size(); ++index) {
        auto parsed = test::test_parse_chunk_frame(received[index]);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(std::get<0>(*parsed), std::get<0>(*first));
        EXPECT_EQ(static_cast<size_t>(std::get<1>(*parsed)), index);
    }
}

TEST(RoutingQueuedSchemaIdentity, SchemaReceiptResolvesAssignedNumericAddressWithoutAddingPeers) {
    auto router = Router::new_with_clock(RouterConfig{}, fixed_clock(0));
    const RouterSideId side = router->add_side_packed("A", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const uint32_t assigned = 0x1234;
    EXPECT_NE(packet::sender_address_u32("SCHEMA_PEER"), assigned);
    {
        auto st = router->state.lock();
        DiscoverySenderState state;
        state.advertised_address = assigned;
        insert_announcer(*st, side, "SCHEMA_PEER", state);
    }
    router->note_schema_received(side, "@addr:4660");
    router->note_schema_received(side, "@addr:4661");
    auto st = router->state.lock();
    const auto& peers = st->discovery_routes.find(side)->announcers;
    EXPECT_EQ(peers.size(), 1u);
    EXPECT_TRUE(announcer(*st, side, "SCHEMA_PEER").has_schema);
}

TEST(RoutingQueuedSchemaIdentity, BusyHandlerReturnsAfterOneAttemptAndOtherErrorsKeepRetryBudget) {
    auto router = Router::new_with_clock(RouterConfig{}, fixed_clock(0));
    size_t attempts = 0;
    auto result = router->retry_with_attempts(8, [&]() -> Result<void> {
        attempts += 1;
        return Err(TelemetryError::Io("side tx busy"));
    });
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().first.is(TelemetryError::Kind::Io, "side tx busy"));
    EXPECT_EQ(result.error().second, 1u);
    EXPECT_EQ(attempts, 1u);
    attempts = 0;
    auto again = router->retry_with_attempts(3, [&]() -> Result<void> {
        attempts += 1;
        return Err(TelemetryError::Io("permanent handler failure"));
    });
    ASSERT_TRUE(again.is_err());
    EXPECT_TRUE(again.error().first.is(TelemetryError::Kind::Io, "permanent handler failure"));
    EXPECT_EQ(again.error().second, 3u);
    EXPECT_EQ(attempts, 3u);
}

TEST(RoutingQueuedSchemaIdentity, RejectedFirstTemplateFrameIsRetriedSelfDescribing) {
    ensure_common_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    const DataType ty = register_type("ROUTER_BUSY_FIRST_TEMPLATE",
                                      MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), radio,
                                      ReliableMode::None, 1);
    auto tx = Router::new_with_clock(RouterConfig{}, fixed_clock(0));
    auto rx = Router::new_with_clock(RouterConfig{}, fixed_clock(0));
    const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(0).with_point_to_point();
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const RouterSideId a = tx->add_side_packed_with_options("wire", ok, opts);
    const RouterSideId b = rx->add_side_packed_with_options("wire", ok, opts);
    const Packet packet = make_packet(ty, radio, "BUSY_PEER", 1, {42});
    const sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(packet);
    const std::vector<uint8_t> raw_vec(raw.begin(), raw.end());
    auto same_as_raw = [&](const std::optional<router::SharedBytes>& got) {
        return got.has_value() && std::ranges::equal(std::span<const uint8_t>(*got), raw_vec);
    };
    // No byte of the dictionary bootstrap reaches the receiver.
    auto first = tx->encode_side_transport_frames(a, opts, router_bytes(raw));
    ASSERT_TRUE(first.is_ok());
    EXPECT_TRUE(send_side_frames_resumable(*tx, a, std::move(first).value(), [](std::span<const uint8_t>) -> Result<void> {
                    return Err(TelemetryError::Io("side tx busy"));
                }).is_err());
    auto retry = tx->encode_side_transport_frames(a, opts, router_bytes(raw));
    ASSERT_TRUE(retry.is_ok());
    std::optional<router::SharedBytes> received;
    ASSERT_TRUE(send_side_frames_resumable(*tx, a, std::move(retry).value(), [&](std::span<const uint8_t> frame) -> Result<void> {
                    EXPECT_EQ(frame[0], side_transport::SIDE_TRANSPORT_KIND_FULL)
                        << "retry requires the unaccepted dictionary bootstrap";
                    SEDS_TRY_ASSIGN(received, rx->decode_side_transport_frame(b, frame));
                    return Ok();
                }).is_ok());
    EXPECT_TRUE(same_as_raw(received));
    // Compression resumes once a full frame has actually been accepted.
    auto next = tx->encode_side_transport_frames(a, opts, router_bytes(raw));
    ASSERT_TRUE(next.is_ok());
    ASSERT_TRUE(send_side_frames_resumable(*tx, a, std::move(next).value(), [&](std::span<const uint8_t> frame) -> Result<void> {
                    EXPECT_EQ(frame[0] & 0xFC, side_transport::SIDE_TRANSPORT_KIND_COMPACT);
                    SEDS_TRY_ASSIGN(auto decoded, rx->decode_side_transport_frame(b, frame));
                    EXPECT_TRUE(same_as_raw(decoded));
                    return Ok();
                }).is_ok());
}

std::unique_ptr<EndToEndReliableSent> pending_record(const Packet& data, std::optional<uint32_t> ordered_type,
                                                     uint64_t owner, RouterSideId side, uint32_t retries) {
    EndToEndReliableSent sent;
    sent.completion_epoch = 0;
    sent.pending_type = data.data_type().as_u32();
    sent.ordered_type = ordered_type;
    sent.waiting_for_predecessor = false;
    sent.data = RouterItem::from_packet(data);
    sent.pending_destinations = {{owner, side}};
    sent.tracked_destinations = true;
    sent.last_send_ms = 0;
    sent.retries = retries;
    sent.queued = false;
    auto boxed = EndToEndReliableSent::try_box(std::move(sent));
    if (boxed.is_err()) std::abort();
    return std::move(boxed).value();
}

TEST(RoutingQueuedSchemaIdentity, AlreadyQueuedReceiptPrecedesOrderedRetryExhaustion) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty = register_type("QUEUED_RECEIPT_DEADLINE",
                                      MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), ep,
                                      ReliableMode::Ordered, 1);
    for (bool isr : {false, true}) {
        auto now = shared_time(0);
        auto router = Router::new_with_clock(RouterConfig::make({}).with_hostname("FC"), atomic_clock(now));
        const RouterSideId side =
            router->add_side_packed("CAN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
        const Packet packet = make_packet(ty, ep, "FC", 1, {42});
        const uint64_t id = packet.packet_id();
        const uint64_t owner = Router::sender_hash("GS");
        router->state.lock()->end_to_end_reliable_tx.insert_or_assign(
            id, pending_record(packet, ty.as_u32(), owner, side, config::runtime_reliable_max_retries()));
        const auto snapshot = router->export_reliable_pending_stats();
        ASSERT_EQ(snapshot.size(), 1u);
        EXPECT_EQ(snapshot[0].packet_id, id);
        EXPECT_EQ(snapshot[0].data_type, ty);
        EXPECT_EQ(snapshot[0].pending_destinations, std::vector<uint64_t>{owner});
        EXPECT_EQ(snapshot[0].retries, config::runtime_reliable_max_retries());
        EXPECT_FALSE(snapshot[0].queued);
        EXPECT_FALSE(snapshot[0].waiting_for_predecessor);
        auto ack = Packet::new_with_wire_contract(
            DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(), "E2EACK:GS", 1, 1,
            arc_bytes(le_bytes_u64(id)), std::nullopt,
            SharedSlice<uint64_t>::copy_from({owner, Router::sender_hash("FC")}));
        ASSERT_TRUE(ack.is_ok());
        const auto packed = wire_format::pack_packet(ack.value());
        if (isr) {
            ASSERT_TRUE(router->rx_packed_queue_from_side_isr(packed, side).is_ok());
        } else {
            ASSERT_TRUE(router->rx_packed_queue_from_side(packed, side).is_ok());
        }
        now->store(config::runtime_reliable_retransmit_ms(), memory_order_relaxed);
        EXPECT_TRUE(router->drain_queues_with_timeout(1).is_ok())
            << "a received ACK must be processed before cancelling its ordered delivery";
        EXPECT_EQ(router->state.lock()->end_to_end_reliable_tx.count(id), 0u);
        EXPECT_TRUE(router->export_reliable_pending_stats().empty());
    }
}

TEST(RoutingQueuedSchemaIdentity, EmbeddedGatewayReceiptWithNumericSenderClearsHostPendingOwner) {
    ensure_common_test_schema();
    // Captured after the actual gateway UART and Pico mailbox. The owner hash
    // is carried in the contract, because the ACK sender is numeric.
    // (Re-encoded in the SEDSnet 7 layout by tools/wire_v6_to_v7.py.)
    const std::vector<uint8_t> bytes{
        0x0c, 0x01, 0xb4, 0xe6, 0xdd, 0x94, 0x07, 0x14, 0x03, 0x44, 0x02, 0x02, 0x06, 0x25, 0xd2, 0x59, 0x1b,
        0xbb, 0xfc, 0xa7, 0x5f, 0x43, 0x92, 0x9e, 0x12, 0xbb, 0xfc, 0xa7, 0xd4, 0xe5, 0xea, 0xb6, 0xb7, 0x33,
        0xff, 0x90, 0x02, 0x26, 0xa2, 0xa0, 0xbe, 0x39, 0x65, 0xe2, 0xd8, 0x31, 0xd8, 0x14, 0xfc,
    };
    auto ack = wire_format::unpack_packet(bytes);
    ASSERT_TRUE(ack.is_ok());
    const uint64_t owner = Router::sender_hash("GB");
    EXPECT_EQ(Router::end_to_end_ack_sender_hash(ack.value()), owner);
    auto id = Router::decode_end_to_end_reliable_ack(ack.value().payload());
    ASSERT_TRUE(id.is_ok());
    auto router = Router::make(RouterConfig::make({}).with_hostname("GS"));
    const RouterSideId side = router->add_side_packed("Pico", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    router->state.lock()->end_to_end_reliable_tx.insert_or_assign(
        id.value(), pending_record(ack.value(), std::nullopt, owner, side, 0));
    ASSERT_TRUE(router->rx_packed_queue_from_side(bytes, side).is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(1).is_ok());
    EXPECT_TRUE(router->export_reliable_pending_stats().empty());
}

TEST(RoutingQueuedSchemaIdentity, FrozenDeliveryContractBypassesDictionaryEvenForBestEffortSchema) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty = register_type("MANAGED_CONTROL_WITH_FROZEN_OWNERS",
                                      MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), ep,
                                      ReliableMode::None, 16);
    auto router = Router::make(RouterConfig::make({}).with_hostname("GS"));
    const RouterSideOptions opts = RouterSideOptions{}.with_template_transport();
    const RouterSideId side =
        router->add_side_packed_with_options("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    auto packet = Packet::new_with_wire_contract(ty, std::span<const DataEndpoint>(&ep, 1), "GS", 1, 1, arc_bytes({1}),
                                                 std::nullopt, SharedSlice<uint64_t>::copy_from({Router::sender_hash("RF")}));
    ASSERT_TRUE(packet.is_ok());
    const sedsnet::SharedSlice<uint8_t> raw = wire_format::pack_packet(packet.value());
    auto p1 = router->item_service_priority(RouterItem::from_packet(packet.value()));
    ASSERT_TRUE(p1.is_ok());
    EXPECT_EQ(p1.value(), 254);
    auto p2 = router->item_service_priority(RouterItem::from_packed(router_bytes(raw)));
    ASSERT_TRUE(p2.is_ok());
    EXPECT_EQ(p2.value(), 254);
    auto info = wire_format::peek_routing_frame_info_unchecked(raw);
    ASSERT_TRUE(info.is_ok());
    EXPECT_FALSE(info.value().envelope.is_reliable);
    for (int i = 0; i < 3; ++i) {
        auto frames = router->encode_side_transport_frames(side, opts, router_bytes(raw));
        ASSERT_TRUE(frames.is_ok());
        size_t count = 0;
        ASSERT_TRUE(send_side_frames_resumable(*router, side, std::move(frames).value(), [&](std::span<const uint8_t> bytes) -> Result<void> {
                        EXPECT_TRUE(std::ranges::equal(bytes, std::span<const uint8_t>(raw)))
                            << "delivery contract must remain independently decodable";
                        count += 1;
                        return Ok();
                    }).is_ok());
        EXPECT_EQ(count, 1u);
    }
}

TEST(RoutingQueuedSchemaIdentity, ManagedReceiveQueuesKeepServicePriorityWithLowSchemaPriority) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty = register_type("MANAGED_RX_SERVICE_PRIORITY",
                                      MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), ep,
                                      ReliableMode::None, 16);
    auto router = Router::make(RouterConfig::make({}).with_hostname("RF"));
    ASSERT_TRUE(router->enable_network_variable(ty, router::NetworkVariablePermissions::READ_ONLY).is_ok());
    const RouterSideId side = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    router->clear_queues();
    const Packet packet = make_packet(ty, ep, "GS", 1, {1});
    const auto wire = wire_format::pack_packet(packet);
    ASSERT_TRUE(router->rx_queue(packet).is_ok());
    ASSERT_TRUE(router->rx_queue_from_side(packet, side).is_ok());
    ASSERT_TRUE(router->rx_packed_queue(wire).is_ok());
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side).is_ok());
    for (int i = 0; i < 4; ++i) {
        auto queued = pop_next_queued_control_rx_item(*router);
        ASSERT_TRUE(queued.is_ok());
        ASSERT_TRUE(queued.value().has_value()) << "registered managed controls must precede queued bulk work";
        EXPECT_EQ(queued.value()->priority, transport_priority(DataType::MANAGED_VARIABLE_VALUE));
    }
    auto last = pop_next_queued_control_rx_item(*router);
    ASSERT_TRUE(last.is_ok());
    EXPECT_FALSE(last.value().has_value());
}

TEST(RoutingQueuedSchemaIdentity, ManagedValueKeepsServicePriorityAfterSideBackpressure) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty = register_type("MANAGED_RETRY_SERVICE_PRIORITY",
                                      MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), ep,
                                      ReliableMode::None, 16);
    auto router = Router::make(RouterConfig::make({}).with_hostname("GS"));
    ASSERT_TRUE(router->enable_network_variable(ty, router::NetworkVariablePermissions::READ_WRITE).is_ok());
    const RouterSideId side = router->add_side_packed(
        "radio", [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("side tx busy")); });
    const RouterItem item = RouterItem::from_packet(make_packet(ty, ep, "GS", 1, {1}));
    for (RouterTxItem queued : {RouterTxItem(RouterTxItem::Broadcast{item}),
                                RouterTxItem(RouterTxItem::ToSide{std::nullopt, side, item})}) {
        ASSERT_TRUE(router->tx_queue_item_for_retry(queued, true).is_ok());
        auto popped = router->state.lock()->transmit_queue.pop_front();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->priority, transport_priority(DataType::MANAGED_VARIABLE_VALUE))
            << "a busy side must not demote managed controls to bulk application priority";
        EXPECT_GT(popped->retry_after_ms, 0u);
    }
}

TEST(RoutingQueuedSchemaIdentity, ReceiptBudgetDoesNotStarveTransmit) {
    ensure_common_test_schema();
    auto now = shared_time(0);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto node =
        Router::new_with_clock(RouterConfig{}, router::make_fn_clock([now]() { return now->fetch_add(1, memory_order_relaxed); }));
    const RouterSideId side = node->add_side_packed("wire", [count](std::span<const uint8_t>) -> Result<void> {
        count->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    node->clear_queues();
    const Packet packet =
        make_packet(DataType::RELIABLE_ACK, DataEndpoint::TELEMETRY_ERROR, "E2EACK:PEER", 1, std::vector<uint8_t>(8, 0));
    ASSERT_TRUE(node->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(packet), 250)).is_ok());
    const Packet rx =
        make_packet(DataType::RELIABLE_ACK, DataEndpoint::TELEMETRY_ERROR, "RX_PEER", 2, std::vector<uint8_t>(8, 0));
    ASSERT_TRUE(node->rx_packed_queue_from_side(wire_format::pack_packet(rx), side).is_ok());
    ASSERT_TRUE(node->drain_queues_with_timeout(1).is_ok());
    EXPECT_EQ(count->load(memory_order_relaxed), 1u)
        << "control RX exhausting its cooperative budget must still allow one queued TX";
}

TEST(RoutingQueuedSchemaIdentity, ReceiptBudgetDoesNotStarveBulkTransmit) {
    ensure_common_test_schema();
    auto now = shared_time(0);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto node =
        Router::new_with_clock(RouterConfig{}, router::make_fn_clock([now]() { return now->fetch_add(1, memory_order_relaxed); }));
    const RouterSideId side = node->add_side_packed("wire", [count](std::span<const uint8_t>) -> Result<void> {
        count->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    node->clear_queues();
    const Packet packet =
        make_packet(DataType::RELIABLE_ACK, DataEndpoint::TELEMETRY_ERROR, "E2EACK:PEER", 1, std::vector<uint8_t>(8, 0));
    ASSERT_TRUE(node->state.lock()->push_transmit(to_side_queued(side, RouterItem::from_packet(packet), 1)).is_ok());
    const Packet rx =
        make_packet(DataType::RELIABLE_ACK, DataEndpoint::TELEMETRY_ERROR, "RX_PEER", 2, std::vector<uint8_t>(8, 0));
    ASSERT_TRUE(node->rx_packed_queue_from_side(wire_format::pack_packet(rx), side).is_ok());
    ASSERT_TRUE(node->process_all_queues_with_timeout_impl(1).is_ok());
    EXPECT_EQ(count->load(memory_order_relaxed), 1u)
        << "control RX exhausting its cooperative budget must still allow one queued bulk TX";
}

}  // namespace
}  // namespace sedsnet::routing_test
#endif  // SEDSNET_FEATURE_STD
