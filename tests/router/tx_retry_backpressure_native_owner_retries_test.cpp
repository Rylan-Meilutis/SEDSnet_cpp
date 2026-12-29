// Port of upstream src/tests/retry_backpressure_native/owner_retries.rs:
// retry ownership under backpressure, child slots and receipt replay.
#include "tx_retry_backpressure_native_support.hpp"

#include <cstdio>

// Upstream: `#[cfg(all(test, feature = "std"))]` (the parent module).
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::retry_native;

std::unique_ptr<Clock> fixed(uint64_t t) {
    return make_fn_clock([t] { return t; });
}

TEST(TxRetryBackpressureNativeOwnerRetries, BlockedSideKeepsOneOwnerWithoutMintingE2eRetryCopies) {
    Fixture f = setup("RETRY_BOUNDED_NATIVE");
    f.mode->store(0);
    publish(f);
    EXPECT_EQ(owned_count(f), 1u);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    for (uint64_t tick = 1; tick <= 8; ++tick) {
        f.now->store(tick * interval);
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
        ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
        std::fprintf(stderr, "tick=%llu queue=%zu calls=%zu\n", static_cast<unsigned long long>(tick), owned_count(f),
                     f.calls->load());
    }
    EXPECT_EQ(owned_count(f), 1u) << "one accepted side-owned retry must suppress new copies while WouldBlock";
    EXPECT_EQ(f.router->state.lock()->end_to_end_reliable_tx.size(), 1u);
}

TEST(TxRetryBackpressureNativeOwnerRetries, AcceptedAfterBackpressureGetsARealPostAdmissionRetryInterval) {
    Fixture f = setup("RETRY_POST_WRITE_NATIVE");
    f.mode->store(0);
    publish(f);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    f.now->store(interval * 3);
    f.mode->store(1);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(owned_count(f), 0u);
    EXPECT_EQ(frame_count(f.frames), 1u) << "first admitted retry must not immediately mint a second write";
    const size_t before = f.calls->load();
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(f.calls->load(), before)
        << "admission must restart timer, rather than immediately duplicate just-written work";
    f.now->store(interval * 4);
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_GT(f.calls->load(), before) << "genuine lost/absent receipt still retries";
}

TEST(TxRetryBackpressureNativeOwnerRetries, LostFirstWriteStillRetriesAndDeliversWithRealReceipt) {
    Fixture f = setup("RETRY_FIRST_LOST_NATIVE");
    f.mode->store(2);
    publish(f);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    EXPECT_EQ(frame_count(f.frames), 0u);
    f.mode->store(1);
    f.now->store(interval);
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(frame_count(f.frames), 1u);
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(f.ep, [delivered](const Packet&) -> Result<void> {
        delivered->fetch_add(1);
        return Ok();
    });
    auto receiver = Router::new_with_clock(RouterConfig::make({handler}).with_sender("FC"), fixed(interval));
    Frames acks = new_frames();
    const RouterSideId side = receiver->add_side_packed("return", [acks](std::span<const uint8_t> w) -> Result<void> {
        push_frame(acks, w);
        return Ok();
    });
    for (const Bytes& wire : snapshot(f.frames)) ASSERT_TRUE(receiver->rx_packed_from_side(wire, side).is_ok());
    ASSERT_TRUE(receiver->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(delivered->load(), 1u);
    for (const Bytes& wire : snapshot(acks)) ASSERT_TRUE(f.router->rx_packed_from_side(wire, f.side).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(f.router->state.lock()->end_to_end_reliable_tx.size(), 0u) << "actual owner receipt retires pending command";
}

TEST(TxRetryBackpressureNativeOwnerRetries, BlockedRadioDoesNotSuppressGenuineRetryOnAnotherDestination) {
    auto ep1_r = config::register_endpoint("RETRY_SPLIT_RADIO", false);
    auto ep2_r = config::register_endpoint("RETRY_SPLIT_WIRED", false);
    ASSERT_TRUE(ep1_r.is_ok() && ep2_r.is_ok());
    const DataEndpoint ep1 = ep1_r.value();
    const DataEndpoint ep2 = ep2_r.value();
    const DataEndpoint eps[] = {ep1, ep2};
    auto ty_r = config::register_data_type("RETRY_SPLIT_CONTROL",
                                           MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                                           ReliableMode::Ordered, 255);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router =
        Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), sedsnet::test::reliable::manual_clock(now));
    auto radio = std::make_shared<std::atomic<size_t>>(0);
    auto wired = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId a =
        router->add_side_packed("blocked-radio", [ty, radio](std::span<const uint8_t> raw) -> Result<void> {
            auto f = wire_format::peek_frame_info(raw);
            if (f.is_ok() && f.value().envelope.ty == ty) {
                radio->fetch_add(1);
                return TelemetryError::Io("side tx busy");
            }
            return Ok();
        });
    const RouterSideId b = router->add_side_packed("accepted-but-first-lost-wired",
                                                   [ty, wired](std::span<const uint8_t> raw) -> Result<void> {
                                                       auto f = wire_format::peek_frame_info(raw);
                                                       if (f.is_ok() && f.value().envelope.ty == ty) wired->fetch_add(1);
                                                       return Ok();
                                                   });
    const std::tuple<RouterSideId, const char*, DataEndpoint> links[] = {{a, "FC", ep1}, {b, "VB", ep2}};
    for (const auto& [side, sender, ep] : links) ASSERT_TRUE(router->rx_from_side(topology_of(sender, ep), side).is_ok());
    router->clear_tx_queue();
    auto packet = Packet::make(ty, eps, "GS", 1, one_byte(1));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(router->tx(std::move(packet).value()).is_ok());
    {
        auto st = router->state.lock();
        ASSERT_FALSE(st->end_to_end_reliable_tx.empty());
        EXPECT_EQ(st->end_to_end_reliable_tx.begin()->second->pending_destinations.size(), 2u);
    }
    EXPECT_EQ(radio->load(), 1u);
    EXPECT_EQ(wired->load(), 1u);
    now->store(config::runtime_reliable_retransmit_ms());
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*router).is_ok());
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(radio->load(), 2u) << "retry existing blocked owner only, not a second encoded copy";
    EXPECT_EQ(wired->load(), 2u) << "independent accepted/lost destination still gets its genuine retry";
}

TEST(TxRetryBackpressureNativeOwnerRetries, ReentrantTimeoutDuringInitialAndClaimedChildCallbacksCannotMintCopy) {
    const auto [ep, ty] = schema(false);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router =
        Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), sedsnet::test::reliable::manual_clock(now));
    std::weak_ptr<Router> weak = router;
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    const DataType frame_ty = ty;
    const RouterSideId side =
        router->add_side_packed("radio", [frame_ty, weak, now, calls](std::span<const uint8_t> raw) -> Result<void> {
            auto f = wire_format::peek_frame_info(raw);
            if (f.is_ok() && f.value().envelope.ty == frame_ty) {
                const size_t n = calls->fetch_add(1) + 1;
                now->store(n * config::runtime_reliable_retransmit_ms() * 3);
                auto router = weak.lock();
                if (!router) std::abort();  // weak.upgrade().unwrap()
                if (process_end_to_end_reliable_timeouts(*router).is_err()) std::abort();  // .unwrap()
                bool replay = false;
                {
                    auto st = router->state.lock();
                    for (const TxQueued& q : st->transmit_queue.iter()) {
                        replay = replay || std::holds_alternative<RouterTxItem::EndToEndReplay>(q.item.v);
                    }
                }
                EXPECT_FALSE(replay) << "in-flight lease must remain visible to reentrant timers";
                return TelemetryError::Io("side tx busy");
            }
            return Ok();
        });
    ASSERT_TRUE(router->rx_from_side(topology_of("FC", ep), side).is_ok());
    router->clear_tx_queue();
    const DataEndpoint eps[] = {ep};
    auto packet = Packet::make(ty, eps, "GS", 1, one_byte(1));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(router->tx(std::move(packet).value()).is_ok());
    EXPECT_EQ(calls->load(), 1u);
    now->fetch_add(1);
    for (int i = 0; i < 8; ++i) {
        if (calls->load() >= 2) break;
        std::optional<TxWork> work = Router::pop_transmit_queue_locked(*router->state.lock(), now->load(), false);
        ASSERT_TRUE(work.has_value());
        ASSERT_TRUE(router->dispatch_queued_item(std::move(*work)).is_ok());
    }
    EXPECT_EQ(calls->load(), 2u);
    EXPECT_EQ(child_count(*router), 1u);
}

TEST(TxRetryBackpressureNativeOwnerRetries, ChildRetryReusesExistingSlotAtExactSharedAndQueueBudget) {
    Fixture f = setup("RETRY_EXACT_BUDGET");
    f.mode->store(0);
    publish(f);
    {
        auto st = f.router->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    for (uint64_t tick = 1; tick <= 12; ++tick) {
        f.now->store(tick * config::runtime_reliable_retransmit_ms());
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
        ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
        ASSERT_EQ(owned_count(f), 1u) << "tick " << tick;
    }
}

/// Index and copy of the first end-to-end child in the transmit queue.
std::pair<size_t, TxQueued> first_child(const Router& router) {
    auto st = router.state.lock();
    size_t index = 0;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        if ((q.disposable & TX_E2E_CHILD) != 0) return {index, q};
        ++index;
    }
    std::abort();  // .unwrap()
}

TEST(TxRetryBackpressureNativeOwnerRetries, OpaqueChildFaultInjectionUsesParentMetadataWithoutPayloadInspection) {
    Fixture f = setup("RETRY_OPAQUE_KEY");
    f.mode->store(0);
    publish(f);
    // Force an opaque owned payload: timer correlation must use cached parent,
    // not inspect/decompress/hash child data. Restore original before actual send.
    const TxQueued original = first_child(*f.router).second;
    // Use a different-cost admitted replacement while preserving its parent tag.
    {
        TxQueued opaque = original;
        if (auto* to_side = opaque.item.as_to_side()) {
            to_side->data = RouterItem::from_packed(shared_bytes::convert<SharedBytes>(one_byte(0x11)));
        }
        const size_t cost = opaque.byte_cost();
        const size_t index = first_child(*f.router).first;
        auto st = f.router->state.lock();
        ASSERT_TRUE(st->transmit_queue.update_admitted(index, cost, [&](TxQueued& q) { q = opaque; }).is_ok());
    }
    for (uint64_t tick = 1; tick <= 6; ++tick) {
        f.now->store(tick * config::runtime_reliable_retransmit_ms());
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
        ASSERT_EQ(child_count(*f.router), 1u) << "tick " << tick;
    }
    {
        const size_t cost = original.byte_cost();
        const size_t index = first_child(*f.router).first;
        auto st = f.router->state.lock();
        ASSERT_TRUE(st->transmit_queue.update_admitted(index, cost, [&](TxQueued& q) { q = original; }).is_ok());
    }
    f.mode->store(1);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(frame_count(f.frames), 1u);
}

TEST(TxRetryBackpressureNativeOwnerRetries, PartialSdtHistoryResumesOnceWithOneParentOwnedSlot) {
    const auto [ep, ty] = schema(true);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router =
        Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), sedsnet::test::reliable::manual_clock(now));
    auto quota = std::make_shared<std::atomic<size_t>>(1000);
    Frames wires = new_frames();
    auto chunk_calls = std::make_shared<std::atomic<size_t>>(0);
    RouterSideOptions options;
    options.reliable_enabled = false;
    options.header_template_enabled = false;
    options.max_frame_bytes = 64;
    const RouterSideId side = router->add_side_packed_with_options(
        "radio",
        [quota, wires, chunk_calls](std::span<const uint8_t> raw) -> Result<void> {
            if (!raw.empty() && raw[0] == side_transport::SIDE_TRANSPORT_KIND_CHUNK) {
                chunk_calls->fetch_add(1);
                // `try_update(.., |x| x.checked_sub(1))`.
                size_t x = quota->load();
                for (;;) {
                    if (x == 0) return TelemetryError::Io("side tx busy");
                    if (quota->compare_exchange_weak(x, x - 1)) break;
                }
            }
            push_frame(wires, raw);
            return Ok();
        },
        options);
    ASSERT_TRUE(router->rx_from_side(topology_of("FC", ep), side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    router->clear_tx_queue();
    drain(wires);
    chunk_calls->store(0);
    quota->store(1);
    std::vector<uint8_t> bytes(512);
    for (size_t x = 0; x < 512; ++x) bytes[x] = static_cast<uint8_t>((x * 73 + x / 7) % 251);
    const SharedSlice<uint8_t> payload = SharedSlice<uint8_t>::from_vector(bytes);
    const DataEndpoint eps[] = {ep};
    auto packet = Packet::make(ty, eps, "GS", 1, payload);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(router->tx(std::move(packet).value()).is_ok());
    EXPECT_EQ(chunk_calls->load(), 2u);
    {
        size_t chunks = 0;
        for (const Bytes& w : snapshot(wires)) chunks += !w.empty() && w[0] == side_transport::SIDE_TRANSPORT_KIND_CHUNK;
        EXPECT_EQ(chunks, 1u);
    }
    for (uint64_t n = 1; n <= 8; ++n) {
        now->store(n * config::runtime_reliable_retransmit_ms());
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*router).is_ok());
        ASSERT_EQ(child_count(*router), 1u) << "n " << n;
    }
    quota->store(1000);
    now->fetch_add(1);
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(child_count(*router), 0u);
    auto delivered = std::make_shared<std::pair<std::mutex, std::vector<Bytes>>>();
    auto target = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(ep,
                                                                [delivered](const Packet& p) -> Result<void> {
                                                                    push_frame(delivered, p.payload());
                                                                    return Ok();
                                                                })})
            .with_sender("FC"),
        fixed(0));
    Frames acks = new_frames();
    const RouterSideId ingress = target->add_side_packed_with_options(
        "return",
        [acks](std::span<const uint8_t> w) -> Result<void> {
            push_frame(acks, w);
            return Ok();
        },
        options);
    for (const Bytes& w : snapshot(wires)) ASSERT_TRUE(target->rx_packed_from_side(w, ingress).is_ok());
    ASSERT_TRUE(target->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(snapshot(delivered), std::vector<Bytes>{bytes});
    for (const Bytes& ack : snapshot(acks)) ASSERT_TRUE(router->rx_packed_from_side(ack, side).is_ok());
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_TRUE(router->state.lock()->end_to_end_reliable_tx.empty());
}

TEST(TxRetryBackpressureNativeOwnerRetries, LostFirstOwnerAckReplaysReceiptWithoutReapplyingControl) {
    Fixture f = setup("RETRY_ACK_FIRST_LOST");
    publish(f);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    auto applied = std::make_shared<std::atomic<size_t>>(0);
    auto target = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(f.ep,
                                                                [applied](const Packet&) -> Result<void> {
                                                                    applied->fetch_add(1);
                                                                    return Ok();
                                                                })})
            .with_sender("FC"),
        fixed(interval));
    Frames acks = new_frames();
    const RouterSideId side = target->add_side_packed("return", [acks](std::span<const uint8_t> w) -> Result<void> {
        push_frame(acks, w);
        return Ok();
    });
    for (const Bytes& w : drain(f.frames)) ASSERT_TRUE(target->rx_packed_from_side(w, side).is_ok());
    ASSERT_TRUE(target->dispatch_tx_queue_with_timeout(0).is_ok());
    drain(acks);  // explicit first-receipt loss
    f.now->store(interval);
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    for (const Bytes& w : drain(f.frames)) ASSERT_TRUE(target->rx_packed_from_side(w, side).is_ok());
    ASSERT_TRUE(target->dispatch_tx_queue_with_timeout(0).is_ok());
    for (const Bytes& w : snapshot(acks)) ASSERT_TRUE(f.router->rx_packed_from_side(w, f.side).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(applied->load(), 1u);
    EXPECT_TRUE(f.router->state.lock()->end_to_end_reliable_tx.empty());
}

TEST(TxRetryBackpressureNativeOwnerRetries, CompressedDowngradeRefusalKeepsParentAndPublishesPreparedOwnerBeforeSend) {
    Fixture f = setup_element("RETRY_CODEC_DOWNGRADE",
                              MessageElement::Static(512, MessageDataType::UInt8, MessageClass::Data));
    f.mode->store(0);
    const SharedSlice<uint8_t> payload = SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(512, 7));
    {
        const DataEndpoint eps[] = {f.ep};
        auto packet = Packet::make(f.ty, eps, "GS", 1, payload);
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(f.router->tx(std::move(packet).value()).is_ok());
    }
    auto [index, owner] = first_child(*f.router);
    auto* to_side = owner.item.as_to_side();
    ASSERT_NE(to_side, nullptr);  // let RouterTxItem::ToSide { .. } else { unreachable!() }
    SharedSlice<uint8_t> raw;
    if (const Packet* p = to_side->data.as_packet()) {
        raw = wire_format::pack_packet(*p);
    } else {
        auto copied = shared_bytes::with_slice(*to_side->data.as_packed(), [](std::span<const uint8_t> r) {
            return SharedSlice<uint8_t>::copy_from(r);
        });
        ASSERT_TRUE(copied.is_ok());
        raw = copied.value();
    }
    auto encoded = wire_format::payload_encoding_for_side(raw.span(), true, 65536);
    ASSERT_TRUE(encoded.is_ok());
    const SharedSlice<uint8_t> compressed = encoded.value().value_or(raw);
    ASSERT_NE(compressed[0] & 1, 0);
    to_side->data = RouterItem::from_packed(shared_bytes::convert<SharedBytes>(compressed));
    const uint64_t parent = owner.deferred_since_ms;
    size_t original_budget = 0;
    {
        auto st = f.router->state.lock();
        const size_t cost = owner.byte_cost();
        ASSERT_TRUE(st->transmit_queue.update_admitted(index, cost, [&](TxQueued& q) { q = owner; }).is_ok());
        original_budget = st->memory.max_queue_budget;
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const size_t calls = f.calls->load();
    f.now->store(config::runtime_reliable_retransmit_ms() * 3);
    // Required expansion cannot fit: no codec/callback progress, original compressed owner survives.
    for (int i = 0; i < 4; ++i) {
        std::optional<TxWork> work = Router::pop_transmit_queue_locked(*f.router->state.lock(), f.now->load(), false);
        if (!work) break;
        ASSERT_TRUE(f.router->dispatch_queued_item(std::move(*work)).is_ok());
    }
    EXPECT_EQ(f.calls->load(), calls);
    auto packed_first_byte = [](const TxQueued& q) -> std::optional<uint8_t> {
        const auto* s = q.item.as_to_side();
        if (s == nullptr || s->data.as_packed() == nullptr) return std::nullopt;
        auto first = shared_bytes::with_slice(*s->data.as_packed(), [](std::span<const uint8_t> r) { return r[0]; });
        if (first.is_err()) return std::nullopt;
        return first.value();
    };
    {
        const TxQueued q = first_child(*f.router).second;
        EXPECT_EQ(q.deferred_since_ms, parent);
        const auto first = packed_first_byte(q);
        ASSERT_TRUE(first.has_value()) << "compressed owner retained";
        EXPECT_NE(*first & 1, 0);
        EXPECT_EQ(f.router->state.lock()->codec_reserved_bytes, 0u);
    }
    f.router->state.lock()->memory.max_queue_budget = original_budget;
    f.now->fetch_add(1);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    {
        const TxQueued q = first_child(*f.router).second;
        const auto first = packed_first_byte(q);
        ASSERT_TRUE(first.has_value()) << "prepared plain owner retained";
        EXPECT_EQ(*first & 1, 0);
        EXPECT_EQ(q.deferred_since_ms, parent);
        EXPECT_EQ(f.router->state.lock()->codec_reserved_bytes, 0u);
    }
    f.mode->store(1);
    f.now->fetch_add(1);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    const std::vector<Bytes> frames = snapshot(f.frames);
    ASSERT_EQ(frames.size(), 1u);
    auto unpacked = wire_format::unpack_packet(frames[0]);
    ASSERT_TRUE(unpacked.is_ok());
    EXPECT_TRUE(std::ranges::equal(unpacked.value().payload(), payload.span()));
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
