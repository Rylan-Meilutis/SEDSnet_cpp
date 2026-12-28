// Port of upstream src/tests/p2p_address_tests.rs: P2P service ports,
// address/hostname conflict resolution and P2P streams between two routers.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "router.hpp"

using namespace sedsnet;
using namespace sedsnet::router;

namespace {

std::span<const uint8_t> bytes_of(std::string_view s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

std::vector<uint8_t> vec_of(std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); }

bool starts_with(const std::vector<uint8_t>& v, std::string_view prefix) {
    return v.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), v.begin());
}

const char* kind_name(P2pStreamEventKind kind) {
    switch (kind) {
        case P2pStreamEventKind::Accepted:
            return "Accepted";
        case P2pStreamEventKind::Connected:
            return "Connected";
        case P2pStreamEventKind::Data:
            return "Data";
        case P2pStreamEventKind::Closed:
            return "Closed";
        case P2pStreamEventKind::Reset:
            return "Reset";
    }
    return "?";
}

void crosswire(const std::shared_ptr<Router>& a, const std::shared_ptr<Router>& b) {
    auto b_rx = b;
    a->add_side_packet("a-to-b", [b_rx](const Packet& pkt) { return b_rx->rx_from_side(pkt, 0); });
    auto a_rx = a;
    b->add_side_packet("b-to-a", [a_rx](const Packet& pkt) { return a_rx->rx_from_side(pkt, 0); });
}

void exchange_discovery(const Router& a, const Router& b) {
    ASSERT_TRUE(a.announce_discovery().is_ok());
    ASSERT_TRUE(b.announce_discovery().is_ok());
    ASSERT_TRUE(a.process_all_queues().is_ok());
    ASSERT_TRUE(b.process_all_queues().is_ok());
    ASSERT_TRUE(a.process_all_queues().is_ok());
    ASSERT_TRUE(b.process_all_queues().is_ok());
}

struct Recorder {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> items;
    void push(std::span<const uint8_t> p) {
        std::lock_guard<std::mutex> g(mu);
        items.emplace_back(p.begin(), p.end());
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return items;
    }
};

struct ChangeLog {
    std::mutex mu;
    std::vector<AddressChange> items;
    std::vector<AddressChange> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return items;
    }
};

ArcFn<Result<void>(AddressChange)> record_changes(const std::shared_ptr<ChangeLog>& log) {
    return [log](AddressChange change) -> Result<void> {
        std::lock_guard<std::mutex> g(log->mu);
        log->items.push_back(std::move(change));
        return Ok();
    };
}

}  // namespace

TEST(P2pAddress, P2pServicePortDeliversHttpLikePayloadByHostnameAndAddress) {
    auto server_seen = std::make_shared<Recorder>();

    auto client = Router::make(RouterConfig().with_hostname("client-node").with_dynamic_address());
    auto server = Router::make(RouterConfig().with_hostname("http-service").with_static_address(0x1020'3040));
    ASSERT_TRUE(server
                    ->bind_p2p_port(80,
                                    [server_seen](P2pMessage msg) -> Result<void> {
                                        EXPECT_EQ(msg.source_hostname, "client-node");
                                        EXPECT_EQ(msg.source_port, 49'152);
                                        EXPECT_EQ(msg.destination_port, 80);
                                        server_seen->push(msg.payload);
                                        return Ok();
                                    })
                    .is_ok());

    crosswire(client, server);
    exchange_discovery(*client, *server);

    ASSERT_TRUE(client
                    ->send_p2p_to_hostname("http-service", 80, 49'152,
                                           bytes_of("GET /status HTTP/1.1\r\nHost: http-service\r\n\r\n"))
                    .is_ok());
    ASSERT_TRUE(server->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    ASSERT_TRUE(client
                    ->send_p2p_to_address(0x1020'3040, 80, 49'152,
                                          bytes_of("POST /upload HTTP/1.1\r\nContent-Length: 0\r\n\r\n"))
                    .is_ok());
    ASSERT_TRUE(server->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    const auto seen = server_seen->snapshot();
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_TRUE(starts_with(seen[0], "GET /status HTTP/1.1"));
    EXPECT_TRUE(starts_with(seen[1], "POST /upload HTTP/1.1"));
}

TEST(P2pAddress, DuplicateDynamicAddressesAreShiftedAndReported) {
    auto changes = std::make_shared<ChangeLog>();
    auto older = Router::make(RouterConfig().with_hostname("older-dynamic").with_requested_address(77));
    auto newer = Router::make(RouterConfig()
                                  .with_hostname("newer-dynamic")
                                  .with_requested_address(77)
                                  .on_address_change(record_changes(changes)));
    crosswire(older, newer);
    exchange_discovery(*older, *newer);

    EXPECT_EQ(older->current_address(), 77u);
    EXPECT_NE(newer->current_address(), 77u);
    const auto seen = changes->snapshot();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].reason, AddressChangeReason::RequestedConflict);
    EXPECT_EQ(seen[0].old_address, 77u);
    EXPECT_EQ(seen[0].new_address, newer->current_address());
}

TEST(P2pAddress, StaticAddressBeatsDynamicAndDuplicateStaticOlderWins) {
    auto static_node = Router::make(RouterConfig().with_hostname("static-owner").with_static_address(0x55));
    auto dynamic = Router::make(RouterConfig().with_hostname("dynamic-loser").with_requested_address(0x55));
    crosswire(static_node, dynamic);
    exchange_discovery(*static_node, *dynamic);
    EXPECT_EQ(static_node->current_address(), 0x55u);
    EXPECT_NE(dynamic->current_address(), 0x55u);

    auto static_changes = std::make_shared<ChangeLog>();
    auto newer_static = Router::make(RouterConfig()
                                         .with_hostname("static-newer")
                                         .with_static_address(0x55)
                                         .on_address_change(record_changes(static_changes)));
    crosswire(static_node, newer_static);
    exchange_discovery(*static_node, *newer_static);

    EXPECT_EQ(static_node->current_address(), 0x55u);
    EXPECT_NE(newer_static->current_address(), 0x55u);
    const auto seen = static_changes->snapshot();
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].reason, AddressChangeReason::StaticConflict);
}

TEST(P2pAddress, DuplicateHostnamesAreRenamedAndHostnameP2pUsesDiscoveredName) {
    auto changes = std::make_shared<ChangeLog>();
    auto first = Router::make(RouterConfig().with_hostname("duplicate-host").with_static_address(0x301));
    auto second_seen = std::make_shared<Recorder>();
    auto second = Router::make(RouterConfig()
                                   .with_hostname("duplicate-host")
                                   .with_static_address(0x302)
                                   .on_address_change(record_changes(changes)));
    ASSERT_TRUE(second
                    ->bind_p2p_port(443,
                                    [second_seen](P2pMessage msg) -> Result<void> {
                                        second_seen->push(msg.payload);
                                        return Ok();
                                    })
                    .is_ok());

    crosswire(first, second);
    exchange_discovery(*first, *second);

    EXPECT_EQ(first->hostname().view(), "duplicate-host");
    EXPECT_NE(second->hostname().view(), "duplicate-host");
    const std::string renamed = second->hostname().to_string();
    const auto seen_changes = changes->snapshot();
    ASSERT_EQ(seen_changes.size(), 1u);
    EXPECT_EQ(seen_changes[0].reason, AddressChangeReason::HostnameConflict);

    ASSERT_TRUE(first->send_p2p_to_hostname(renamed, 443, 50'000, bytes_of("GET /secure HTTP/1.1\r\n\r\n")).is_ok());
    ASSERT_TRUE(second->process_all_queues().is_ok());
    ASSERT_TRUE(first->process_all_queues().is_ok());
    EXPECT_EQ(second_seen->snapshot(), std::vector<std::vector<uint8_t>>{vec_of("GET /secure HTTP/1.1\r\n\r\n")});
}

TEST(P2pAddress, P2pStreamConnectsSendsAndClosesWithoutDatagramDelivery) {
    struct Events {
        std::mutex mu;
        std::vector<std::string> items;
        std::vector<std::string> snapshot() {
            std::lock_guard<std::mutex> g(mu);
            return items;
        }
    };
    auto client_events = std::make_shared<Events>();
    auto server_events = std::make_shared<Events>();
    auto datagrams = std::make_shared<Recorder>();

    auto client = Router::make(RouterConfig().with_hostname("stream-client").with_dynamic_address());
    auto server = Router::make(RouterConfig().with_hostname("stream-server").with_static_address(0x4040));

    auto format_event = [](const P2pStreamEvent& event) {
        return std::string(kind_name(event.kind)) + ":" + std::to_string(event.stream_id) + ":" +
               std::to_string(event.peer_stream_id) + ":" + std::to_string(event.sequence) + ":" +
               std::string(reinterpret_cast<const char*>(event.payload.data()), event.payload.size());
    };

    ASSERT_TRUE(client
                    ->bind_p2p_stream_port(49'200,
                                           [client_events, format_event](P2pStreamEvent event) -> Result<void> {
                                               EXPECT_TRUE(event.kind == P2pStreamEventKind::Connected ||
                                                           event.kind == P2pStreamEventKind::Data ||
                                                           event.kind == P2pStreamEventKind::Closed ||
                                                           event.kind == P2pStreamEventKind::Reset);
                                               std::lock_guard<std::mutex> g(client_events->mu);
                                               client_events->items.push_back(format_event(event));
                                               return Ok();
                                           })
                    .is_ok());

    ASSERT_TRUE(server
                    ->bind_p2p_stream_port(8080,
                                           [server_events, format_event](P2pStreamEvent event) -> Result<void> {
                                               EXPECT_TRUE(event.kind == P2pStreamEventKind::Accepted ||
                                                           event.kind == P2pStreamEventKind::Data ||
                                                           event.kind == P2pStreamEventKind::Closed ||
                                                           event.kind == P2pStreamEventKind::Reset);
                                               std::lock_guard<std::mutex> g(server_events->mu);
                                               server_events->items.push_back(format_event(event));
                                               return Ok();
                                           })
                    .is_ok());

    ASSERT_TRUE(server
                    ->bind_p2p_port(8080,
                                    [datagrams](P2pMessage msg) -> Result<void> {
                                        datagrams->push(msg.payload);
                                        return Ok();
                                    })
                    .is_ok());

    crosswire(client, server);
    exchange_discovery(*client, *server);

    auto opened = client->open_p2p_stream_to_hostname("stream-server", 8080, 49'200);
    ASSERT_TRUE(opened.is_ok());
    const P2pStreamId client_stream = opened.value();
    ASSERT_TRUE(server->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    const auto connected = client_events->snapshot();
    ASSERT_EQ(connected.size(), 1u);
    EXPECT_TRUE(connected[0].starts_with("Connected:"));

    const auto accepted = server_events->snapshot();
    ASSERT_EQ(accepted.size(), 1u);
    ASSERT_TRUE(accepted[0].starts_with("Accepted:"));
    const size_t a = accepted[0].find(':');
    const size_t b = accepted[0].find(':', a + 1);
    const P2pStreamId server_stream = static_cast<P2pStreamId>(std::stoul(accepted[0].substr(a + 1, b - a - 1)));

    ASSERT_TRUE(client->send_p2p_stream(client_stream, bytes_of("GET /stream HTTP/1.1\r\n\r\n")).is_ok());
    ASSERT_TRUE(server->process_all_queues().is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());

    ASSERT_TRUE(
        server->send_p2p_stream(server_stream, bytes_of("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK")).is_ok());
    ASSERT_TRUE(client->process_all_queues().is_ok());
    ASSERT_TRUE(server->process_all_queues().is_ok());

    ASSERT_TRUE(client->close_p2p_stream(client_stream).is_ok());
    ASSERT_TRUE(server->process_all_queues().is_ok());

    const auto server_seen = server_events->snapshot();
    EXPECT_TRUE(std::any_of(server_seen.begin(), server_seen.end(), [](const std::string& e) {
        return e.starts_with("Data:") && e.ends_with("GET /stream HTTP/1.1\r\n\r\n");
    }));
    EXPECT_TRUE(std::any_of(server_seen.begin(), server_seen.end(),
                            [](const std::string& e) { return e.starts_with("Closed:"); }));

    const auto client_seen = client_events->snapshot();
    EXPECT_TRUE(std::any_of(client_seen.begin(), client_seen.end(), [](const std::string& e) {
        return e.starts_with("Data:") && e.ends_with("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK");
    }));

    EXPECT_TRUE(datagrams->snapshot().empty());
}

#endif  // SEDSNET_FEATURE_STD
