// Port of upstream src/tests/managed_order_side_gate_causal/original_order.rs.
//
// Original-order control across discovery collisions and shared sides.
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

Worker spawn_discovery(const std::shared_ptr<Router>& r) {
    return spawn([r]() -> Result<void> {
        SEDS_TRY(r->announce_discovery());
        return r->process_tx_queue_with_timeout(1);
    });
}

TEST(TxManagedOrderOriginalOrder, HealthyOriginalOrderControl) {
    auto f = Fixture::make();
    std::vector<uint64_t> ids;
    for (uint8_t v : {3, 2, 1, 0}) {
        Packet p = f->packet(v);
        ids.push_back(p.packet_id());
        f->submit(std::move(p));
    }
    f->drain();
    const auto got = f->finish("healthy", ids);
    EXPECT_EQ(got, ids);
}

void run_direct_collision(std::unique_ptr<Fixture> f, const char* kase, bool unsequenced) {
    Packet a = f->packet(3);
    std::vector<uint64_t> ids = {a.packet_id()};
    auto reached = std::make_shared<Signal>();
    auto resume = std::make_shared<Signal>();
    {
        std::lock_guard<std::mutex> g(f->audit->pause_m);
        f->audit->pause = Pause{a.packet_id(), reached, resume};
    }
    std::shared_ptr<Router> r = f->writer;
    std::shared_ptr<Audit> audit = f->audit;
    Worker producer = spawn([r, audit, a]() mutable -> Result<void> {
        audit->event("submit_begin");
        Result<void> result = r->set_network_variable(std::move(a));
        audit->event("submit_end");
        return result;
    });
    ASSERT_TRUE(reached->recv_timeout(3s)) << "original reached post-tail barrier";
    f->armed->store(true, std::memory_order_release);
    Worker discovery = spawn_discovery(f->writer);
    ASSERT_TRUE(f->entered->recv_timeout(3s)) << "real discovery owns side gate";
    resume->send();
    Result<void> result = producer.get();
    observe(*f->writer, "A_return_before_discovery_release", [&] { return err_text(result); });
    (void)(f->clock->fetch_add(1, std::memory_order_relaxed) + 1);
    f->audit->event("release_clock_plus_one");
    f->release->send();
    Result<void> discovery_result = discovery.get();
    unwrap(std::move(result));
    unwrap(std::move(discovery_result));
    for (uint8_t v : {2, 1, 0}) {
        Packet p = f->packet(v);
        ids.push_back(p.packet_id());
        f->submit(std::move(p));
    }
    f->drain();
    const auto got = f->finish(kase, ids);
    if (unsequenced) {
        std::vector<WireRow> app;
        for (const WireRow& row : f->wire->snapshot()) {
            if (std::find(ids.begin(), ids.end(), row.id) != ids.end()) app.push_back(row);
        }
        EXPECT_EQ(app.size(), 4u);
        EXPECT_TRUE(std::all_of(app.begin(), app.end(),
                                [](const WireRow& row) {
                                    return row.reliable.has_value() && row.reliable->flags == 128 &&
                                           row.reliable->seq == 0;
                                }))
            << "actual multi-announcer default must negotiate unsequenced";
        std::vector<uint64_t> third;
        for (const auto& [id, value] : f->third_seen->get()) {
            if (std::find(ids.begin(), ids.end(), id) != ids.end()) third.push_back(id);
        }
        EXPECT_EQ(third, ids);
    }
    EXPECT_EQ(got, ids) << "actual ordered originals must not cross a deferred direct original";
}

TEST(TxManagedOrderOriginalOrder, DirectAfterTailDiscoveryCollisionOriginalOrder) {
    run_direct_collision(Fixture::make(), "direct_collision", false);
}

TEST(TxManagedOrderOriginalOrder, DiscoveryActiveBeforeAdmissionPreservesOriginalOwnerControl) {
    auto f = Fixture::make();
    f->armed->store(true, std::memory_order_release);
    Worker discovery = spawn_discovery(f->writer);
    ASSERT_TRUE(f->entered->recv_timeout(3s));
    Packet p = f->packet(3);
    std::vector<uint64_t> ids = {p.packet_id()};
    f->submit(std::move(p));
    observe(*f->writer, "initial_busy_queued_owner", [] { return 0; });
    (void)(f->clock->fetch_add(1, std::memory_order_relaxed) + 1);
    f->audit->event("release_clock_plus_one");
    f->release->send();
    unwrap(discovery.get());
    for (uint8_t v : {2, 1, 0}) {
        Packet q = f->packet(v);
        ids.push_back(q.packet_id());
        f->submit(std::move(q));
    }
    f->drain();
    const auto got = f->finish("initial_busy", ids);
    EXPECT_EQ(got, ids);
}

TEST(TxManagedOrderOriginalOrder, SharedDefaultSenderObservationControl) {
    auto f = Fixture::with_shared_sender(true);
    std::vector<uint64_t> ids;
    for (uint8_t value : {3, 2, 1, 0}) {
        Packet p = f->packet(value);
        ids.push_back(p.packet_id());
        f->submit(std::move(p));
    }
    f->drain();
    const auto got = f->finish("shared_default_sender", ids);
    EXPECT_EQ(got, ids) << "identity observation never weakens original order";
}

TEST(TxManagedOrderOriginalOrder, ThreeDistinctDefaultSharedSideUnsequencedCollision) {
    auto f = Fixture::with_peer_layout(false, true);
    EXPECT_EQ(f->writer->sender_arc().view(), "audit-writer");
    EXPECT_EQ(f->peer->sender_arc().view(), "audit-peer");
    EXPECT_EQ(f->third->sender_arc().view(), "audit-third");
    {
        auto st = f->writer->state.lock();
        EXPECT_TRUE(f->writer->side_has_multiple_announcers_locked(*st, 0, f->clock->load(std::memory_order_relaxed)));
        EXPECT_EQ(st->source_route_modes.count(std::nullopt), 0u) << "actual default routing profile";
    }
    run_direct_collision(std::move(f), "three_default_collision", true);
}

TEST(TxManagedOrderOriginalOrder, ThreeDistinctRfdSharedSideUnsequencedCollision) {
    auto f = Fixture::with_bus_profile(false, true, false);
    EXPECT_EQ(f->writer->sender_arc().view(), "audit-writer");
    EXPECT_EQ(f->peer->sender_arc().view(), "audit-peer");
    EXPECT_EQ(f->third->sender_arc().view(), "audit-third");
    {
        auto st = f->writer->state.lock();
        EXPECT_TRUE(f->writer->side_has_multiple_announcers_locked(*st, 0, f->clock->load(std::memory_order_relaxed)));
        EXPECT_EQ(st->source_route_modes.count(std::nullopt), 0u);
        EXPECT_FALSE(st->sides.get()[0]->opts.reliable_enabled) << "public RFD shared-bus configuration";
    }
    run_direct_collision(std::move(f), "three_rfd_collision", true);
}

std::vector<std::optional<uint64_t>> group_anchors(const Fixture& f) {
    auto st = f.writer->state.lock();
    std::vector<std::optional<uint64_t>> out;
    for (const TxQueued& row : st->transmit_queue.iter()) {
        if (row.accepted_type == f.ty.as_u32() && RouterInner::local_ordered_side(row)) {
            out.push_back(RouterInner::local_side_anchor(row));
        }
    }
    return out;
}

using Anchors = std::vector<std::optional<uint64_t>>;

TEST(TxManagedOrderOriginalOrder, SharedKnownAnchorZeroAndTokenRemainExact) {
    auto f = Fixture::make();
    for (int selector : {0, 1, 2}) {
        const uint32_t token = std::max<uint32_t>(f->writer->state.lock()->ordered_claim_seq + 1, 1);
        uint64_t anchor;
        switch (selector) {
            case 0:
                anchor = 0;
                break;
            case 1:
                anchor = f->clock->load(std::memory_order_relaxed) - 2;
                break;
            default:
                anchor = static_cast<uint64_t>(token);
                break;
        }
        auto [first, other] = two_claimed_siblings(*f, anchor);
        EXPECT_EQ(group_anchors(*f), (Anchors{anchor, anchor})) << "selector=" << selector;
        {
            auto st = f->writer->state.lock();
            EXPECT_TRUE(st->claim_index(first.token).has_value());
            EXPECT_TRUE(st->claim_index(other.token).has_value());
        }
        // Stale stack None must not renew the actual retained anchor.
        const DispatchContext stale{};
        f->clock->fetch_add(7, std::memory_order_relaxed);
        unwrap(f->writer->finish_local_ordered_claim(first, stale, Err(TelemetryError::Io("side tx busy"))));
        f->clock->fetch_add(9, std::memory_order_relaxed);
        unwrap(f->writer->finish_local_ordered_claim(other, stale, Err(TelemetryError::Io("side tx busy"))));
        EXPECT_EQ(group_anchors(*f), (Anchors{anchor, anchor})) << "selector=" << selector;
        f->writer->state.lock()->cancel_accepted_type(f->ty.as_u32());
    }
}

TEST(TxManagedOrderOriginalOrder, ConcurrentlyClaimedLateRefusalKeepsFirstAnchor) {
    auto f = Fixture::make();
    auto [first, other] = two_claimed_siblings(*f, std::nullopt);
    EXPECT_EQ(group_anchors(*f), (Anchors{std::nullopt, std::nullopt}));
    const uint64_t first_time = f->clock->load(std::memory_order_relaxed);
    auto done = std::make_shared<Signal>();
    std::shared_ptr<Router> r = f->writer;
    const TxClaim first_claim = first;
    const TxClaim other_claim = other;
    Worker a = spawn([r, first_claim, done]() -> Result<void> {
        SEDS_TRY(r->finish_local_ordered_claim(first_claim, DispatchContext{}, Err(TelemetryError::Io("side tx busy"))));
        done->send();
        return Ok();
    });
    auto clock = f->clock;
    Worker b = spawn([r, other_claim, done, clock]() -> Result<void> {
        if (!done->recv_timeout(3s)) throw std::runtime_error("waited.recv_timeout: timed out");
        clock->fetch_add(500, std::memory_order_relaxed);
        return r->finish_local_ordered_claim(other_claim, DispatchContext{}, Err(TelemetryError::Io("side tx busy")));
    });
    unwrap(a.get());
    unwrap(b.get());
    EXPECT_EQ(group_anchors(*f), (Anchors{first_time, first_time}));
    f->clock->store(first_time + reliable_lifetime(), std::memory_order_relaxed);
    const size_t before = f->wire->len();
    Result<void> error = f->writer->dispatch_tx_queue_with_timeout(1);
    ASSERT_TRUE(error.is_err());
    EXPECT_TRUE(error.error().is(TelemetryError::Kind::HandlerError, "accepted reliable delivery expired before dispatch"))
        << error.error().to_string();
    EXPECT_EQ(f->wire->len(), before) << "expired sibling cannot emit";
    EXPECT_TRUE(group_anchors(*f).empty());
}

TEST(TxManagedOrderOriginalOrder, SlowFirstSuccessDoesNotStartGroupTtl) {
    auto f = Fixture::make();
    auto [first, other] = two_claimed_siblings(*f, std::nullopt);
    f->clock->fetch_add(reliable_lifetime() + 100, std::memory_order_relaxed);
    DispatchContext completed{};
    completed.admitted = true;
    unwrap(f->writer->finish_local_ordered_claim(first, completed, Ok()));
    EXPECT_EQ(group_anchors(*f), (Anchors{std::nullopt})) << "successful side is not a refusal";
    const uint64_t first_refusal = f->clock->load(std::memory_order_relaxed);
    unwrap(f->writer->finish_local_ordered_claim(other, DispatchContext{}, Err(TelemetryError::Io("side tx busy"))));
    EXPECT_EQ(group_anchors(*f), (Anchors{first_refusal}));
}

TEST(TxManagedOrderOriginalOrder, PackedLocalOriginIsNumericCrcCheckedAndForeignInert) {
    auto f = Fixture::make();
    Packet p = f->packet(3);
    const sedsnet::SharedSlice<uint8_t> wire = wire_format::pack_packet(p);
    const auto frame = unwrap(wire_format::peek_routing_frame_info(wire.span()));
    EXPECT_EQ(frame.envelope.source_address, packet::sender_address_u32(f->writer->sender_arc().view()));
    EXPECT_TRUE(unwrap(f->writer->local_ordered_candidate(
        RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire)), f->ty)));
    const std::string alias = "@addr:" + std::to_string(frame.envelope.source_address);
    EXPECT_EQ(packet::sender_address_u32(alias), packet::sender_address_u32(p.sender()));
    const uint8_t three[1] = {3};
    Packet foreign = unwrap(Packet::make(f->ty, std::span<const DataEndpoint>(&f->ep, 1), "foreign-audit", p.timestamp(),
                                         sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(three, 1))));
    EXPECT_FALSE(unwrap(f->writer->local_ordered_candidate(
        RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire_format::pack_packet(foreign))), f->ty)));
    // A corrupted local-origin frame is refused where it enters the router;
    // the ordering predicate only ever sees admitted frames.
    std::vector<uint8_t> corrupt(wire.span().begin(), wire.span().end());
    corrupt.back() ^= 1;
    {
        Result<void> r = f->writer->tx_packed(sedsnet::SharedSlice<uint8_t>::from_vector(std::move(corrupt)));
        EXPECT_TRUE(r.is_err() && r.error().is(TelemetryError::Kind::Unpack, "crc32 mismatch")) << err_text(r);
    }
    // Public packed owner path and actual second-router delivery, not predicate alone.
    const uint64_t id = p.packet_id();
    unwrap(f->writer->tx_packed(wire));
    f->drain();
    EXPECT_EQ(f->finish("packed_numeric", {id}), std::vector<uint64_t>{id});
}

TEST(TxManagedOrderOriginalOrder, QueuedTwoSidesOneBusySuccessNeverReplays) {
    auto f = Fixture::make();
    SecondPeer second_peer = attach_second_actual_peer(*f);
    const DataType ty = f->ty;
    f->armed->store(true, std::memory_order_release);
    Worker discovery = spawn_discovery(f->writer);
    ASSERT_TRUE(f->entered->recv_timeout(3s));
    std::vector<uint64_t> ids;
    for (uint8_t v : {3, 2, 1, 0}) {
        Packet p = multi_packet(*f, second_peer.ep, v);
        assert_two_selected_no_managed_cohort(*f, p);
        ids.push_back(p.packet_id());
        f->submit(std::move(p));
    }
    unwrap(f->writer->dispatch_tx_queue_with_timeout(1));
    unwrap(second_peer.router->process_all_queues());
    EXPECT_EQ(second_peer.got->get(), std::vector<uint64_t>{ids[0]});
    EXPECT_TRUE(f->seen->get().empty());
    {
        auto st = f->writer->state.lock();
        size_t local = 0, tail = 0;
        for (const TxQueued& q : st->transmit_queue.iter()) {
            if (q.accepted_type != ty.as_u32()) continue;
            if (RouterInner::local_ordered_side(q)) ++local;
            if (q.delivery_state == QueuedDelivery::OrderedTail) ++tail;
        }
        EXPECT_EQ(local, 1u);
        EXPECT_EQ(tail, 3u);
    }
    unwrap(f->writer->dispatch_tx_queue_with_timeout(1));
    unwrap(second_peer.router->process_all_queues());
    EXPECT_EQ(second_peer.got->get(), std::vector<uint64_t>{ids[0]}) << "successful side is not replayed";
    f->clock->fetch_add(1, std::memory_order_relaxed);
    f->release->send();
    unwrap(discovery.get());
    for (int i = 0; i < 8; ++i) {
        unwrap(f->writer->process_all_queues());
        unwrap(f->peer->process_all_queues());
        unwrap(second_peer.router->process_all_queues());
        f->clock->fetch_add(1, std::memory_order_relaxed);
    }
    EXPECT_EQ(second_peer.got->get(), ids);
    EXPECT_EQ(f->finish("two_sides_one_busy", ids), ids);
}

}  // namespace
