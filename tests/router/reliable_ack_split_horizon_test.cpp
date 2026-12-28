// Port of upstream src/tests/ack_split_horizon.rs.
#include <gtest/gtest.h>

#include <mutex>
#include <optional>
#include <vector>

#include "discovery.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

TEST(ReliableAckSplitHorizon, NamedReceiptsDoNotEscapeThePublishersIngressSegment) {
    sedsnet::test::ensure_common_test_schema();
    for (bool packed : {false, true}) {
        for (std::optional<RouterSideId> publisher_side :
             {std::optional<RouterSideId>(0), std::optional<RouterSideId>(1), std::optional<RouterSideId>()}) {
            auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("BRIDGE"),
                                                 make_fn_clock([] { return uint64_t{100}; }));
            auto output = std::make_shared<std::mutex>();
            auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
            RouterSideId can = router->add_side_packed("can", [](std::span<const uint8_t>) { return Ok(); });
            RouterSideId ethernet = router->add_side_packed("ethernet", [output, frames](std::span<const uint8_t> b) {
                std::lock_guard<std::mutex> g(*output);
                frames->emplace_back(b.begin(), b.end());
                return Ok();
            });
            ASSERT_EQ(can, 0u);
            ASSERT_EQ(ethernet, 1u);
            RouterSideId announce_side = publisher_side.value_or(can);
            const char* name = publisher_side ? "VB" : "UNRELATED";
            DataEndpoint radio = DataEndpoint::named("RADIO");
            auto announce = discovery::build_discovery_announce(name, 0, std::span<const DataEndpoint>(&radio, 1));
            ASSERT_TRUE(announce.is_ok());
            ASSERT_TRUE(router->rx_from_side(announce.value(), announce_side).is_ok());
            ASSERT_TRUE(router->process_all_queues().is_ok());
            {
                std::lock_guard<std::mutex> g(*output);
                frames->clear();
            }
            uint8_t id[8];
            for (int i = 0; i < 8; ++i) id[i] = static_cast<uint8_t>(uint64_t{1234} >> (8 * i));
            DataEndpoint disc = DataEndpoint::DISCOVERY;
            auto ack = Packet::make(DataType::RELIABLE_ACK, std::span<const DataEndpoint>(&disc, 1), "E2EACK:DAQ", 100,
                                    bytes_of(id));
            ASSERT_TRUE(ack.is_ok());
            const uint64_t targets[2] = {Router::sender_hash("DAQ"), Router::sender_hash("VB")};
            auto wire = wire_format::pack_packet_with_wire_contract(ack.value(), std::nullopt, std::nullopt, targets);
            ASSERT_TRUE(wire.is_ok());
            if (packed) {
                ASSERT_TRUE(router->rx_packed_from_side(wire.value().span(), can).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(wire.value().span());
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router->rx_from_side(unpacked.value(), can).is_ok());
            }
            ASSERT_TRUE(router->process_all_queues().is_ok());
            size_t receipts = 0;
            {
                std::lock_guard<std::mutex> g(*output);
                for (const auto& bytes : *frames) {
                    auto p = wire_format::unpack_packet(bytes);
                    if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK) ++receipts;
                }
            }
            EXPECT_EQ(receipts, publisher_side != std::optional<RouterSideId>(can) ? 1u : 0u)
                << "packed=" << packed << ": a same-segment receipt must not flood the other network; remote and "
                << "unknown publisher recovery must still work";
        }
    }
}

}  // namespace
