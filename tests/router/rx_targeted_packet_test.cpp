// Port of the inline `#[cfg(all(test, feature = "std"))] mod tests` of
// upstream src/router/targeted_packet.rs.
#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string_view>

#include "router.hpp"
#include "../unit/test_support.hpp"

namespace sedsnet::router {
namespace {

#if SEDSNET_FEATURE_STD
TEST(RxTargetedPacket, IdenticalExistingTargetsWithoutInlineShapeRemainUnchanged) {
    test::ensure_common_test_schema();
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("unshaped-origin"),
                                         make_fn_clock([]() -> uint64_t { return 1000; }));
    const RouterSideId side = router->add_side_packed("known-peer", [](std::span<const uint8_t>) { return Ok(); });
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    auto announce = discovery::build_discovery_announce("unshaped-target", 1000, std::span<const DataEndpoint>(&endpoint, 1));
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx_from_side(*announce, side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    const std::array<uint8_t, 12> payload{};
    const uint64_t target = Router::sender_hash("unshaped-target");
    auto original = Packet::new_with_wire_contract(
        DataType::named("GPS_DATA"), std::span<const DataEndpoint>(&endpoint, 1), "unshaped-origin", 1000, 9,
        sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)), std::nullopt,
        SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(&target, 1)));
    ASSERT_TRUE(original.is_ok());
    EXPECT_FALSE(original->wire_shape().has_value());
    const auto original_wire = wire_format::pack_packet(*original);
    const std::array<std::string_view, 1> names{"unshaped-target"};
    auto prepared = router->prepare_targeted_packet(*original, names);
    ASSERT_TRUE(prepared.is_ok());
    EXPECT_EQ(prepared.value().packet(), *original);
    EXPECT_EQ(wire_format::pack_packet(prepared.value().packet()), original_wire);
}
#endif

}  // namespace
}  // namespace sedsnet::router
