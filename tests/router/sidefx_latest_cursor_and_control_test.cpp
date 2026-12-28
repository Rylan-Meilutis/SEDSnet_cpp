// Port of src/router/latest/tests/cursor_and_control.rs: cursor provenance,
// scoped packet ids and control/latest capacity sharing.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

Result<void> ok_handler(std::span<const uint8_t>) { return Ok(); }

TEST(SidefxLatestCursorAndControl, scoped_packet_ids_match_public_and_wire_identity) {
    auto [ty, ep] = schema("SCOPED_ID_EQUIVALENCE", ReliableMode::None, 0);
    const DataEndpoint other = must(config::register_endpoint("SCOPED_ID_OTHER_ENDPOINT", false));
    for (size_t size : {size_t{0}, size_t{1}, size_t{16}, size_t{128}, size_t{4096}}) {
        for (uint64_t timestamp : {uint64_t{0}, uint64_t{127}, uint64_t{65536}, uint64_t{1'767'225'600'000}}) {
            std::vector<uint8_t> bytes(size);
            for (size_t index = 0; index < size; ++index) bytes[index] = static_cast<uint8_t>(index);
            const std::vector<DataEndpoint> eps = {other, ep, other};
            Packet original = must(Packet::new_with_nonce(ty, eps, "SOURCE", timestamp, 19,
                                                          sedsnet::SharedSlice<uint8_t>::from_vector(std::move(bytes))));
            const uint64_t expected = original.packet_id();
            // Parking moves the payload into the packet arena when it exists.
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
            must(original.park_for_queue());
#endif
            EXPECT_EQ(must(original.scoped_packet_id()), expected);
            const auto raw = wire_format::pack_packet(original);
            EXPECT_EQ(must(wire_format::packet_id_from_wire(raw)), expected);
            const Packet decoded = unpack(raw);
            EXPECT_EQ(must(decoded.scoped_packet_id()), expected);
        }
    }
}

TEST(SidefxLatestCursorAndControl, cursor_latest_provenance_survives_retry_but_not_new_owner_or_expiry) {
    side_transport::SideTxProgress progress;
    const Result<void> busy(busy_error());
    EXPECT_EQ(must(progress.begin_classified(11, 10, false, true)), 0u);
    progress.finish(11, 1, 10, busy);
    EXPECT_TRUE(progress.has_live_latest_owner(10));
    EXPECT_EQ(must(progress.begin_classified(11, 11, false, false)), 1u);
    EXPECT_TRUE(progress.has_live_latest_owner(11)) << "retry cannot erase ownership";
    progress.clear_latest_owner();
    EXPECT_FALSE(progress.has_live_latest_owner(11));
    EXPECT_TRUE(progress.has_live_key(11, 11)) << "clearing provenance never clears bytes/progress";
    EXPECT_EQ(must(progress.begin_classified(12, 20, true, true)), 0u);
    progress.finish(12, 1, 20, busy);
    EXPECT_TRUE(progress.has_live_latest_owner(2020));
    EXPECT_FALSE(progress.has_live_latest_owner(2021));
    EXPECT_TRUE(progress.has_available_slot(2021));
    EXPECT_EQ(must(progress.begin_classified(13, 2021, false, false)), 0u);
    EXPECT_FALSE(progress.has_live_latest_owner(2021)) << "expired classification is not inherited";
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(SidefxLatestCursorAndControl, saturated_cursor_selection_and_scoped_ids_never_retain_arena_pins) {
    const Packet original = unpack(captured_local_gs());
    auto store = must(packet_store::PacketStore::make(65536, 16, SIZE_MAX));
    std::optional<packet_store::StoredBytes> stored = must(store->store(original.payload()));
    {
        auto [router, side] = setup();
        must(router->set_latest_value_side(side));
        auto state = router->state.lock();
        state->sides.get_mut()[side]->opts = RouterSideOptions{}.with_small_packet_transport(80);
        side_transport::SideTxProgress progress;
        for (uint16_t nonce = 1; nonce <= 4; ++nonce) {
            const Packet plain = must(Packet::new_with_nonce(
                original.data_type(), original.endpoints(), "SCOPED_CATALOG_" + std::to_string(nonce),
                original.timestamp(), nonce, sedsnet::SharedSlice<uint8_t>::copy_from(original.payload())));
            const uint64_t expected = plain.packet_id();
            auto payload = config::StandardSmallPayload::managed(packet_store::ParkedPayload(*stored));
            Packet managed = must(Packet::new_with_owned_wire_contract(
                original.data_type(), SharedSlice<DataEndpoint>::copy_from(original.endpoints()),
                SharedStr(plain.sender()), original.timestamp(), nonce, std::move(payload), std::nullopt,
                std::nullopt));
            must(managed.park_for_queue());
            EXPECT_EQ(must(managed.scoped_packet_id()), expected);
            const uint64_t key = side_transport::canonical_packet_progress_key(expected, 80);
            must(progress.begin_classified(key, 0, false, false));
            progress.finish(key, 1, 0, Result<void>(busy_error()));
            TxQueued owner = queued(side, RouterItem::from_packet(std::move(managed)));
            owner.disposable = TX_HISTORY_OWNED | TX_CANONICAL_SERVED;
            must(state->push_transmit(std::move(owner)));
        }
        transport_entry(*state, side).tx_chunk_progress = Box<side_transport::SideTxProgress>(progress);
        EXPECT_EQ(state->transmit_queue.len(), 4u)
            << "four distinct source owners avoid legitimate schema-snapshot coalescence";
        const auto before = store->stats();
        EXPECT_EQ(before.pinned_bytes, 0u);
        const size_t queue_bytes = state->transmit_queue.bytes_used();
        for (int i = 0; i < 1000; ++i) {
            const auto selected = state->latest_turn_selection(true, 0);
            EXPECT_TRUE(selected.has_value() && *selected != SIZE_MAX);
            const auto stats = store->stats();
            EXPECT_EQ(stats.pinned_bytes, 0u);
            EXPECT_EQ(stats.live_bytes, before.live_bytes);
            EXPECT_EQ(stats.live_handles, before.live_handles);
            EXPECT_EQ(state->transmit_queue.bytes_used(), queue_bytes);
        }
    }
    stored.reset();
    EXPECT_EQ(store->stats().live_handles, 0u);
    EXPECT_EQ(store->stats().live_bytes, 0u);
    EXPECT_EQ(store->stats().pinned_bytes, 0u);
}
#endif

void fragmented_forwarding_control_and_latest_share_capacity(bool control_first) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    const auto memory = must(config::RuntimeMemoryConfig::make(1024 * 1024, 128, 4096, 1.5));
    auto router = router_with_clock(must(config_with_sender("RF").with_memory_config(memory)), now);
    auto allowance = std::make_shared<std::atomic<size_t>>(80);
    auto accepted = std::make_shared<Captured>();
    auto control_started = std::make_shared<std::atomic<bool>>(false);
    const RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(80);
    const RouterSideId side = router->add_side_packed_with_priority_and_options(
        "finite-radio",
        [allowance, accepted, control_started, now](std::span<const uint8_t> raw, uint8_t priority) -> Result<void> {
            EXPECT_LE(raw.size(), 80u);
            // Declared driver refusal after the first control prefix. This is
            // an ownership test, not a physical-RFD latency benchmark.
            if (priority == 255 && control_started->load() && now->load() < 100) {
                return busy_error();
            }
            if (!take_credit(*allowance, raw.size())) return busy_error();
            if (priority == 255) control_started->store(true);
            accepted->push(raw);
            now->fetch_add(1);
            return Ok();
        },
        options);
    router->clear_tx_queue();
    const std::string suffix = control_first ? "CONTROL_FIRST" : "FRESH_FIRST";
    auto [fresh_ty, fresh_ep] = schema("CAPACITY_FRESH_" + suffix, ReliableMode::None, 0);
    auto [control_ty, control_ep] = schema("CAPACITY_CONTROL_" + suffix, ReliableMode::Ordered, 255);
    const uint64_t target = 0x1919;
    const Packet control = must(Packet::new_with_owned_wire_contract(
        control_ty, SharedSlice<DataEndpoint>::copy_from(std::span<const DataEndpoint>(&control_ep, 1)),
        SharedStr("SOURCE"), 0, 91,
        config::StandardSmallPayload::from_arc(sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(512, 0x33))),
        MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
        SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(&target, 1))));
    std::vector<CatalogRecord> expected_catalogs;
    for (int n = 0; n < 3; ++n) {
        const Packet catalog =
            must(discovery::build_discovery_schema("CONTROL_CAT_" + suffix + "_" + std::to_string(n), 0));
        expected_catalogs.emplace_back(catalog.packet_id(), to_vec(catalog.payload()));
        TxQueued item = queued(side, RouterItem::from_packet(catalog));
        item.priority = transport_priority(DataType::DISCOVERY_SCHEMA);
        must(router->state.lock()->push_transmit(std::move(item)));
    }
    for (int i = 0; i < 3; ++i) {
        allowance->store(80);
        must(router->dispatch_tx_queue_with_timeout(1));
        now->fetch_add(1);
    }
    std::vector<Bytes> prefixes = accepted->take();
    ASSERT_EQ(prefixes.size(), 3u);
    std::set<uint32_t> catalog_transfers;
    for (const auto& raw : prefixes) catalog_transfers.insert(chunk_transfer(raw));
    ASSERT_EQ(catalog_transfers.size(), 3u);
    must(router->set_latest_value_side(side));
    const Packet fresh = must(Packet::new_with_nonce(fresh_ty, std::span<const DataEndpoint>(&fresh_ep, 1), "FC",
                                                     now->load(), 7,
                                                     sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(1024, 0x55))));
    // Earned credit is actual canonical admission, never seeded numerically.
    allowance->store(80);
    must(router->dispatch_tx_queue_with_timeout(1));
    std::vector<Bytes> pending_frames = std::move(prefixes);
    for (auto& f : accepted->take()) pending_frames.push_back(std::move(f));
    auto queue_control = [&]() {
        TxQueued item = queued(side, RouterItem::from_packet(control));
        // Exact forwarding-stage frozen owner: non-disposable, no minted latest
        // service tag, original wire shape and receipt targets.
        item.disposable = 0;
        item.priority = 255;
        must(router->state.lock()->push_transmit(std::move(item)));
    };
    if (control_first) {
        queue_control();
    } else {
        EXPECT_TRUE(must(router->queue_latest_egress(side, std::nullopt, RouterItem::from_packet(fresh))));
    }
    std::optional<uint32_t> first_transfer_found;
    for (int i = 0; i < 32; ++i) {
        allowance->store(80);
        must(router->dispatch_tx_queue_with_timeout(1));
        for (auto& raw : accepted->take()) {
            if (!raw.empty() && raw[0] == 0x61) {
                const uint32_t transfer = chunk_transfer(raw);
                if (!catalog_transfers.count(transfer)) first_transfer_found = transfer;
            }
            pending_frames.push_back(std::move(raw));
        }
        if (first_transfer_found) break;
        now->fetch_add(1);
    }
    ASSERT_TRUE(first_transfer_found.has_value()) << "first fragmented owner actually starts";
    const uint32_t first_transfer = *first_transfer_found;
    EXPECT_EQ(live_cursors(*router->state.lock(), side), 4u);
    if (control_first) {
        EXPECT_TRUE(must(router->queue_latest_egress(side, std::nullopt, RouterItem::from_packet(fresh))));
    } else {
        queue_control();
    }
    auto receiver = router_with_clock(config_with_sender("RECEIVER"), now);
    const RouterSideId input = receiver->add_side_packed_with_options("finite-radio", ok_handler, options);
    bool fresh_started = false;
    bool fresh_received = false;
    bool control_received = false;
    std::vector<CatalogRecord> catalogs;
    bool saw_blocked_control_owner = false;
    for (int i = 0; i < 5000; ++i) {
        for (const auto& raw : std::exchange(pending_frames, {})) {
            if (!raw.empty() && raw[0] == 0x61) {
                const uint32_t transfer = chunk_transfer(raw);
                const bool is_fresh = control_first
                                          ? (!catalog_transfers.count(transfer) && transfer != first_transfer)
                                          : transfer == first_transfer;
                if (is_fresh) fresh_started = true;
                if (catalog_transfers.count(transfer)) {
                    EXPECT_TRUE(!fresh_started || fresh_received)
                        << "partial fresh cursor keeps serialization ahead of catalogs";
                }
            }
            if (auto wire = decode(*receiver, input, raw)) {
                const Packet p = unpack(*wire);
                if (p.data_type() == DataType::DISCOVERY_SCHEMA) {
                    catalogs.emplace_back(p.packet_id(), to_vec(p.payload()));
                }
                if (p.packet_id() == fresh.packet_id()) {
                    EXPECT_TRUE(p == fresh);
                    EXPECT_FALSE(fresh_received);
                    EXPECT_LE(sat_sub_u64(now->load(), fresh.timestamp()), 1500u);
                    fresh_received = true;
                }
                if (p.packet_id() == control.packet_id()) {
                    EXPECT_FALSE(control_received);
                    EXPECT_EQ(to_vec(p.payload()), to_vec(control.payload()));
                    EXPECT_EQ(p.wire_shape(), control.wire_shape());
                    EXPECT_EQ(std::vector<uint64_t>(p.wire_target_senders().begin(), p.wire_target_senders().end()),
                              std::vector<uint64_t>(control.wire_target_senders().begin(),
                                                    control.wire_target_senders().end()));
                    control_received = true;
                }
            }
        }
        if (!control_received) {
            auto state = router->state.lock();
            size_t count = 0;
            for (const TxQueued& q : state->transmit_queue.iter()) {
                if (q.priority == 255 && (q.disposable & TX_DISPOSABLE) == 0) ++count;
            }
            EXPECT_EQ(count, 1u)
                << "accepted untagged protected forwarding owner stays queued until fully handed off";
            saw_blocked_control_owner |= now->load() < 100;
        }
        if (fresh_received && control_received && catalogs.size() == expected_catalogs.size()) break;
        allowance->store(80);
        must(router->dispatch_tx_queue_with_timeout(1));
        for (auto& f : accepted->take()) pending_frames.push_back(std::move(f));
        now->fetch_add(1);
    }
    EXPECT_TRUE(saw_blocked_control_owner && control_received && fresh_received);
    sort_by_id(catalogs);
    sort_by_id(expected_catalogs);
    EXPECT_EQ(catalogs, expected_catalogs);
    // Decoder reconstruction is not an application receipt; no ACK was
    // fabricated and this fixture makes no end-to-end confirmation claim.
}

TEST(SidefxLatestCursorAndControl, protected_fragmented_control_before_large_fresh_retains_all_owned_bytes) {
    fragmented_forwarding_control_and_latest_share_capacity(true);
}

TEST(SidefxLatestCursorAndControl, protected_fragmented_control_after_large_fresh_retains_all_owned_bytes) {
    fragmented_forwarding_control_and_latest_share_capacity(false);
}

bool latest_owner_live(const Router& router, RouterSideId side) {
    auto st = router.state.lock();
    return st->side_transport.at(side)->tx_chunk_progress->has_live_latest_owner(0);
}

TEST(SidefxLatestCursorAndControl, reentrant_rebind_cannot_resurrect_an_old_cursor_service_classification) {
    auto [router, side] = setup();
    must(router->set_latest_value_side(side));
    {
        auto state = router->state.lock();
        state->latest_service_seq = 100;
        state->latest_turn_phase = 4;
        transport_entry(*state, side);
    }
    EgressService service;
    service.token = 100;
    service.side = static_cast<uint8_t>(static_cast<uint8_t>(side) + 1);
    service.kind = 2;
    const Router& r = *router;
    // Private reservation-boundary test. No physical write, receipt, or
    // delivery completion is synthesized by these zero-prefix callbacks.
    const Result<void> result =
        r.run_side_chunk_transfer<void>(side, 123, false, service, [&](size_t&) -> Result<void> {
            EXPECT_TRUE(latest_owner_live(r, side));
            must(r.set_latest_value_side(std::nullopt));
            must(r.set_latest_value_side(side));
            EXPECT_FALSE(latest_owner_live(r, side));
            return busy_error();
        });
    EXPECT_TRUE(result.is_err());
    must(r.run_side_chunk_transfer<void>(side, 124, false, service, [&](size_t&) -> Result<void> {
        EXPECT_FALSE(latest_owner_live(r, side)) << "stale token/phase cannot claim a newly allocated cursor";
        return Ok();
    }));
    EXPECT_TRUE(progress_idle(*router->state.lock(), side));
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
