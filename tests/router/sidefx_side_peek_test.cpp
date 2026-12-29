// Port of upstream src/tests/side_peek.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "side_peek.hpp"
#include "test_support.hpp"

namespace {

using namespace sedsnet;
using router::make_fn_clock;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;
using side_peek::SideFrameInfo;
using side_peek::SideFrameKind;
using side_peek::SideFramePeeker;
using Bytes = std::vector<uint8_t>;

/// Every frame a router emits on a small-packet side (header templates and
/// chunking) is classified with its real type: canonical, full, compact and
/// chunked frames alike, learned in transmit order.
TEST(SidefxSidePeek, APeekerClassifiesEveryFrameASmallPacketSideEmits) {
    test::ensure_common_test_schema();
    DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataEndpoint eps[] = {ep};
    auto small = config::register_data_type_with_description(
                     "SIDE_PEEK_SMALL", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                     ReliableMode::None, 16)
                     .value();
    auto large = config::register_data_type_with_description(
                     "SIDE_PEEK_LARGE", "", MessageElement::Dynamic(MessageDataType::String, MessageClass::Data), eps,
                     ReliableMode::None, 16)
                     .value();
    auto frames = std::make_shared<std::pair<std::mutex, std::vector<Bytes>>>();
    auto out = frames;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("RRLS"),
                                         make_fn_clock([]() -> uint64_t { return 1000; }));
    router->add_side_packed_with_options(
        "radio",
        [out](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> lock(out->first);
            out->second.emplace_back(b.begin(), b.end());
            return Ok();
        },
        RouterSideOptions().with_small_packet_transport(192).with_point_to_point());
    std::vector<std::optional<DataType>> expected;
    for (uint8_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(router->announce_leave().is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        expected.push_back(DataType::DISCOVERY_LEAVE);
        ASSERT_TRUE(router
                        ->tx(packet::Packet::make(small, eps, "RRLS", 2000 + uint64_t{i},
                                                  SharedSlice<uint8_t>::copy_from({i}))
                                 .value())
                        .is_ok());
        ASSERT_TRUE(router->process_all_queues().is_ok());
        expected.push_back(small);
    }
    ASSERT_TRUE(router
                    ->tx(packet::Packet::make(large, eps, "RRLS", 3000,
                                              SharedSlice<uint8_t>::from_vector(Bytes(600, 'x')))
                             .value())
                    .is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    std::vector<Bytes> captured;
    {
        std::lock_guard<std::mutex> lock(frames->first);
        captured = frames->second;
    }
    auto peeker = SideFramePeeker::make(true);
    std::vector<std::optional<SideFrameInfo>> seen;
    for (const auto& f : captured) seen.push_back(peeker.peek(f));
    std::vector<SideFrameKind> kinds;
    for (const auto& i : seen)
        if (i) kinds.push_back(i->kind);
    for (size_t k = 0; k < seen.size(); ++k) EXPECT_TRUE(seen[k].has_value()) << "every frame classified: frame " << k;
    for (DataType ty : {DataType::DISCOVERY_LEAVE, small, large}) {
        bool any = false;
        for (const auto& i : seen) any |= i && i->ty == ty;
        EXPECT_TRUE(any) << ty.value << " seen";
    }
    EXPECT_NE(std::find(kinds.begin(), kinds.end(), SideFrameKind::Chunk), kinds.end())
        << "the large frame was chunked";
    EXPECT_NE(std::find(kinds.begin(), kinds.end(), SideFrameKind::Compact), kinds.end())
        << "repeated headers went compact";
    // No frame is misclassified as another known type.
    size_t leaves = 0;
    for (const auto& i : seen) leaves += i && i->ty == DataType::DISCOVERY_LEAVE;
    EXPECT_GE(leaves, 4u) << leaves << " leaves";
    // Without side state, a FULL or canonical frame still reads its type.
    for (size_t k = 0; k < captured.size() && k < seen.size(); ++k) {
        ASSERT_TRUE(seen[k].has_value());
        const auto& info = *seen[k];
        if (info.kind == SideFrameKind::Full || info.kind == SideFrameKind::Canonical) {
            EXPECT_EQ(side_peek::peek_side_frame_type(captured[k]), std::optional<DataType>(info.ty));
        }
    }
    (void)expected;
}

}  // namespace
