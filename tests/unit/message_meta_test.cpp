// Port of the message_meta tests: the scheduler band test in
// src/tests/mod.rs (src/message_meta.rs itself has no #[cfg(test)] module),
// plus checks of `transport_priority` taken directly from its match arms.
#include <gtest/gtest.h>

#include "config.hpp"
#include "message_meta.hpp"
#include "test_support.hpp"

namespace {

using namespace sedsnet;

TEST(MessageMeta, SchedulerReservesDiscoveryAndSharedStatePriorityBands) {
    uint8_t discovery = scheduler_priority(DataType::DISCOVERY_ADDRESS);
    uint8_t schema = scheduler_priority(DataType::DISCOVERY_SCHEMA);
    uint8_t managed = scheduler_priority(DataType::MANAGED_VARIABLE_VALUE);
    uint8_t timesync = scheduler_priority(DataType::TIME_SYNC_ANNOUNCE);
    uint8_t user = scheduler_priority(DataType::P2P_MESSAGE);

    EXPECT_EQ(discovery, 255);
    EXPECT_EQ(schema, managed);
    EXPECT_EQ(managed, timesync);
    EXPECT_GT(discovery, managed);
    EXPECT_GT(managed, user);
}

TEST(MessageMeta, TransportPriorityBandsFollowUpstreamMatchArms) {
    for (DataType ty : {DataType::RELIABLE_ACK, DataType::RELIABLE_PARTIAL_ACK, DataType::RELIABLE_PACKET_REQUEST,
                        DataType::DISCOVERY_ANNOUNCE, DataType::DISCOVERY_TIMESYNC_SOURCES,
                        DataType::DISCOVERY_TOPOLOGY, DataType::DISCOVERY_TOPOLOGY_REQUEST, DataType::DISCOVERY_LEAVE,
                        DataType::DISCOVERY_LINK_CAPABILITIES, DataType::DISCOVERY_ADDRESS}) {
        EXPECT_EQ(transport_priority(ty), 255) << ty.value;
    }
    for (DataType ty : {DataType::DISCOVERY_SCHEMA, DataType::DISCOVERY_SCHEMA_REQUEST,
                        DataType::MANAGED_VARIABLE_REQUEST, DataType::MANAGED_VARIABLE_VALUE,
                        DataType::TIME_SYNC_ANNOUNCE, DataType::TIME_SYNC_REQUEST, DataType::TIME_SYNC_RESPONSE}) {
        EXPECT_EQ(transport_priority(ty), NETWORK_CONTROL_PRIORITY) << ty.value;
    }
    // P2P_MESSAGE has schema priority 246: application band, below 254.
    EXPECT_EQ(transport_priority(DataType::P2P_MESSAGE), 246);
    // Application data is clamped to 0..=253.
    auto ep = config::register_endpoint("MESSAGE_META_PRIORITY_EP", false);
    ASSERT_TRUE(ep.is_ok());
    DataEndpoint eps[] = {ep.value()};
    auto high = config::register_data_type("MESSAGE_META_PRIORITY_HIGH",
                                           MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                                           ReliableMode::None, 254);
    auto low = config::register_data_type("MESSAGE_META_PRIORITY_LOW",
                                          MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                                          ReliableMode::Unordered, 7);
    ASSERT_TRUE(high.is_ok());
    ASSERT_TRUE(low.is_ok());
    EXPECT_EQ(message_priority(high.value()), 254);
    EXPECT_EQ(transport_priority(high.value()), 253);
    EXPECT_EQ(transport_priority(low.value()), 7);
    EXPECT_EQ(reliable_mode(low.value()), ReliableMode::Unordered);
    EXPECT_TRUE(is_reliable_type(low.value()));
    EXPECT_FALSE(is_reliable_type(high.value()));
}

}  // namespace
