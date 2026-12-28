// Port of upstream src/router/published_p2p_tuple_causal.rs (`#[cfg(all(test,
// feature = "std"))]`): actual published runtime and SDK encoders; no
// application frame clone. The `Mesh` fixture is in
// p2p_prepared_p2p_support.hpp (the prepared-P2P control tests share it).
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <cstdlib>
#include <string>

#include "p2p_prepared_p2p_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test_p2p;

uint32_t peer_stream_of(const Router& r, uint32_t id) {
    return r.state.lock()->local_services->p2p_stream_sessions.at(id).peer_stream_id;
}

void run_binding_control(const std::string& c4se) {
    SCOPED_TRACE("case=" + c4se);
    Mesh m(c4se != "early_server_data_before_synack");
    const auto a = unwrap(m.nodes[0]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    if (c4se == "early_client_data_before_synack") {
        EXPECT_EQ(peer_stream_of(*m.nodes[0], a), 0u);
        unwrap(m.nodes[0]->send_p2p_stream(a, b("early-client")));
        m.pump();
        const auto server = m.server->clone();
        EXPECT_TRUE(std::any_of(server.begin(), server.end(), [](const Seen& e) {
            return e.peer == "CLIENT_A" && e.kind == P2pStreamEventKind::Data && e.data == v("early-client");
        }));
        return;
    }
    if (c4se == "early_server_data_before_synack") {
        for (const auto& [to, side, w] : m.wire->take()) unwrap(m.nodes[to]->rx_packed_from_side(w, side));
        uint32_t server_id = 0;
        {
            const auto server = m.server->clone();
            auto it = std::find_if(server.begin(), server.end(), [](const Seen& e) {
                return e.kind == P2pStreamEventKind::Accepted && e.peer == "CLIENT_A";
            });
            ASSERT_NE(it, server.end());
            server_id = it->id;
        }
        EXPECT_EQ(peer_stream_of(*m.nodes[0], a), 0u);
        unwrap(m.nodes[1]->send_p2p_stream(server_id, b("early-server")));
        std::vector<WireFrame> held;
        bool delivered = false;
        for (auto& [to, side, w] : m.wire->take()) {
            const auto decoded = wire_stream_frame(w);
            const bool data = decoded.has_value() && (decoded->flags & P2P_STREAM_DATA) != 0;
            if (to == 0 && data) {
                unwrap(m.nodes[to]->rx_packed_from_side(w, side));
                delivered = true;
            } else {
                held.emplace_back(to, side, std::move(w));
            }
        }
        EXPECT_TRUE(delivered)
            << "actual no-hop-reliability profile must deliver held-server DATA independently of SYNACK";
        EXPECT_EQ(peer_stream_of(*m.nodes[0], a), 0u) << "early DATA does not learn/rebind unknown peer stream";
        const auto client = m.client->clone();
        EXPECT_TRUE(std::any_of(client.begin(), client.end(), [](const Seen& e) {
            return e.peer == "SERVICE_B" && e.kind == P2pStreamEventKind::Data && e.data == v("early-server");
        }));
        EXPECT_FALSE(std::any_of(client.begin(), client.end(),
                                 [](const Seen& e) { return e.kind == P2pStreamEventKind::Connected; }));
        {
            std::lock_guard<std::mutex> lk(m.wire->mu);
            for (auto& entry : held) m.wire->value.push_back(std::move(entry));
        }
        m.pump();
        EXPECT_NE(peer_stream_of(*m.nodes[0], a), 0u);
        return;
    }
    m.pump();
    const auto c = unwrap(m.nodes[2]->open_p2p_stream_to_hostname("SERVICE_B", 90, 91));
    m.pump();
    ASSERT_EQ(a, c) << "independent clients genuinely collide in local stream ID";
    auto accepted_from = [&](const char* peer) {
        const auto server = m.server->clone();
        auto it = std::find_if(server.begin(), server.end(), [&](const Seen& e) {
            return e.kind == P2pStreamEventKind::Accepted && e.peer == peer;
        });
        if (it == server.end()) std::abort();  // unwrap()
        return it->id;
    };
    const uint32_t victim = accepted_from("CLIENT_A");
    const uint32_t own = accepted_from("CLIENT_C");
    EXPECT_NE(victim, own);
    (void)m.server->take();
    (void)m.client->take();
    const uint32_t before = peer_stream_of(*m.nodes[0], a);
    size_t actor = 2;
    std::string target = "SERVICE_B";
    P2pPort dst_port = 90;
    P2pPort src_port = 91;
    uint32_t source = c;
    uint32_t destination = victim;
    uint8_t flags = P2P_STREAM_DATA;
    if (c4se == "data_foreign") {
    } else if (c4se == "fin_foreign") {
        flags = P2P_STREAM_FIN;
    } else if (c4se == "rst_foreign") {
        flags = P2P_STREAM_RST;
    } else if (c4se == "wrong_source_port") {
        actor = 0;
        src_port = 92;
    } else if (c4se == "wrong_destination_port") {
        actor = 0;
        dst_port = 92;
    } else if (c4se == "wrong_source_stream") {
        actor = 0;
        source = a + 77;
    } else if (c4se == "synack_foreign") {
        target = "CLIENT_A";
        dst_port = 91;
        src_port = 90;
        destination = a;
        source = c + 77;
        flags = P2P_STREAM_SYN | P2P_STREAM_ACK;
    } else if (c4se == "synack_wrong_ports") {
        actor = 1;
        target = "CLIENT_A";
        dst_port = 92;
        src_port = 93;
        destination = a;
        source = victim;
        flags = P2P_STREAM_SYN | P2P_STREAM_ACK;
    } else if (c4se == "synack_existing_rebind") {
        actor = 1;
        target = "CLIENT_A";
        dst_port = 91;
        src_port = 90;
        destination = a;
        source = victim + 77;
        flags = P2P_STREAM_SYN | P2P_STREAM_ACK;
    } else if (c4se == "zero_destination_uses_full_tuple") {
        destination = 0;
    } else if (c4se == "positive_bound_data") {
        actor = 0;
        source = a;
    } else {
        FAIL() << "unknown case";
    }
    auto frame = unwrap(Router::encode_p2p_stream_payload(flags, source, destination, 1, b("probe-origin")));
    // A forged stream frame travels through the stream framing; plain P2P
    // sends can never be taken for stream frames.
    auto entry = m.nodes[actor]->resolve_hostname(target);
    ASSERT_TRUE(entry.has_value());
    unwrap(m.nodes[actor]->send_p2p_stream_to_entry(std::move(*entry), dst_port, src_port, frame.span()));
    m.pump();
    const auto server = m.server->clone();
    const auto client = m.client->clone();
    const uint32_t after = peer_stream_of(*m.nodes[0], a);
    const bool present = m.nodes[1]->state.lock()->local_services->p2p_stream_sessions.count(victim) != 0;
    if (c4se == "positive_bound_data") {
        EXPECT_TRUE(std::any_of(server.begin(), server.end(), [&](const Seen& e) {
            return e.id == victim && e.peer == "CLIENT_A" && e.kind == P2pStreamEventKind::Data && e.source == a &&
                   e.data == v("probe-origin");
        }));
    } else if (c4se == "zero_destination_uses_full_tuple") {
        EXPECT_FALSE(std::any_of(server.begin(), server.end(), [&](const Seen& e) { return e.id == victim; }));
        EXPECT_TRUE(std::any_of(server.begin(), server.end(),
                                [&](const Seen& e) { return e.id == own && e.peer == "CLIENT_C"; }));
    } else {
        EXPECT_TRUE(std::all_of(server.begin(), server.end(), [&](const Seen& e) { return e.id != victim; }))
            << "foreign/wrong tuple reached stored victim callback";
        EXPECT_TRUE(client.empty()) << "foreign/wrong SYNACK emitted stored-peer callback";
        EXPECT_EQ(before, after) << "SYNACK rebound established peer";
        EXPECT_TRUE(present) << "foreign FIN/RST removed legitimate session";
    }
}

TEST(PublishedP2pTupleCausal, TupleBindingControl) {
    if (const char* c4se = std::getenv("SEDSNET_P2P_CAUSAL_CASE")) {
        run_binding_control(c4se);
        return;
    }
    for (const char* c4se : {
             "data_foreign",
             "fin_foreign",
             "rst_foreign",
             "wrong_source_port",
             "wrong_destination_port",
             "wrong_source_stream",
             "synack_foreign",
             "synack_wrong_ports",
             "synack_existing_rebind",
             "zero_destination_uses_full_tuple",
             "positive_bound_data",
             "early_client_data_before_synack",
             "early_server_data_before_synack",
         }) {
        run_binding_control(c4se);
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
