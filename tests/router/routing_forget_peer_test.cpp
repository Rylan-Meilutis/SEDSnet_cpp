// Port of upstream src/tests/forget_peer.rs.
#include "routing_support.hpp"

#include "config/tuning.hpp"
#include "message_meta.hpp"

namespace sedsnet::routing_test {
namespace {

using router::RouterItem;

std::unique_ptr<router::Clock> fixed(uint64_t ms) {
    return router::make_fn_clock([ms]() { return ms; });
}

std::unique_ptr<router::Clock> shared_clock(const std::shared_ptr<std::atomic<uint64_t>>& n) {
    auto c = n;
    return router::make_fn_clock([c]() { return c->load(); });
}

Result<void> ok_frame(std::span<const uint8_t>) { return Ok(); }

DataType register_type(const char* name, DataEndpoint endpoint, ReliableMode mode) {
    return config::register_data_type_with_description(
               name, "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
               std::span<const DataEndpoint>(&endpoint, 1), mode, 16)
        .value();
}

/// The same ABORT definition router_managed_refresh registers (the type
/// registry is process-wide).
std::pair<DataEndpoint, DataType> register_abort() {
    const DataEndpoint abort_ep = config::register_endpoint("GENERIC_REFRESH_CHURN_ENDPOINT", false).value();
    const DataType abort = config::register_data_type_with_description(
                               "ABORT", "Diagnostic application Stop ownership",
                               MessageElement::Dynamic(MessageDataType::String, MessageClass::Error),
                               std::span<const DataEndpoint>(&abort_ep, 1), ReliableMode::Unordered, 0)
                               .value();
    return {abort_ep, abort};
}

sedsnet::SharedSlice<uint8_t> bytes_of(std::initializer_list<uint8_t> v) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(v.begin(), v.size()));
}

std::map<uint64_t, RouterSideId> owners_on(std::span<const uint64_t> owners, RouterSideId side) {
    std::map<uint64_t, RouterSideId> out;
    for (uint64_t owner : owners) out.emplace(owner, side);
    return out;
}

/// Registers a packed copy of `packet` as an end-to-end reliable frame owed
/// to `owners` on `side`; returns its packet id.
uint64_t register_packed(const Router& node, const Packet& packet, std::span<const uint64_t> owners,
                         RouterSideId side) {
    const RouterItem item = RouterItem::from_packed(
        shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet)));
    const uint64_t id = Router::get_hash(item);
    EXPECT_TRUE(node.register_end_to_end_reliable_tx(item, owners_on(owners, side)).is_ok());
    return id;
}

std::vector<uint64_t> pending_owners(const router::RouterInner& st, uint64_t id) {
    std::vector<uint64_t> out;
    for (const auto& [owner, side] : st.end_to_end_reliable_tx.at(id)->pending_destinations) {
        (void)side;
        out.push_back(owner);
    }
    return out;
}

// An application that has decided a peer is out of range (an RRLS that took
// over from a primary it can no longer hear) retires it at once: a frame owed
// to it and to a reachable owner completes on the reachable owner's receipt,
// and one owed only to it completes now, instead of both waiting for the full
// retry span on a peer that can never answer.
TEST(RoutingForgetPeer, ForgettingAPeerRetiresItFromPendingFrames) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataType ty = register_type("FORGET_PEER_WRITE", endpoint, ReliableMode::Unordered);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("RRLS"), fixed(1000));
    const RouterSideId radio = node->add_side_packed("radio", ok_frame);
    node->clear_queues();
    const uint64_t rf = Router::sender_hash("RF");
    const uint64_t gs = Router::sender_hash("GS");
    auto frame = [&](uint64_t timestamp, std::vector<uint64_t> owners) {
        const Packet packet =
            Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), "RRLS", timestamp, bytes_of({1})).value();
        return register_packed(*node, packet, owners, radio);
    };
    const uint64_t both = frame(1, {rf, gs});
    const uint64_t gs_only = frame(2, {gs});
    const uint64_t rf_only = frame(3, {rf});

    EXPECT_EQ(node->forget_peer("GS").value(), 2u);
    {
        auto st = node->state.lock();
        EXPECT_EQ(pending_owners(*st, both), std::vector<uint64_t>{rf}) << "still owed to the reachable owner";
        EXPECT_EQ(st->end_to_end_reliable_tx.count(gs_only), 0u) << "owed to no one else: complete";
        EXPECT_EQ(st->end_to_end_reliable_tx.at(rf_only)->pending_destinations.size(), 1u) << "untouched";
    }
    uint8_t le[8];
    for (int i = 0; i < 8; ++i) le[i] = static_cast<uint8_t>(both >> (8 * i));
    const uint64_t targets[] = {rf, Router::sender_hash("RRLS")};
    const Packet receipt =
        Packet::new_with_wire_contract(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(),
                                       "E2EACK:RF", 2, 3, sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(le, 8)),
                                       std::nullopt, SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(targets)))
            .value();
    EXPECT_TRUE(node->handle_internal_reliable_packet(receipt, radio, true).is_ok());
    EXPECT_EQ(node->state.lock()->end_to_end_reliable_tx.count(both), 0u)
        << "the reachable owner's receipt completes it";
    EXPECT_EQ(node->forget_peer("GS").value(), 0u) << "nothing left to retire";
}

// Forgetting a peer never completes an ABORT or another urgent frame (as
// complete_reliable never does): one owed only to the forgotten peer stays
// pending and retries out its span; one also owed to a reachable owner still
// drops the forgotten peer and waits for that owner's receipt.
TEST(RoutingForgetPeer, ForgettingAPeerNeverCompletesAnAbortOrUrgentFrame) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const auto [abort_ep, abort] = register_abort();
    const DataType urgent = register_type("FORGET_PEER_URGENT", endpoint, ReliableMode::Unordered);
    EXPECT_TRUE(set_type_scheduling_class(urgent, -1));
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("RRLS"), fixed(1000));
    const RouterSideId radio = node->add_side_packed("radio", ok_frame);
    node->clear_queues();
    const uint64_t rf = Router::sender_hash("RF");
    const uint64_t gs = Router::sender_hash("GS");
    auto frame = [&](DataType ty, uint64_t timestamp, std::vector<uint64_t> owners) {
        const DataEndpoint ep = ty == abort ? abort_ep : endpoint;
        const Packet packet =
            Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "RRLS", timestamp, bytes_of({'K'})).value();
        return register_packed(*node, packet, owners, radio);
    };
    const uint64_t abort_gs_only = frame(abort, 1, {gs});
    const uint64_t urgent_gs_only = frame(urgent, 2, {gs});
    const uint64_t abort_both = frame(abort, 3, {rf, gs});
    EXPECT_EQ(node->forget_peer("GS").value(), 1u) << "only the frame a reachable owner still owes";
    {
        auto st = node->state.lock();
        EXPECT_EQ(pending_owners(*st, abort_gs_only), std::vector<uint64_t>{gs})
            << "an ABORT owed to no one else is never completed by forget_peer";
        EXPECT_EQ(st->end_to_end_reliable_tx.count(urgent_gs_only), 1u) << "nor an urgent frame";
        EXPECT_EQ(pending_owners(*st, abort_both), std::vector<uint64_t>{rf})
            << "an ABORT still owed to a reachable owner waits for its receipt";
    }
    EXPECT_TRUE(set_type_scheduling_class(urgent, 0));
}

// A station that went silent (its discovery leave lost): an Unordered frame
// the GS acknowledged but the RRLS never did completes for the GS when its
// retries run out, and the RRLS is retired from the other Unordered frames
// still pending. It stays owed every Ordered frame (the application re-sends
// from an Ordered exhaustion and its owners) and every ABORT.
TEST(RoutingForgetPeer, AnOwnerThatMissedEveryRetryIsRetiredNotTheStream) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataType ty = register_type("SILENT_OWNER_UNORDERED", endpoint, ReliableMode::Unordered);
    const DataType ordered = register_type("SILENT_OWNER_ORDERED", endpoint, ReliableMode::Ordered);
    const auto [abort_ep, abort] = register_abort();
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), shared_clock(now));
    const RouterSideId radio = node->add_side_packed("radio", ok_frame);
    node->clear_queues();
    const uint64_t gs = Router::sender_hash("GS");
    const uint64_t rr = Router::sender_hash("RRLS");
    auto frame = [&](DataType t, DataEndpoint ep, uint64_t timestamp, std::vector<uint64_t> owners) {
        Packet packet =
            Packet::make(t, std::span<const DataEndpoint>(&ep, 1), "RF", timestamp, bytes_of({'K'})).value();
        const RouterItem item = node->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), owners).value();
        const uint64_t id = Router::get_hash(item);
        EXPECT_TRUE(node->register_end_to_end_reliable_tx(item, owners_on(owners, radio)).is_ok());
        return id;
    };
    const uint64_t head = frame(ty, endpoint, 1, {gs, rr});
    // The GS acknowledges the head; the RRLS never answers.
    node->state.lock()->end_to_end_reliable_tx.at(head)->pending_destinations.erase(gs);
    const uint64_t span = config::runtime_reliable_retransmit_ms() *
                          (static_cast<uint64_t>(config::runtime_reliable_max_retries()) + 2);
    std::optional<uint64_t> later, ordered_rr, abort_rr;
    uint64_t elapsed = 0;
    while (node->state.lock()->end_to_end_reliable_tx.count(head) != 0 && elapsed < 2 * span) {
        if (!later && elapsed >= span / 2) {
            // Sent while the head still retries: another Unordered frame, an
            // Ordered one and an ABORT, each also owed to the RRLS.
            later = frame(ty, endpoint, 2, {gs, rr});
            ordered_rr = frame(ordered, endpoint, 3, {gs, rr});
            abort_rr = frame(abort, abort_ep, 4, {gs, rr});
        }
        now->fetch_add(10);
        elapsed += 10;
        (void)node->process_all_queues_with_timeout(0);
    }
    {
        auto st = node->state.lock();
        EXPECT_EQ(st->end_to_end_reliable_tx.count(head), 0u) << "the head completed for the GS";
        ASSERT_TRUE(later && ordered_rr && abort_rr);
        EXPECT_EQ(pending_owners(*st, *later), std::vector<uint64_t>{gs})
            << "the silent RRLS is retired from the other Unordered frames";
        std::vector<uint64_t> both{gs, rr};
        std::sort(both.begin(), both.end());
        EXPECT_EQ(pending_owners(*st, *ordered_rr), both) << "an Ordered frame keeps every owner";
        EXPECT_EQ(pending_owners(*st, *abort_rr), both) << "an ABORT keeps every owner";
    }
    // Counted with the exhaustion counters: the RRLS retired from the head and
    // the later Unordered frame, the head completed only after it.
    const auto counts = node->export_runtime_stats().reliable.exhausted;
    EXPECT_EQ(counts.silent_owner_retired_unordered, 2u);
    EXPECT_EQ(counts.silent_owner_completed_unordered, 1u);
    EXPECT_EQ(counts.silent_owner_retired_ordered, 0u);
    EXPECT_EQ(counts.silent_owner_completed_ordered, 0u);
    EXPECT_EQ(counts.end_to_end_unordered, 0u);
}

/// Frames in flight: (destination, side, bytes).
struct Air {
    std::mutex mu;
    std::vector<std::tuple<std::shared_ptr<Router>, RouterSideId, std::vector<uint8_t>>> frames;

    void push(const std::shared_ptr<Router>& to, RouterSideId side, std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> lock(mu);
        frames.emplace_back(to, side, std::vector<uint8_t>(b.begin(), b.end()));
    }
    auto drain() {
        std::lock_guard<std::mutex> lock(mu);
        auto out = std::move(frames);
        frames.clear();
        return out;
    }
};

void pump(const std::vector<std::shared_ptr<Router>>& all, Air& air, size_t rounds) {
    for (size_t i = 0; i < rounds; ++i) {
        for (const auto& r : all) EXPECT_TRUE(r->process_all_queues().is_ok());
        for (auto& [to, side, bytes] : air.drain()) (void)to->rx_packed_from_side(bytes, side);
    }
}

// RRLS and GS share a radio bus with RF, which relays onto a CAN side where FC
// is. After the GS is cut and the RRLS forgets it (its takeover), a reliable
// frame from the RRLS to an FC endpoint must still reach FC through RF and
// FC's receipt must complete it at the RRLS.
TEST(RoutingForgetPeer, AfterForgettingThePrimaryAFrameStillReachesABoardBehindTheRelay) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty = register_type("FORGET_RELAY_WRITE", ep, ReliableMode::Unordered);
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto got = std::make_shared<std::atomic<uint32_t>>(0);
    auto fc = Router::new_with_clock(RouterConfig::make({router::EndpointHandler::new_packet_handler(
                                                             ep,
                                                             [got](const Packet&) -> Result<void> {
                                                                 got->fetch_add(1);
                                                                 return Ok();
                                                             })})
                                         .with_sender("FC"),
                                     shared_clock(now));
    auto rf = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), shared_clock(now));
    auto rrls = Router::new_with_clock(RouterConfig::make({}).with_sender("RRLS"), shared_clock(now));
    auto gs = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), shared_clock(now));
    auto air = std::make_shared<Air>();
    auto gs_up = std::make_shared<std::atomic<bool>>(true);
    // Side ids: rf 0 radio, 1 can; rrls 0 radio; gs 0 radio; fc 0 can.
    std::weak_ptr<Router> wfc = fc, wrf = rf, wrrls = rrls, wgs = gs;
    rf->add_side_packed("radio", [air, gs_up, wrrls, wgs](std::span<const uint8_t> b) -> Result<void> {
        air->push(wrrls.lock(), 0, b);
        if (gs_up->load()) air->push(wgs.lock(), 0, b);
        return Ok();
    });
    rf->add_side_packed("can", [air, wfc](std::span<const uint8_t> b) -> Result<void> {
        air->push(wfc.lock(), 0, b);
        return Ok();
    });
    rrls->add_side_packed("radio", [air, gs_up, wrf, wgs](std::span<const uint8_t> b) -> Result<void> {
        air->push(wrf.lock(), 0, b);
        if (gs_up->load()) air->push(wgs.lock(), 0, b);
        return Ok();
    });
    gs->add_side_packed("radio", [air, gs_up, wrf, wrrls](std::span<const uint8_t> b) -> Result<void> {
        if (gs_up->load()) {
            air->push(wrf.lock(), 0, b);
            air->push(wrrls.lock(), 0, b);
        }
        return Ok();
    });
    fc->add_side_packed("can", [air, wrf](std::span<const uint8_t> b) -> Result<void> {
        air->push(wrf.lock(), 1, b);
        return Ok();
    });
    const std::vector<std::shared_ptr<Router>> all{fc, rf, rrls, gs};
    for (const auto& r : all) EXPECT_TRUE(r->announce_discovery().is_ok());
    pump(all, *air, 20);
    for (const auto& r : all) EXPECT_TRUE(r->announce_discovery().is_ok());
    pump(all, *air, 20);
    auto send = [&](uint64_t ts) {
        EXPECT_TRUE(
            rrls->tx(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "RRLS", ts, bytes_of({1})).value()).is_ok());
        pump(all, *air, 20);
    };
    send(2);
    EXPECT_EQ(got->load(), 1u) << "baseline: FC receives through RF";
    EXPECT_TRUE(rrls->export_reliable_pending_stats().empty()) << "baseline: FC's receipt completes it";
    gs_up->store(false);
    EXPECT_TRUE(rrls->forget_peer("GS").is_ok());
    send(3);
    EXPECT_EQ(got->load(), 2u) << "after forgetting the primary FC still receives";
    EXPECT_TRUE(rrls->export_reliable_pending_stats().empty()) << "and its receipt still completes it";
}

// fullnet C-fix2/Cshort: the primary forgot an idle (listening) RRLS when it
// went Offline, and later the FC behind RF refused the RRLS's takeover
// FLIGHT_STATE and FLIGHT_COMMAND while RF accepted them. The FC authorizes a
// station by resolving the frame's compact sender address to its hostname.
// Does the primary's forget make a board behind the relay lose the RRLS?
TEST(RoutingForgetPeer, ABoardBehindTheRelayKeepsResolvingAPeerAnotherStationForgot) {
    ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto fc = Router::new_with_clock(RouterConfig::make({}).with_sender("FC"), shared_clock(now));
    auto rf = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"), shared_clock(now));
    auto rrls = Router::new_with_clock(RouterConfig::make({}).with_sender("RRLS"), shared_clock(now));
    auto gs = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), shared_clock(now));
    auto air = std::make_shared<Air>();
    const std::vector<std::weak_ptr<Router>> radio{rf, rrls, gs};
    for (const auto& me : {rf, rrls, gs}) {
        const Router* mine = me.get();
        me->add_side_packed("radio", [air, radio, mine](std::span<const uint8_t> b) -> Result<void> {
            for (const auto& w : radio) {
                auto p = w.lock();
                if (p.get() != mine) air->push(p, 0, b);
            }
            return Ok();
        });
    }
    std::weak_ptr<Router> wfc = fc, wrf = rf;
    rf->add_side_packed("can", [air, wfc](std::span<const uint8_t> b) -> Result<void> {
        air->push(wfc.lock(), 0, b);
        return Ok();
    });
    fc->add_side_packed("can", [air, wrf](std::span<const uint8_t> b) -> Result<void> {
        air->push(wrf.lock(), 1, b);
        return Ok();
    });
    const std::vector<std::shared_ptr<Router>> all{fc, rf, rrls, gs};
    for (int i = 0; i < 2; ++i) {
        for (const auto& r : all) EXPECT_TRUE(r->announce_discovery().is_ok());
        pump(all, *air, 20);
    }
    // What the RRLS's frames carry as their source (seen on air: the name's identity).
    const std::string rrls_sender = "@addr:" + std::to_string(packet::sender_address_u32("RRLS"));
    EXPECT_TRUE(rf->sender_matches_hostname(rrls_sender, "RRLS")) << "RF resolves the RRLS";
    EXPECT_TRUE(fc->sender_matches_hostname(rrls_sender, "RRLS")) << "FC resolves the RRLS through RF";
    // The primary decides the RRLS is out of range and forgets it, then keeps announcing.
    EXPECT_TRUE(gs->forget_peer("RRLS").is_ok());
    now->fetch_add(1'000);
    for (const auto& r : {gs, rf}) EXPECT_TRUE(r->announce_discovery().is_ok());
    pump(all, *air, 20);
    EXPECT_TRUE(rf->sender_matches_hostname(rrls_sender, "RRLS")) << "RF still resolves the RRLS";
    EXPECT_TRUE(fc->sender_matches_hostname(rrls_sender, "RRLS"))
        << "FC still resolves the RRLS after the primary forgot it";
}

}  // namespace
}  // namespace sedsnet::routing_test
