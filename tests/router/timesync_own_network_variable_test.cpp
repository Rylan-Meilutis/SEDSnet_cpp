// Port of upstream src/tests/own_network_variable.rs (network_variables.rs is
// in the time sync group's file set).
//
// A writer of a network variable answers requests with its own last write,
// never with another sender's report of the same type that it cached later
// (a flight computer's own state report on a station that writes the desired
// state). Its cache still holds the newest observation for readers.
#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "router.hpp"

namespace {

using namespace sedsnet;
using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;

constexpr const char* WRITER = "WRITER";

std::pair<DataType, DataEndpoint> own_type() {
    test::ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataEndpoint endpoints[1] = {endpoint};
    auto ty = config::register_data_type_with_description(
        "OWN_NETWORK_VARIABLE", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), endpoints,
        ReliableMode::None, 16);
    EXPECT_TRUE(ty.is_ok());
    return {ty.value(), endpoint};
}

Packet value(DataType ty, DataEndpoint endpoint, const std::string& sender, uint64_t timestamp, uint8_t byte) {
    const DataEndpoint endpoints[1] = {endpoint};
    auto pkt = Packet::make(ty, endpoints, sender, timestamp, SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>{byte}));
    EXPECT_TRUE(pkt.is_ok());
    return std::move(pkt).value();
}

/// What the client received from the writer.
struct Received {
    std::mutex mu;
    std::vector<std::pair<std::string, uint8_t>> items;

    std::vector<std::pair<std::string, uint8_t>> get() {
        std::lock_guard<std::mutex> lock(mu);
        return items;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        items.clear();
    }
};

std::shared_ptr<Router> fixed_router(const char* sender) {
    return Router::new_with_clock(RouterConfig::make({}).with_sender(sender),
                                  router::make_fn_clock([] { return uint64_t{1000}; }));
}

/// A writer and a requesting client, linked both ways. Returns the writer,
/// the client and what the client received from the writer.
std::tuple<std::shared_ptr<Router>, std::shared_ptr<Router>, std::shared_ptr<Received>> link(DataType ty) {
    auto writer = fixed_router(WRITER);
    EXPECT_TRUE(writer->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    auto client = fixed_router("CLIENT");
    EXPECT_TRUE(client->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    auto seen = std::make_shared<Received>();
    writer->add_side_packet("to-client", [ty, to_client = client, record = seen](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == ty) {
            std::lock_guard<std::mutex> lock(record->mu);
            record->items.emplace_back(std::string(pkt.sender()), pkt.payload()[0]);
        }
        return to_client->rx_from_side(pkt, 0);
    });
    client->add_side_packet("to-writer", [to_writer = writer](const Packet& pkt) -> Result<void> {
        return to_writer->rx_from_side(pkt, 0);
    });
    return {writer, client, seen};
}

void pump(std::initializer_list<const std::shared_ptr<Router>*> routers) {
    for (int i = 0; i < 5; ++i) {
        for (const auto* router : routers) ASSERT_TRUE((*router)->process_all_queues().is_ok());
    }
}

/// Another sender's report reaching the writer, as from a side.
void report(const Router& writer, const Packet& packet) { ASSERT_TRUE(writer.rx_from_side(packet, 0).is_ok()); }

std::optional<uint8_t> first_byte(const std::optional<Packet>& p) {
    if (!p) return std::nullopt;
    return p->payload()[0];
}

std::optional<std::pair<uint64_t, uint8_t>> stamp_and_byte(const std::optional<Packet>& p) {
    if (!p) return std::nullopt;
    return std::make_pair(p->timestamp(), p->payload()[0]);
}

using Seen = std::vector<std::pair<std::string, uint8_t>>;

TEST(OwnNetworkVariable, a_writer_answers_a_request_with_its_own_write_not_a_newer_report) {
    const auto [ty, endpoint] = own_type();
    auto [writer, client, seen] = link(ty);
    ASSERT_TRUE(writer->set_network_variable(value(ty, endpoint, WRITER, 10, 15)).is_ok());
    pump({&writer, &client});
    report(*writer, value(ty, endpoint, "REPORTER", 20, 16));
    pump({&writer, &client});
    EXPECT_EQ(first_byte(writer->cached_managed_variable(ty)), std::optional<uint8_t>(16))
        << "the cache keeps the newest observation";
    seen->clear();
    ASSERT_TRUE(client->request_managed_variable(ty).is_ok());
    pump({&client, &writer});
    EXPECT_EQ(seen->get(), (Seen{{WRITER, 15}}));
}

TEST(OwnNetworkVariable, a_writer_never_answers_with_another_senders_report) {
    const auto [ty, endpoint] = own_type();
    auto [writer, client, seen] = link(ty);
    report(*writer, value(ty, endpoint, "REPORTER", 20, 16));
    pump({&writer, &client});
    seen->clear();
    ASSERT_TRUE(client->request_managed_variable(ty).is_ok());
    pump({&client, &writer});
    EXPECT_EQ(seen->get(), Seen{}) << "no write of its own to answer with";
}

TEST(OwnNetworkVariable, own_network_variable_is_the_routers_own_latest_write) {
    const auto [ty, endpoint] = own_type();
    auto writer = fixed_router(WRITER);
    ASSERT_TRUE(writer->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE).is_ok());
    writer->add_side_packet("radio", [](const Packet&) -> Result<void> { return Ok(); });
    EXPECT_FALSE(writer->own_network_variable(ty).has_value());
    ASSERT_TRUE(writer->set_network_variable(value(ty, endpoint, WRITER, 10, 1)).is_ok());
    ASSERT_TRUE(writer->set_network_variable(value(ty, endpoint, WRITER, 20, 2)).is_ok());
    report(*writer, value(ty, endpoint, "REPORTER", 30, 9));
    EXPECT_EQ(stamp_and_byte(writer->own_network_variable(ty)), std::make_optional(std::make_pair(uint64_t{20}, uint8_t{2})));
    // An older copy of its own write, served back by some other cache, is not newer.
    report(*writer, value(ty, endpoint, WRITER, 10, 1));
    EXPECT_EQ(stamp_and_byte(writer->own_network_variable(ty)), std::make_optional(std::make_pair(uint64_t{20}, uint8_t{2})));
    // Its own later write is.
    ASSERT_TRUE(writer->set_network_variable(value(ty, endpoint, WRITER, 40, 3)).is_ok());
    EXPECT_EQ(first_byte(writer->own_network_variable(ty)), std::optional<uint8_t>(3));
    EXPECT_TRUE(writer->invalidate_network_variable_cache(ty));
    EXPECT_FALSE(writer->own_network_variable(ty).has_value()) << "invalidated with the cache";
}

/// A read-only router keeps its own transmitted value too (a station that
/// writes it only as ordinary data), and still never answers.
TEST(OwnNetworkVariable, a_read_only_router_keeps_its_own_sent_value_and_never_answers) {
    const auto [ty, endpoint] = own_type();
    auto [writer, client, seen] = link(ty);
    ASSERT_TRUE(writer->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    ASSERT_TRUE(writer->tx(value(ty, endpoint, WRITER, 10, 15)).is_ok());
    pump({&writer, &client});
    report(*writer, value(ty, endpoint, "REPORTER", 20, 16));
    EXPECT_EQ(first_byte(writer->own_network_variable(ty)), std::optional<uint8_t>(15));
    seen->clear();
    ASSERT_TRUE(client->request_managed_variable(ty).is_ok());
    pump({&client, &writer});
    EXPECT_EQ(seen->get(), Seen{});
}

}  // namespace
