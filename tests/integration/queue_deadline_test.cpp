// Port of upstream tests/queue_deadline.rs.
#include <gtest/gtest.h>

#include <atomic>
#include <memory>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"

namespace queue_deadline {

using namespace sedsnet;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;

TEST(QueueDeadline, OneMillisecondBudgetServicesMultiplePacketsAndStopsAtDeadline) {
    auto ep = config::register_endpoint_with_description("BUDGET_TEST", "queue deadline test", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "BUDGET_TEST_DATA", "queue deadline test",
        MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None, 0);
    ASSERT_TRUE(ty.is_ok());
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto step = std::make_shared<std::atomic<uint64_t>>(0);
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto handler = EndpointHandler::new_packet_handler(ep.value(), [clock, step, hits](const Packet&) -> Result<void> {
        hits->fetch_add(1);
        clock->fetch_add(step->load());
        return Ok();
    });
    auto router = Router::new_with_clock(RouterConfig::make({handler}),
                                         router::make_fn_clock([clock] { return clock->load(); }));
    auto queue = [&](uint64_t base) {
        for (uint64_t i = 0; i < 12; ++i) {
            const float v[] = {static_cast<float>(i)};
            auto packet = Packet::from_f32_slice(ty.value(), v, eps, base + i);
            ASSERT_TRUE(packet.is_ok());
            ASSERT_TRUE(router->tx_queue(packet.value()).is_ok());
        }
    };
    queue(0);
    ASSERT_TRUE(router->process_all_queues_with_timeout(1).is_ok());
    EXPECT_EQ(hits->load(), 12u) << "1 ms must not round TX to one packet per pass";
    step->store(1);
    queue(20);
    ASSERT_TRUE(router->process_all_queues_with_timeout(1).is_ok());
    EXPECT_EQ(hits->load(), 13u) << "stop after the callback consumes the deadline";
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(hits->load(), 24u) << "zero budget still drains completely";
}

}  // namespace queue_deadline
