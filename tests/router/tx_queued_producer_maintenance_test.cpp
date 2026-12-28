// Port of src/tests/queued_producer_maintenance_tests.rs.
#include "tx_support.hpp"

#include <algorithm>
#include <array>

#include "discovery.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;

TEST(TxQueuedProducerMaintenance, QueuedPublicationDefersDiscoveryToWorkerMaintenance) {
    sedsnet::test::ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const std::array<float, 3> values = {1.0f, 2.0f, 3.0f};
    for (int variant = 0; variant < 4; ++variant) {
        auto sent = std::make_shared<std::pair<std::mutex, std::vector<DataType>>>();
        auto router = Router::new_with_clock(RouterConfig(), fn_clock([] { return uint64_t{0}; }));
        router->add_side_packed("wire", [sent](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(Packet pkt, wire_format::unpack_packet(bytes));
            std::lock_guard<std::mutex> lk(sent->first);
            sent->second.push_back(pkt.data_type());
            return Ok();
        });
        router->clear_queues();
        auto packet = Packet::from_f32_slice(ty, std::span<const float>(values), message_meta(ty).endpoints_ref(), 42);
        ASSERT_TRUE(packet.is_ok());
        switch (variant) {
            case 0:
                ASSERT_TRUE(router->tx_queue(packet.value()).is_ok());
                break;
            case 1:
                ASSERT_TRUE(router->tx_packed_queue(wire_format::pack_packet(packet.value())).is_ok());
                break;
            case 2:
                ASSERT_TRUE(router->log_queue<float>(ty, std::span<const float>(values)).is_ok());
                break;
            default:
                ASSERT_TRUE(router->log_queue_ts<float>(ty, 42, std::span<const float>(values)).is_ok());
                break;
        }
        {
            std::lock_guard<std::mutex> lk(sent->first);
            EXPECT_TRUE(sent->second.empty()) << "producer invoked a transport";
        }
        EXPECT_EQ(router->state.lock()->transmit_queue.len(), 1u)
            << "queued API performed discovery on the producer stack (variant " << variant << ")";
        ASSERT_TRUE(router->periodic(0).is_ok());
        std::lock_guard<std::mutex> lk(sent->first);
        EXPECT_NE(std::find(sent->second.begin(), sent->second.end(), ty), sent->second.end());
        EXPECT_TRUE(std::any_of(sent->second.begin(), sent->second.end(),
                                [](DataType t) { return discovery::is_discovery_type(t); }))
            << "worker maintenance must still announce the board";
    }
}

}  // namespace
