// Port of upstream src/tests/retry_backpressure_native/completion_tracker.rs:
// egress completion audit, retry tracker and handoff retry clock.
#include "tx_retry_backpressure_native_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]` (the parent module).
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::retry_native;

std::unique_ptr<Clock> zero() { return sedsnet::test::reliable::zero_clock(); }

EndpointHandler accept_all(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); });
}

bool has_forwarded_receipt(const RouterInner& state, uint64_t id) {
    const auto& cache = state.forwarded_receipts.get();
    return cache && cache->destinations.contains(id);
}

bool delivery_completed(const RouterInner& state, uint64_t id) {
    auto it = state.reliable_return_routes.find(id);
    return it != state.reliable_return_routes.end() && it->second.delivery_completed;
}

// Read-only completion-evidence audit. No production query/pruning API.
TEST(TxRetryBackpressureNativeCompletionTracker, EgressCompletionAuditAuthoritativeLocalReceiptLeavesNoCompletionCache) {
    Fixture f = setup("EGRESS_LOCAL_COMPLETION_AUDIT");
    publish(f);
    const uint64_t id = first_e2e_id(*f.router);
    auto target = Router::new_with_clock(RouterConfig::make({accept_all(f.ep)}).with_sender("FC"), zero());
    Frames receipts = new_frames();
    const RouterSideId side = target->add_side_packed("return", [receipts](std::span<const uint8_t> w) -> Result<void> {
        push_frame(receipts, w);
        return Ok();
    });
    for (const Bytes& wire : snapshot(f.frames)) ASSERT_TRUE(target->rx_packed_from_side(wire, side).is_ok());
    ASSERT_TRUE(target->dispatch_tx_queue_with_timeout(0).is_ok());
    for (const Bytes& receipt : snapshot(receipts)) ASSERT_TRUE(f.router->rx_packed_from_side(receipt, f.side).is_ok());
    auto state = f.router->state.lock();
    EXPECT_FALSE(state->end_to_end_reliable_tx.contains(id));
    EXPECT_FALSE(has_forwarded_receipt(*state, id))
        << "local publisher completion does not populate forwarding-receipt cache";
    EXPECT_FALSE(delivery_completed(*state, id))
        << "local application-delivery marker is not publisher all-owner completion";
}

TEST(TxRetryBackpressureNativeCompletionTracker, EgressCompletionAuditTimeoutHasSameAbsentParentAndReceiptCache) {
    Fixture f = setup("EGRESS_TIMEOUT_AUDIT");
    publish(f);
    const uint64_t id = first_e2e_id(*f.router);
    f.router->state.lock()->end_to_end_reliable_tx.at(id)->retries = config::runtime_reliable_max_retries();
    f.now->store(config::runtime_reliable_retransmit_ms());
    (void)process_end_to_end_reliable_timeouts(*f.router);
    auto state = f.router->state.lock();
    EXPECT_FALSE(state->end_to_end_reliable_tx.contains(id));
    EXPECT_FALSE(has_forwarded_receipt(*state, id));
    EXPECT_FALSE(delivery_completed(*state, id));
}

TEST(TxRetryBackpressureNativeCompletionTracker, EgressCompletionAuditPacketIdDoesNotBindFrozenOwnerContract) {
    Fixture f = setup("EGRESS_CONTRACT_AUDIT");
    auto p = [&](std::initializer_list<uint64_t> targets) {
        const DataEndpoint eps[] = {f.ep};
        auto packet = Packet::new_with_wire_contract(f.ty, eps, "GS", 123, 7, one_byte(1),
                                                     config::get_message_meta(f.ty).element,
                                                     SharedSlice<uint64_t>::copy_from(targets));
        if (packet.is_err()) std::abort();
        return std::move(packet).value();
    };
    const Packet first = p({Router::sender_hash("FC")});
    const Packet changed = p({Router::sender_hash("RF"), Router::sender_hash("FC")});
    EXPECT_EQ(first.packet_id(), changed.packet_id());
    EXPECT_FALSE(std::ranges::equal(first.wire_target_senders(), changed.wire_target_senders()));
    EXPECT_NE(wire_format::pack_packet(first), wire_format::pack_packet(changed));
}

std::vector<Bytes> completion_actual_receipts(const Fixture& f, const char* sender, std::span<const uint8_t> wire) {
    auto receiver = Router::new_with_clock(RouterConfig::make({accept_all(f.ep)}).with_sender(sender), zero());
    Frames receipts = new_frames();
    const RouterSideId side =
        receiver->add_side_packed("return", [receipts](std::span<const uint8_t> w) -> Result<void> {
            auto env = wire_format::peek_envelope(w);
            if (env.is_ok() && env.value().ty == DataType::RELIABLE_ACK) push_frame(receipts, w);
            return Ok();
        });
    if (receiver->rx_packed_from_side(wire, side).is_err()) std::abort();
    if (receiver->dispatch_tx_queue_with_timeout(0).is_err()) std::abort();
    std::vector<Bytes> result = snapshot(receipts);
    EXPECT_FALSE(result.empty()) << "actual successful owner must generate a receipt";
    return result;
}

using Leases = std::shared_ptr<std::pair<std::mutex, std::vector<PackedWriteLease>>>;

PackedWriteLease lease_at(const Leases& leases, size_t index) {
    std::lock_guard<std::mutex> g(leases->first);
    return leases->second.at(index);
}
PackedWriteLease last_lease(const Leases& leases) {
    std::lock_guard<std::mutex> g(leases->first);
    return leases->second.back();
}
size_t lease_count(const Leases& leases) {
    std::lock_guard<std::mutex> g(leases->first);
    return leases->second.size();
}

struct Tracked {
    Fixture f;
    RetryTracker tracker;
    Leases leases;
};

Tracked tracked_fixture(bool admit) {
    Fixture f = setup("INTERNAL_TRACKER");
    if (f.router->remove_side(f.side).is_err()) std::abort();
    Leases leases = std::make_shared<Leases::element_type>();
    const Frames frames = f.frames;
    const DataType ty = f.ty;
    const auto behavior = f.mode;
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.header_template_enabled = false;
    auto added = f.router->add_side_packed_leased_with_priority_and_options(
        "radio",
        [leases, frames, ty, behavior, admit](PackedWriteLease lease, uint8_t) -> Result<void> {
            auto env = wire_format::peek_envelope(lease.bytes());
            if (env.is_ok() && env.value().ty == ty) {
                if (behavior->load() == 0) return TelemetryError::Io("side tx busy");
                if (admit) SEDS_TRY(lease.admit());
                push_frame(frames, lease.bytes());
                std::lock_guard<std::mutex> g(leases->first);
                leases->second.push_back(std::move(lease));
            }
            return Ok();
        },
        opts, RetryTrackerLimits{});
    if (added.is_err()) std::abort();
    auto [side, tracker] = std::move(added).value();
    EXPECT_EQ(side, f.side);
    if (f.router->rx_from_side(topology_of("FC", f.ep), side).is_err()) std::abort();
    f.router->clear_tx_queue();
    return Tracked{std::move(f), std::move(tracker), std::move(leases)};
}

void next_tracked_retry(const Fixture& f) {
    f.now->fetch_add(config::runtime_reliable_retransmit_ms());
    ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
}

void finish_tracked(const Fixture& f, std::span<const uint8_t> wire) {
    for (const Bytes& receipt : completion_actual_receipts(f, "FC", wire)) {
        ASSERT_TRUE(f.router->rx_packed_from_side(receipt, f.side).is_ok());
    }
}

auto noop_leased() {
    return [](PackedWriteLease, uint8_t) -> Result<void> { return Ok(); };
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerFinalOwnerRetiresOnlySdkRetryAfterPhysicalDrain) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    next_tracked_retry(f);
    const PackedWriteLease retry = last_lease(t.leases);
    finish_tracked(f, first.bytes());
    EXPECT_TRUE(retry.discard_if_retired());
    EXPECT_EQ(retry.try_start(), WriteStart::Retired);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerFirstUnknownAndStartedRetriesAreRetained) {
    for (bool drained : {false, true}) {
        Tracked t = tracked_fixture(true);
        const Fixture& f = t.f;
        publish(f);
        const PackedWriteLease first = lease_at(t.leases, 0);
        if (drained) {
            EXPECT_EQ(first.try_start(), WriteStart::Ready);
            ASSERT_TRUE(first.report_drained().is_ok());
        }
        next_tracked_retry(f);
        const PackedWriteLease retry = last_lease(t.leases);
        if (drained) EXPECT_EQ(retry.try_start(), WriteStart::Ready);
        finish_tracked(f, first.bytes());
        EXPECT_FALSE(retry.discard_if_retired()) << "drained=" << drained;
        EXPECT_EQ(retry.try_start(), WriteStart::Ready);
        EXPECT_FALSE(first.discard_if_retired());
    }
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerLateAdmissionCannotConsumePriorCompletion) {
    Tracked t = tracked_fixture(false);
    const Fixture& f = t.f;
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::PendingAdmission);
    ASSERT_TRUE(first.admit().is_ok());
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    next_tracked_retry(f);
    const PackedWriteLease retry = last_lease(t.leases);
    finish_tracked(f, first.bytes());
    ASSERT_TRUE(retry.admit().is_ok());
    EXPECT_FALSE(retry.discard_if_retired());
    EXPECT_EQ(retry.try_start(), WriteStart::Ready);
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerReconnectInvalidatesUnconsumedRetirementButNotConsumedDiscard) {
    for (bool discard : {false, true}) {
        Tracked t = tracked_fixture(true);
        const Fixture& f = t.f;
        publish(f);
        const PackedWriteLease first = lease_at(t.leases, 0);
        EXPECT_EQ(first.try_start(), WriteStart::Ready);
        ASSERT_TRUE(first.report_drained().is_ok());
        next_tracked_retry(f);
        const PackedWriteLease retry = last_lease(t.leases);
        finish_tracked(f, first.bytes());
        if (discard) EXPECT_TRUE(retry.discard_if_retired());
        ASSERT_TRUE(t.tracker.invalidate_generation().is_ok());
        EXPECT_EQ(retry.try_start(), discard ? WriteStart::Retired : WriteStart::Ready) << "discard=" << discard;
    }
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerUnrelatedSideResetDoesNotInvalidateRadio) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    auto other = f.router->add_side_packed_leased_with_priority_and_options("other", noop_leased(), RouterSideOptions{},
                                                                            RetryTrackerLimits{});
    ASSERT_TRUE(other.is_ok());
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    next_tracked_retry(f);
    const PackedWriteLease retry = last_lease(t.leases);
    ASSERT_TRUE(other.value().second.invalidate_generation().is_ok());
    finish_tracked(f, first.bytes());
    EXPECT_TRUE(retry.discard_if_retired());
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerWaitsForAllFrozenOwnersAndRejectsUnknownReceipts) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    ASSERT_TRUE(f.router->rx_from_side(topology_of("RF", f.ep), f.side).is_ok());
    f.router->clear_tx_queue();
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    next_tracked_retry(f);
    const PackedWriteLease retry = last_lease(t.leases);
    finish_tracked(f, first.bytes());
    EXPECT_FALSE(retry.discard_if_retired());
    for (const Bytes& receipt : completion_actual_receipts(f, "RF", first.bytes())) {
        ASSERT_TRUE(f.router->rx_packed_from_side(receipt, f.side).is_ok());
    }
    EXPECT_TRUE(retry.discard_if_retired());
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerWrongOwnerPublisherAndLegacyReceiptsRetainWork) {
    for (int mode = 0; mode < 3; ++mode) {
        Tracked t = tracked_fixture(true);
        const Fixture& f = t.f;
        publish(f);
        const PackedWriteLease first = lease_at(t.leases, 0);
        EXPECT_EQ(first.try_start(), WriteStart::Ready);
        ASSERT_TRUE(first.report_drained().is_ok());
        next_tracked_retry(f);
        const PackedWriteLease retry = last_lease(t.leases);
        std::vector<Bytes> receipts = completion_actual_receipts(f, "FC", first.bytes());
        ASSERT_FALSE(receipts.empty());
        const Bytes receipt = receipts.front();  // .remove(0)
        auto unpacked = wire_format::unpack_packet(receipt);
        ASSERT_TRUE(unpacked.is_ok());
        const Packet& ack = unpacked.value();
        const auto payload = SharedSlice<uint8_t>::copy_from(ack.payload());
        auto altered = mode == 2
                           ? Packet::make(ack.data_type(), ack.endpoints(), "E2EACK:FC", ack.timestamp(), payload)
                           : Packet::new_with_wire_contract(
                                 ack.data_type(), ack.endpoints(), ack.sender(), ack.timestamp(),
                                 static_cast<uint16_t>(ack.nonce() + 1), payload, ack.wire_shape(),
                                 mode == 0 ? SharedSlice<uint64_t>::copy_from(
                                                 {Router::sender_hash("UNKNOWN"), Router::sender_hash("GS")})
                                           : SharedSlice<uint64_t>::copy_from(
                                                 {Router::sender_hash("FC"), Router::sender_hash("OTHER_PUBLISHER")}));
        ASSERT_TRUE(altered.is_ok());
        ASSERT_TRUE(f.router->rx_packed_from_side(wire_format::pack_packet(altered.value()), f.side).is_ok());
        EXPECT_FALSE(retry.discard_if_retired()) << "mode=" << mode;
        if (mode == 0) {
            ASSERT_TRUE(f.router->rx_packed_from_side(receipt, f.side).is_ok());
            EXPECT_TRUE(retry.discard_if_retired());
        }
    }
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerTimeoutAndSideReuseNeverAuthorizeOldProofs) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    next_tracked_retry(f);
    const PackedWriteLease retry = last_lease(t.leases);
    ASSERT_TRUE(f.router->remove_side(f.side).is_ok());
    auto replacement = f.router->add_side_packed_leased_with_priority_and_options(
        "replacement", noop_leased(), RouterSideOptions{}, RetryTrackerLimits{});
    ASSERT_TRUE(replacement.is_ok());
    EXPECT_EQ(replacement.value().first, f.side);
    finish_tracked(f, first.bytes());
    EXPECT_FALSE(retry.discard_if_retired());
    EXPECT_EQ(retry.try_start(), WriteStart::Ready);
    ASSERT_TRUE(t.tracker.invalidate_generation().is_ok());
}

TEST(TxRetryBackpressureNativeCompletionTracker, TrackerRetryProvenanceSurvivesChildQueueAdmissionAndRefusal) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    f.mode->store(0);
    next_tracked_retry(f);
    {
        auto st = f.router->state.lock();
        bool found = false;
        for (const TxQueued& q : st->transmit_queue.iter()) {
            found = found || ((q.disposable & TX_E2E_CHILD) != 0 && (q.disposable & TX_E2E_RETRY) != 0);
        }
        EXPECT_TRUE(found);
    }
    f.now->fetch_add(2);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(lease_count(t.leases), 1u);
    f.mode->store(1);
    f.now->fetch_add(2);
    ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    const PackedWriteLease retry = last_lease(t.leases);
    EXPECT_NE(retry.bytes().data(), first.bytes().data());
    finish_tracked(f, first.bytes());
    EXPECT_TRUE(retry.discard_if_retired());
}

TEST(TxRetryBackpressureNativeCompletionTracker, RetryClockStartsWhenTheWriteDrainsNotAtHandoff) {
    // A transport that holds its write most of a retry interval (GS turn
    // writer behind an RF burst) must not see a replay queued right behind
    // the first copy: the retry interval counts from the physical drain.
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    auto step = [&] {
        f.now->fetch_add(10);
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
        ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    };
    const uint64_t hold = interval * 7 / 8;
    for (uint64_t i = 0; i < hold / 10; ++i) step();
    EXPECT_EQ(lease_count(t.leases), 1u) << "no replay while the first copy is held";
    ASSERT_TRUE(first.report_drained().is_ok());
    for (uint64_t i = 0; i < interval / 10 - 2; ++i) {
        step();
        ASSERT_EQ(lease_count(t.leases), 1u) << "replay before drain + retry interval";
    }
    for (int i = 0; i < 4; ++i) step();
    EXPECT_EQ(lease_count(t.leases), 2u) << "one replay after drain + retry interval";
}

TEST(TxRetryBackpressureNativeCompletionTracker, UrgentSendsKeepTheHandoffRetryClockWhileHeld) {
    // ABORT-class traffic never re-sends slower than before the drain-based
    // clock: a copy the writer still holds is replayed one interval after
    // handoff, as in 4.x. Ordinary traffic keeps waiting for drain + interval.
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    ASSERT_TRUE(set_type_scheduling_class(f.ty, -1));
    publish(f);
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    const uint64_t interval = config::runtime_reliable_retransmit_ms();
    auto step = [&] {
        f.now->fetch_add(10);
        ASSERT_TRUE(process_end_to_end_reliable_timeouts(*f.router).is_ok());
        ASSERT_TRUE(f.router->dispatch_tx_queue_with_timeout(0).is_ok());
    };
    for (uint64_t i = 0; i < interval / 10 - 1; ++i) step();
    EXPECT_EQ(lease_count(t.leases), 1u) << "no replay before one interval";
    for (int i = 0; i < 3; ++i) step();
    const size_t replays = lease_count(t.leases);
    ASSERT_TRUE(set_type_scheduling_class(f.ty, 1));
    EXPECT_EQ(replays, 2u) << "a held urgent copy replays one interval after handoff";
}

TEST(TxRetryBackpressureNativeCompletionTracker, ApplicationCanCompleteAPendingSendButNeverAnUrgentOne) {
    Tracked t = tracked_fixture(true);
    const Fixture& f = t.f;
    publish(f);
    const uint64_t id = first_e2e_id(*f.router);
    // Urgent (ABORT-class) sends are never completed by the application.
    ASSERT_TRUE(set_type_scheduling_class(f.ty, -1));
    {
        auto r = f.router->complete_reliable(id);
        ASSERT_TRUE(r.is_err());
        EXPECT_EQ(r.error(), TelemetryError::PermissionDenied());
    }
    EXPECT_TRUE(f.router->state.lock()->end_to_end_reliable_tx.contains(id));
    ASSERT_TRUE(set_type_scheduling_class(f.ty, 1));
    // Proof of delivery from elsewhere: retries stop.
    {
        auto r = f.router->complete_reliable(id);
        ASSERT_TRUE(r.is_ok());
        EXPECT_TRUE(r.value());
    }
    EXPECT_FALSE(f.router->state.lock()->end_to_end_reliable_tx.contains(id));
    {
        auto r = f.router->complete_reliable(id);
        ASSERT_TRUE(r.is_ok());
        EXPECT_FALSE(r.value());
    }
    const PackedWriteLease first = lease_at(t.leases, 0);
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    const size_t before = lease_count(t.leases);
    next_tracked_retry(f);
    next_tracked_retry(f);
    EXPECT_EQ(lease_count(t.leases), before) << "a completed send is not replayed";
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
