// Port of upstream src/router/prepared_p2p/tests/controls.rs: wire sequence
// wrap, peer control rejection and nested budget overflow.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <thread>

#include "p2p_prepared_p2p_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test_p2p;

std::shared_ptr<std::atomic<bool>> flag() { return std::make_shared<std::atomic<bool>>(false); }

uint32_t session_for_peer(const Router& r, std::string_view peer) {
    auto st = r.state.lock();
    for (const auto& [id, s] : st->local_services->p2p_stream_sessions) {
        if (s.peer_hostname.view() == peer) return id;
    }
    std::abort();  // unwrap()
}

TEST(PreparedP2pControls, WireSequenceAndStreamIdWrapKeepRevisionIdentity) {
    auto inside = flag();
    auto router = local(inside);
    router->state.lock()->local_services->next_p2p_stream_id = UINT32_MAX;
    auto open = unwrap(router->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 0));
    EXPECT_EQ(open.stream_id, UINT32_MAX);
    const auto id = unwrap_ok(router->try_queue_prepared_p2p(open)).stream_id;
    unwrap(router->process_all_queues());
    {
        auto state = router->state.lock();
        state->local_services->p2p_stream_sessions.at(id).next_sequence = UINT32_MAX;
        state->invalidate_prepared_p2p();
    }
    auto a = unwrap(router->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("wrap")), 0));
    auto stale = unwrap(router->prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("stale")), 0));
    EXPECT_EQ(unwrap_ok(router->try_queue_prepared_p2p(a)).sequence, UINT32_MAX);
    EXPECT_EQ(router->state.lock()->local_services->p2p_stream_sessions.at(id).next_sequence, 1u);
    EXPECT_TRUE(is_err(router->try_queue_prepared_p2p(stale), TryP2pError::Stale));
}

TEST(PreparedP2pControls, AllControlsBusyLeaveLiveSessionSequenceAndBuffers) {
    auto inside = flag();
    auto router = local(inside);
    auto open = unwrap(router->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9000));
    const auto id = unwrap_ok(router->try_queue_prepared_p2p(open)).stream_id;
    unwrap(router->process_all_queues());
    for (auto operation :
         {P2pStreamOperation::Data(b("data")), P2pStreamOperation::Close(), P2pStreamOperation::Reset()}) {
        std::optional<PreparedP2p> prepared(unwrap(router->prepare_p2p_stream_control(id, operation, 9001)));
        const auto before = snapshot(*router);
        const auto frozen = bytes(*prepared);
        {
            auto held = router->state.lock();
            // Upstream try-locks from the holding thread (Rust's Mutex
            // reports WouldBlock); a std::mutex try_lock by its owner is
            // undefined, so the attempt runs on another thread.
            std::optional<Expected<P2pAdmission, TryP2pError>> result;
            std::thread([&] { result.emplace(router->try_queue_prepared_p2p(*prepared)); }).join();
            EXPECT_TRUE(is_err(*result, TryP2pError::Busy));
        }
        EXPECT_EQ(snapshot(*router), before);
        EXPECT_EQ(bytes(*prepared), frozen);
        prepared.reset();
        EXPECT_EQ(snapshot(*router), before);
    }
}

TEST(PreparedP2pControls, RejectedPeerControlsDoNotRevokePreparedOwner) {
    for (uint8_t flags : {P2P_STREAM_DATA, P2P_STREAM_FIN, P2P_STREAM_RST}) {
        Mesh mesh;
        const auto a = unwrap(mesh.nodes[0]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
        mesh.pump();
        const auto c = unwrap(mesh.nodes[2]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
        mesh.pump();
        EXPECT_EQ(a, c);
        const auto& receiver = *mesh.nodes[1];
        const uint32_t id = session_for_peer(receiver, "CLIENT_A");
        auto prepared =
            unwrap(receiver.prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("valid-owned-reply")), 9000));
        const auto frozen = bytes(prepared);
        const auto before = snapshot(receiver);
        auto frame = unwrap(Router::encode_p2p_stream_payload(flags, c, id, 1, b("mismatched-peer")));
        unwrap(send_stream_to_hostname(*mesh.nodes[2], "SERVICE_B", 90, 91, frame.span()));
        mesh.pump();
        const auto after = snapshot(receiver);
        EXPECT_EQ(std::get<0>(after), std::get<0>(before)) << "rejected peer revoked preparation";
        EXPECT_EQ(std::get<1>(after), std::get<1>(before));
        EXPECT_EQ(std::get<2>(after), std::get<2>(before));
        EXPECT_EQ(bytes(prepared), frozen);
        EXPECT_TRUE(receiver.try_queue_prepared_p2p(prepared).is_ok())
            << "same current owner can progress after inert rejection";
        mesh.pump();
    }
}

TEST(PreparedP2pControls, InvalidSynackIsInertButIdenticalValidRetryIsProgress) {
    Mesh mesh;
    const auto id = unwrap(mesh.nodes[0]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    mesh.pump();
    (void)unwrap(mesh.nodes[2]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    mesh.pump();
    const auto& receiver = *mesh.nodes[0];
    const uint32_t peer = receiver.state.lock()->local_services->p2p_stream_sessions.at(id).peer_stream_id;
    auto prepared = unwrap(receiver.prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("pending")), 9000));
    const auto before = snapshot(receiver);
    const auto frozen = bytes(prepared);
    const std::tuple<size_t, uint32_t, P2pPort, P2pPort> cases[] = {
        {2, peer, 90, 91},
        {1, peer + 77, 90, 91},
        {1, peer, 92, 91},
        {1, 0, 90, 91},
    };
    for (const auto& [sender, source, src_port, dst_port] : cases) {
        auto frame = unwrap(Router::encode_p2p_stream_payload(P2P_STREAM_SYN | P2P_STREAM_ACK, source, id, 0, {}));
        unwrap(send_stream_to_hostname(*mesh.nodes[sender], "CLIENT_A", dst_port, src_port, frame.span()));
        mesh.pump();
        const auto after = snapshot(receiver);
        EXPECT_EQ(std::get<0>(after), std::get<0>(before));
        EXPECT_EQ(std::get<2>(after), std::get<2>(before));
        EXPECT_EQ(bytes(prepared), frozen);
    }
    // Valid identical SYNACK retries retain the legacy Connected notification;
    // this accepted progress must invalidate an older prepared operation.
    auto frame = unwrap(Router::encode_p2p_stream_payload(P2P_STREAM_SYN | P2P_STREAM_ACK, peer, id, 0, {}));
    unwrap(send_stream_to_hostname(*mesh.nodes[1], "CLIENT_A", 91, 90, frame.span()));
    mesh.pump();
    EXPECT_GT(std::get<0>(snapshot(receiver)), std::get<0>(before));
    EXPECT_TRUE(is_err(receiver.try_queue_prepared_p2p(prepared), TryP2pError::Stale));
    auto fresh = unwrap(receiver.prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("fresh")), 9000));
    EXPECT_TRUE(receiver.try_queue_prepared_p2p(fresh).is_ok());
    mesh.pump();
}

TEST(PreparedP2pControls, InconsistentPacketNameAndAddressNeverTouchSession) {
    Mesh mesh;
    const auto a = unwrap(mesh.nodes[0]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    mesh.pump();
    const auto& receiver = *mesh.nodes[1];
    const uint32_t id = session_for_peer(receiver, "CLIENT_A");
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    unwrap(receiver.bind_p2p_stream_port(90, [calls](P2pStreamEvent) -> Result<void> {
        calls->fetch_add(1);
        return Ok();
    }));
    auto prepared = unwrap(receiver.prepare_p2p_stream_control(id, P2pStreamOperation::Data(b("owned")), 9000));
    const auto before = snapshot(receiver);
    const std::pair<const char*, NodeAddress> cases[] = {{"CLIENT_C", 31}, {"CLIENT_A", 999}};
    for (const auto& [packet_name, address] : cases) {
        auto stream = unwrap(Router::encode_p2p_stream_payload(P2P_STREAM_DATA, a, id, 1, b("mismatched-metadata")));
        auto outer = unwrap(Router::encode_p2p_stream_message("CLIENT_A", address, 91, 90, stream.span()));
        const DataEndpoint endpoints[] = {DataEndpoint::DISCOVERY};
        auto packet = unwrap(Packet::make(DataType::P2P_MESSAGE, endpoints, packet_name, 9000,
                                          shared_bytes::convert<sedsnet::SharedSlice<uint8_t>>(std::move(outer))));
        unwrap(receiver.dispatch_p2p_packet(packet));
        EXPECT_EQ(snapshot(receiver), before);
        EXPECT_EQ(calls->load(), 0u);
    }
    EXPECT_TRUE(receiver.try_queue_prepared_p2p(prepared).is_ok());
    mesh.pump();
}

TEST(PreparedP2pControls, ZeroSourceSynackCannotEstablishUnknownPeer) {
    Mesh mesh(false);
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    unwrap(mesh.nodes[0]->bind_p2p_stream_port(91, [calls](P2pStreamEvent event) -> Result<void> {
        if (event.kind == P2pStreamEventKind::Connected) calls->fetch_add(1);
        return Ok();
    }));
    const auto id = unwrap(mesh.nodes[0]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    for (const auto& [to, side, w] : mesh.wire->take()) unwrap(mesh.nodes[to]->rx_packed_from_side(w, side));
    const auto before = snapshot(*mesh.nodes[0]);
    EXPECT_EQ(mesh.nodes[0]->state.lock()->local_services->p2p_stream_sessions.at(id).peer_stream_id, 0u);
    auto frame = unwrap(Router::encode_p2p_stream_payload(P2P_STREAM_SYN | P2P_STREAM_ACK, 0, id, 0, {}));
    unwrap(send_stream_to_hostname(*mesh.nodes[1], "CLIENT_A", 91, 90, frame.span()));
    std::vector<WireFrame> held;
    bool delivered = false;
    for (auto& [to, side, w] : mesh.wire->take()) {
        const auto decoded = wire_stream_frame(w);
        const bool zero = decoded.has_value() && decoded->flags == (P2P_STREAM_SYN | P2P_STREAM_ACK) &&
                          decoded->source_stream_id == 0;
        if (to == 0 && zero) {
            unwrap(mesh.nodes[to]->rx_packed_from_side(w, side));
            delivered = true;
        } else {
            held.emplace_back(to, side, std::move(w));
        }
    }
    EXPECT_TRUE(delivered);
    EXPECT_EQ(calls->load(), 0u);
    const auto after = snapshot(*mesh.nodes[0]);
    EXPECT_EQ(std::get<0>(after), std::get<0>(before));
    EXPECT_EQ(std::get<2>(after), std::get<2>(before));
    EXPECT_FALSE(mesh.nodes[0]->state.lock()->local_services->p2p_stream_sessions.at(id).connected);
    {
        std::lock_guard<std::mutex> lk(mesh.wire->mu);
        for (auto& frame_entry : held) mesh.wire->value.push_back(std::move(frame_entry));
    }
    mesh.pump();
    EXPECT_EQ(calls->load(), 1u);
    EXPECT_NE(mesh.nodes[0]->state.lock()->local_services->p2p_stream_sessions.at(id).peer_stream_id, 0u);
}

void assert_nested_overflow_preserves_plan(const Router& r, std::array<RouterSideId, 2> sides, PreparedP2p& plan) {
    auto protocol = [&] {
        auto st = r.state.lock();
        const auto& services = *st->local_services;
        std::vector<std::tuple<uint32_t, uint32_t, uint32_t, NodeAddress, bool, bool>> sessions;
        for (const auto& [id, s] : services.p2p_stream_sessions) {
            sessions.emplace_back(id, s.peer_stream_id, s.next_sequence, s.peer_address, s.peer_address_bound,
                                  s.connected);
        }
        return std::make_tuple(st->p2p_revision, services.next_p2p_stream_id, std::move(sessions),
                               st->transmit_queue.len(), st->transmit_queue.bytes_used(), st->received_queue.len(),
                               st->received_queue.bytes_used());
    };
    const auto before = protocol();
    const auto frozen = bytes(plan);
    {
        auto st = r.state.lock();
        for (auto side : sides) st->side_transport.at(side)->rx_chunk_bytes = SIZE_MAX / 2 + 1;
    }
    EXPECT_TRUE(is_err(r.try_queue_prepared_p2p(plan), TryP2pError::Capacity));
    EXPECT_EQ(protocol(), before);
    EXPECT_FALSE(plan.admitted);
    EXPECT_EQ(bytes(plan), frozen);
    {
        auto st = r.state.lock();
        for (auto side : sides) st->side_transport.at(side)->rx_chunk_bytes = 0;
        const size_t ordinary = st->shared_queue_bytes_used();
        auto schema = config::try_prepared_schema_guard();
        ASSERT_TRUE(schema.has_value());
        EXPECT_EQ(st->prepared_shared_queue_bytes_used(*schema), ordinary);
    }
}

TEST(PreparedP2pControls, NestedBudgetOverflowRefusesOpenDataFinRstWithoutAnyTransfer) {
    auto inside = flag();
    auto r = local(inside);
    auto noop = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const std::array<RouterSideId, 2> sides = {r->add_side_packed("overflow-a", noop),
                                               r->add_side_packed("overflow-b", noop)};
    unwrap(r->bind_p2p_stream_port(90, [](P2pStreamEvent) -> Result<void> { return Ok(); }));
    auto open = unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("LOCAL"), 90, 91, 9001));
    assert_nested_overflow_preserves_plan(*r, sides, open);
    const auto id = unwrap_ok(r->try_queue_prepared_p2p(open)).stream_id;
    unwrap(r->process_all_queues());
    for (auto operation :
         {P2pStreamOperation::Data(b("unchanged")), P2pStreamOperation::Close(), P2pStreamOperation::Reset()}) {
        auto control = unwrap(r->prepare_p2p_stream_control(id, operation, 9002));
        assert_nested_overflow_preserves_plan(*r, sides, control);
    }
}

TEST(PreparedP2pControls, DirectRouterPreparesAndAdmitsWithoutFixtureSchemaInitialization) {
    // This intentionally bypasses local(). Preparation may initialize schema
    // metadata; protocol, queues and session ownership must remain inert.
    auto r = Router::new_with_clock(RouterConfig::make({}).with_sender("COLD_DIRECT").with_static_address(11),
                                    make_fn_clock([]() -> uint64_t { return 10000; }));
    r->clear_queues();
    auto protocol = [&] {
        auto state = r->state.lock();
        const auto& services = *state->local_services;
        return std::make_tuple(state->p2p_revision, services.next_p2p_stream_id, services.p2p_stream_sessions.size(),
                               state->transmit_queue.len(), state->transmit_queue.bytes_used(),
                               state->received_queue.len(), state->received_queue.bytes_used());
    };
    const auto before = protocol();
    std::optional<PreparedP2p> plan(
        unwrap(r->prepare_p2p_stream_open(P2pTarget::Hostname("COLD_DIRECT"), 90, 91, 0)));
    EXPECT_EQ(protocol(), before);
    EXPECT_FALSE(plan->admitted);
    const auto frozen = bytes(*plan);
    EXPECT_EQ(unwrap(wire_format::unpack_packet(frozen[0])).timestamp(), 0u);
    const auto receipt = unwrap_ok(r->try_queue_prepared_p2p(*plan));
    EXPECT_EQ(receipt.frames_queued, 1);
    EXPECT_EQ(receipt.sequence, 0u);
    EXPECT_TRUE(plan->admitted);
    EXPECT_TRUE(std::all_of(plan->frames.begin(), plan->frames.end(), [](const auto& f) { return !f.has_value(); }));
    const auto owned = protocol();
    EXPECT_EQ(std::get<0>(owned), std::get<0>(before) + 1);
    EXPECT_EQ(std::get<1>(owned), std::max<uint32_t>(receipt.stream_id + 1, 1));
    EXPECT_EQ(std::get<2>(owned), std::get<2>(before) + 1);
    EXPECT_EQ(std::get<3>(owned), std::get<3>(before));
    EXPECT_EQ(std::get<4>(owned), std::get<4>(before));
    EXPECT_EQ(std::get<5>(owned), std::get<5>(before) + 1);
    EXPECT_GT(std::get<6>(owned), std::get<6>(before));
    {
        auto state = r->state.lock();
        const auto& session = state->local_services->p2p_stream_sessions.at(receipt.stream_id);
        EXPECT_EQ(session.next_sequence, 1u);
        EXPECT_EQ(session.peer_stream_id, 0u);
        EXPECT_FALSE(session.connected);
    }
    plan.reset();
    EXPECT_EQ(protocol(), owned);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
