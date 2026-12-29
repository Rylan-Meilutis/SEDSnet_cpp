// Port of upstream src/tests/managed_order_side_gate_causal/local_expiry.rs.
//
// Group refusal, local expiry and retired local work.
#include <gtest/gtest.h>

#include "config/tuning.hpp"
#include "tx_managed_order_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::managed_order;

uint64_t reliable_lifetime() {
    const uint64_t retransmit = config::runtime_reliable_retransmit_ms();
    const uint64_t n = static_cast<uint64_t>(config::runtime_reliable_max_retries()) + 1;
    // saturating_mul
    if (n != 0 && retransmit > UINT64_MAX / n) return UINT64_MAX;
    return retransmit * n;
}

TEST(TxManagedOrderLocalExpiry, ConstrainedRingGroupRefusalHasNoOutputOrHiddenReservation) {
    auto f = Fixture::make();
    SecondPeer second = attach_second_actual_peer(*f);
    Packet p = multi_packet(*f, second.ep, 3);
    const DataType ty = f->ty;
    assert_two_selected_no_managed_cohort(*f, p);
    {
        auto st = f->writer->state.lock();
        ASSERT_EQ(st->transmit_queue.len(), 0u);
        // A deliberate fixed one-slot queue fixture after normal discovery.
        // Byte budget is unchanged; no fake routing, sender or reliable flags.
        st->transmit_queue = BoundedDeque<TxQueued>::make(st->memory.max_queue_budget, rust_size::TX_QUEUED, 1.0);
        ASSERT_EQ(st->transmit_queue.capacity(), 1u);
    }
    const size_t reservation_before = f->writer->state.lock()->codec_reserved_bytes;
    unwrap(f->writer->tx_item(RouterTxItem::Broadcast{RouterItem::from_packet(std::move(p))}));
    EXPECT_TRUE(second.got->get().empty());
    EXPECT_TRUE(f->seen->get().empty());
    uint64_t anchor = 0;
    {
        auto st = f->writer->state.lock();
        std::vector<const TxQueued*> rows;
        for (const TxQueued& r : st->transmit_queue.iter()) {
            if (r.accepted_type == ty.as_u32()) rows.push_back(&r);
        }
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0]->delivery_state, QueuedDelivery::DeferredOrdered);
        EXPECT_TRUE(rows[0]->ignore_local);
        EXPECT_FALSE(RouterInner::local_ordered_side(*rows[0]));
        anchor = rows[0]->deferred_since_ms;
    }
    EXPECT_EQ(f->writer->state.lock()->codec_reserved_bytes, reservation_before);
    f->clock->store(anchor + reliable_lifetime(), std::memory_order_relaxed);
    {
        Result<void> r = f->writer->dispatch_tx_queue_with_timeout(1);
        EXPECT_TRUE(r.is_err() &&
                    r.error().is(TelemetryError::Kind::HandlerError, "accepted reliable delivery expired before dispatch"))
            << err_text(r);
    }
    EXPECT_TRUE(second.got->get().empty());
    EXPECT_TRUE(f->seen->get().empty());
    auto st = f->writer->state.lock();
    for (const TxQueued& r : st->transmit_queue.iter()) EXPECT_NE(r.accepted_type, ty.as_u32());
}

TEST(TxManagedOrderLocalExpiry, RetiredLocalExpiryCannotCancelFreshSameTypeOwner) {
    auto f = Fixture::make();
    auto [first, old_claim] = two_claimed_siblings(*f, std::nullopt);
    const uint64_t anchor = f->clock->load(std::memory_order_relaxed);
    unwrap(f->writer->finish_local_ordered_claim(first, DispatchContext{}, Err(TelemetryError::Io("side tx busy"))));
    f->clock->store(anchor + reliable_lifetime(), std::memory_order_relaxed);
    RouterSideId side;
    std::optional<RouterItem> data;
    {
        auto st = f->writer->state.lock();
        const TxQueued* row = st->transmit_queue.get(st->claim_index(old_claim.token).value());
        const auto* to_side = row->item.as_to_side();
        ASSERT_NE(to_side, nullptr) << "actual local side claim";
        side = to_side->dst;
        data = to_side->data;
    }
    auto reached = std::make_shared<Signal>();
    auto resume = std::make_shared<Signal>();
    EXPIRY_PAUSE.set(ExpiryPause{reinterpret_cast<uintptr_t>(f->writer.get()), old_claim.token, reached, resume});
    std::shared_ptr<Router> r = f->writer;
    const TxClaim claim = old_claim;
    Worker old = spawn([r, side, d = std::move(*data), claim]() mutable {
        DispatchContext context;
        context.claim = claim;
        return r->send_local_ordered_side(side, std::move(d), context, true);
    });
    ASSERT_TRUE(reached->recv_timeout(3s)) << "old owner reached actual expiry outside Core";
    // These are the real public cancellation and submission operations.
    f->writer->clear_tx_queue();
    Packet fresh = f->packet(2);
    Packet tail = f->packet(1);
    const std::vector<uint64_t> expected = {fresh.packet_id(), tail.packet_id()};
    unwrap(f->writer->tx_queue(std::move(fresh)));
    unwrap(f->writer->tx_queue(std::move(tail)));
    (void)queue_rows(*f->writer);
    write_case_artifact("stale-expiry-before");
    resume->send();
    Result<void> old_result = old.get();
    EXPECT_TRUE(old_result.is_err()) << "expired or retired old work cannot report success";
    const auto after = queue_rows(*f->writer);
    write_case_artifact("stale-expiry-after");
    EXPECT_EQ(queued_ids(after, f->ty), expected)
        << "retired old expiry must not cancel a newly admitted same-type head/tail";
    EXPECT_FALSE(wire_has_type(f->wire->snapshot(), f->ty.as_u32())) << "retired work cannot emit";
}

TEST(TxManagedOrderLocalExpiry, RetiredKnownLocalWorkNeverFallsBackToOrdinarySend) {
    auto f = Fixture::make();
    auto [old_claim, other] = two_claimed_siblings(*f, std::nullopt);
    (void)other;
    TxWork work;
    {
        auto st = f->writer->state.lock();
        TxQueued row = *st->transmit_queue.get(st->claim_index(old_claim.token).value());
        ASSERT_TRUE(RouterInner::local_ordered_side(row));
        work.queued = std::move(row);
        work.claim = old_claim;
        work.owed_turn = false;
    }
    auto reached = std::make_shared<Signal>();
    auto resume = std::make_shared<Signal>();
    CHILD_DISPATCH_PAUSE.set(
        ExpiryPause{reinterpret_cast<uintptr_t>(f->writer.get()), old_claim.token, reached, resume});
    std::shared_ptr<Router> r = f->writer;
    Worker worker = spawn([r, w = std::move(work)]() mutable { return r->dispatch_queued_item(std::move(w)); });
    ASSERT_TRUE(reached->recv_timeout(3s)) << "actual known child paused before generic dispatch";
    f->writer->clear_tx_queue();
    Packet fresh = f->packet(2);
    Packet tail = f->packet(1);
    const std::vector<uint64_t> expected = {fresh.packet_id(), tail.packet_id()};
    unwrap(f->writer->tx_queue(std::move(fresh)));
    unwrap(f->writer->tx_queue(std::move(tail)));
    write_case_artifact("retired-dispatch-before");
    resume->send();
    Result<void> result = worker.get();
    const auto after = queue_rows(*f->writer);
    const auto wire = f->wire->snapshot();
    write_case_artifact("retired-dispatch-after");
    EXPECT_FALSE(wire_has_type(wire, f->ty.as_u32())) << "retired known local work cannot become ordinary side output";
    EXPECT_TRUE(result.is_err()) << "retired local work returns old-owner error";
    EXPECT_EQ(queued_ids(after, f->ty), expected) << "fresh same-type head/tail must survive retired old work";
}

}  // namespace
