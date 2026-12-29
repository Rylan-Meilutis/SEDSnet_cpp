// Port of upstream src/tests/router_cold_cycle_trace/admission_and_layout.rs.
//
// Side reuse, admission tokens, route layout and compact parking.
#include <gtest/gtest.h>

#include <future>
#include <thread>

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif
#include "tx_cold_cycle_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::cold_cycle;
using namespace std::chrono_literals;

TEST(TxColdCycleAdmissionAndLayout, CycleHeldCallbackSideReuseIsAbaSafe) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}});
    std::shared_ptr<Router> node = f.routers[1];
    const DataType ty = f.ty;
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    auto first_call = std::make_shared<std::atomic<bool>>(true);
    std::weak_ptr<Router> weak = node;
    unwrap(node->on_network_variable_update(ty, [=](const Packet&) -> Result<void> {
        if (first_call->exchange(false, std::memory_order_relaxed)) {
            entered->send();
            release->recv();
            (void)weak.lock()->invalidate_network_variable_cache(ty);
            return Err(TelemetryError::Io("old side validation rejected"));
        }
        return Ok();
    }));
    Packet packet = make_packet(ty, f.ep, "writer", 99, one_byte(1), 43);
    const uint64_t id = packet.packet_id();
    const uint64_t target = Router::sender_hash(node->sender().view());
    RouterItem data = unwrap(f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)),
                                                                        std::span<const uint64_t>(&target, 1)));
    const std::vector<uint8_t> wire = item_wire(data);
    const RouterSideId old = f.link(3, 1).side;
    std::shared_ptr<Router> worker = node;
    const std::vector<uint8_t> first_wire = wire;
    auto join = std::async(std::launch::async,
                           [worker, first_wire, old] { return worker->rx_packed_from_side(first_wire, old); });
    ASSERT_TRUE(entered->recv_timeout(2s));
    const uint64_t token = node->state.lock()->reliable_return_routes.at(id).local_admission_token;
    unwrap(node->remove_side(old));
    const RouterSideId replacement = node->add_side_packed_with_options(
        "replacement", [](std::span<const uint8_t>) -> Result<void> { return Ok(); },
        RouterSideOptions{}.with_small_packet_transport(192));
    EXPECT_EQ(replacement, old);
    EXPECT_TRUE(node->rx_packed_from_side(wire, replacement).is_err());
    {
        auto state = node->state.lock();
        const auto& route = state->reliable_return_routes.at(id);
        EXPECT_EQ(route.local_admission_token, token);
        EXPECT_TRUE(route.admission_cancelled);
        EXPECT_FALSE(route.local_admission_completed);
    }
    release->send();
    EXPECT_TRUE(join.get().is_err());
    EXPECT_EQ(node->state.lock()->reliable_return_routes.count(id), 0u);
    unwrap(node->rx_packed_from_side(wire, replacement));
    {
        auto state = node->state.lock();
        const auto& route = state->reliable_return_routes.at(id);
        EXPECT_EQ(route.local_admission_token, 0u);
        EXPECT_FALSE(route.admission_cancelled);
        EXPECT_TRUE(route.local_admission_completed);
        EXPECT_GT(state->local_admission_sequence, token);
    }
}

TEST(TxColdCycleAdmissionAndLayout, CycleAdmissionTokenExhaustionIsFailClosed) {
    Fixture f = cycle_fixture({{0, 1}});
    const auto& node = f.routers[1];
    const RouterSideId side = f.link(0, 1).side;
    node->state.lock()->local_admission_sequence = UINT64_MAX;
    const size_t count = node->state.lock()->reliable_return_routes.size();
    EXPECT_TRUE(node->begin_reliable_local_admission(side, 101).is_err());
    EXPECT_EQ(node->state.lock()->reliable_return_routes.size(), count);
    EXPECT_EQ(node->state.lock()->local_admission_sequence, UINT64_MAX);
}

TEST(TxColdCycleAdmissionAndLayout, CycleAcyclicFailedEndpointWithAcceptedChildrenHasNoLocalReceipt) {
    DataType ty;
    DataEndpoint ep;
    {
        Fixture seed = cycle_fixture({{0, 1}, {1, 2}});
        ty = seed.ty;
        ep = seed.ep;
    }
    Fixture f = Fixture::new_with_endpoint_failure("acyclic_endpoint_refused", {{0, 1}, {1, 2}}, false, ty, ep, true);
    Packet packet = make_packet(ty, ep, "writer", 99, one_byte(1), 44);
    const uint64_t id = packet.packet_id();
    const uint64_t owners[2] = {
        Router::sender_hash(f.routers[1]->sender().view()),
        Router::sender_hash(f.routers[2]->sender().view()),
    };
    RouterItem data = unwrap(
        f.routers[0]->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), std::span(owners)));
    Packet framed = data.as_packet() != nullptr ? *data.as_packet()
                                                : unwrap(wire_format::unpack_packet(item_wire(data)));
    unwrap(f.routers[0]->set_network_variable(std::move(framed)));
    f.pump(100, 300);
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u) << "downstream child actually accepted";
    EXPECT_GT(f.errors, 0u);
    auto receipt = [&](size_t from, const Fixture& fx) {
        return std::any_of(fx.frames.begin(), fx.frames.end(), [&](const auto& fr) {
            if (std::get<0>(fr) != from) return false;
            auto p = wire_format::unpack_packet(std::get<2>(fr));
            return p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK &&
                   payload_is_id(p.value().payload(), id) &&
                   Router::end_to_end_ack_sender_hash(p.value()) == std::optional<uint64_t>(owners[from - 1]);
        });
    };
    EXPECT_TRUE(receipt(2, f)) << "real exact frozen child receipt must arrive";
    EXPECT_FALSE(receipt(1, f)) << "failed local endpoint cannot receive aggregate success from its accepted child";
    {
        auto state = f.routers[0]->state.lock();
        auto it = state->end_to_end_reliable_tx.find(id);
        ASSERT_NE(it, state->end_to_end_reliable_tx.end()) << "local receipt still owed";
        const auto& pending = it->second->pending_destinations;
        EXPECT_EQ(pending.count(owners[0]), 1u);
        EXPECT_EQ(pending.count(owners[1]), 0u);
    }
    f.endpoint_reject->store(false, std::memory_order_relaxed);
    f.pump(400, 100);
    EXPECT_TRUE(receipt(1, f)) << "same-parent retry reaches genuine callback acceptance";
    EXPECT_FALSE(f.owes(0, id));
}

TEST(TxColdCycleAdmissionAndLayout, CycleFourIndependentBackedgesDoNotSerializeDeadline) {
    Fixture f = cycle_fixture({{0, 1},
                               {1, 2},
                               {2, 3},
                               {3, 1},
                               {1, 4},
                               {4, 5},
                               {5, 1},
                               {1, 6},
                               {6, 7},
                               {7, 1},
                               {1, 8},
                               {8, 9},
                               {9, 1}});
    f.publish(1, 1);
    f.pump(100, 500);
    EXPECT_EQ(f.callbacks->load(std::memory_order_relaxed), 1u);
    EXPECT_EQ(f.errors, 0u);
    EXPECT_TRUE(f.all_settled()) << "independent duplicate edges must not wait behind each other's retry cooldown";
}

// Not ported: cycle_route_layout_reports_real_host_growth -- it measures Rust
// type layout: core::mem::size_of of `ReliableReturnRouteState` (which rustc
// reorders and packs) against a literal Rust baseline struct. C++ keeps
// upstream's field order without reordering, so a sizeof comparison would
// measure a different layout, not the upstream property.

TEST(TxColdCycleAdmissionAndLayout, CycleAfterDrainDuplicatesHaveOneReceiptPerInputAndNoDataReplay) {
    Fixture f = cycle_fixture({{0, 1}, {1, 2}, {2, 3}, {3, 1}, {2, 4}});
    f.link(2, 4).blocked->store(true, std::memory_order_relaxed);
    f.publish(1, 1);
    const uint64_t id = owner_id(f);
    f.pump(100, 10);
    std::vector<uint8_t> duplicate;
    {
        auto it = std::find_if(f.frames.begin(), f.frames.end(), [&](const auto& fr) {
            return std::get<0>(fr) == 3 && std::get<1>(fr) == 1 && envelope_is(std::get<2>(fr), f.ty);
        });
        ASSERT_NE(it, f.frames.end());
        duplicate = std::get<2>(*it);
    }
    const RouterSideId src = f.link(3, 1).side;
    const uint64_t owner = Router::sender_hash(f.routers[1]->sender().view());
    auto receipts = [&](const Fixture& fx) {
        return std::count_if(fx.frames.begin(), fx.frames.end(), [&](const auto& fr) {
            if (std::get<0>(fr) != 1) return false;
            auto p = wire_format::unpack_packet(std::get<2>(fr));
            return p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK &&
                   payload_is_id(p.value().payload(), id) &&
                   Router::end_to_end_ack_sender_hash(p.value()) == std::optional<uint64_t>(owner);
        });
    };
    auto data = [&](const Fixture& fx) {
        return std::count_if(fx.frames.begin(), fx.frames.end(), [&](const auto& fr) {
            return std::get<0>(fr) == 1 && envelope_is(std::get<2>(fr), fx.ty);
        });
    };
    const auto before = receipts(f);
    const auto before_data = data(f);
    for (uint64_t i = 0; i < 32; ++i) {
        f.clock->store(110 + i, std::memory_order_relaxed);
        unwrap(f.routers[1]->rx_packed_from_side(duplicate, src));
        f.pump(110 + i, 1);
    }
    EXPECT_EQ(receipts(f) - before, 32) << "at most one side-directed receipt per valid input after physical drain";
    EXPECT_EQ(data(f), before_data) << "duplicate closure never expands/reforwards the value";
    EXPECT_TRUE(f.owes(2, id)) << "the distinct missing child remains owed by its segment proxy";
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(TxColdCycleAdmissionAndLayout, CycleCompactPositiveParkedOwnerAndReceiptScansStayUnpinned) {
    struct Restore {
        std::shared_ptr<packet_store::PacketStore> saved;
        ~Restore() { packet_store::set_default_store(std::move(saved)); }
    } restore{packet_store::default_store()};
    std::shared_ptr<packet_store::PacketStore> store = unwrap(packet_store::PacketStore::make(32768, 512, 512));
    packet_store::set_default_store(store);
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_CYCLE_COMPACT_ENDPOINT", false));
    DataType ty = unwrap(config::register_data_type_with_description(
        "GENERIC_CYCLE_COMPACT_VALUE", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16));
    std::optional<Link> held;
    std::optional<RouterRxItem> item;
    {
        Fixture f = Fixture::make("parked_cycle", {{0, 1}, {1, 2}, {2, 3}, {3, 1}}, false, ty, ep);
        held = f.remove_link(3, 1);
        uint32_t seed = 0x73912468u;
        std::vector<uint8_t> payload(1024);
        for (auto& b : payload) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            b = static_cast<uint8_t>(seed);
        }
        Packet packet = make_packet(ty, ep, "writer", 99, sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)), 45);
        const uint64_t id = packet.packet_id();
        unwrap(f.routers[0]->set_network_variable(std::move(packet)));
        f.pump(100, 20);
        // A segment proxy acknowledges on acceptance and owns delivery behind it,
        // so a router whose segment completed holds no record. The proxy (1),
        // still owed over the held back edge, and the cycle's far router (3), whose
        // record is the duplicate input below, both still own one.
        for (size_t index : {size_t{1}, size_t{3}}) {
            EXPECT_TRUE(f.owes(index, id)) << "router " << index << " still owns its segment's delivery";
        }
        // Move actual retained canonical owner bytes into the configured arena. The
        // bytes, frozen recipients and ownership maps stay exact; this gives a
        // positive witness even when automatic parking thresholds differ by profile.
        for (size_t r = 0; r < 4; ++r) {
            auto st = f.routers[r]->state.lock();
            auto it = st->end_to_end_reliable_tx.find(id);
            if (it == st->end_to_end_reliable_tx.end()) continue;
            if (SharedBytes* bytes = it->second->data.as_packed()) {
                auto handle = unwrap(unwrap(
                    shared_bytes::with_slice(*bytes, [&](std::span<const uint8_t> view) { return store->store(view); })));
                *bytes = SharedBytes::managed(packet_store::ParkedPayload(std::move(handle)));
            }
        }
        RouterItem input = f.routers[3]->state.lock()->end_to_end_reliable_tx.at(id)->data;
        item = RouterRxItem{held->side, input, 254};
        const auto positive = store->stats();
        EXPECT_TRUE(positive.live_bytes >= 1024 && positive.live_handles > 0);
        EXPECT_EQ(positive.pinned_bytes, 0u);
        unwrap(f.routers[1]->queue_duplicate_proxy_edge_receipt(*item, id));
        EXPECT_EQ(ack_count(f, 1, id), 1u);
        // Also make the exact queued ACK an arena owner, exercising the coalescing
        // scan instead of allowing a zero-arena ACK path to pass vacuously.
        {
            auto st = f.routers[1]->state.lock();
            const RouterSideId held_side = held->side;
            for (size_t index = 0; index < st->transmit_queue.len(); ++index) {
                st->transmit_queue.update_metadata(index, [&](TxQueued& queued) {
                    auto* to_side = queued.item.as_to_side();
                    if (to_side == nullptr || to_side->dst != held_side) return;
                    SharedBytes* bytes = to_side->data.as_packed();
                    if (bytes == nullptr) return;
                    const bool is_ack = unwrap(shared_bytes::with_slice(*bytes, [](std::span<const uint8_t> view) {
                        return wire_format::scheduling_type(view) == std::optional<DataType>(DataType::RELIABLE_ACK);
                    }));
                    if (is_ack) {
                        auto handle = unwrap(unwrap(shared_bytes::with_slice(
                            *bytes, [&](std::span<const uint8_t> view) { return store->store(view); })));
                        *bytes = SharedBytes::managed(packet_store::ParkedPayload(std::move(handle)));
                    }
                });
            }
        }
        const auto baseline = store->stats();
        EXPECT_GT(baseline.live_handles, positive.live_handles);
        EXPECT_EQ(baseline.pinned_bytes, 0u);
        for (int i = 0; i < 32; ++i) {
            unwrap(f.routers[1]->queue_duplicate_proxy_edge_receipt(*item, id));
            const auto current = store->stats();
            EXPECT_EQ(std::make_tuple(current.live_bytes, current.live_handles, current.pinned_bytes),
                      std::make_tuple(baseline.live_bytes, baseline.live_handles, size_t{0}));
        }
        std::cerr << "CYCLE_COMPACT_POSITIVE owner=" << positive.debug_string()
                  << " with_queued_receipt=" << baseline.debug_string() << "\n";
        item.reset();
    }
    held.reset();
    const auto final_stats = store->stats();
    EXPECT_EQ(std::make_tuple(final_stats.live_bytes, final_stats.live_handles, final_stats.pinned_bytes),
              std::make_tuple(size_t{0}, size_t{0}, size_t{0}));
}
#endif

}  // namespace
