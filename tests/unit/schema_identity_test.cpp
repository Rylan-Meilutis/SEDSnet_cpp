// Port of the unit tests in src/schema_identity.rs.
#include <gtest/gtest.h>

#include <cstdint>
#include <string_view>
#include <utility>

#include "schema_identity.hpp"

namespace {

using namespace sedsnet::schema_identity;

TEST(SchemaIdentity, ApplicationNamesHaveNoReservedMeaning) {
    for (auto [name, old] : {std::pair<std::string_view, uint32_t>{"GPS_DATA", 100},
                             {"IMU_DATA", 101},
                             {"BATTERY_STATUS", 102},
                             {"SYSTEM_STATUS", 103},
                             {"BAROMETER_DATA", 104},
                             {"MESSAGE_DATA", 105},
                             {"HEARTBEAT", 106},
                             {"IPC_MESSAGE", 107}}) {
        SCOPED_TRACE(name);
        EXPECT_EQ(type_id(name), name_id(name, 0x5459));
        EXPECT_NE(type_id(name), old);
        EXPECT_EQ(resolve_type(name, old), resolve_ok(old));
    }
    for (auto [name, old] :
         {std::pair<std::string_view, uint32_t>{"SD_CARD", 100}, {"RADIO", 101}, {"SOFTWARE_BUS", 102}}) {
        SCOPED_TRACE(name);
        EXPECT_EQ(endpoint_id(name), name_id(name, 0x4550));
        EXPECT_NE(endpoint_id(name), old);
    }
    EXPECT_EQ(resolve_type("ANY_APPLICATION", 100u), resolve_ok(100));
    EXPECT_EQ(resolve_endpoint("ANY_DESTINATION", 100u), resolve_ok(100));
}

TEST(SchemaIdentity, OnlyExactProtocolIdentitiesAreReserved) {
    constexpr std::string_view names[] = {
        "SEDSNET_ERROR",
        "SEDSNET_RELIABLE_ACK",
        "SEDSNET_RELIABLE_PACKET_REQUEST",
        "SEDSNET_RELIABLE_PARTIAL_ACK",
        "SEDSNET_TIME_SYNC_ANNOUNCE",
        "SEDSNET_TIME_SYNC_REQUEST",
        "SEDSNET_TIME_SYNC_RESPONSE",
        "SEDSNET_DISCOVERY_ANNOUNCE",
        "SEDSNET_DISCOVERY_TIMESYNC_SOURCES",
        "SEDSNET_DISCOVERY_TOPOLOGY",
        "SEDSNET_DISCOVERY_SCHEMA",
        "SEDSNET_DISCOVERY_TOPOLOGY_REQUEST",
        "SEDSNET_DISCOVERY_SCHEMA_REQUEST",
        "SEDSNET_MANAGED_VARIABLE_REQUEST",
        "SEDSNET_MANAGED_VARIABLE_VALUE",
        "SEDSNET_DISCOVERY_LEAVE",
        "SEDSNET_DISCOVERY_LINK_CAPABILITIES",
        "SEDSNET_DISCOVERY_ADDRESS",
        "SEDSNET_P2P_MESSAGE",
    };
    for (uint32_t id = 0; id < std::size(names); ++id) {
        std::string_view name = names[id];
        SCOPED_TRACE(name);
        EXPECT_EQ(resolve_type(name, std::nullopt), resolve_ok(id));
        EXPECT_EQ(resolve_type(name, id), resolve_ok(id));
        EXPECT_TRUE(resolve_type(name, 100u).is_err());
        EXPECT_TRUE(resolve_type("ARBITRARY", id).is_err());
    }
    for (auto [id, name] : {std::pair<uint32_t, std::string_view>{200, "SEDSNET_TIME_SYNC"},
                            {201, "SEDSNET_DISCOVERY"},
                            {202, "SEDSNET_ERROR"}}) {
        SCOPED_TRACE(name);
        EXPECT_EQ(resolve_endpoint(name, std::nullopt), resolve_ok(id));
        EXPECT_TRUE(resolve_endpoint("ARBITRARY", id).is_err());
        EXPECT_TRUE(resolve_endpoint(name, 100u).is_err());
    }
}

// Not an upstream test: the resolver error texts and the empty-name rule of
// `resolve` (src/schema_identity.rs), which the JSON loaders map to BadArg.
TEST(SchemaIdentity, ResolverErrorsMatchUpstreamTexts) {
    auto empty = resolve_type("", std::nullopt);
    ASSERT_TRUE(empty.is_err());
    EXPECT_STREQ(empty.error, "schema name must not be empty");
    auto reserved = resolve_endpoint("ARBITRARY", 201u);
    ASSERT_TRUE(reserved.is_err());
    EXPECT_STREQ(reserved.error, "schema ID conflicts with a reserved SEDSNET protocol identity");
    // Endpoint IDs 200..=202 are protocol IDs; type IDs above 18 are not.
    EXPECT_EQ(resolve_endpoint("ARBITRARY", 199u), resolve_ok(199));
    EXPECT_EQ(resolve_endpoint("ARBITRARY", 203u), resolve_ok(203));
    EXPECT_EQ(resolve_type("ARBITRARY", 19u), resolve_ok(19));
    EXPECT_EQ(resolve_endpoint("ARBITRARY", 0u), resolve_ok(0));
}

// Hash values pinned from upstream (name_id over UTF-8 bytes; the JSON
// strictness test checks many more through schema snapshots).
static_assert(endpoint_id("SEDSNET_TIME_SYNC") == 200);
static_assert(type_id("SEDSNET_P2P_MESSAGE") == 18);
static_assert(type_id("SEDSNET_P2P_MESSAGEX") != 18);

}  // namespace
