// Port of src/router/latest/tests/canonical_catalog.rs: canonical catalog
// streams, schema service freshness and refusal handling.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

Result<void> ok_handler(std::span<const uint8_t>) { return Ok(); }

/// `match dispatch { Ok(()) | Err(HandlerError(_)) => {}, Err(e) => panic }`.
void dispatch_tolerating_handler_errors(const Router& router) {
    auto result = router.dispatch_tx_queue_with_timeout(0);
    if (result.is_err() && !is_handler_error(result.error())) {
        throw std::runtime_error("unexpected dispatch error: " + std::string(result.error().message()));
    }
}

TEST(SidefxLatestCanonicalCatalog, canonical_catalog_chunks_do_not_block_independent_latest_reports) {
    auto [ty, ep] = schema("LATEST_CANONICAL_CATALOG", ReliableMode::None, 0);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = router_with_clock(config_with_sender("RF"), now);
    auto allowance = std::make_shared<std::atomic<size_t>>(1);
    auto captured = std::make_shared<Captured>();
    const RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(192);
    const RouterSideId side = router->add_side_packed_with_options(
        "radio",
        [allowance, captured](std::span<const uint8_t> raw) -> Result<void> {
            if (!raw.empty() && raw[0] == side_transport::SIDE_TRANSPORT_KIND_CHUNK && !take_credit(*allowance, 1)) {
                return busy_error();
            }
            captured->push(raw);
            return Ok();
        },
        options);
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    const Packet catalog = must(discovery::build_discovery_schema("RF", 0));
    ASSERT_GT(catalog.payload().size(), 192u);
    const Bytes expected_catalog = to_vec(catalog.payload());
    must(router->emit_internal_tx(RouterTxItem::ToSide{std::nullopt, side, RouterItem::from_packet(catalog)}, true,
                                  true));
    must(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(captured->len(), 1u);
    EXPECT_FALSE(progress_idle(*router->state.lock(), side));
    now->store(2);
    must(router->queue_latest_egress(side, std::nullopt, packet(ty, {ep}, "FC", 2, 1)));
    for (uint64_t tick = 2; tick <= 10; ++tick) {
        now->store(tick);
        dispatch_tolerating_handler_errors(*router);
    }
    EXPECT_GT(captured->len(), 1u) << "a canonical catalog owns no TX dictionary history; independent reports must "
                                      "pass before its remaining chunks";
    // Complete the exact retained transfer, then prove both original owners
    // decode in one real receiver despite report/chunk interleaving.
    allowance->store(1000);
    now->store(12);
    // Busy retry retains and resumes the exact original canonical owner.
    must(router->dispatch_tx_queue_with_timeout(0));
    EXPECT_EQ(router->state.lock()->transmit_queue.len(), 0u);
    auto receiver = router_at(config_with_sender("GS"), 12);
    const RouterSideId input = receiver->add_side_packed_with_options("radio", ok_handler, options);
    std::vector<Bytes> catalogs;
    std::vector<std::pair<uint64_t, Bytes>> reports;
    for (const auto& frame : captured->snapshot()) {
        if (auto canonical = decode(*receiver, input, frame)) {
            const Packet p = unpack(*canonical);
            if (p.data_type() == DataType::DISCOVERY_SCHEMA) catalogs.push_back(to_vec(p.payload()));
            if (p.data_type() == ty) reports.emplace_back(p.timestamp(), to_vec(p.payload()));
        }
    }
    EXPECT_EQ(catalogs, (std::vector<Bytes>{expected_catalog}));
    EXPECT_EQ(reports, (std::vector<std::pair<uint64_t, Bytes>>{{2, Bytes{2}}}));
}

TEST(SidefxLatestCanonicalCatalog, schema_service_keeps_two_five_hz_flows_fresh_under_finite_capacity) {
    const std::array<std::pair<DataType, DataEndpoint>, 2> flows = {
        schema("LATEST_CATALOG_FLOW_A", ReliableMode::None, 0),
        schema("LATEST_CATALOG_FLOW_B", ReliableMode::None, 0),
    };
    const std::array<size_t, 2> sizes = {24, 12};
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = router_with_clock(config_with_sender("RF"), now);
    // Finite synthetic transport: at most 320 B per 200 ms, no unused credit
    // carried forward. This is an SDK service proof, not an RFD profile.
    auto allowance = std::make_shared<std::atomic<size_t>>(320);
    auto accepted = std::make_shared<Captured>();
    const RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(192);
    const RouterSideId side = router->add_side_packed_with_options(
        "finite-radio",
        [allowance, accepted](std::span<const uint8_t> raw) -> Result<void> {
            if (!take_credit(*allowance, raw.size())) return busy_error();
            accepted->push(raw);
            return Ok();
        },
        options);
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    const Packet request = must(discovery::build_discovery_schema_request("GS", 0));
    must(router->learn_discovery_packet(request, side, true));
    // Freeze the real service's one admitted catalog snapshot. Never inject or
    // replace its owner; production poll/dispatch must retain and finish it.
    std::optional<CatalogRecord> found;
    {
        auto st = router->state.lock();
        for (const TxQueued& q : st->transmit_queue.iter()) {
            const auto* to_side = q.item.as_to_side();
            if (to_side == nullptr) continue;
            const Packet* p = to_side->data.as_packet();
            if (p != nullptr && p->data_type() == DataType::DISCOVERY_SCHEMA) {
                found = CatalogRecord{p->packet_id(), to_vec(p->payload())};
                break;
            }
        }
    }
    ASSERT_TRUE(found.has_value()) << "real schema request admitted a catalog";
    const CatalogRecord expected = *found;
    ASSERT_GT(expected.second.size(), 192u);
    const uint64_t duration =
        std::max<uint64_t>(static_cast<uint64_t>((expected.second.size() + 175) / 176) * 200 + 4000, 8000);
    ASSERT_LE(duration, 120000u) << "fixture catalog exceeds bounded native scene";
    auto receiver = router_with_clock(config_with_sender("GS"), now);
    const RouterSideId input = receiver->add_side_packed_with_options("radio", ok_handler, options);
    std::array<std::vector<std::pair<uint64_t, uint64_t>>, 2> reports;
    std::vector<CatalogRecord> catalogs;
    for (uint64_t ms = 0; ms <= duration; ++ms) {
        now->store(ms);
        if (ms % 200 == 0) {
            allowance->store(320);
            for (size_t index = 0; index < flows.size(); ++index) {
                must(router->queue_latest_egress(
                    side, std::nullopt, packet(flows[index].first, {flows[index].second}, "FC", ms, sizes[index])));
            }
        }
        must(router->poll_schema_response_on_side(side));
        {
            auto result = router->dispatch_tx_queue_with_timeout(0);
            if (result.is_err() && !is_handler_error(result.error())) {
                FAIL() << "unexpected finite transport error: " << result.error().message();
            }
        }
        for (const auto& raw : accepted->take()) {
            if (auto canonical = decode(*receiver, input, raw)) {
                const Packet p = unpack(*canonical);
                if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
                    must(discovery::decode_discovery_schema(p));
                    catalogs.emplace_back(p.packet_id(), to_vec(p.payload()));
                }
                for (size_t n = 0; n < flows.size(); ++n) {
                    if (p.data_type() == flows[n].first) {
                        EXPECT_EQ(to_vec(p.payload()), Bytes(sizes[n], static_cast<uint8_t>(p.timestamp())));
                        EXPECT_LE(ms - p.timestamp(), 500u) << "fresh report waited " << (ms - p.timestamp()) << "ms";
                        reports[n].emplace_back(p.timestamp(), ms);
                    }
                }
            }
        }
    }
    EXPECT_EQ(catalogs, (std::vector<CatalogRecord>{expected}))
        << "the actual service must finish the single original catalog";
    auto state = router->state.lock();
    const auto& throttle = state->discovery_side_throttle.at(side);
    EXPECT_TRUE(!throttle.schema_response_active() && !throttle.schema_response_pending());
    for (const auto& flow : reports) {
        ASSERT_FALSE(flow.empty()) << "flow delivered a report";
        EXPECT_LE(flow.front().second, 400u) << "startup schema suppressed the first five-Hz report";
        std::vector<std::pair<uint64_t, uint64_t>> steady;
        for (const auto& row : flow) {
            if (row.first >= 1000) steady.push_back(row);
        }
        EXPECT_GE(static_cast<uint64_t>(steady.size()), (duration - 1000) / 200 - 1)
            << "five-Hz report cadence lost during catalog";
        for (size_t i = 1; i < steady.size(); ++i) {
            EXPECT_LE(steady[i].second - steady[i - 1].second, 400u) << "unbounded report gap";
        }
    }
}

TEST(SidefxLatestCanonicalCatalog, canonical_stream_proof_retains_unknown_and_stateful_first_refusals) {
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    const Packet catalog = must(discovery::build_discovery_schema("RF", 0));
    ASSERT_GT(catalog.payload().size(), 192u);
    const uint64_t key = side_transport::canonical_packet_progress_key(catalog.packet_id(), 192);
    TxQueued owner = queued(side, RouterItem::from_packet(catalog));
    owner.disposable = TX_HISTORY_OWNED;
    auto state = router->state.lock();
    state->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(192);
    must(state->push_transmit(owner));
    EXPECT_TRUE(state->independently_streaming_catalog(*state->transmit_queue.get(0), 0))
        << "the actual canonical streaming branch has no history even at its first refusal";
    EXPECT_EQ(state->latest_blocked_side(0), std::nullopt);
    side_transport::SideTxProgress progress;
    must(progress.begin(key ^ 1, 0, true));
    progress.finish(key ^ 1, 1, 0, Result<void>(busy_error()));
    state->side_transport.at(side)->tx_chunk_progress = Box<side_transport::SideTxProgress>(progress);
    EXPECT_EQ(state->latest_blocked_side(0), std::optional<RouterSideId>(side))
        << "no independent catalog can erase ANY outstanding stateful history";
    state->side_transport.at(side)->tx_chunk_progress.reset();
    state->sides.get_mut()[side]->opts.reliable_enabled = true;
    EXPECT_FALSE(state->independently_streaming_catalog(*state->transmit_queue.get(0), 0))
        << "hop sequencing can transform the Packet before its callback";
    EXPECT_EQ(state->latest_blocked_side(0), std::optional<RouterSideId>(side));
    state->sides.get_mut()[side]->opts.reliable_enabled = false;
    state->retain_transmit([](const TxQueued&) { return false; });
    TxQueued packed_owner = queued(side, packed(wire_format::pack_packet(catalog)));
    packed_owner.disposable = TX_HISTORY_OWNED | TX_CANONICAL_OWED | TX_CANONICAL_SERVED;
    must(state->push_transmit(packed_owner));
    EXPECT_FALSE(state->independently_streaming_catalog(*state->transmit_queue.get(0), 2001))
        << "a type peek cannot exempt Packed canonical or wrapped SDT owners";
    EXPECT_EQ(state->latest_blocked_side(2001), std::optional<RouterSideId>(side));
    EXPECT_EQ(state->transmit_queue.get(0)->disposable & TX_CANONICAL_TURN, 0)
        << "representation conversion invalidates only its private turn flags";
    EXPECT_FALSE(RouterInner::transmit_eviction_candidate(state->transmit_queue).has_value());
}

bool has_history_owner(const RouterInner& st) {
    for (const TxQueued& q : st.transmit_queue.iter()) {
        if (q.disposable == TX_HISTORY_OWNED) return true;
    }
    return false;
}

TEST(SidefxLatestCanonicalCatalog, fair_and_priority_pressure_never_evict_opt_in_encoded_history) {
    auto [ty, ep] = schema("LATEST_HISTORY_EVICT", ReliableMode::None, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    auto st = router->state.lock();
    st->transmit_queue = BoundedDeque<TxQueued>::make(512, 512, 1.0);
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 0, 1))));
    auto work = pop_transmit_queue_locked(*st, 0, false);
    ASSERT_TRUE(work.has_value());
    EXPECT_EQ(work->queued.disposable, TX_HISTORY_OWNED);
    TxQueued retry = work->queued;
    retry.retry_after_ms = 1;
    must(st->push_transmit(retry));
    EXPECT_FALSE(RouterInner::tx_bulk_owner(*st->transmit_queue.get(0)).has_value());
    for (uint64_t tick = 1; tick <= 40; ++tick) {
        (void)st->push_transmit(queued(side, packet(ty, {ep}, "FLOOD_" + std::to_string(tick), tick, 1)));
        EXPECT_TRUE(has_history_owner(*st));
    }
    // Priority admission may reclaim disposable freshness samples, never history.
    TxQueued control = queued(side, packet(ty, {ep}, "CONTROL", 100, 1));
    control.priority = 255;
    must(st->push_transmit(control));
    EXPECT_TRUE(has_history_owner(*st));
    EXPECT_LE(st->transmit_queue.bytes_used(), 512u);
    st->memory.max_queue_budget = st->shared_queue_bytes_used();
    (void)st->push_transmit(queued(side, packet(ty, {ep}, "NEW", 101, 128)));
    EXPECT_TRUE(has_history_owner(*st));
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

void repeated_refusal(uint64_t interval) {
    auto [ty, ep] = schema(interval == 0 ? "LATEST_BUSY_SUBMS" : "LATEST_BUSY_1MS", ReliableMode::None, 0);
    auto [unused_remote_ty, remote] =
        schema(interval == 0 ? "LATEST_BUSY_REMOTE0" : "LATEST_BUSY_REMOTE1", ReliableMode::None, 0);
    (void)unused_remote_ty;
    auto [command, command_ep] =
        schema(interval == 0 ? "LATEST_COMMAND0" : "LATEST_COMMAND1", ReliableMode::None, 255);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto sd = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(ep, [sd](const Packet&) -> Result<void> {
        sd->fetch_add(1);
        return Ok();
    });
    auto router = router_with_clock(config_with_sender("GS", {handler}), now);
    auto busy = std::make_shared<std::atomic<bool>>(true);
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    auto controls = std::make_shared<std::atomic<size_t>>(0);
    auto delivered = std::make_shared<std::pair<std::mutex, std::vector<uint64_t>>>();
    const DataType want = ty;
    const RouterSideId side = router->add_side_packed(
        "radio", [want, busy, attempts, controls, delivered](std::span<const uint8_t> raw) -> Result<void> {
            SEDS_TRY_ASSIGN(const auto info, wire_format::peek_frame_info(raw));
            if (info.envelope.ty == want && !info.ack_only()) {
                attempts->fetch_add(1);
                if (busy->load()) return busy_error();
                std::lock_guard<std::mutex> g(delivered->first);
                delivered->second.push_back(info.envelope.timestamp_ms);
            } else {
                controls->fetch_add(1);
            }
            return Ok();
        });
    router->clear_tx_queue();
    must(router->set_latest_value_side(side));
    must(router->queue_latest_egress(side, std::nullopt, packet(ty, {remote}, "GS", 0, 1)));
    must(router->dispatch_tx_queue_with_timeout(0));
    for (uint64_t tick = 1; tick <= 20; ++tick) {
        now->store(tick * interval);
        must(router->tx_item(RouterTxItem::Broadcast{packet(ty, {ep}, "GS", tick, 1)}));
        must(router->queue_latest_egress(side, std::nullopt, packet(ty, {remote}, "GS", tick, 1)));
        must(router->dispatch_tx_queue_with_timeout(0));
        EXPECT_EQ(ticks(*router->state.lock()).size(), 2u)
            << "one attempted owner plus newest pending, not one attempted owner per sample";
    }
    EXPECT_EQ(attempts->load(), interval == 0 ? 1u : 21u) << "busy service must retry only the existing encoded owner";
    EXPECT_EQ(sd->load(), 20u) << "SD acquisition never slows";
    // Commands and ACKs use their ordinary ownership and remain dispatchable.
    must(router->tx_item_impl(RouterTxItem::ToSide{std::nullopt, side, packet(command, {command_ep}, "GS", 30, 1)},
                              true, false));
    const auto ack = wire_format::pack_reliable_ack("GS", ty, 30, 1);
    must(router->tx_item_impl(RouterTxItem::ToSide{std::nullopt, side, packed(ack)}, true, false));
    EXPECT_EQ(controls->load(), 2u);
    auto other_count = std::make_shared<std::atomic<size_t>>(0);
    const RouterSideId other_side = router->add_side_packet("other-side", [other_count](const Packet&) -> Result<void> {
        other_count->fetch_add(1);
        return Ok();
    });
    for (uint64_t tick = 1; tick <= 20; ++tick) {
        must(router->tx_item_impl(RouterTxItem::ToSide{std::nullopt, other_side, packet(ty, {remote}, "GS", tick, 1)},
                                  true, false));
    }
    EXPECT_EQ(other_count->load(), 20u);
    busy->store(false);
    now->store(30);
    must(router->dispatch_tx_queue_with_timeout(0));
    std::lock_guard<std::mutex> g(delivered->first);
    EXPECT_EQ(delivered->second, (std::vector<uint64_t>{0, 20}));
}

TEST(SidefxLatestCanonicalCatalog,
     submillisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides) {
    repeated_refusal(0);
}

TEST(SidefxLatestCanonicalCatalog,
     millisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides) {
    repeated_refusal(1);
}

TEST(SidefxLatestCanonicalCatalog, invalid_packed_payload_cannot_displace_a_valid_pending_sample) {
    auto [ty, ep] = schema("LATEST_INVALID", ReliableMode::None, 0);
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    const RouterItem item = packet(ty, {ep}, "GS", 2, 1);
    Bytes raw = to_vec(std::span<const uint8_t>(wire_format::pack_packet(*item.as_packet())));
    raw.resize(raw.size() - 4);
    // Valid CRC, malformed header: both endpoint-encoding bits set never
    // occurs in a canonical frame (a v7 frame has no declared payload length
    // to mismatch).
    raw[0] |= 0x60;
    const uint32_t crc = crc32::crc32(raw);
    for (int i = 0; i < 4; ++i) raw.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    const RouterItem invalid = packed(sedsnet::SharedSlice<uint8_t>::from_vector(raw));
    auto st = router->state.lock();
    must(st->push_transmit(queued(side, packet(ty, {ep}, "GS", 1, 1))));
    EXPECT_FALSE(st->latest_data_eligible(invalid, 0));
    must(st->push_transmit(queued(side, invalid)));
    EXPECT_EQ(st->transmit_queue.len(), 2u);
    EXPECT_EQ(with_view<uint64_t>(side_data(*st->transmit_queue.get(0)),
                                  [](const View& v) { return view_timestamp(v); }),
              std::optional<uint64_t>(1));
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
