// Port of src/router/latest/tests/report_pressure.rs: large and concurrent
// reports under fresh-sample pressure.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

Result<void> ok_handler(std::span<const uint8_t>) { return Ok(); }

size_t latest_turn_markers(const RouterInner& st) {
    size_t marked = 0;
    for (const TxQueued& q : st.transmit_queue.iter()) {
        if ((q.disposable & TX_LATEST_TURN) != 0) ++marked;
    }
    return marked;
}

TEST(SidefxLatestReportPressure, partially_admitted_large_report_finishes_before_canonical_turns_resume) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = router_with_clock(config_with_sender("GS"), now);
    auto allowance = std::make_shared<std::atomic<size_t>>(1);
    auto output = std::make_shared<Captured>();
    const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(80);
    const RouterSideId side = router->add_side_packed_with_options(
        "radio",
        [allowance, output](std::span<const uint8_t> raw) -> Result<void> {
            if (!take_credit(*allowance, 1)) return busy_error();
            output->push(raw);
            return Ok();
        },
        opts);
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    const Packet schema_packet = unpack(captured_local_gs());
    auto [ty, ep] = schema("LATEST_LARGE_MARKED_OWNER", ReliableMode::None, 0);
    const Packet original = must(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "FC", 0, 7,
                                                        sedsnet::SharedSlice<uint8_t>::from_vector(Bytes(1024, 0x55))));
    must(router->emit_internal_tx(RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(schema_packet)},
                                  true, true));
    must(router->queue_latest_egress(side, std::nullopt, RouterItem::from_packet(original)));
    must(router->dispatch_tx_queue_with_timeout(0));
    auto receiver = router_with_clock(config_with_sender("RF"), now);
    const RouterSideId input = receiver->add_side_packed_with_options("radio", ok_handler, opts);
    bool original_received = false;
    bool saw_partial_marker = false;
    size_t schema_frames_during_large = 0;
    size_t catalog_frames_before_large = 0;
    std::optional<uint32_t> schema_transfer;
    for (uint64_t ms = 1; ms <= 64; ++ms) {
        now->store(ms);
        allowance->store(1);
        must(router->queue_latest_egress(side, std::nullopt, packet(ty, {ep}, "FC", ms, 16)));
        must(router->dispatch_tx_queue_with_timeout(0));
        {
            auto st = router->state.lock();
            const size_t marked = latest_turn_markers(*st);
            EXPECT_LE(marked, 1u) << "a fresh grant has exactly one immutable owner";
            saw_partial_marker |= marked == 1;
        }
        for (const auto& raw : output->take()) {
            // The captured catalog's transfer, learned from its first chunk.
            if (auto chunk = test::test_parse_chunk_frame(raw)) {
                const auto& [transfer, index, total, prefix] = *chunk;
                (void)total;
                if (index == 0) {
                    auto info = wire_format::peek_frame_info_inner(prefix);
                    if (info.is_ok() && info.value().envelope.ty == DataType::DISCOVERY_SCHEMA) {
                        schema_transfer = transfer;
                    }
                }
            }
            const auto chunk = test::test_parse_chunk_frame(raw);
            const bool schema_chunk = chunk.has_value() && std::optional<uint32_t>(std::get<0>(*chunk)) == schema_transfer;
            if (schema_chunk && !original_received) {
                if (saw_partial_marker && ms > 1) {
                    schema_frames_during_large += 1;
                } else {
                    catalog_frames_before_large += 1;
                }
            }
            if (auto canonical = decode(*receiver, input, raw)) {
                const Packet p = unpack(*canonical);
                if (p.packet_id() == original.packet_id()) {
                    EXPECT_TRUE(p == original);
                    original_received = true;
                }
            }
        }
        if (original_received) break;
    }
    EXPECT_GT(catalog_frames_before_large, 0u);
    EXPECT_TRUE(saw_partial_marker && original_received) << "the actual partial SDT owner must finish";
    EXPECT_EQ(schema_frames_during_large, 0u)
        << "canonical service must not steal an already-started report's remaining fragments";
}

TEST(SidefxLatestReportPressure, queued_dispatch_snapshot_cannot_pick_up_a_later_policy_generation) {
    auto router = router_at(config_with_sender("GS"), 0);
    auto allowance = std::make_shared<std::atomic<size_t>>(1);
    const RouterSideId side = router->add_side_packed("radio", [allowance](std::span<const uint8_t>) -> Result<void> {
        if (!take_credit(*allowance, 1)) return busy_error();
        return Ok();
    });
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    const Packet original = unpack(captured_local_gs());
    std::optional<TxWork> work;
    {
        auto st = router->state.lock();
        st->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(80);
        must(st->push_transmit(queued(side, RouterItem::from_packet(original))));
        work = pop_transmit_queue_locked(*st, 0, false);
    }
    ASSERT_TRUE(work.has_value());
    const EgressService old = work->service;
    must(router->set_latest_value_side(std::nullopt));
    must(router->set_latest_value_side(side));
    EXPECT_NE(router->state.lock()->latest_service_seq, old.token);
    must(router->dispatch_queued_item(std::move(*work)));
    auto st = router->state.lock();
    EXPECT_EQ(st->latest_turn_credit, 0);
    EXPECT_EQ(st->latest_turn_phase, 0);
    bool retained = false;
    for (const TxQueued& q : st->transmit_queue.iter()) {
        EXPECT_EQ(q.disposable & (TX_CANONICAL_TURN | TX_LATEST_TURN), 0);
        const auto* to_side = q.item.as_to_side();
        if (to_side != nullptr && to_side->data.as_packet() != nullptr && *to_side->data.as_packet() == original) {
            retained = true;
        }
    }
    EXPECT_TRUE(retained) << "generation invalidation retains the original partially accepted owner";
}

TEST(SidefxLatestReportPressure, egress_transition_and_service_sequence_exhaustion_fail_closed_without_owner_loss) {
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    EgressService old;
    {
        auto st = router->state.lock();
        st->latest_service_seq = 10;
        st->latest_turn_phase = 3;
        st->latest_turn_credit = 80;
        old.token = 10;
        old.side = 1;
        old.kind = 1;
    }
    must(router->set_side_egress_enabled(side, false));
    must(router->set_side_egress_enabled(side, true));
    DispatchContext context;
    context.admitted = true;
    context.completion_flags = TX_CANONICAL_OWED;
    context.latest_service = old;
    EXPECT_EQ(router->current_egress_requeue(context), (std::pair<uint8_t, bool>{0, false}));
    router->finish_dispatch_turn(false, context);
    EXPECT_EQ(router->state.lock()->latest_turn_credit, 0);
    EXPECT_EQ(router->state.lock()->latest_turn_phase, 0);
    const Packet original = unpack(captured_local_gs());
    {
        auto st = router->state.lock();
        st->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(80);
        must(st->push_transmit(queued(side, RouterItem::from_packet(original))));
        st->latest_service_seq = UINT32_MAX;
    }
    EXPECT_TRUE(router->set_latest_value_side(side).is_err());
    auto st = router->state.lock();
    auto work = pop_transmit_queue_locked(*st, 0, false);
    ASSERT_TRUE(work.has_value());
    EXPECT_EQ(st->latest_side(), std::nullopt) << "exhaustion disables only the optional policy";
    EXPECT_EQ(work->service.side, 0);
    const auto* to_side = work->queued.item.as_to_side();
    ASSERT_NE(to_side, nullptr);
    ASSERT_NE(to_side->data.as_packet(), nullptr);
    EXPECT_TRUE(*to_side->data.as_packet() == original) << "fallback work retains the exact original owner";
}

TEST(SidefxLatestReportPressure, five_concurrent_catalogs_retain_all_owners_under_fresh_report_pressure) {
    FiniteRadio f(false);
    must(f.router->set_latest_value_side(f.side));
    std::vector<std::pair<DataType, DataEndpoint>> flows;
    for (int n = 0; n < 8; ++n) {
        flows.push_back(schema("CATALOG_CAPACITY_REPORT_" + std::to_string(n), ReliableMode::None, 0));
    }
    std::vector<CatalogRecord> expected = f.queue_catalogs("CAT_", 5, 80);
    auto receiver = f.receiver("GS");
    const RouterSideId input = receiver->add_side_packed_with_options("finite-radio", ok_handler, f.options);
    std::vector<CatalogRecord> completed;
    std::optional<TelemetryError> terminal;
    for (uint64_t ms = 0; ms <= 5000; ++ms) {
        f.now->store(ms);
        f.allowance->store(80);
        for (const auto& [ty, ep] : flows) {
            EXPECT_TRUE(must(f.router->queue_latest_egress(f.side, std::nullopt, packet(ty, {ep}, "FC", ms, 16))));
        }
        auto result = f.router->dispatch_tx_queue_with_timeout(0);
        for (const auto& frame : f.accepted->take()) {
            if (auto raw = decode(*receiver, input, frame)) {
                const Packet p = unpack(*raw);
                if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
                    must(discovery::decode_discovery_schema(p));
                    completed.emplace_back(p.packet_id(), to_vec(p.payload()));
                }
            }
        }
        // (Upstream also records per-pass `Debug` diagnostics; not ported.)
        if (result.is_err()) {
            terminal = result.error();
            break;
        }
        if (completed.size() == expected.size()) break;
    }
    EXPECT_FALSE(terminal.has_value()) << "a legal fifth canonical catalog must retain its owner and service prior "
                                          "cursors, not return a terminal saturation error";
    sort_by_id(expected);
    sort_by_id(completed);
    EXPECT_EQ(completed, expected) << "all original catalog IDs and exact payloads complete once before expiry; no "
                                      "owner is silently lost";
}

TEST(SidefxLatestReportPressure, late_fragmented_fresh_report_survives_four_existing_catalog_prefixes) {
    FiniteRadio f(true);
    EXPECT_EQ(f.router->state.lock()->latest_side(), std::nullopt);
    std::vector<CatalogRecord> expected_catalogs = f.queue_catalogs("LATE_CAT_", 4, 160);
    for (int i = 0; i < 4; ++i) {
        f.allowance->store(80);
        must(f.router->dispatch_tx_queue_with_timeout(1));
        f.now->fetch_add(1);
    }
    const std::vector<Bytes> first_frames = f.accepted->take();
    ASSERT_EQ(first_frames.size(), 4u) << "one actual accepted prefix per pre-policy turn";
    std::set<uint32_t> transfers;
    for (const auto& raw : first_frames) {
        EXPECT_TRUE(!raw.empty() && raw[0] == 0x61);
        transfers.insert(chunk_transfer(raw));
    }
    EXPECT_EQ(transfers.size(), 4u) << "four different original catalog transfers actually started";
    EXPECT_EQ(live_cursors(*f.router->state.lock(), f.side), 4u)
        << "the negative precondition is four real live cursors, never fabricated state";
    must(f.router->set_latest_value_side(f.side));
    EXPECT_EQ(f.router->state.lock()->latest_turn_credit, 0) << "policy enable does not invent credit";
    auto [ty, ep] = schema("CAPACITY_LATE_FRAGMENTED_FRESH", ReliableMode::None, 0);
    const Packet original = must(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "FC", f.now->load(),
                                                        7, sedsnet::SharedSlice<uint8_t>::from_vector(Bytes(1024, 0x55))));
    EXPECT_TRUE(must(f.router->queue_latest_egress(f.side, std::nullopt, RouterItem::from_packet(original))));
    auto receiver = f.receiver("GS");
    const RouterSideId input = receiver->add_side_packed_with_options("finite-radio", ok_handler, f.options);
    for (const auto& frame : first_frames) {
        EXPECT_FALSE(decode(*receiver, input, frame).has_value());
    }
    DrainState state = drain_fresh(f, *receiver, input, original, expected_catalogs.size(),
                                   [](const Bytes&, const DrainState&) {});
    EXPECT_TRUE(state.errors.empty())
        << "an earned fragmented fresh owner must survive full catalog cursor capacity without terminal loss";
    EXPECT_TRUE(state.original_received)
        << "a waiting latest marker must not pin ahead of live catalog continuations until expiry";
    sort_by_id(expected_catalogs);
    sort_by_id(state.completed_catalogs);
    EXPECT_EQ(state.completed_catalogs, expected_catalogs) << "every exact original catalog also completes once";
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
