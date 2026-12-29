// Port of upstream src/tests/relay_ack_split_horizon.rs: named receipts do
// not escape the publisher's ingress segment of a relay (a
// relay_legacy_contracts.rs submodule).
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>

#include "relay_legacy_support.hpp"

using namespace sedsnet;
using namespace sedsnet::relay_test;

TEST(RelayAckSplitHorizon, NamedReceiptsDoNotEscapeThePublishersIngressSegment) {
    ensure_common_test_schema();
    for (bool packed : {false, true}) {
        for (std::optional<size_t> publisher_side : {std::optional<size_t>(0), std::optional<size_t>(1),
                                                     std::optional<size_t>()}) {
            Relay router(router::make_fn_clock([] { return uint64_t{100}; }));
            FrameLog output;
            const auto can = router.add_side_packed("can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
            const auto ethernet = router.add_side_packed("ethernet", output.handler());
            ASSERT_EQ(can, 0u);
            ASSERT_EQ(ethernet, 1u);
            const size_t announce_side = publisher_side.value_or(can);
            const char* name = publisher_side ? "VB" : "UNRELATED";
            const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
            auto announce = discovery::build_discovery_announce(name, 0, radio);
            ASSERT_TRUE(announce.is_ok());
            ASSERT_TRUE(router.rx_from_side(announce_side, std::move(announce).value()).is_ok());
            ASSERT_TRUE(router.process_all_queues().is_ok());
            output.clear();
            const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
            auto ack = Packet::make(DataType::RELIABLE_ACK, discovery_ep, "E2EACK:DAQ", 100, le_u64(1234));
            ASSERT_TRUE(ack.is_ok());
            const uint64_t targets[] = {Router::sender_hash("DAQ"), Router::sender_hash("VB")};
            auto wire = wire_format::pack_packet_with_wire_contract(ack.value(), std::nullopt, std::nullopt, targets);
            ASSERT_TRUE(wire.is_ok());
            if (packed) {
                ASSERT_TRUE(router.rx_packed_from_side(can, wire.value().span()).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(wire.value().span());
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router.rx_from_side(can, std::move(unpacked).value()).is_ok());
            }
            ASSERT_TRUE(router.process_all_queues().is_ok());
            size_t receipts = 0;
            for (const auto& bytes : output.snapshot()) {
                auto p = wire_format::unpack_packet(bytes);
                if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK) ++receipts;
            }
            EXPECT_EQ(receipts, static_cast<size_t>(publisher_side != std::optional<size_t>(can)))
                << "packed=" << packed << " publisher_side="
                << (publisher_side ? std::to_string(*publisher_side) : std::string("None"))
                << ": a same-segment receipt must not flood the other network; remote and unknown publisher "
                   "recovery must still work";
        }
    }
}
