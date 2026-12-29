// Tests for src/side_peek.rs. Upstream's only test
// (src/tests/side_peek.rs) drives a Router's small-packet side and is ported
// in tests/router/sidefx_side_peek_test.cpp; this file additionally builds
// the same frame shapes (canonical, FULL, COMPACT and chunked) with the
// side-transport codec directly. The
// golden comparison with upstream is SideBundleGolden.PeekerClassifiesLikeUpstream.
#include <gtest/gtest.h>

#include "side_peek.hpp"
#include "side_transport.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "side_transport_test_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::side_peek;
using sedsnet::test::Bytes;

DataType small_type() {
    return test::radio_type("SIDE_PEEK_SMALL", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                            ReliableMode::None);
}
DataType large_type() {
    return test::radio_type("SIDE_PEEK_LARGE", MessageElement::Dynamic(MessageDataType::String, MessageClass::Data),
                            ReliableMode::None);
}

TEST(SidePeek, APeekerClassifiesEveryFrameShapeASmallPacketSideEmits) {
    const uint8_t sender[] = {'R', 'R', 'L', 'S'};
    std::vector<Bytes> frames;
    std::vector<DataType> types;
    // Template 1: FULL once, then COMPACT.
    for (uint8_t i = 0; i < 4; ++i) {
        Bytes raw = wire_format::pack_packet(test::radio_packet(small_type(), "RRLS", 2000 + i, {i}, 0)).to_vec();
        if (i == 0) {
            frames.push_back(side_transport::encode_full_frame(raw, 1, 0, 0).to_vec());
        } else {
            frames.push_back(test::test_compact_frame(raw, 1, 2000).to_vec());
        }
        types.push_back(small_type());
    }
    // A canonical frame and a chunked large frame.
    frames.push_back(wire_format::pack_reliable_ack("RRLS", small_type(), 5, 1).to_vec());
    types.push_back(small_type());
    auto large = wire_format::pack_packet(test::radio_packet(large_type(), "RRLS", 3000, Bytes(600, 'x'), 0));
    auto chunks = side_transport::SideTransportFrames::split(shared_bytes::convert<SharedBytes>(large), 192, sender).value();
    while (auto c = chunks.next()) {
        frames.push_back(c->to_vec());
        types.push_back(large_type());
    }
    auto peeker = SideFramePeeker::make(true);
    bool saw_chunk = false, saw_compact = false;
    for (size_t i = 0; i < frames.size(); ++i) {
        auto info = peeker.peek(frames[i]);
        ASSERT_TRUE(info) << "frame " << i << " classified";
        EXPECT_EQ(info->ty, types[i]) << i;
        saw_chunk |= info->kind == SideFrameKind::Chunk;
        saw_compact |= info->kind == SideFrameKind::Compact;
        // Without side state, a FULL or canonical frame still reads its type.
        if (info->kind == SideFrameKind::Full || info->kind == SideFrameKind::Canonical)
            EXPECT_EQ(peek_side_frame_type(frames[i]), std::optional<DataType>(info->ty));
    }
    EXPECT_TRUE(saw_chunk);
    EXPECT_TRUE(saw_compact);
    // A peeker for a side without templates does not learn them.
    auto no_templates = SideFramePeeker::make(false);
    EXPECT_TRUE(no_templates.peek(frames[0]));
    EXPECT_FALSE(no_templates.peek(frames[1]));
}

TEST(SidePeek, FrameHelpers) {
    Bytes raw = wire_format::pack_packet(test::radio_packet(small_type(), "RRLS", 7, {1}, 0)).to_vec();
    Bytes full = side_transport::encode_full_frame(raw, 300, 2, -5).to_vec();
    Bytes compact = test::test_compact_frame(raw, 9, 7).to_vec();
    const uint8_t payload[] = {5, 6, 7};
    Bytes chunk = test::test_chunk_frame(0x1234, 1, 3, payload);

    EXPECT_FALSE(is_side_transport_frame(raw));
    EXPECT_TRUE(is_side_transport_frame(full));
    EXPECT_TRUE(is_side_transport_frame(compact));
    EXPECT_TRUE(is_side_transport_frame(chunk));
    const uint8_t bundle[] = {0x62, 0, 0, 0, 0};
    EXPECT_FALSE(is_side_transport_frame(bundle));
    EXPECT_TRUE(is_side_transport_chunk(chunk));
    EXPECT_TRUE(is_side_full_frame(full));
    EXPECT_TRUE(is_side_compact_frame(compact));
    EXPECT_FALSE(is_side_compact_frame(full));

    auto c = side_chunk(chunk);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->transfer, 0x1234);
    EXPECT_EQ(c->index, 1);
    EXPECT_EQ(c->total, 3);
    EXPECT_EQ(Bytes(c->payload.begin(), c->payload.end()), Bytes({5, 6, 7}));
    Bytes bad = chunk;
    bad.back() ^= 1;
    EXPECT_FALSE(side_chunk(bad));
    EXPECT_TRUE(side_chunk_unchecked(bad));

    auto f = side_full_frame(full);
    ASSERT_TRUE(f);
    EXPECT_EQ(f->first, 300u);
    EXPECT_EQ(f->second, raw);
    EXPECT_EQ(side_template_id(full), std::optional<uint32_t>(300));
    EXPECT_EQ(side_template_id(compact), std::optional<uint32_t>(9));
    EXPECT_FALSE(side_template_id(chunk));
    auto prefix = side_full_frame_prefix(full);
    ASSERT_TRUE(prefix);
    EXPECT_EQ(Bytes(prefix->begin(), prefix->begin() + 4), Bytes(raw.begin(), raw.begin() + 4));
    EXPECT_EQ(peek_side_frame_type(raw), std::optional<DataType>(small_type()));
    EXPECT_FALSE(peek_side_frame_type(compact));
}

}  // namespace
