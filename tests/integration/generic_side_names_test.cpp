// Port of upstream tests/generic_side_names.rs.
#include <gtest/gtest.h>

#include "config.hpp"

#if SEDSNET_FEATURE_STD

#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "packet.hpp"
#include "router.hpp"

namespace generic_side_names {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

TEST(GenericSideNames, SideLabelsDoNotSelectCodecMtuPriorityOrRouting) {
    auto endpoint = config::register_endpoint("GENERIC_SIDE_DESTINATION", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty = config::register_data_type("GENERIC_SIDE_VALUE",
                                         MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
                                         ReliableMode::None, 37);
    ASSERT_TRUE(ty.is_ok());
    auto packet = Packet::make(ty.value(), eps, "FIXED_SOURCE", 100,
                               SharedSlice<uint8_t>::copy_from(std::vector<uint8_t>(160, 42)));
    ASSERT_TRUE(packet.is_ok());
    std::optional<std::vector<std::vector<uint8_t>>> expected;
    for (const char* label : {"RADIO", "SD_CARD", "SOFTWARE_BUS", "IMU", "GPS", "entirely arbitrary label"}) {
        auto seen = std::make_shared<std::mutex>();
        auto frames_seen = std::make_shared<std::vector<std::vector<uint8_t>>>();
        auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("GENERIC_LOCAL"),
                                           router::make_fn_clock([] { return uint64_t{100}; }));
        RouterSideOptions options = RouterSideOptions{}.with_ipv6_like_compact_header_target();
        options.max_frame_bytes = 80;
        auto side = node->add_side_packed_with_priority_and_options(
            label,
            [seen, frames_seen](std::span<const uint8_t> frame, uint8_t priority) -> Result<void> {
                // Compare the fixed application's exact wire frames. Separate
                // discovery owner nonces are intentionally not comparable.
                if (priority == 37) {
                    std::lock_guard<std::mutex> lock(*seen);
                    frames_seen->emplace_back(frame.begin(), frame.end());
                }
                return Ok();
            },
            options);
        node->clear_queues();
        {
            std::lock_guard<std::mutex> lock(*seen);
            frames_seen->clear();
        }
        ASSERT_TRUE(node->set_typed_route(std::nullopt, ty.value(), side, true).is_ok());
        ASSERT_TRUE(node->tx(packet.value()).is_ok());
        ASSERT_TRUE(node->process_all_queues().is_ok());
        std::vector<std::vector<uint8_t>> frames;
        {
            std::lock_guard<std::mutex> lock(*seen);
            frames = *frames_seen;
        }
        EXPECT_FALSE(frames.empty());
        for (const auto& frame : frames) EXPECT_LE(frame.size(), 80u);
        if (expected) {
            EXPECT_EQ(frames, *expected) << "label " << label << " changed wire behavior";
        } else {
            expected = frames;
        }
    }
}

}  // namespace generic_side_names

#endif  // SEDSNET_FEATURE_STD
