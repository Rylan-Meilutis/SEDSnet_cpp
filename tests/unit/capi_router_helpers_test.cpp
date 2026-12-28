// C API router-group helpers that do not need the router to link: upstream
// src/c_api/tests.rs `side_callback_permanent_errors_are_not_backpressure`
// and `packet_view_preserves_fields_across_endpoint_storage_boundary`.
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <vector>

#include "c_api/router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "packet.hpp"
#include "test_support.hpp"

namespace {

using sedsnet::DataEndpoint;
using sedsnet::DataType;
using sedsnet::Packet;
using sedsnet::TelemetryError;
using sedsnet::c_api::ROUTER_STACK_EPS;
using sedsnet::c_api::with_packet_view;
using sedsnet::c_api::router_group::side_callback_result;
using sedsnet::c_api::router_group::view_to_packet;

TEST(CApiRouterHelpers, SideCallbackPermanentErrorsAreNotBackpressure) {
    auto busy = side_callback_result(-14, "failed");
    ASSERT_TRUE(busy.is_err());
    EXPECT_EQ(busy.error(), TelemetryError::Io("side tx busy"));
    auto failed = side_callback_result(-1, "failed");
    ASSERT_TRUE(failed.is_err());
    EXPECT_EQ(failed.error(), TelemetryError::Io("failed"));
    EXPECT_TRUE(side_callback_result(0, "failed").is_ok());
}

TEST(CApiRouterHelpers, PacketViewPreservesFieldsAcrossEndpointStorageBoundary) {
    sedsnet::test::ensure_common_test_schema();
    for (size_t count : {size_t{1}, ROUTER_STACK_EPS, ROUTER_STACK_EPS + 1}) {
        std::vector<DataEndpoint> endpoints;
        std::vector<uint32_t> expected;
        for (uint32_t i = 0; i < count; ++i) {
            endpoints.emplace_back(i);
            expected.push_back(i);
        }
        const std::array<float, 3> values{4.0f, 5.0f, 6.0f};
        auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, endpoints, 42);
        ASSERT_TRUE(pkt.is_ok());
        const Packet& p = pkt.value();
        bool called = false;
        with_packet_view(p, [&](const SedsPacketView& view) {
            called = true;
            EXPECT_EQ(view.ty, p.data_type().as_u32());
            EXPECT_EQ(view.data_size, p.data_size());
            EXPECT_EQ(view.timestamp, 42u);
            EXPECT_EQ(view.num_endpoints, count);
            // All borrowed buffers must remain valid during the callback.
            EXPECT_EQ(std::vector<uint32_t>(view.endpoints, view.endpoints + view.num_endpoints), expected);
            EXPECT_EQ(std::string_view(view.sender, view.sender_len), p.sender());
            ASSERT_EQ(view.payload_len, p.payload().size());
            EXPECT_EQ(std::memcmp(view.payload, p.payload().data(), view.payload_len), 0);
            EXPECT_EQ(view.time_epoch, p.time_epoch());
        });
        EXPECT_TRUE(called);
    }
}

// The view a callback receives converts back to the same packet (the C API
// round trip of `with_packet_view` and `view_to_packet`).
TEST(CApiRouterHelpers, PacketViewRoundTripsThroughViewToPacket) {
    sedsnet::test::ensure_common_test_schema();
    const std::array<DataEndpoint, 2> endpoints{DataEndpoint(100), DataEndpoint(101)};
    const std::array<float, 3> values{1.0f, 2.0f, 3.0f};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, endpoints, 7);
    ASSERT_TRUE(pkt.is_ok());
    const Packet stated = pkt.value().with_time_epoch(3);
    with_packet_view(stated, [&](const SedsPacketView& view) {
        auto back = view_to_packet(view);
        ASSERT_TRUE(back.has_value());
        EXPECT_EQ(back->data_type(), stated.data_type());
        EXPECT_EQ(back->timestamp(), 7u);
        EXPECT_EQ(back->time_epoch(), 3u);
        EXPECT_TRUE(back->time_epoch_stated());
        EXPECT_EQ(back->data_as_f32().value(), std::vector<float>(values.begin(), values.end()));

        SedsPacketView inconsistent = view;
        inconsistent.data_size = view.payload_len + 1;
        EXPECT_FALSE(view_to_packet(inconsistent).has_value());
        SedsPacketView bad_type = view;
        bad_type.ty = 0xFFFF'FFF0u;
        EXPECT_FALSE(view_to_packet(bad_type).has_value());
        const char invalid_utf8[] = {static_cast<char>(0xFF)};
        SedsPacketView bad_sender = view;
        bad_sender.sender = invalid_utf8;
        bad_sender.sender_len = 1;
        EXPECT_FALSE(view_to_packet(bad_sender).has_value());
    });
}

}  // namespace
