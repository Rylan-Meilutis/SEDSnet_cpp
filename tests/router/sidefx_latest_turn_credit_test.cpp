// Port of src/router/latest/tests/turn_credit.rs: service turns, earned-byte
// credit and encoding deferral.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

Result<void> ok_handler(std::span<const uint8_t>) { return Ok(); }

TEST(SidefxLatestTurnCredit, setting_and_retry_hint_are_independent_and_remove_clears_policy) {
    auto [router, side] = setup();
    router->state.lock()->tx_policy_flags |= 1;
    must(router->set_latest_value_side(side));
    EXPECT_EQ(router->state.lock()->tx_policy_flags & 1, 1);
    {
        auto st = router->state.lock();
        st->tx_policy_flags &= static_cast<uint8_t>(~1);
        st->refresh_retry_hint();
        EXPECT_EQ(st->latest_side(), std::optional<RouterSideId>(side));
    }
    EXPECT_TRUE(router->set_latest_value_side(127).is_err());
    const RouterSideId packet_side =
        router->add_side_packet("callback", [](const Packet&) -> Result<void> { return Ok(); });
    EXPECT_TRUE(router->set_latest_value_side(packet_side).is_err());
    must(router->remove_side(side));
    EXPECT_EQ(router->state.lock()->latest_side(), std::nullopt);
    must(router->set_latest_value_side(std::nullopt));
}

TEST(SidefxLatestTurnCredit, direct_routing_defers_radio_encoding_but_preserves_sd_every_sample) {
    auto [ty, ep] = schema("LATEST_FANOUT", ReliableMode::None, 0);
    auto [unused_ty, remote_ep] = schema("LATEST_REMOTE", ReliableMode::None, 0);
    (void)unused_ty;
    auto sd_count = std::make_shared<std::atomic<size_t>>(0);
    const DataType want = ty;
    auto handler = EndpointHandler::new_packet_handler(ep, [sd_count, want](const Packet& p) -> Result<void> {
        if (p.data_type() == want) sd_count->fetch_add(1);
        return Ok();
    });
    auto router = router_at(config_with_sender("GS", {handler}), 0);
    auto radio_count = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId side = router->add_side_packed("radio", [radio_count, want](std::span<const uint8_t> raw) -> Result<void> {
        auto f = wire_format::peek_frame_info(raw);
        if (f.is_ok() && f.value().envelope.ty == want) radio_count->fetch_add(1);
        return Ok();
    });
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    for (uint64_t tick = 1; tick <= 10; ++tick) {
        must(router->tx_item(RouterTxItem::Broadcast{packet(ty, {ep, remote_ep}, "GS", tick, 1)}));
    }
    EXPECT_EQ(radio_count->load(), 0u) << "nothing encoded for radio before dispatch";
    EXPECT_EQ(sd_count->load(), 10u) << "local SD/acquisition fanout keeps every value";
    EXPECT_EQ(ticks(*router->state.lock()), (std::vector<uint64_t>{10}));
    must(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(radio_count->load(), 1u);
}

Bytes first_canonical_chunk_for_turn_test() {
    const Packet pkt = unpack(captured_local_gs());
    std::optional<Bytes> first;
    size_t next = 0;
    static const uint8_t sender[] = {'G', 'S'};
    auto result = side_transport::send_packet_chunks(pkt, 80, std::span<const uint8_t>(sender, 2), next,
                                                     [&](std::span<const uint8_t> raw) -> Result<void> {
                                                         if (first.has_value()) return busy_error();
                                                         first = to_vec(raw);
                                                         return Ok();
                                                     });
    EXPECT_TRUE(result.is_err());
    EXPECT_EQ(next, 1u);
    return first.value();
}

EgressService service(uint32_t token, uint8_t side, uint8_t kind) {
    EgressService s;
    s.token = token;
    s.side = side;
    s.kind = kind;
    return s;
}

TEST(SidefxLatestTurnCredit, earned_bytes_require_the_exact_successful_dispatch_reservation) {
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    {
        auto st = router->state.lock();
        st->sides.get_mut()[side]->opts.max_frame_bytes = 80;
        st->latest_service_seq = 7;
        st->latest_turn_phase = 3;
    }
    const EgressService tag = service(7, 1, 1);
    const auto good = RouterTxHandlerFn::Packed(ok_handler);
    const auto busy =
        RouterTxHandlerFn::Packed([](std::span<const uint8_t>) -> Result<void> { return busy_error(); });
    const Bytes raw = first_canonical_chunk_for_turn_test();
    const int32_t len = static_cast<int32_t>(raw.size());
    EXPECT_TRUE(router->packed_handler_call(side, busy, raw, 254, tag).is_err());
    EXPECT_EQ(router->state.lock()->latest_turn_credit, 0);
    must(router->packed_handler_call(side, good, raw, 255, EgressService{}));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, 0) << "control bypass earns no catalog credit";
    must(router->packed_handler_call(side, good, raw, 254, service(6, tag.side, tag.kind)));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, 0) << "stale dispatch cannot earn";
    must(router->packed_handler_call(side, good, raw, 254, tag));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, len);
    router->state.lock()->latest_turn_phase = 4;
    must(router->packed_handler_call(side, good, raw, 0, service(tag.token, tag.side, 2)));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, -len) << "actual bytes spend once and retain bounded debt";
    // Queue completion itself cannot earn/spend a second time.
    DispatchContext context;
    context.admitted = true;
    context.completion_flags = TX_LATEST_TURN;
    context.latest_service = service(tag.token, tag.side, 2);
    router->finish_dispatch_turn(false, context);
    EXPECT_EQ(router->state.lock()->latest_turn_credit, -len);
    {
        auto st = router->state.lock();
        st->latest_turn_phase = 3;
        st->latest_turn_credit = INT32_MAX - 1;
        st->sides.get_mut()[side]->opts.max_frame_bytes = SIZE_MAX;
    }
    must(router->packed_handler_call(side, good, raw, 254, tag));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, INT32_MAX)
        << "MTU*burst and earned bytes saturate without overflow";
}

TEST(SidefxLatestTurnCredit, nested_control_and_rebinding_cannot_consume_the_outer_credit) {
    auto router = router_at(config_with_sender("GS"), 0);
    const RouterSideId side = router->add_side_packed("radio", ok_handler);
    must(router->set_latest_value_side(side));
    {
        auto st = router->state.lock();
        st->latest_service_seq = 10;
        st->latest_turn_phase = 3;
        st->sides.get_mut()[side]->opts.max_frame_bytes = 80;
    }
    std::weak_ptr<Router> weak = router;
    const auto nested = RouterTxHandlerFn::Packed([weak, side](std::span<const uint8_t> raw) -> Result<void> {
        auto r = weak.lock();
        const auto control = RouterTxHandlerFn::Packed(ok_handler);
        SEDS_TRY(r->packed_handler_call(side, control, raw, 255, EgressService{}));
        EXPECT_EQ(r->state.lock()->latest_turn_credit, 0);
        EXPECT_EQ(r->state.lock()->latest_turn_phase, 3);
        return Ok();
    });
    const Bytes raw = first_canonical_chunk_for_turn_test();
    const EgressService tag = service(10, 1, 1);
    must(router->packed_handler_call(side, nested, raw, 254, tag));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, static_cast<int32_t>(raw.size()));
    router->state.lock()->latest_turn_credit = 0;
    const auto rebind = RouterTxHandlerFn::Packed([weak, side](std::span<const uint8_t>) -> Result<void> {
        auto r = weak.lock();
        SEDS_TRY(r->set_latest_value_side(std::nullopt));
        SEDS_TRY(r->set_latest_value_side(side));
        return Ok();
    });
    must(router->packed_handler_call(side, rebind, raw, 254, tag));
    EXPECT_EQ(router->state.lock()->latest_turn_credit, 0);
    DispatchContext old;
    old.admitted = true;
    old.completion_flags = TX_CANONICAL_OWED;
    old.latest_service = tag;
    router->finish_dispatch_turn(false, old);
    EXPECT_EQ(router->state.lock()->latest_turn_phase, 0)
        << "old callback cannot advance a new side-policy generation";
}

TEST(SidefxLatestTurnCredit, large_side_ids_never_alias_an_encoded_latest_service_side) {
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    RouterSideId last = side;
    for (int n = 1; n <= 256; ++n) {
        last = router->add_side_packed("other-" + std::to_string(n), ok_handler);
    }
    EXPECT_GT(last, 255u);
    router->clear_tx_queue();
    EXPECT_TRUE(router->set_latest_value_side(last).is_err());
    auto [ty, ep] = schema("LATEST_LARGE_SIDE", ReliableMode::None, 0);
    TxQueued owner = queued(last, packet(ty, {ep}, "FC", 0, 1));
    owner.disposable = TX_HISTORY_OWNED | TX_LATEST_TURN;
    auto st = router->state.lock();
    st->latest_turn_phase = 4;
    EXPECT_EQ(st->latest_dispatch_tag(owner), 0);
    must(st->push_transmit(owner));
    EXPECT_EQ(st->transmit_queue.get(0)->disposable & TX_LATEST_TURN, 0)
        << "changing an owner destination cannot carry its old-side turn marker";
    EXPECT_EQ(st->latest_side(), std::optional<RouterSideId>(side));
}

TEST(SidefxLatestTurnCredit, turn_flag_space_and_deferred_owner_are_stable_without_payload_or_queue_growth) {
    EXPECT_EQ(TX_DISPOSABLE | TX_LATEST_PENDING | TX_HISTORY_OWNED | TX_E2E_CHILD | TX_E2E_RETRY | TX_CANONICAL_OWED |
                  TX_CANONICAL_SERVED | TX_LATEST_TURN,
              UINT8_MAX);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    const Packet original = unpack(captured_local_gs());
    auto st = router->state.lock();
    st->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(80);
    TxQueued owner = queued(side, RouterItem::from_packet(original));
    owner.disposable = TX_HISTORY_OWNED | TX_CANONICAL_OWED;
    owner.retry_after_ms = 123;
    owner.deferred_since_ms = 0;
    must(st->push_transmit(owner));
    const size_t before = st->transmit_queue.bytes_used();
    EXPECT_FALSE(pop_transmit_queue_locked(*st, 122, false).has_value());
    EXPECT_EQ(st->latest_turn_phase, 1);
    EXPECT_EQ(st->transmit_queue.bytes_used(), before);
    EXPECT_EQ(st->transmit_queue.get(0)->retry_after_ms, 123u);
    EXPECT_EQ(st->transmit_queue.get(0)->deferred_since_ms, 0u);
    auto work = pop_transmit_queue_locked(*st, 123, false);
    ASSERT_TRUE(work.has_value());
    EXPECT_EQ(work->queued.disposable & TX_CANONICAL_OWED, TX_CANONICAL_OWED);
    EXPECT_EQ(work->service.side, 1);
    EXPECT_NE(work->service.token, 0u);
    EXPECT_EQ(st->latest_turn_phase, 3);
    EXPECT_EQ(st->latest_turn_selection(true, 0), std::optional<size_t>(SIZE_MAX))
        << "nested pop cannot steal an in-flight owner";
    const auto* to_side = work->queued.item.as_to_side();
    ASSERT_NE(to_side, nullptr);
    ASSERT_NE(to_side->data.as_packet(), nullptr);
    EXPECT_TRUE(*to_side->data.as_packet() == original);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(SidefxLatestTurnCredit, compact_turn_metadata_scans_never_pin_or_duplicate_the_catalog_payload) {
    const Packet original = unpack(captured_local_gs());
    auto store = must(packet_store::PacketStore::make(8192, 8, SIZE_MAX));
    auto payload = config::StandardSmallPayload::managed(
        packet_store::ParkedPayload(must(store->store(original.payload()))));
    Packet catalog = must(Packet::new_with_owned_wire_contract(
        original.data_type(), SharedSlice<DataEndpoint>::copy_from(original.endpoints()), SharedStr(original.sender()),
        original.timestamp(), original.nonce(), std::move(payload), std::nullopt, std::nullopt));
    must(catalog.park_for_queue());
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    st->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(80);
    TxQueued owner = queued(side, RouterItem::from_packet(std::move(catalog)));
    owner.disposable = TX_HISTORY_OWNED | TX_CANONICAL_OWED;
    owner.retry_after_ms = 1;
    must(st->push_transmit(std::move(owner)));
    const size_t before = st->transmit_queue.bytes_used();
    const size_t live_bytes = store->stats().live_bytes;
    for (int i = 0; i < 1000; ++i) {
        EXPECT_TRUE(st->canonical_catalog_owner(*st->transmit_queue.get(0)));
        EXPECT_EQ(st->latest_blocked_side(0), std::nullopt);
        EXPECT_EQ(st->latest_turn_selection(true, 0), std::optional<size_t>(0));
        EXPECT_EQ(store->stats().pinned_bytes, 0u)
            << "metadata scanning must not hash/read the retained3.7KB payload";
    }
    TxQueued clone = *st->transmit_queue.get(0);
    st->retain_transmit([](const TxQueued&) { return false; });
    must(st->push_transmit(std::move(clone)));
    EXPECT_EQ(st->transmit_queue.bytes_used(), before);
    EXPECT_EQ(store->stats().live_bytes, live_bytes);
    EXPECT_EQ(store->stats().live_handles, 1u);
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
    EXPECT_EQ(st->transmit_queue.get(0)->disposable & TX_CANONICAL_OWED, TX_CANONICAL_OWED);
}
#endif

TEST(SidefxLatestTurnCredit, actual_hop_reliable_and_force_all_schema_paths_preserve_their_encoding_and_ack_owner) {
    for (bool force_all : {false, true}) {
        for (bool hop : {false, true}) {
            RouterConfig config = config_with_sender("GS").with_reliable_enabled(true);
            if (force_all) {
                config = config.with_e2e_encryption(RouterE2eEncryptionMode::ForceAll);
            }
            auto tx = router_at(config, 0);
            auto frames = std::make_shared<Captured>();
            RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(80);
            opts.reliable_enabled = hop;
            const RouterSideId side = tx->add_side_packed_with_options(
                "radio",
                [frames](std::span<const uint8_t> raw) -> Result<void> {
                    frames->push(raw);
                    return Ok();
                },
                opts);
            tx->clear_tx_queue();
            must(tx->set_latest_value_side(side));
            const Packet catalog = unpack(captured_local_gs());
            const TxQueued owner = queued(side, RouterItem::from_packet(catalog));
            EXPECT_EQ(tx->state.lock()->canonical_catalog_owner(owner), !hop);
            // This direct encoder-path proof holds its caller-owned Packet;
            // the separate SchemaRequest service regression proves queue ownership.
            for (int i = 0; i < 100; ++i) {
                auto result = send_reliable_to_side(*tx, side, RouterItem::from_packet(catalog), false);
                if (result.is_ok()) break;
                if (!hop && result.error().is(TelemetryError::Kind::Io, "side tx busy")) continue;
                FAIL() << "unexpected schema path result: " << result.error().message();
            }
            auto rx = router_at(config_with_sender("RF"), 0);
            const RouterSideId input = rx->add_side_packed_with_options("radio", ok_handler, opts);
            std::vector<Bytes> complete;
            for (const auto& raw : frames->snapshot()) {
                if (auto canonical = decode(*rx, input, raw)) complete.push_back(*canonical);
            }
            ASSERT_EQ(complete.size(), 1u);
            const auto info = must(wire_format::peek_routing_frame_info(complete[0]));
            EXPECT_TRUE(unpack(complete[0]) == catalog);
            const auto key = std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32());
            if (hop) {
                ASSERT_TRUE(info.reliable.has_value());
                const uint32_t seq = info.reliable->seq;
                EXPECT_NE(seq, 0u);
                EXPECT_EQ(tx->state.lock()->reliable_tx.at(key).sent.size(), 1u);
                must(tx->rx_packed_from_side(
                    wire_format::pack_reliable_ack("RF", DataType::DISCOVERY_SCHEMA, 0, seq - 1), side));
                EXPECT_EQ(tx->state.lock()->reliable_tx.at(key).sent.size(), 1u);
                must(tx->rx_packed_from_side(wire_format::pack_reliable_ack("RF", DataType::DISCOVERY_SCHEMA, 0, seq),
                                             side));
                EXPECT_TRUE(tx->state.lock()->reliable_tx.at(key).sent.empty());
            } else {
                EXPECT_EQ(complete[0], captured_local_gs());
                EXPECT_TRUE(info.reliable.has_value() &&
                            info.reliable->flags == wire_format::RELIABLE_FLAG_UNSEQUENCED && info.reliable->seq == 0);
                auto st = tx->state.lock();
                for (const auto& [k, state] : st->reliable_tx) {
                    (void)k;
                    EXPECT_TRUE(state.sent.empty());
                }
            }
        }
    }
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
