// Port of upstream tests/lower_layer_packetization.rs.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"

// `#![cfg(feature = "std")]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::lower_layer_packetization_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

template <class T>
T must(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

void must_ok(Result<void> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
}

size_t div_ceil(size_t a, size_t b) { return (a + b - 1) / b; }

std::pair<size_t, size_t> transfer(size_t max_frame, const std::vector<uint8_t>& payload) {
    const DataEndpoint ep = must(
        config::register_endpoint_with_description("PACKING_DEST_" + std::to_string(max_frame), "", false));
    const DataEndpoint eps[] = {ep};
    const DataType ty = must(config::register_data_type_with_description(
        "PACKING_DATA_" + std::to_string(max_frame), "",
        MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps, ReliableMode::None, 0));
    struct Received {
        std::mutex mu;
        std::vector<std::vector<uint8_t>> items;
    };
    auto received = std::make_shared<Received>();
    auto output = received;
    std::shared_ptr<Router> receiver =
        Router::new_with_clock(RouterConfig::make({EndpointHandler::new_packet_handler(
                                   ep,
                                   [output](const Packet& packet) -> Result<void> {
                                       std::lock_guard<std::mutex> g(output->mu);
                                       output->items.emplace_back(packet.payload().begin(), packet.payload().end());
                                       return Ok();
                                   })}),
                               router::make_fn_clock([] { return uint64_t{0}; }));
    // Always use the smaller receiver, including the old128-byte sender case:
    // changing an outbound cap must not break mixed-firmware reception.
    RouterSideOptions receive_options = RouterSideOptions{}.with_small_packet_transport(110);
    receive_options.max_side_transport_templates = 0;
    const auto ingress = receiver->add_side_packed_with_options(
        "wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, receive_options);
    struct Frames {
        std::mutex mu;
        std::vector<size_t> lengths;
    };
    auto frames = std::make_shared<Frames>();
    auto captured = frames;
    auto sink = receiver;
    auto sender = Router::new_with_clock(RouterConfig{}, router::make_fn_clock([] { return uint64_t{0}; }));
    RouterSideOptions options = RouterSideOptions{}.with_small_packet_transport(max_frame);
    options.max_side_transport_templates = 0;
    const auto side = sender->add_side_packed_with_options(
        "wire",
        [captured, sink, ingress](std::span<const uint8_t> bytes) -> Result<void> {
            {
                std::lock_guard<std::mutex> g(captured->mu);
                captured->lengths.push_back(bytes.size());
            }
            return sink->rx_packed_from_side(bytes, ingress);
        },
        options);
    const discovery::TopologyBoardNode boards[] = {discovery::TopologyBoardNode{
        "PACKING_SINK",
        {ep},
        {},
        {},
    }};
    must_ok(sender->rx_from_side(must(discovery::build_discovery_topology("PACKING_SINK", 0, boards)), side));
    must_ok(sender->drain_queues_with_timeout(0));
    must_ok(receiver->drain_queues_with_timeout(0));
    {
        std::lock_guard<std::mutex> g(frames->mu);
        frames->lengths.clear();
    }
    {
        std::lock_guard<std::mutex> g(received->mu);
        received->items.clear();
    }
    must_ok(sender->tx(must(Packet::make(ty, eps, "PACKING_SOURCE", 1, SharedSlice<uint8_t>::copy_from(payload)))));
    must_ok(sender->drain_queues_with_timeout(0));
    must_ok(receiver->drain_queues_with_timeout(0));
    {
        std::lock_guard<std::mutex> g(received->mu);
        EXPECT_EQ(received->items, std::vector<std::vector<uint8_t>>{payload})
            << "full logical payload must arrive exactly once";
    }
    std::lock_guard<std::mutex> g(frames->mu);
    const auto& lengths = frames->lengths;
    for (size_t len : lengths) EXPECT_LE(len, max_frame);
    // Existing hardware framing:55 payload bytes per fragment. Multipart
    // frames retain64-byte DLC, preserving compatibility with current peers.
    size_t physical_frames = 0;
    for (size_t len : lengths) physical_frames += div_ceil(len, 55);
    size_t padded_bytes = 0;
    for (size_t len : lengths) {
        if (len > 55) {
            padded_bytes += div_ceil(len, 55) * 64;
        } else {
            const size_t used = len + 9;
            const std::array<size_t, 7> dlcs{12, 16, 20, 24, 32, 48, 64};
            size_t found = 0;
            for (size_t dlc : dlcs) {
                if (dlc >= used) {
                    found = dlc;
                    break;
                }
            }
            if (found == 0) {
                ADD_FAILURE() << "no DLC fits " << used << " bytes";
                std::abort();
            }
            padded_bytes += found;
        }
    }
    return {physical_frames, padded_bytes};
}

TEST(LowerLayerPacketization, AlignedChunksReducePhysicalFramesWithoutReducingLogicalMessages) {
    uint32_t state = 0x5EED1234u;
    std::vector<uint8_t> payload;
    payload.reserve(4096);
    for (size_t i = 0; i < 4096; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        payload.push_back(static_cast<uint8_t>(state));
    }
    const auto old = transfer(128, payload);
    const auto aligned = transfer(110, payload);
    std::printf("4KiB logical payload: old (%zu, %zu), aligned (%zu, %zu) (physical frames,padded bytes)\n",
                old.first, old.second, aligned.first, aligned.second);
    EXPECT_TRUE(aligned.first < old.first && aligned.second < old.second);
}

}  // namespace
}  // namespace sedsnet::lower_layer_packetization_test
#endif
