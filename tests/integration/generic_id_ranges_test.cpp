// Port of upstream tests/generic_id_ranges.rs.
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_STD

#include <cstdint>
#include <string_view>
#include <vector>

#include "message_meta.hpp"
#include "packet.hpp"
#include "wire_format.hpp"

namespace generic_id_ranges {

using namespace sedsnet;

TEST(GenericIdRanges, SmallApplicationIdsAndEndpointZeroKeepApplicationSemantics) {
    constexpr std::string_view schema =
        R"({"endpoints":[{"name":"ZERO_DESTINATION","id":0},{"name":"HUNDRED_DESTINATION","id":100},{"name":"OTHER_DESTINATION","id":101}],"types":[{"name":"OPAQUE_READING","id":50,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":["ZERO_DESTINATION","HUNDRED_DESTINATION","OTHER_DESTINATION"],"reliable":"Off","priority":7},{"name":"LOW_APPLICATION","id":19,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":[],"reliable":"Off","priority":255},{"name":"HIGH_APPLICATION","id":99,"class":"Data","element":{"kind":"Dynamic","data_type":"Binary"},"endpoints":[],"reliable":"Off","priority":2}]})";
    // This process owns a private application schema; no standard test schema
    // is preloaded by this integration test's call site.
    auto snapshot = config::schema_snapshot_from_json_bytes(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(schema.data()), schema.size()));
    ASSERT_TRUE(snapshot.is_ok());
    for (const auto& endpoint : snapshot.value().endpoints) {
        // build.py may preload its application test fixture in this private
        // process. Replace only these non-protocol test destinations.
        if (config::endpoint_exists(endpoint.id)) ASSERT_TRUE(config::remove_endpoint(endpoint.id).is_ok());
        ASSERT_TRUE(config::register_endpoint_id(endpoint.id, endpoint.name, false).is_ok());
    }
    for (const auto& ty : snapshot.value().types) {
        ASSERT_TRUE(
            config::register_data_type_id(ty.id, ty.name, ty.element, ty.endpoints, ty.reliable, ty.priority).is_ok());
    }
    const DataEndpoint eps[] = {DataEndpoint(0), DataEndpoint(100), DataEndpoint(101)};
    const uint8_t payload[] = {1, 2, 3, 4};
    auto packet = Packet::make(DataType(50), eps, "CUSTOM_SOURCE", 77, SharedSlice<uint8_t>::copy_from(payload));
    ASSERT_TRUE(packet.is_ok());
    auto decoded = wire_format::unpack_packet(wire_format::pack_packet(packet.value()).span());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value().data_type(), DataType(50));
    EXPECT_TRUE(std::equal(decoded.value().endpoints().begin(), decoded.value().endpoints().end(), std::begin(eps),
                           std::end(eps)));
    EXPECT_TRUE(std::equal(decoded.value().payload().begin(), decoded.value().payload().end(), std::begin(payload),
                           std::end(payload)));
    EXPECT_EQ(transport_priority(DataType(50)), 7);
    EXPECT_EQ(transport_priority(DataType(19)), 253) << "application priority remains capped below protocol control";
    EXPECT_EQ(transport_priority(DataType(99)), 2);
    EXPECT_FALSE(is_reliable_type(DataType(50)));
}

TEST(GenericIdRanges, LaterSchemaResolvesAnUnclaimedEndpointPlaceholder) {
    const DataEndpoint id(645'999);
    ASSERT_TRUE(config::ensure_endpoint_id(id, false).is_ok());
    config::OwnedRuntimeSchemaSnapshot snapshot;
    snapshot.endpoints.push_back(
        config::OwnedEndpointDefinition{id, "ACTUAL_GENERIC_DESTINATION", "learned after its numeric ID", false});
    ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(snapshot, SIZE_MAX).is_ok());
    EXPECT_EQ(DataEndpoint::named("ACTUAL_GENERIC_DESTINATION"), id);
    config::OwnedRuntimeSchemaSnapshot conflict;
    conflict.endpoints.push_back(config::OwnedEndpointDefinition{id, "ANOTHER_REAL_CLAIM", "", false});
    EXPECT_TRUE(config::merge_owned_schema_snapshot_with_budget(conflict, SIZE_MAX).is_err());
    EXPECT_EQ(DataEndpoint::named("ACTUAL_GENERIC_DESTINATION"), id);
}

}  // namespace generic_id_ranges

#endif  // SEDSNET_FEATURE_STD
