// Port of src/router/latest/tests/fragmented_reports.rs: fragmented fresh
// reports beside existing catalog prefixes.
#include "sidefx_latest_support.hpp"

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD

namespace sedsnet::router::latest_test {
namespace {

Result<void> ok_handler(std::span<const uint8_t>) { return Ok(); }

size_t queued_catalog_count(const RouterInner& st) {
    size_t count = 0;
    for (const TxQueued& q : st.transmit_queue.iter()) {
        const auto* to_side = q.item.as_to_side();
        if (to_side != nullptr && to_side->data.as_packet() != nullptr &&
            to_side->data.as_packet()->data_type() == DataType::DISCOVERY_SCHEMA) {
            ++count;
        }
    }
    return count;
}

TEST(SidefxLatestFragmentedReports, startup_optin_fixed_time_late_fragmented_fresh_report_keeps_all_originals) {
    FiniteRadio f(true);
    must(f.router->set_latest_value_side(f.side));
    std::vector<CatalogRecord> expected_catalogs = f.queue_catalogs("STARTUP_LATE_CAT_", 4, 160);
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
    EXPECT_TRUE(transfers.size() == 3 || transfers.size() == 4)
        << "baseline opens four; reserve-one candidate may open three, keeping fourth queued";
    const size_t live = live_cursors(*f.router->state.lock(), f.side);
    EXPECT_TRUE(live == 3 || live == 4) << "explicit startup reservation boundary: baseline four vs candidate three";
    EXPECT_EQ(queued_catalog_count(*f.router->state.lock()), 4u)
        << "reservation must retain the unstarted fourth original catalog";
    EXPECT_EQ(f.now->load(), 8u) << "same fixed injection time, not after a convenient completion";
    EXPECT_GT(f.router->state.lock()->latest_turn_credit, 0) << "accepted canonical frames really earned the fresh turn";
    auto [ty, ep] = schema("CAPACITY_STARTUP_LATE_FRAGMENTED_FRESH", ReliableMode::None, 0);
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

TEST(SidefxLatestFragmentedReports, partially_admitted_report_with_three_catalogs_keeps_cursor_ownership) {
    FiniteRadio f(true);
    EXPECT_EQ(f.router->state.lock()->latest_side(), std::nullopt);
    std::vector<CatalogRecord> expected_catalogs = f.queue_catalogs("PARTIAL_CAT_", 3, 160);
    for (int i = 0; i < 3; ++i) {
        f.allowance->store(80);
        must(f.router->dispatch_tx_queue_with_timeout(1));
        f.now->fetch_add(1);
    }
    const std::vector<Bytes> first_frames = f.accepted->take();
    ASSERT_EQ(first_frames.size(), 3u) << "one actual accepted prefix per pre-policy turn";
    std::set<uint32_t> transfers;
    for (const auto& raw : first_frames) {
        EXPECT_TRUE(!raw.empty() && raw[0] == 0x61);
        transfers.insert(chunk_transfer(raw));
    }
    EXPECT_EQ(transfers.size(), 3u) << "three different original catalog transfers actually started";
    EXPECT_EQ(live_cursors(*f.router->state.lock(), f.side), 3u)
        << "the negative precondition is three real live cursors, never fabricated state";
    must(f.router->set_latest_value_side(f.side));
    EXPECT_EQ(f.router->state.lock()->latest_turn_credit, 0) << "policy enable does not invent credit";
    auto [ty, ep] = schema("CAPACITY_PARTIAL_THREE_FRESH", ReliableMode::None, 0);
    const Packet original = must(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "FC", f.now->load(),
                                                        7, sedsnet::SharedSlice<uint8_t>::from_vector(Bytes(1024, 0x55))));
    EXPECT_TRUE(must(f.router->queue_latest_egress(f.side, std::nullopt, RouterItem::from_packet(original))));
    auto receiver = f.receiver("GS");
    const RouterSideId input = receiver->add_side_packed_with_options("finite-radio", ok_handler, f.options);
    for (const auto& frame : first_frames) {
        EXPECT_FALSE(decode(*receiver, input, frame).has_value());
    }
    bool fresh_started = false;
    bool saw_full_cursor_capacity = false;
    const Router& sender = *f.router;
    const RouterSideId side = f.side;
    DrainState state = drain_fresh(
        f, *receiver, input, original, expected_catalogs.size(), [&](const Bytes& frame, const DrainState& seen) {
            if (frame.empty() || frame[0] != 0x61) return;
            const uint32_t transfer = chunk_transfer(frame);
            if (transfers.count(transfer)) {
                EXPECT_TRUE(!fresh_started || seen.original_received)
                    << "an admitted fragmented fresh owner must finish before canonical turns resume, even with all "
                       "four cursors live";
            } else {
                fresh_started = true;
                saw_full_cursor_capacity |= live_cursors(*sender.state.lock(), side) == 4;
            }
        });
    EXPECT_TRUE(state.errors.empty())
        << "an earned fragmented fresh owner must survive full catalog cursor capacity without terminal loss";
    EXPECT_TRUE(state.original_received)
        << "a waiting latest marker must not pin ahead of live catalog continuations until expiry";
    EXPECT_TRUE(fresh_started && saw_full_cursor_capacity)
        << "actual partial fresh report shares four live slots with three catalogs";
    sort_by_id(expected_catalogs);
    sort_by_id(state.completed_catalogs);
    EXPECT_EQ(state.completed_catalogs, expected_catalogs) << "every exact original catalog also completes once";
}

}  // namespace
}  // namespace sedsnet::router::latest_test

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS && SEDSNET_FEATURE_STD
