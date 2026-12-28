// Port of upstream src/tests/schema_response_admission.rs with its
// partial_schema_turns.rs and response_queue.rs: bounded response generation
// for captured startup and restart requests.
#include <algorithm>
#include <cstring>

#include "../unit/side_transport_test_support.hpp"
#include "routing_schema_support.hpp"

// `#[cfg(all(test, feature = "std"))]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::routing_test {
namespace {

using router::EndToEndReliableSent;
using router::RouterQueueKind;
using std::memory_order_relaxed;

std::vector<std::vector<uint8_t>> chunk_frames(const std::vector<std::vector<uint8_t>>& frames) {
    std::vector<std::vector<uint8_t>> out;
    for (const auto& b : frames) {
        if (!b.empty() && b.front() == 0x61) out.push_back(b);
    }
    return out;
}

void expect_one_transfer_in_order(const std::vector<std::vector<uint8_t>>& chunks) {
    ASSERT_GT(chunks.size(), 1u);
    auto first = test::test_parse_chunk_frame(chunks[0]);
    ASSERT_TRUE(first.has_value());
    for (size_t index = 0; index < chunks.size(); ++index) {
        auto parsed = test::test_parse_chunk_frame(chunks[index]);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(std::get<0>(*parsed), std::get<0>(*first));
        EXPECT_EQ(static_cast<size_t>(std::get<1>(*parsed)), index);
    }
}

Packet u32_packet(DataType ty, DataEndpoint endpoint, std::string_view sender, uint64_t ts, uint32_t value) {
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), sender, ts, arc_bytes(le_bytes_u32(value)));
    if (packet.is_err()) std::abort();
    return packet.value();
}

DataType register_u32_type(std::string_view name, DataEndpoint endpoint, ReliableMode mode, uint8_t priority) {
    auto ty = config::register_data_type_with_description(
        name, "", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
        std::span<const DataEndpoint>(&endpoint, 1), mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

DataEndpoint register_endpoint(std::string_view name) {
    // `crate::config::register_endpoint(name, false).unwrap()` (also on the
    // second iteration of a loop, as upstream).
    auto ep = config::register_endpoint(name, false);
    EXPECT_TRUE(ep.is_ok()) << name;
    if (ep.is_err()) std::abort();
    return ep.value();
}

std::optional<DataType> frame_type(std::span<const uint8_t> bytes) {
    auto info = wire_format::peek_frame_info(bytes);
    if (info.is_err()) return std::nullopt;
    return info.value().envelope.ty;
}

RouterSideOptions slow_radio_options() {
    return RouterSideOptions{}.with_small_packet_transport(192).with_point_to_point();
}

/// A packed side that accepts one frame per unit of `credit` and records it.
ArcFn<Result<void>(std::span<const uint8_t>)> credited(std::shared_ptr<std::atomic<size_t>> credit, FrameLog frames) {
    auto emit = frames.handler();
    return [credit, emit](std::span<const uint8_t> bytes) -> Result<void> {
        if (!take_credit(*credit)) return Err(TelemetryError::Io("side tx busy"));
        return emit(bytes);
    };
}

// ---- partial_schema_turns.rs ----

TEST(RoutingSchemaResponseAdmission, RefusedReliableReplayKeepsPriorityAheadOfPartialSchema) {
    ensure_common_test_schema();
    for (ReliableMode mode : {ReliableMode::Ordered, ReliableMode::Unordered}) {
        const DataEndpoint endpoint = register_endpoint("SCHEMA_REPLAY_OWNER");
        const std::string name =
            std::string("SCHEMA_REPLAY_") + (mode == ReliableMode::Ordered ? "Ordered" : "Unordered");
        const DataType ty = register_u32_type(name, endpoint, mode, 16);
        EXPECT_EQ(transport_priority(ty), 16);
        auto now = shared_time(0);
        auto router = Router::new_with_clock(sender_config("GS"), atomic_clock(now));
        auto credit = std::make_shared<std::atomic<size_t>>(1);
        FrameLog frames;
        const RouterSideId side = router->add_side_packed_with_options("RFD", credited(credit, frames), slow_radio_options());
        auto catalog = discovery::build_discovery_schema("GS", 0);
        ASSERT_TRUE(catalog.is_ok());
        EXPECT_TRUE(is_io_err(send_reliable_to_side(*router, side, RouterItem::from_packet(catalog.value()), false)));
        EXPECT_EQ(frames.snapshot()[0][0], side_transport::SIDE_TRANSPORT_KIND_CHUNK);
        ASSERT_TRUE(router->tx_queue_item_with_flags(to_side_packet(side, catalog.value()), true).is_ok());
        const Packet packet = u32_packet(ty, endpoint, "GS", 1, 1);
        const uint64_t id = packet.packet_id();
        {
            EndToEndReliableSent sent;
#if SEDSNET_FEATURE_STD
            sent.completion_epoch = 0;
            sent.pending_type = ty.as_u32();
#endif
            if (mode == ReliableMode::Ordered) sent.ordered_type = ty.as_u32();
            sent.waiting_for_predecessor = false;
            sent.data = RouterItem::from_packet(packet);
            sent.pending_destinations = {{Router::sender_hash("RF"), side}};
            sent.tracked_destinations = true;
            sent.last_send_ms = 0;
            sent.retries = 1;
            sent.queued = false;
            auto boxed = EndToEndReliableSent::try_box(std::move(sent));
            ASSERT_TRUE(boxed.is_ok());
            router->state.lock()->end_to_end_reliable_tx.insert_or_assign(id, std::move(boxed).value());
        }
        ASSERT_TRUE(router->queue_end_to_end_reliable_retransmit(id).is_ok());
        // The original high-priority replay callback is refused. Repeat that
        // refusal before a transport slot opens, as in the captured campaign.
        for (uint64_t tick = 1; tick <= 3; ++tick) {
            now->store(tick, memory_order_relaxed);
            ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
        }
        now->store(4, memory_order_relaxed);
        credit->store(1);
        ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
        {
            const auto captured = frames.snapshot();
            ASSERT_EQ(captured.size(), 2u);
            EXPECT_EQ(frame_type(captured[1]), ty)
                << "a denied replay must retain its service priority for the next ready slot instead of falling "
                   "behind schema chunks";
        }
        EXPECT_EQ(message_priority(ty), 16) << "application schema priority stays unchanged";
        // Resume the same partial catalog, proving the replay did not reset
        // its prefix, transfer identity or chunk order.
        for (uint64_t tick = 5; tick < 500; ++tick) {
            now->store(tick, memory_order_relaxed);
            credit->store(1);
            ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
            if (!router->has_queued_work()) break;
        }
        expect_one_transfer_in_order(chunk_frames(frames.snapshot()));
    }
}

TEST(RoutingSchemaResponseAdmission, RefusedOrdinaryTurnSurvivesUntilAdmissionDuringPartialSchema) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = register_endpoint("SCHEMA_ORDINARY_OWNER");
    const DataType ty = register_u32_type("SCHEMA_ORDINARY_REPORT", endpoint, ReliableMode::None, 0);
    auto now = shared_time(0);
    auto router = Router::new_with_clock(sender_config("RF"), atomic_clock(now));
    auto credit = std::make_shared<std::atomic<size_t>>(1);
    FrameLog frames;
    const RouterSideId side = router->add_side_packed_with_options("RFD", credited(credit, frames), slow_radio_options());
    auto catalog = discovery::build_discovery_schema("RF", 0);
    ASSERT_TRUE(catalog.is_ok());
    EXPECT_TRUE(is_io_err(send_reliable_to_side(*router, side, RouterItem::from_packet(catalog.value()), false)));
    ASSERT_TRUE(router->tx_queue_item_with_flags(to_side_packet(side, catalog.value()), true).is_ok());
    ASSERT_TRUE(router->tx_queue_item_with_flags(to_side_packet(side, u32_packet(ty, endpoint, "RF", 1, 1)), true).is_ok());
    // Refusals and later one-frame opportunities match the fixed-capacity
    // driver: failed attempts cannot use up an ordinary stream's owed turn.
    for (uint64_t tick = 1; tick <= 10; ++tick) {
        now->store(tick, memory_order_relaxed);
        credit->store(tick >= 4 ? 1 : 0);
        ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    }
    auto decoder = Router::make(RouterConfig{});
    const RouterSideId decode_side = decoder->add_side_packed_with_options(
        "trace", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, slow_radio_options());
    bool delivered = false;
    for (const auto& frame : frames.snapshot()) {
        auto canonical = decoder->decode_side_transport_frame(decode_side, frame);
        ASSERT_TRUE(canonical.is_ok());
        if (canonical.value()) {
            auto info = wire_format::peek_frame_info(*canonical.value());
            ASSERT_TRUE(info.is_ok());
            delivered = delivered || info.value().envelope.ty == ty;
        }
    }
    EXPECT_TRUE(delivered) << "ordinary report must reach an actual ready slot before another full schema completes";
    EXPECT_EQ(message_priority(ty), 0);
    for (uint64_t tick = 11; tick < 500; ++tick) {
        now->store(tick, memory_order_relaxed);
        credit->store(1);
        ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
        if (!router->has_queued_work()) break;
    }
    expect_one_transfer_in_order(chunk_frames(frames.snapshot()));
}

TEST(RoutingSchemaResponseAdmission, RefusedTurnCannotOverwriteReentrantSideAdmission) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = register_endpoint("FAIR_REENTRANT_OWNER");
    const DataType ty = register_u32_type("FAIR_REENTRANT_REPORT", endpoint, ReliableMode::None, 0);
    auto now = shared_time(0);
    auto node = Router::new_with_clock(RouterConfig::make({}), atomic_clock(now));
    std::weak_ptr<Router> weak = node;
    auto open = std::make_shared<std::atomic<bool>>(false);
    const RouterSideId low = node->add_side_packed("blocked", [weak, open](std::span<const uint8_t>) -> Result<void> {
        if (open->load(memory_order_relaxed)) return Ok();
        EXPECT_TRUE(weak.lock()->dispatch_tx_queue_with_timeout(0).is_ok());
        return Err(TelemetryError::Io("side tx busy"));
    });
    auto accepted = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId high = node->add_side_packet("other", [accepted](const Packet&) -> Result<void> {
        accepted->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    auto catalog = discovery::build_discovery_schema("RF", 0);
    ASSERT_TRUE(catalog.is_ok());
    ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(high, catalog.value()), true).is_ok());
    ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(low, u32_packet(ty, endpoint, "RF", 1, 1)), true).is_ok());
    node->state.lock()->tx_priority_burst = router::MAX_PRIORITY_BURST;
    ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(accepted->load(memory_order_relaxed), 1u);
    {
        auto st = node->state.lock();
        bool band = false;
        for (const TxQueued& item : st->transmit_queue.iter()) band = band || item.priority == 0;
        EXPECT_TRUE(band) << "refused report retains its original band and owner";
    }
    open->store(true, memory_order_relaxed);
    now->store(1, memory_order_relaxed);
    ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_FALSE(node->has_queued_work());
    EXPECT_EQ(node->state.lock()->tx_priority_burst, 0)
        << "actual radio admission settles the owed turn after the independent side's admission";
}

TEST(RoutingSchemaResponseAdmission, UnrelatedNestedAdmissionDoesNotCreditSelectedDispatch) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = register_endpoint("NESTED_PROGRESS_OWNER");
    const DataType ty = register_u32_type("NESTED_PROGRESS_REPORT", endpoint, ReliableMode::None, 0);
    auto node = Router::make(RouterConfig::make({}));
    auto accepted = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId other = node->add_side_packet("other", [accepted](const Packet&) -> Result<void> {
        accepted->fetch_add(1, memory_order_relaxed);
        return Ok();
    });
    const Packet nested = u32_packet(ty, endpoint, "RF", 1, 1);
    std::weak_ptr<Router> weak = node;
    const RouterSideId blocked =
        node->add_side_packed("blocked", [weak, other, nested](std::span<const uint8_t>) -> Result<void> {
            EXPECT_TRUE(send_reliable_to_side(*weak.lock(), other, RouterItem::from_packet(nested), false).is_ok());
            return Err(TelemetryError::Io("side tx busy"));
        });
    auto catalog = discovery::build_discovery_schema("RF", 0);
    ASSERT_TRUE(catalog.is_ok());
    bool admitted = false;
    EXPECT_TRUE(is_io_err(
        send_reliable_to_side_with_progress(*node, blocked, RouterItem::from_packet(catalog.value()), false, admitted)));
    EXPECT_GT(accepted->load(memory_order_relaxed), 0u);
    EXPECT_FALSE(admitted) << "only the selected callback's successful admission counts, even during reentry";
}

TEST(RoutingSchemaResponseAdmission, RefusedTurnCannotRollBackReentrantClear) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = register_endpoint("FAIR_CLEAR_OWNER");
    const DataType ty = register_u32_type("FAIR_CLEAR_REPORT", endpoint, ReliableMode::None, 0);
    auto node = Router::make(RouterConfig::make({}));
    std::weak_ptr<Router> weak = node;
    const RouterSideId side = node->add_side_packed("blocked", [weak](std::span<const uint8_t>) -> Result<void> {
        weak.lock()->clear_tx_queue();
        return Err(TelemetryError::Io("side tx busy"));
    });
    ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(side, u32_packet(ty, endpoint, "RF", 1, 1)), true).is_ok());
    node->state.lock()->tx_priority_burst = router::MAX_PRIORITY_BURST;
    ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
    auto st = node->state.lock();
    EXPECT_EQ(st->tx_priority_burst, 0);
    EXPECT_EQ(st->transmit_queue.priority_fair_cursor(), UINT8_MAX);
}

TEST(RoutingSchemaResponseAdmission, OnePartialSchemaRequestCompletesWithoutInventingAnotherGeneration) {
    ensure_common_test_schema();
    for (bool packed : {false, true}) {
        auto now = shared_time(1000);
        auto node = Router::new_with_clock(sender_config("SOURCE"), atomic_clock(now));
        auto credit = std::make_shared<std::atomic<size_t>>(1);
        FrameLog frames;
        const RouterSideId side = node->add_side_packed_with_options("slow", credited(credit, frames), slow_radio_options());
        auto request = discovery::build_discovery_schema_request("PEER", 1000);
        ASSERT_TRUE(request.is_ok());
        ASSERT_TRUE(node->learn_discovery_packet(request.value(), side, true).is_ok());
        if (packed) {
            auto st = node->state.lock();
            std::optional<size_t> index;
            size_t i = 0;
            for (const TxQueued& item : st->transmit_queue.iter()) {
                const auto* to_side = item.item.as_to_side();
                if (to_side != nullptr && to_side->data.as_packet() != nullptr &&
                    to_side->data.as_packet()->data_type() == DataType::DISCOVERY_SCHEMA) {
                    index = i;
                    break;
                }
                ++i;
            }
            ASSERT_TRUE(index.has_value());
            const TxQueued old = *st->transmit_queue.get(*index);
            const size_t old_cost = old.byte_cost();
            const auto* to_side = old.item.as_to_side();
            const Packet& p = *to_side->data.as_packet();
            RouterTxItem item = RouterTxItem::ToSide{to_side->src, to_side->dst,
                                                     RouterItem::from_packed(router_bytes(wire_format::pack_packet(p)))};
            const size_t cost = router::sat_add(router::sat_sub(old_cost, p.byte_cost()), item.byte_cost());
            ASSERT_TRUE(st->transmit_queue.update_admitted(*index, cost, [&](TxQueued& entry) { entry.item = item; }).is_ok());
        }
        for (uint64_t tick = 1000; tick < 2000; ++tick) {
            now->store(tick, memory_order_relaxed);
            credit->store(1, memory_order_relaxed);
            ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
            if (!node->has_queued_work()) break;
        }
        EXPECT_FALSE(node->has_queued_work());
        now->store(3000, memory_order_relaxed);
        auto polled = node->poll_schema_response_on_side(side);
        ASSERT_TRUE(polled.is_ok());
        EXPECT_FALSE(polled.value()) << "retained partial IO is a continuation, not a fresh request (packed=" << packed
                                     << ")";
        {
            auto state = node->state.lock();
            EXPECT_FALSE(state->discovery_side_throttle.at(side).schema_response_active());
            EXPECT_FALSE(state->discovery_side_throttle.at(side).schema_response_pending());
        }
        auto decoder = Router::make(RouterConfig{});
        const RouterSideId rx = decoder->add_side_packed_with_options(
            "trace", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, slow_radio_options());
        size_t catalogs = 0;
        for (const auto& frame : frames.snapshot()) {
            auto bytes = decoder->decode_side_transport_frame(rx, frame);
            ASSERT_TRUE(bytes.is_ok());
            if (bytes.value()) catalogs += frame_type(*bytes.value()) == DataType::DISCOVERY_SCHEMA ? 1 : 0;
        }
        EXPECT_EQ(catalogs, 1u);
        auto restart = discovery::build_discovery_schema_request("PEER", 3001);
        ASSERT_TRUE(restart.is_ok());
        now->store(3001, memory_order_relaxed);
        ASSERT_TRUE(node->learn_discovery_packet(restart.value(), side, true).is_ok());
        EXPECT_TRUE(node->state.lock()->discovery_side_throttle.at(side).schema_response_active())
            << "a genuine restart still gets a fresh generation";
    }
}

TEST(RoutingSchemaResponseAdmission, OwedRadioProgressSurvivesContinuouslyReadyReentrantMetadata) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = register_endpoint("SUSTAINED_RADIO_OWNER");
    const DataType ty = register_u32_type("SUSTAINED_RADIO_REPORT", endpoint, ReliableMode::None, 0);
    auto now = shared_time(0);
    auto node = Router::new_with_clock(RouterConfig::make({}), atomic_clock(now));
    auto metadata = discovery::build_discovery_topology_request("METADATA", 0);
    ASSERT_TRUE(metadata.is_ok());
    const Packet refill = metadata.value();
    std::weak_ptr<Router> weak = node;
    auto fill_side = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId high =
        node->add_side_packet("ready", [count, now, weak, fill_side, refill](const Packet&) -> Result<void> {
            count->fetch_add(1, memory_order_relaxed);
            now->fetch_add(1, memory_order_relaxed);
            EXPECT_TRUE(weak.lock()
                            ->tx_queue_item_with_flags(to_side_packet(fill_side->load(memory_order_relaxed), refill), true)
                            .is_ok());
            return Ok();
        });
    fill_side->store(high, memory_order_relaxed);
    auto delivered = std::make_shared<std::atomic<uint64_t>>(UINT64_MAX);
    const RouterSideId radio =
        node->add_side_packed("periodic", [now, delivered, weak](std::span<const uint8_t>) -> Result<void> {
            const uint64_t at = now->load(memory_order_relaxed);
            if (at != 0 && at % 40 == 0) {
                delivered->store(at, memory_order_relaxed);
                now->fetch_add(1, memory_order_relaxed);
                return Ok();
            }
            // Another side settles a real metadata admission during each
            // refusal; it must not erase this radio's owed service band.
            EXPECT_TRUE(weak.lock()->dispatch_tx_queue_with_timeout(1).is_ok());
            return Err(TelemetryError::Io("side tx busy"));
        });
    ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(high, metadata.value()), true).is_ok());
    ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(radio, u32_packet(ty, endpoint, "RF", 1, 1)), true).is_ok());
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(1).is_ok());
        EXPECT_LE(node->state.lock()->transmit_queue.len(), 2u);
        if (delivered->load(memory_order_relaxed) != UINT64_MAX) break;
    }
    EXPECT_EQ(delivered->load(memory_order_relaxed), 40u)
        << "first ready40ms radio slot must survive independent metadata admissions";
    EXPECT_GE(count->load(memory_order_relaxed), 40u);
    EXPECT_EQ(message_priority(ty), 0);
}

TEST(RoutingSchemaResponseAdmission, LostPartialSchemaOwnerCanRecoverAfterClearEvictionOrReadmissionFailure) {
    ensure_common_test_schema();
    for (std::string_view loss : {"clear", "eviction", "readmission", "policy"}) {
        auto now = shared_time(1000);
        auto node = Router::new_with_clock(RouterConfig::make({}), atomic_clock(now));
        auto credit = std::make_shared<std::atomic<size_t>>(1);
        auto chunks = std::make_shared<std::atomic<size_t>>(0);
        const RouterSideId side = node->add_side_packed_with_options(
            "slow",
            [credit, chunks](std::span<const uint8_t> bytes) -> Result<void> {
                if (!take_credit(*credit)) return Err(TelemetryError::Io("side tx busy"));
                if (!bytes.empty() && bytes.front() == 0x61) chunks->fetch_add(1, memory_order_relaxed);
                return Ok();
            },
            slow_radio_options());
        auto request = discovery::build_discovery_schema_request("PEER", 1000);
        ASSERT_TRUE(request.is_ok());
        ASSERT_TRUE(node->learn_discovery_packet(request.value(), side, true).is_ok());
        for (uint64_t tick = 1000; tick < 1100; ++tick) {
            now->store(tick, memory_order_relaxed);
            credit->store(1, memory_order_relaxed);
            ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
            if (chunks->load(memory_order_relaxed) > 0) break;
        }
        ASSERT_GT(chunks->load(memory_order_relaxed), 0u);
        const uint64_t original = node->state.lock()->discovery_side_throttle.at(side).schema_response_packet_id;
        EXPECT_TRUE(node->state.lock()->discovery_side_throttle.at(side).schema_response_active());
        if (loss == "clear") {
            node->clear_tx_queue();
        } else if (loss == "eviction") {
            EXPECT_TRUE(node->state.lock()->pop_shared_queue_item(RouterQueueKind::Transmit));
        } else if (loss == "policy") {
            ASSERT_TRUE(node->set_typed_route(std::nullopt, DataType::DISCOVERY_SCHEMA, side, false).is_ok());
            now->fetch_add(1, memory_order_relaxed);
            credit->store(0, memory_order_relaxed);
            ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_ok());
        } else {
            const size_t budget = node->state.lock()->memory.max_queue_budget;
            node->state.lock()->memory.max_queue_budget = 1;
            now->fetch_add(1, memory_order_relaxed);
            credit->store(0, memory_order_relaxed);
            EXPECT_TRUE(node->dispatch_tx_queue_with_timeout(0).is_err());
            node->state.lock()->memory.max_queue_budget = budget;
        }
        {
            auto st = node->state.lock();
            const auto& state = st->discovery_side_throttle.at(side);
            if (loss == "clear") {
                EXPECT_FALSE(state.schema_response_active());
                EXPECT_TRUE(state.schema_response_pending()) << "explicit clear requests a fresh prefix";
            } else {
                EXPECT_TRUE(state.schema_response_active());
                EXPECT_EQ(state.schema_response_phase, SchemaResponsePhase::CatalogWaiting)
                    << "quota/policy retirement preserves the already admitted prefix: " << loss;
                EXPECT_EQ(state.schema_response_packet_id, 0u);
            }
        }
        if (loss == "policy") {
            ASSERT_TRUE(node->set_typed_route(std::nullopt, DataType::DISCOVERY_SCHEMA, side, true).is_ok());
        }
        now->store(3000, memory_order_relaxed);
        credit->store(0, memory_order_relaxed);
        auto polled = node->poll_schema_response_on_side(side);
        ASSERT_TRUE(polled.is_ok());
        EXPECT_TRUE(polled.value()) << "restart after " << loss;
        auto st = node->state.lock();
        const auto& state = st->discovery_side_throttle.at(side);
        EXPECT_TRUE(state.schema_response_active());
        EXPECT_NE(state.schema_response_packet_id, original);
    }
}

// ---- response_queue.rs ----

TEST(RoutingSchemaResponseAdmission, FullGeneralTransportDoesNotHideAFreeReceiptSlot) {
    ensure_common_test_schema();
    auto now = shared_time(0);
    auto node = Router::new_with_clock(sender_config("RESERVE_RF"), atomic_clock(now));
    auto general_credit = std::make_shared<std::atomic<size_t>>(1);
    auto receipt_at = std::make_shared<std::atomic<uint64_t>>(UINT64_MAX);
    FrameLog frames;
    auto capture = frames.handler();
    const RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(128).with_point_to_point();
    const RouterSideId side = node->add_side_packed_with_priority_and_options(
        "finite-transport",
        [now, general_credit, receipt_at, capture](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
            // A C callback consumes the complete cooperative worker budget.
            // The next worker turn arrives after the one-millisecond retry
            // delay.
            const uint64_t tick = now->fetch_add(1, memory_order_relaxed);
            if (priority == 255) {
                if (tick < 40) return Err(TelemetryError::Io("side tx busy"));
                receipt_at->store(tick, memory_order_relaxed);
            } else if (!take_credit(*general_credit)) {
                return Err(TelemetryError::Io("side tx busy"));
            }
            return capture(bytes);
        },
        options);
    // Use a fixed, valid catalog so other tests' process-wide registrations
    // cannot change the fragment count or this transport-pressure fixture.
    static const std::string description =
        "A bounded catalog tests fragmentation across a blocked general partition. "
        "A bounded catalog tests fragmentation across a blocked general partition. "
        "A bounded catalog tests fragmentation across a blocked general partition. "
        "A bounded catalog tests fragmentation across a blocked general partition. ";
    config::RuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.push_back(config::EndpointDefinition{DataEndpoint(230), "INDEPENDENT_SCHEMA", description, false});
    auto catalog = discovery::build_discovery_schema_from_snapshot("RESERVE_RF", 0, snapshot);
    ASSERT_TRUE(catalog.is_ok());
    // Start a real SDT transfer and retain its accepted prefix across refusals.
    EXPECT_TRUE(is_io_err(send_reliable_to_side(*node, side, RouterItem::from_packet(catalog.value()), false)));
    auto receipt = Packet::new_with_wire_contract(
        DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(), "E2EACK:FC", 1, 1,
        arc_bytes(le_bytes_u64(42)), std::nullopt,
        SharedSlice<uint64_t>::copy_from({Router::sender_hash("FC"), Router::sender_hash("GS")}));
    ASSERT_TRUE(receipt.is_ok());
    for (const Packet& packet : {catalog.value(), receipt.value()}) {
        ASSERT_TRUE(node->tx_queue_item_with_flags(to_side_packet(side, packet), true).is_ok());
    }
    node->state.lock()->tx_priority_burst = router::MAX_PRIORITY_BURST;
    for (uint64_t tick = 4; tick < 240; tick += 2) {
        now->store(tick, memory_order_relaxed);
        general_credit->store(tick >= 100 ? 1 : 0, memory_order_relaxed);
        ASSERT_TRUE(node->dispatch_tx_queue_with_timeout(1).is_ok());
        if (!node->has_queued_work()) break;
    }
    EXPECT_LE(receipt_at->load(memory_order_relaxed), 42u)
        << "receipt missed free reserved capacity until " << receipt_at->load(memory_order_relaxed) << "ms";
    EXPECT_FALSE(node->has_queued_work()) << "schema must also finish after general capacity returns";
    auto decoder = Router::make(RouterConfig{});
    const RouterSideId decode_side = decoder->add_side_packed_with_options(
        "decode", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options);
    std::vector<uint64_t> ids;
    for (const auto& frame : frames.snapshot()) {
        auto canonical = decoder->decode_side_transport_frame(decode_side, frame);
        ASSERT_TRUE(canonical.is_ok());
        if (canonical.value()) {
            auto p = wire_format::unpack_packet(*canonical.value());
            ASSERT_TRUE(p.is_ok());
            ids.push_back(p.value().packet_id());
        }
    }
    EXPECT_EQ(ids, (std::vector<uint64_t>{receipt.value().packet_id(), catalog.value().packet_id()}))
        << "receipt bypass must preserve the complete schema transfer and both packet identities";
}

TEST(RoutingSchemaResponseAdmission, SchemaRequestCaptureBurstHasOneActiveAndOnePendingResponse) {
    ensure_common_test_schema();
    auto now = shared_time(1966);
    auto router = Router::new_with_clock(RouterConfig{}.with_sender("DAQ_CAPTURE"), atomic_clock(now));
    auto sent = std::make_shared<std::pair<std::mutex, std::vector<uint64_t>>>();
    auto link = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    std::weak_ptr<Router> weak = router;
    const RouterSideId side = router->add_side_packet("CAN", [sent, link, weak, now](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_SCHEMA) {
            bool first;
            {
                std::lock_guard<std::mutex> lock(sent->first);
                sent->second.push_back(pkt.packet_id());
                first = sent->second.size() == 1;
            }
            if (first) {
                // Second captured request arrives while the first catalog is
                // active. Its callback then completes at 2054 ms.
                now->store(1967);
                auto request = discovery::build_discovery_schema_request("RF", 1967);
                EXPECT_TRUE(request.is_ok());
                EXPECT_TRUE(weak.lock()->learn_discovery_packet(request.value(), link->load(), true).is_ok());
                now->store(2054);
            }
        }
        return Ok();
    });
    link->store(side);
    auto count = [&] {
        std::lock_guard<std::mutex> lock(sent->first);
        return sent->second.size();
    };
    auto request = discovery::build_discovery_schema_request("FC", 1966);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    // Third captured request lands just after that 88 ms transmission.
    now->store(2059);
    request = discovery::build_discovery_schema_request("RF", 2059);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count(), 1u) << "later requests wait for one fresh generation";
    now->store(2216);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(count(), 2u) << "startup burst must retain only one fresh pending generation";
}

TEST(RoutingSchemaResponseAdmission, SchemaResponseFailuresRetainPendingWithoutGrowingTheQueue) {
    ensure_common_test_schema();
    auto now = shared_time(1000);
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(now));
    auto refuse = std::make_shared<std::atomic<bool>>(true);
    PacketLog sent;
    auto capture = sent.handler();
    const RouterSideId side = router->add_side_packet("CAN", [refuse, capture](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_SCHEMA) {
            if (refuse->load()) return Err(TelemetryError::BadArg());
            return capture(pkt);
        }
        return Ok();
    });
    auto request = discovery::build_discovery_schema_request("PEER", 1);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
    EXPECT_TRUE(router->drain_queues_with_timeout(0).is_err());
    for (uint64_t tick = 1001; tick < 1250; ++tick) {
        now->store(tick);
        ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
        EXPECT_LE(router->state.lock()->transmit_queue.len(), 1u);
    }
    EXPECT_TRUE(router->state.lock()->discovery_side_throttle.at(side).schema_response_pending());
    // The eventual generation is rebuilt from the current catalog, not a
    // retained clone made before this late schema registration.
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto ty = config::register_data_type_with_description(
        "COALESCED_LATE_CATALOG", "pending response must see this entry",
        MessageElement::Dynamic(MessageDataType::UInt32, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
        ReliableMode::None, 16);
    ASSERT_TRUE(ty.is_ok());
    refuse->store(false);
    now->store(1250);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    {
        const auto packets = sent.snapshot();
        ASSERT_EQ(packets.size(), 1u);
        const auto payload = packets[0].payload();
        const std::string_view needle = "COALESCED_LATE_CATALOG";
        const bool found = std::search(payload.begin(), payload.end(), needle.begin(), needle.end()) != payload.end();
        EXPECT_TRUE(found) << "fresh schema " << ty.value().as_u32() << " missing";
    }
    EXPECT_FALSE(router->state.lock()->discovery_side_throttle.at(side).schema_response_pending());
    // A peer restarting after the old response gets another full response.
    now->store(1500);
    ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(sent.snapshot().size(), 2u);
}

TEST(RoutingSchemaResponseAdmission, SchemaResponsePartialFragmentsSurviveBurstsAndRefreshOnlyAtStart) {
    ensure_common_test_schema();
    auto now = shared_time(1000);
    auto allowance = std::make_shared<std::atomic<size_t>>(0);
    FrameLog frames;
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(now));
    const RouterSideId side = router->add_side_packed_with_options(
        "CAN", credited(allowance, frames), RouterSideOptions{}.with_small_packet_transport(128).with_point_to_point());
    auto request = discovery::build_discovery_schema_request("PEER", 1);
    ASSERT_TRUE(request.is_ok());
    router->state.lock()->side_transport.at(side)->tx_compact_uses.insert_or_assign(99, 7);
    ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
    EXPECT_EQ(router->state.lock()->side_transport.at(side)->tx_compact_uses.at(99), UINT8_MAX);
    std::optional<Packet> packet;
    {
        auto st = router->state.lock();
        for (const TxQueued& entry : st->transmit_queue.iter()) {
            const auto* to_side = entry.item.as_to_side();
            if (to_side != nullptr && to_side->data.as_packet() != nullptr &&
                to_side->data.as_packet()->data_type() == DataType::DISCOVERY_SCHEMA) {
                packet = *to_side->data.as_packet();
                break;
            }
        }
    }
    ASSERT_TRUE(packet.has_value());
    // Queue admission starts one generation, refreshing headers immediately.
    // Actual TX begins later; requests/retries must not refresh it again.
    router->state.lock()->side_transport.at(side)->tx_compact_uses.insert_or_assign(99, 11);
    now->store(1200);
    bool complete = false;
    for (uint64_t tick = 1200; tick < 2200; ++tick) {
        now->store(tick);
        allowance->store(1);
        Result<void> result = send_reliable_to_side(*router, side, RouterItem::from_packet(*packet), false);
        {
            auto st = router->state.lock();
            auto& uses = st->side_transport.at(side)->tx_compact_uses;
            if (tick == 1200) {
                EXPECT_EQ(uses.at(99), UINT8_MAX);
                uses.insert_or_assign(99, 11);
            } else {
                EXPECT_EQ(uses.at(99), 11);
            }
        }
        ASSERT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_ok());
        EXPECT_EQ(router->state.lock()->side_transport.at(side)->tx_compact_uses.at(99), 11)
            << "requests cannot reset a partial transfer's templates";
        if (result.is_ok()) {
            complete = true;
            break;
        }
        ASSERT_EQ(result.error().kind(), TelemetryError::Kind::Io) << result.error().to_string();
    }
    EXPECT_TRUE(complete);
    {
        const auto received = frames.snapshot();
        ASSERT_GT(received.size(), 1u);
        auto first = test::test_parse_chunk_frame(received[0]);
        ASSERT_TRUE(first.has_value());
        for (size_t index = 0; index < received.size(); ++index) {
            auto parsed = test::test_parse_chunk_frame(received[index]);
            ASSERT_TRUE(parsed.has_value());
            EXPECT_EQ(std::get<0>(*parsed), std::get<0>(*first));
            EXPECT_EQ(static_cast<size_t>(std::get<1>(*parsed)), index);
        }
    }
    // The production queue retains this exact owner through partial IO.
    // Remove it as dispatch would after completion, then serve the pending
    // restart response at the actual start+250 ms (not admission+250 ms).
    router->state.lock()->transmit_queue.clear();
    now->store(1449);
    auto polled = router->poll_schema_response_on_side(side);
    ASSERT_TRUE(polled.is_ok());
    EXPECT_FALSE(polled.value());
    now->store(1450);
    polled = router->poll_schema_response_on_side(side);
    ASSERT_TRUE(polled.is_ok());
    EXPECT_TRUE(polled.value());
    auto st = router->state.lock();
    EXPECT_NE(st->discovery_side_throttle.at(side).schema_response_packet_id, packet->packet_id());
    EXPECT_EQ(st->side_transport.at(side)->tx_compact_uses.at(99), UINT8_MAX)
        << "a fresh pending generation refreshes headers for a restarting peer";
}

TEST(RoutingSchemaResponseAdmission, SchemaResponseQueueAdmissionFailureIsRetried) {
    ensure_common_test_schema();
    auto now = shared_time(1000);
    auto router = Router::new_with_clock(RouterConfig{}, atomic_clock(now));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = router->add_side_packet("CAN", [sent](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_SCHEMA) sent->fetch_add(1);
        return Ok();
    });
    const size_t original_budget = router->state.lock()->memory.max_queue_budget;
    router->state.lock()->memory.max_queue_budget = 1;
    auto request = discovery::build_discovery_schema_request("PEER", 1);
    ASSERT_TRUE(request.is_ok());
    EXPECT_TRUE(router->learn_discovery_packet(request.value(), side, true).is_err());
    EXPECT_TRUE(router->state.lock()->discovery_side_throttle.at(side).schema_response_pending());
    router->state.lock()->memory.max_queue_budget = original_budget;
    now->store(1250);
    ASSERT_TRUE(router->poll_discovery().is_ok());
    ASSERT_TRUE(router->drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(sent->load(), 1u);
}

std::vector<router::SharedBytes> collect(Result<side_transport::SideTransportFrames> frames) {
    if (frames.is_err()) std::abort();
    std::vector<router::SharedBytes> out;
    while (auto frame = frames.value().next()) out.push_back(std::move(*frame));
    return out;
}

TEST(RoutingSchemaResponseAdmission, CoalescedRestartsReceiveFullHeadersAfterPendingDispatch) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    auto ty = config::register_data_type_with_description(
        "COALESCED_RESTART_APP", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 1);
    ASSERT_TRUE(ty.is_ok());
    auto application_r = Packet::make(ty.value(), std::span<const DataEndpoint>(&ep, 1), "DAQ", 1970, arc_bytes({42}));
    ASSERT_TRUE(application_r.is_ok());
    const Packet application = application_r.value();
    auto app_bytes = [&] { return router_bytes(wire_format::pack_packet(application)); };
    auto now = shared_time(1966);
    auto tx = Router::new_with_clock(RouterConfig{}.with_sender("DAQ"), atomic_clock(now));
    const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(0).with_point_to_point();
    auto side_index = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    std::weak_ptr<Router> weak = tx;
    auto schemas = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = tx->add_side_packet_with_options(
        "CAN",
        [weak, side_index, now, schemas, opts, application](const Packet& pkt) -> Result<void> {
            if (pkt.data_type() == DataType::DISCOVERY_SCHEMA && schemas->fetch_add(1) == 0) {
                auto node = weak.lock();
                const RouterSideId side = side_index->load();
                now->store(1967);
                auto request = discovery::build_discovery_schema_request("B", 1967);
                EXPECT_TRUE(request.is_ok());
                EXPECT_TRUE(node->learn_discovery_packet(request.value(), side, true).is_ok());
                // This full application header reaches B, before C restarts.
                now->store(1970);
                auto frames = collect(node->encode_side_transport_frames(
                    side, opts, router_bytes(wire_format::pack_packet(application))));
                EXPECT_EQ(std::span<const uint8_t>(frames[0])[0], side_transport::SIDE_TRANSPORT_KIND_FULL);
                now->store(2054);
            }
            return Ok();
        },
        opts);
    side_index->store(side);
    // Warm the template before A requests its fresh response generation.
    (void)collect(tx->encode_side_transport_frames(side, opts, app_bytes()));
    auto request = discovery::build_discovery_schema_request("A", 1966);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(tx->learn_discovery_packet(request.value(), side, true).is_ok());
    ASSERT_TRUE(tx->drain_queues_with_timeout(0).is_ok());
    now->store(2059);
    request = discovery::build_discovery_schema_request("C", 2059);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(tx->learn_discovery_packet(request.value(), side, true).is_ok());
    auto restarted = Router::make(RouterConfig{});
    const RouterSideId rx_side = restarted->add_side_packed_with_options(
        "CAN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    auto before = collect(tx->encode_side_transport_frames(side, opts, app_bytes()));
    EXPECT_NE(std::span<const uint8_t>(before[0])[0], side_transport::SIDE_TRANSPORT_KIND_FULL);
    {
        auto decoded = restarted->decode_side_transport_frame(rx_side, before[0]);
        EXPECT_FALSE(decoded.is_ok() && decoded.value().has_value()) << "fixture peer really missed the old prefix";
    }
    now->store(2216);
    ASSERT_TRUE(tx->poll_schema_response_on_side(side).is_ok());
    ASSERT_TRUE(tx->drain_queues_with_timeout(0).is_ok());
    auto after = collect(tx->encode_side_transport_frames(side, opts, app_bytes()));
    EXPECT_EQ(std::span<const uint8_t>(after[0])[0], side_transport::SIDE_TRANSPORT_KIND_FULL);
    {
        auto decoded = restarted->decode_side_transport_frame(rx_side, after[0]);
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_TRUE(decoded.value().has_value());
    }
    EXPECT_EQ(schemas->load(), 2u);

    // Stronger queue-delay case: a later generation is admitted, an
    // application consumes its immediate refresh, then another receiver
    // restarts before TX.
    now->store(2466);
    request = discovery::build_discovery_schema_request("D", 2466);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(tx->learn_discovery_packet(request.value(), side, true).is_ok());
    (void)collect(tx->encode_side_transport_frames(side, opts, app_bytes()));
    now->store(2467);
    request = discovery::build_discovery_schema_request("E", 2467);
    ASSERT_TRUE(request.is_ok());
    ASSERT_TRUE(tx->learn_discovery_packet(request.value(), side, true).is_ok());
    auto late = Router::make(RouterConfig{});
    const RouterSideId late_side = late->add_side_packed_with_options(
        "CAN", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    now->store(2470);
    ASSERT_TRUE(tx->drain_queues_with_timeout(0).is_ok());
    after = collect(tx->encode_side_transport_frames(side, opts, app_bytes()));
    EXPECT_EQ(std::span<const uint8_t>(after[0])[0], side_transport::SIDE_TRANSPORT_KIND_FULL);
    auto decoded = late->decode_side_transport_frame(late_side, after[0]);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_TRUE(decoded.value().has_value());
}

}  // namespace
}  // namespace sedsnet::routing_test
#endif  // SEDSNET_FEATURE_STD
