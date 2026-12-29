// Port of upstream src/tests/router_managed_refresh/priority_and_layout.rs:
// writer priority, native layout charge and compact arena behaviour.
#include "routing_managed_refresh_support.hpp"

#include <cstdio>

#include "config/tuning.hpp"
#include "message_meta.hpp"
#include "packet_store.hpp"
#include "router/rust_sizes.hpp"
#include "shared_bytes.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::managed_refresh_test {
namespace {

using router::DiscoverySideState;
using router::ManagedVariableCacheEntry;
using router::ManagedVariableSubscription;
using router::QueuedDelivery;
using router::RouterInner;
using router::RouterItem;
using router::RouterTxItem;

DataType large_low(DataEndpoint ep) {
    return config::register_data_type_with_description(
               "GENERIC_REFRESH_LARGE_LOW", "Large low schema-priority managed observation",
               MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
               ReliableMode::Ordered, 1)
        .value();
}

std::vector<uint8_t> noise_payload(uint32_t noise) {
    std::vector<uint8_t> payload(1024);
    for (auto& b : payload) {
        noise ^= noise << 13;
        noise ^= noise >> 17;
        noise ^= noise << 5;
        b = static_cast<uint8_t>(noise);
    }
    return payload;
}

const router::TxQueued* queued_hop(const RouterInner& state, uint64_t id) {
    for (const auto& q : state.transmit_queue.iter()) {
        const auto* to_side = q.item.as_to_side();
        if (to_side && Router::get_hash(to_side->data) == id) return &q;
    }
    return nullptr;
}

/// The shared opening of the two large low-priority tests: commit a large
/// value, check the writer's service priority and park one refresh hop on
/// the blocked proxy link. Returns (value id, writer priority).
std::pair<uint64_t, uint8_t> park_large_refresh(Fixture& f, DataType ty, DataEndpoint ep,
                                                const std::vector<uint8_t>& payload) {
    const Packet value =
        Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "writer", 99, bytes_of(payload)).value().with_nonce(1);
    const uint64_t id = value.packet_id();
    EXPECT_TRUE(f.routers[0]->set_network_variable(value).is_ok());
    f.pump(100, 300);
    for (const auto& r : f.routers) {
        EXPECT_EQ(payload_of(r->cached_managed_variable(ty).value()), payload);
        EXPECT_FALSE(r->has_pending_reliable_tx_type(ty));
    }
    EXPECT_FALSE(small_frozen_control(ty, 1, std::nullopt));
    const RouterItem original =
        RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(value)));
    const uint8_t writer_priority = f.routers[0]->item_service_priority(original).value();
    EXPECT_EQ(f.routers[1]->item_service_priority(original).value(), writer_priority);
    EXPECT_LT(Router::item_type_priority(original).value().second, 200)
        << "large original is not a small interactive control";
    return {id, writer_priority};
}

void request_and_park(Fixture& f, DataType ty, uint64_t id, uint8_t writer_priority, size_t payload_len) {
    f.routers[2]->invalidate_network_variable_cache(ty);
    ASSERT_TRUE(f.routers[2]->get_network_variable(ty, std::nullopt).is_ok());
    f.pump(400, 3);
    EXPECT_EQ(hops(f, id), 1u);
    {
        auto state = f.routers[1]->state.lock();
        const router::TxQueued* queued = queued_hop(*state, id);
        ASSERT_NE(queued, nullptr);
        EXPECT_EQ(queued->priority, writer_priority) << "new hop follows actual writer original-item service policy";
        EXPECT_GE(state->transmit_queue.bytes_used(), payload_len)
            << "full logical observation is charged, not only its first chunk";
    }
    f.link(1, 2).blocked->store(true, std::memory_order_relaxed);
    f.pump(403, 3);
}

TEST(RoutingManagedRefreshPriorityAndLayout, GenericManagedRefreshLargeLowPriorityKeepsWriterPolicyAndControlProgress) {
    const DataEndpoint ep = schema().second;
    const DataType ty = large_low(ep);
    const DataEndpoint control_ep = std::get<0>(churn_schema());
    const DataType control_ty = config::register_data_type_with_description(
                                    "GENERIC_REFRESH_INTERACTIVE_CONTROL",
                                    "Independent reliable small control during bulk refusal",
                                    MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                    std::span<const DataEndpoint>(&control_ep, 1), ReliableMode::Ordered, 200)
                                    .value();
    Fixture f("large_low", {{0, 1}, {1, 2}}, false, ty, ep);
    const auto payload = noise_payload(0x1357'2468u);
    const auto [id, writer_priority] = park_large_refresh(f, ty, ep, payload);
    request_and_park(f, ty, id, writer_priority, payload.size());
    const std::string source(f.routers[1]->sender());
    const uint64_t target = Router::sender_hash(std::string_view(f.routers[2]->sender()));
    const Packet control = Packet::new_with_wire_contract(
                               control_ty, std::span<const DataEndpoint>(&control_ep, 1), source, 405, 77, bytes_of({1}),
                               std::nullopt, sedsnet::SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(&target, 1)))
                               .value();
    const uint64_t control_id = control.packet_id();
    ASSERT_TRUE(f.routers[1]->tx_queue(control).is_ok());
    f.pump(406, 30);
    bool receipt = false;
    for (const auto& [from, to, bytes] : f.frames) {
        if (from != 2 || to != 1) continue;
        auto packet = wire_format::unpack_packet(bytes);
        if (packet.is_err()) continue;
        uint8_t id_le[8];
        for (int i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(control_id >> (8 * i));
        auto envelope = wire_format::peek_envelope(bytes);
        if (packet.value().data_type() == DataType::RELIABLE_ACK &&
            payload_of(packet.value()) == std::vector<uint8_t>(id_le, id_le + 8) && envelope.is_ok() &&
            !envelope.value().target_senders.empty() && envelope.value().target_senders[0] == target) {
            receipt = true;
        }
    }
    EXPECT_TRUE(receipt) << "genuine independent control reaches its leaf and returns that frozen owner's exact-ID "
                            "receipt while bulk stays refused";
    {
        auto state = f.routers[1]->state.lock();
        EXPECT_FALSE(state->end_to_end_reliable_tx.contains(control_id));
        bool queued = false;
        for (const auto& q : state->transmit_queue.iter()) {
            if (const RouterItem* data = q.item.data()) {
                queued = queued || Router::get_hash(*data) == control_id;
            } else if (const auto* e2e = q.item.as_end_to_end_replay()) {
                queued = queued || e2e->packet_id == control_id;
            } else if (const auto* hop = q.item.as_reliable_replay()) {
                queued = queued || hop->ty == control_ty;
            }
        }
        EXPECT_FALSE(queued);
    }
    EXPECT_FALSE(f.routers[2]->cached_managed_variable(ty).has_value());
    EXPECT_EQ(hops(f, id), 1u);
    // A later explicit GET cannot create a second queued copy while the
    // unchanged first hop is still retained by the busy transport.
    ASSERT_TRUE(f.routers[2]->get_network_variable(ty, std::nullopt).is_ok());
    f.pump(503, 5);
    EXPECT_EQ(hops(f, id), 1u);
    EXPECT_EQ(pending_grants(f), 0u);
    f.link(1, 2).blocked->store(false, std::memory_order_relaxed);
    f.pump(508, 300);
    const auto received = f.routers[2]->cached_managed_variable(ty);
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(payload_of(*received), payload);
    EXPECT_EQ(received->packet_id(), id);
    EXPECT_EQ(received->timestamp(), 99u);
    EXPECT_EQ(hops(f, id), 0u);
    std::lock_guard<std::mutex> lk(f.priorities->m);
    const auto& priorities = f.priorities->frames;
    const uint8_t wp = writer_priority;
    EXPECT_TRUE(std::any_of(priorities.begin(), priorities.end(),
                            [&](const PriorityFrame& x) { return x.from == 0 && x.to == 1 && x.sdt && x.priority == wp; }));
    EXPECT_TRUE(std::any_of(priorities.begin(), priorities.end(),
                            [&](const PriorityFrame& x) { return x.from == 1 && x.to == 2 && x.sdt && x.priority == wp; }));
    EXPECT_TRUE(std::all_of(priorities.begin(), priorities.end(), [](const PriorityFrame& x) { return !x.sdt || x.len <= 192; }))
        << "large observation keeps actual SDT bounds; opaque chunks do not become canonical interactive frames";
}

TEST(RoutingManagedRefreshPriorityAndLayout, GenericManagedRefreshActualNativeLayoutAndQueueCharge) {
    const auto [ty, ep] = schema();
    const Packet packet =
        Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "writer", 99, bytes_of({1})).value();
    ManagedVariableCacheEntry current;
    current.packet = packet;
    current.sender_address = 1;
    current.packet_is_own = true;
    current.cached_at_ms = 3;
    current.upstream = std::nullopt;
    EXPECT_EQ(current.packet.timestamp(), 99u);
    // Not ported: the `OldCacheEntry` / `ManagedVariableCacheEntry` size
    // comparison (`new_size - old_size <= size_of::<Option<NonZeroUsize>>() +
    // size_of::<Option<Box<Packet>>>()`) checks Rust struct layout only.
    DiscoverySideState route;
    const size_t before = RouterInner::discovery_route_byte_cost(0, route);
    ASSERT_TRUE(router::reserve_managed_subscriptions(route.requested_network_variables, 1).is_ok());
    route.requested_network_variables.push_back(ManagedVariableSubscription{1, 0, 2, 3, 0, ty, 4, 5, true});
    EXPECT_EQ(route.requested_network_variables.size(), route.requested_network_variables.capacity());
    const size_t row = router::rust_size::MANAGED_VARIABLE_SUBSCRIPTION;
    EXPECT_EQ(RouterInner::discovery_route_byte_cost(0, route) - before, row);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(RoutingManagedRefreshPriorityAndLayout, GenericManagedRefreshCompactArenaHasNoRepeatedPinOrHandleGrowth) {
    struct Restore {
        std::shared_ptr<packet_store::PacketStore> saved;
        ~Restore() { packet_store::set_default_store(std::move(saved)); }
    } restore{packet_store::default_store()};
    // Same dedicated shared-process arena size as existing compact router
    // regressions. This measures retention, not any MCU's heap headroom.
    auto store = packet_store::PacketStore::make(32768, 512, 512).value();
    packet_store::set_default_store(store);
    const DataEndpoint ep = schema().second;
    const DataType ty = config::register_data_type_with_description(
                            "GENERIC_REFRESH_COMPACT_LARGE", "Actual arena retention under repeated observed-value refresh",
                            MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                            std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16)
                            .value();
    auto f = std::make_unique<Fixture>("arena", std::vector<std::pair<size_t, size_t>>{{0, 1}, {1, 2}}, false, ty, ep);
    const auto payload = noise_payload(0x7351'2468u);
    const Packet packet =
        Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "writer", 99, bytes_of(payload)).value().with_nonce(17);
    const uint64_t id = packet.packet_id();
    ASSERT_TRUE(f->routers[0]->set_network_variable(packet).is_ok());
    f->pump(100, 300);
    std::optional<std::tuple<size_t, size_t, size_t>> baseline;
    for (int round = 0; round < 17; ++round) {
        SCOPED_TRACE(round);
        EXPECT_TRUE(f->routers[2]->invalidate_network_variable_cache(ty));
        {
            auto got = f->routers[2]->get_network_variable(ty, std::nullopt);
            ASSERT_TRUE(got.is_ok());
            EXPECT_FALSE(got.value().has_value());
        }
        const uint64_t start = f->now() + 1;
        // Stop before the proxy transport callback. Require a real parked
        // queued value, so an idle zero-arena result cannot pass vacuously.
        f->pump(start, 3);
        const auto owned = store->stats();
        EXPECT_TRUE(owned.live_bytes >= payload.size() && owned.live_handles > 0);
        EXPECT_EQ(hops(*f, id), 1u);
        const auto inspected = store->stats();
        for (int i = 0; i < 32; ++i) {
            EXPECT_EQ(hops(*f, id), 1u);
            const auto again = store->stats();
            EXPECT_EQ(std::make_tuple(again.live_bytes, again.live_handles, again.pinned_bytes),
                      std::make_tuple(inspected.live_bytes, inspected.live_handles, inspected.pinned_bytes))
                << "repeated inspection of an owned large Packed hop cannot add pins or materializations";
        }
        f->pump(start + 3, config::runtime_reliable_retransmit_ms() + 5);
        {
            const auto value = f->routers[2]->cached_managed_variable(ty);
            ASSERT_TRUE(value.has_value());
            EXPECT_EQ(value->packet_id(), id);
            EXPECT_EQ(value->timestamp(), 99u);
            EXPECT_EQ(payload_of(*value), payload);
        }
        const auto stats = store->stats();
        const auto now = std::make_tuple(stats.live_bytes, stats.live_handles, stats.pinned_bytes);
        if (baseline) {
            EXPECT_EQ(now, *baseline) << "round" << round
                                      << ": repeated hashing/refresh cannot accumulate retained materializations/pins";
        } else {
            baseline = now;
        }
    }
    f.reset();
    const auto final_stats = store->stats();
    EXPECT_EQ(std::make_tuple(final_stats.live_bytes, final_stats.live_handles, final_stats.pinned_bytes),
              std::make_tuple(size_t{0}, size_t{0}, size_t{0}));
}
#endif

TEST(RoutingManagedRefreshPriorityAndLayout, GenericManagedRefreshKnownQueuedHopMustNotClaimAbort) {
    const DataEndpoint ep = schema().second;
    const DataType ty = large_low(ep);
    const DataEndpoint control_ep = std::get<0>(churn_schema());
    // Same ABORT definition as routing_forget_peer_test.cpp (process-wide
    // registry).
    const DataType control_ty = config::register_data_type_with_description(
                                    "ABORT", "Diagnostic application Stop ownership",
                                    MessageElement::Dynamic(MessageDataType::String, MessageClass::Error),
                                    std::span<const DataEndpoint>(&control_ep, 1), ReliableMode::Unordered, 0)
                                    .value();
    Fixture f("large_low", {{0, 1}, {1, 2}}, false, ty, ep);
    const auto payload = noise_payload(0x1357'2468u);
    const auto [id, writer_priority] = park_large_refresh(f, ty, ep, payload);
    EXPECT_FALSE(f.routers[1]->has_pending_reliable_tx_type(control_ty)) << "settled baseline has no Stop ownership";
    request_and_park(f, ty, id, writer_priority, payload.size());
    const Router& node = *f.routers[1];
    std::vector<uint64_t> unknown_packed;
    std::vector<std::tuple<uint64_t, uint32_t, uint32_t, QueuedDelivery>> queue;
    {
        auto state = node.state.lock();
        for (const auto& queued : state->transmit_queue.iter()) {
            const RouterItem* data = queued.item.data();
            if (!data) {
                ADD_FAILURE() << "fixture unexpectedly contains a retry marker";
                std::abort();
            }
            const uint64_t packet_id = Router::get_hash(*data);
            const DataType logical = Router::item_data_type(*data).value();
            EXPECT_NE(logical, control_ty);
            if (queued.accepted_type == 0 && data->is_packed()) unknown_packed.push_back(packet_id);
            queue.emplace_back(packet_id, logical.as_u32(), queued.accepted_type, queued.delivery_state);
        }
        EXPECT_TRUE(state->end_to_end_reliable_tx.empty()) << "retained-owner wildcard is not the cause";
        for (const auto& [key, owner] : state->reliable_tx) {
            EXPECT_TRUE(key.second != control_ty.as_u32() || owner.sent.empty());
        }
    }
    EXPECT_TRUE(unknown_packed.empty()) << "known refresh hop must carry cached type before parking";
    EXPECT_EQ(queue, (std::vector<std::tuple<uint64_t, uint32_t, uint32_t, QueuedDelivery>>{
                         {id, ty.as_u32(), ty.as_u32(), QueuedDelivery::Untracked}}));
    EXPECT_EQ(node.active_queued_tx.load(std::memory_order_acquire), 0u) << "no active dispatch wildcard is involved";
    const bool pending = node.has_pending_reliable_tx_type(control_ty);
    EXPECT_FALSE(pending) << "known non-Stop managed refresh must not masquerade as pending ABORT";

    // Positive control: a genuine queued application Stop remains visible.
    const std::vector<uint8_t> stop_bytes = {'s', 't', 'o', 'p'};
    const Packet stop = Packet::new_with_nonce(control_ty, std::span<const DataEndpoint>(&control_ep, 1), "writer", 405, 2,
                                               bytes_of(stop_bytes))
                            .value();
    const uint64_t stop_id = stop.packet_id();
    ASSERT_TRUE(node.tx_packed_queue(wire_format::pack_packet(stop)).is_ok());
    {
        auto state = node.state.lock();
        bool found = false;
        for (const auto& queued : state->transmit_queue.iter()) {
            const auto* b = queued.item.as_broadcast();
            if (!b) continue;
            auto logical = Router::item_data_type(b->data);
            if (Router::get_hash(b->data) == stop_id && logical.is_ok() && logical.value() == control_ty &&
                queued.accepted_type == control_ty.as_u32()) {
                found = true;
            }
        }
        EXPECT_TRUE(found) << "exact Stop packet must have a queued logical owner";
    }
    EXPECT_TRUE(node.has_pending_reliable_tx_type(control_ty));
}

}  // namespace
}  // namespace sedsnet::managed_refresh_test

#endif  // SEDSNET_FEATURE_STD
