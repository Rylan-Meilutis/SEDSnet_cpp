// Port of src/tests/try_tx_queue_role_tests.rs.
#include "tx_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;

TEST(TxTryTxQueueRole, RelayRoleRefusesApplicationOriginBeforeCoreAdmission) {
    auto endpoint = config::register_endpoint("TRY_TX_ROLE", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty = config::register_data_type("TRY_TX_ROLE",
                                         MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                                         ReliableMode::Unordered, 128);
    ASSERT_TRUE(ty.is_ok());
    auto packet = Packet::make(ty.value(), eps, "producer", 10, bytes_of({1}));
    ASSERT_TRUE(packet.is_ok());
    auto relay = Router::make(RouterConfig::relay());
    {
        auto held = relay->state.lock();
        auto tried = relay->try_tx_queue(packet.value());
        ASSERT_TRUE(tried.is_err());
        EXPECT_EQ(tried.error().kind(), TelemetryError::Kind::PermissionDenied);
        auto queued = relay->tx_queue(packet.value());
        ASSERT_TRUE(queued.is_err());
        EXPECT_EQ(queued.error().kind(), TelemetryError::Kind::PermissionDenied);
    }
    EXPECT_FALSE(relay->has_queued_work());
}

}  // namespace
