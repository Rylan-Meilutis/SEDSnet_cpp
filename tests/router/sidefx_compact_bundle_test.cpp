// Port of the router tests of upstream src/tests/compact_bundle.rs
// (`#[cfg(all(test, feature = "std", feature = "compact-bundle"))]`). The
// router-free tests of that file are in tests/unit/wire_bundle_test.cpp.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE

#include <algorithm>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "router.hpp"
#include "side_transport.hpp"
#include "side_transport_test_support.hpp"
#include "wire_bundle.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using router::EndpointHandler;
using router::make_fn_clock;
using router::Router;
using router::RouterConfig;
using router::RouterItem;
using router::RouterSideId;
using router::RouterSideOptions;
using sedsnet::test::Bytes;
using sedsnet::test::radio_packet;
using sedsnet::test::radio_type;
using wire_bundle::frame_bundleable;
using wire_bundle::pack_bundle;

DataType imu() { return radio_type("CB_TEST_IMU", test::f32s(6), ReliableMode::None); }
DataType blob() { return radio_type("CB_TEST_BLOB", test::binary_element(), ReliableMode::None); }

const std::string_view NODES[] = {"GS", "RRLS", "RF", "FC", "PB", "AB", "VB", "GB", "DAQ"};

void with_table() { wire_bundle::set_node_table(NODES); }

struct NodeTableReset {
    ~NodeTableReset() { wire_bundle::set_node_table({}); }
};

struct Frames {
    std::mutex m;
    std::vector<Bytes> frames;
};

RouterSideOptions opts(bool bundle) {
    RouterSideOptions o = RouterSideOptions().with_small_packet_transport(1024).with_point_to_point();
    o.compact_bundle = bundle;
    return o;
}

struct SenderNode {
    std::shared_ptr<Router> node;
    RouterSideId side;
    std::shared_ptr<Frames> out;
};

SenderNode sender_node(bool side_bundle) {
    test::ensure_common_test_schema();
    auto out = std::make_shared<Frames>();
    auto cap = out;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"),
                                       make_fn_clock([]() -> uint64_t { return 100; }));
    RouterSideId side = node->add_side_packed_with_options(
        "radio",
        [cap](std::span<const uint8_t> f) -> Result<void> {
            std::lock_guard<std::mutex> lock(cap->m);
            cap->frames.emplace_back(f.begin(), f.end());
            return Ok();
        },
        opts(side_bundle));
    return {node, side, out};
}

struct Received {
    std::mutex m;
    std::vector<std::pair<uint32_t, Bytes>> seen;
};

struct ReceiverNode {
    std::shared_ptr<Router> node;
    RouterSideId side;
    std::shared_ptr<Received> seen;
};

ReceiverNode receiver_node() {
    test::ensure_common_test_schema();
    auto seen = std::make_shared<Received>();
    auto log = seen;
    std::vector<EndpointHandler> handlers;
    handlers.push_back(
        EndpointHandler::new_packet_handler(DataEndpoint::named("RADIO"), [log](const Packet& p) -> Result<void> {
            std::lock_guard<std::mutex> lock(log->m);
            log->seen.emplace_back(p.data_type().as_u32(), Bytes(p.payload().begin(), p.payload().end()));
            return Ok();
        }));
    auto node = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("GS"),
                                       make_fn_clock([]() -> uint64_t { return 100; }));
    RouterSideId side = node->add_side_packed_with_options(
        "radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts(true));
    return {node, side, seen};
}

void emit(const Router& node, RouterSideId side, const RouterItem& item) {
    router::RouterTxHandlerFn handler;
    {
        auto state = node.state.lock();
        handler = state->sides.get()[side]->tx_handler;
    }
    ASSERT_TRUE(node.call_side_tx_handler(side, handler, item, false).is_ok());
}

/// The writer the boards and GS run: bundle consecutive bundleable frames.
std::vector<Bytes> writer(const std::vector<Bytes>& frames) {
    std::vector<Bytes> out;
    std::vector<std::span<const uint8_t>> run;
    for (const auto& f : frames) {
        if (frame_bundleable(f)) {
            run.emplace_back(f);
        } else {
            if (!run.empty()) {
                out.push_back(pack_bundle(run).value());
                run.clear();
            }
            out.push_back(f);
        }
    }
    if (!run.empty()) out.push_back(pack_bundle(run).value());
    return out;
}

TEST(SidefxCompactBundle, ABundleSideHandsItsWriterCanonicalFrames) {
    for (bool bundle : {false, true}) {
        auto [tx, side, out] = sender_node(bundle);
        EXPECT_EQ(tx->side_compact_bundle_active(side), bundle);
        {
            std::lock_guard<std::mutex> lock(out->m);
            out->frames.clear();
        }
        for (uint64_t i = 0; i < 4; ++i) {
            emit(*tx, side, RouterItem::from_packet(radio_packet(imu(), "RF", 100 + i, Bytes(24, 1))));
        }
        std::vector<Bytes> frames;
        {
            std::lock_guard<std::mutex> lock(out->m);
            frames = out->frames;
        }
        EXPECT_EQ(frames.size(), 4u);
        EXPECT_EQ(std::all_of(frames.begin(), frames.end(), [](const Bytes& f) { return frame_bundleable(f); }),
                  bundle);
        EXPECT_EQ(std::any_of(frames.begin(), frames.end(),
                              [](const Bytes& f) { return side_transport::side_frame_kind(f).has_value(); }),
                  !bundle);
    }
    auto [tx, side, out] = sender_node(false);
    ASSERT_TRUE(tx->set_side_compact_bundle(side, true).is_ok());
    EXPECT_TRUE(tx->side_compact_bundle_active(side));
}

/// Whole new stack: a bundle-side RF router's stream reaches a bundle-side GS
/// router through bundles (direct and queued receive) with every packet.
TEST(SidefxCompactBundle, RoutersDeliverEveryPacketThroughBundles) {
    NodeTableReset reset;
    with_table();
    std::vector<Packet> stream;
    for (uint64_t i = 0; i < 12; ++i) {
        switch (i % 3) {
            case 0: stream.push_back(radio_packet(imu(), "RF", 1'000 + i * 20, Bytes(24, uint8_t(i)))); break;
            case 1: stream.push_back(radio_packet(blob(), "FC", 1'000 + i * 20, Bytes(7, uint8_t(i)))); break;
            default: stream.push_back(radio_packet(imu(), "PB", 1'000 + i * 20 - 50, Bytes(24, 0xEE))); break;
        }
    }
    std::vector<std::pair<uint32_t, Bytes>> want;
    for (const auto& p : stream) want.emplace_back(p.data_type().as_u32(), Bytes(p.payload().begin(), p.payload().end()));
    std::sort(want.begin(), want.end());
    for (bool queued : {false, true}) {
        auto [tx, tx_side, out] = sender_node(true);
        auto [rx, rx_side, seen] = receiver_node();
        std::vector<Bytes> wire_frames;
        for (size_t i = 0; i < stream.size(); ++i) {
            emit(*tx, tx_side, RouterItem::from_packet(stream[i]));
            if (i % 3 == 2) {
                std::vector<Bytes> frames;
                {
                    std::lock_guard<std::mutex> lock(out->m);
                    frames.swap(out->frames);
                }
                auto bundled = writer(frames);
                wire_frames.insert(wire_frames.end(), bundled.begin(), bundled.end());
            }
        }
        EXPECT_EQ(wire_frames.size(), 4u);
        EXPECT_TRUE(
            std::all_of(wire_frames.begin(), wire_frames.end(), [](const Bytes& w) { return wire_bundle::is_bundle(w); }));
        for (const auto& w : wire_frames) {
            if (queued) {
                ASSERT_TRUE(rx->rx_packed_queue_from_side(w, rx_side).is_ok());
            } else {
                ASSERT_TRUE(rx->rx_packed_from_side(w, rx_side).is_ok());
            }
        }
        ASSERT_TRUE(rx->process_all_queues().is_ok());
        std::vector<std::pair<uint32_t, Bytes>> got;
        {
            std::lock_guard<std::mutex> lock(seen->m);
            got = seen->seen;
        }
        std::sort(got.begin(), got.end());
        EXPECT_EQ(got, want) << "queued=" << queued;
        ASSERT_FALSE(wire_frames.empty());
        Bytes bad = wire_frames[0];
        size_t last = bad.size() - 6;
        bad[last] ^= 1;
        EXPECT_TRUE(rx->rx_packed_from_side(bad, rx_side).is_err());
    }
}

/// An ABORT is never bundled by the writers; as a canonical frame it decodes
/// on a node that has never seen any bundle or node table.
TEST(SidefxCompactBundle, ACanonicalAbortDecodesWithNoPriorState) {
    DataType abort = radio_type("CB_TEST_ABORT", MessageElement::Dynamic(MessageDataType::String, MessageClass::Error),
                                ReliableMode::None);
    Bytes frame = wire_format::pack_packet(radio_packet(abort, "GS", 5, Bytes{'A', 'B', 'O', 'R', 'T'})).to_vec();
    auto [rx, rx_side, seen] = receiver_node();
    ASSERT_TRUE(rx->rx_packed_from_side(frame, rx_side).is_ok());
    ASSERT_TRUE(rx->process_all_queues().is_ok());
    std::lock_guard<std::mutex> lock(seen->m);
    EXPECT_EQ(seen->seen.size(), 1u);
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_COMPACT_BUNDLE
