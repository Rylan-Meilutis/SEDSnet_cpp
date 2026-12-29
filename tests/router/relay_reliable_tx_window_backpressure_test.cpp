// Port of upstream src/tests/reliable_tx_window_backpressure_relay.rs: an
// accepted relay hop waits for ACK credit instead of dropping (a
// relay_legacy_contracts.rs submodule, gated on `std`).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

using namespace sedsnet;
using namespace sedsnet::relay_test;

TEST(RelayReliableTxWindowBackpressure, RelayAcceptedHopQueueWaitsForAckCredit) {
    for (bool ordered : {false, true}) {
        for (bool packed : {false, true}) {
            ensure_common_test_schema();
            const std::string suffix = std::string(ordered ? "true" : "false") + "_" + (packed ? "true" : "false");
            auto ep_reg = config::register_endpoint_with_description("RELAY_HOP_WINDOW_" + suffix, "", false);
            ASSERT_TRUE(ep_reg.is_ok());
            const DataEndpoint ep = ep_reg.value();
            auto ty_reg = config::register_data_type_with_description(
                "RELAY_HOP_BATCH_" + suffix, "", MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data),
                std::span<const DataEndpoint>(&ep, 1), ordered ? ReliableMode::Ordered : ReliableMode::Unordered, 0);
            ASSERT_TRUE(ty_reg.is_ok());
            const DataType ty = ty_reg.value();
            ManualClock time;
            time.set(1000);
            Relay relay(time.boxed());
            const auto src =
                relay.add_side_packed("source", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
            auto wanted = std::make_shared<std::atomic<uint64_t>>(0);
            FrameLog frames;
            RelaySideOptions opts{};
            opts.reliable_enabled = true;
            opts.header_template_enabled = false;
            const auto side = relay.add_side_packed_with_options(
                "CAN",
                [wanted, frames](std::span<const uint8_t> bytes) -> Result<void> {
                    auto id = wire_format::packet_id_from_wire(bytes);
                    if (id.is_ok() && id.value() == wanted->load(std::memory_order_relaxed)) {
                        std::lock_guard<std::mutex> g(*frames.mu);
                        frames.frames->emplace_back(bytes.begin(), bytes.end());
                    }
                    return Ok();
                },
                opts);
            relay.clear_tx_queue();
            const DataEndpoint eps[] = {ep};
            for (size_t n = 0; n < config::runtime_reliable_max_pending(); ++n) {
                auto packet = Packet::make(ty, eps, "source", n + 1, filled(44, 1));
                ASSERT_TRUE(packet.is_ok());
                ASSERT_TRUE(send_reliable_to_side(relay, side, RouterItem::from_packet(std::move(packet).value()), true)
                                .is_ok());
            }
            auto packet = Packet::make(ty, eps, "source", 10000, filled(44, 42));
            ASSERT_TRUE(packet.is_ok());
            const uint64_t id = packet.value().packet_id();
            wanted->store(id, std::memory_order_relaxed);
            RouterItem data =
                packed ? RouterItem::from_packed(
                             shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet.value())))
                       : RouterItem::from_packet(std::move(packet).value());
            {
                auto st = relay.core.state.lock();
                ASSERT_TRUE(push_tx(*st, RelayTxItem{src, side, std::move(data), 0, 0}).is_ok());
            }
            ASSERT_TRUE(relay.process_tx_queue().is_ok()) << "relay hop pressure must preserve accepted data";
            EXPECT_EQ(frames.len(), 0u);
            EXPECT_EQ(relay.core.state.lock()->transmit_queue.len(), 1u);
            ASSERT_TRUE(relay.rx_packed_from_side(side, wire_format::pack_reliable_ack("sink", ty, 1000, 1).span())
                            .is_ok());
            time.set(1002);
            ASSERT_TRUE(relay.process_tx_queue().is_ok());
            EXPECT_EQ(frames.len(), 1u);
            EXPECT_EQ(relay.core.state.lock()->reliable_tx.at(std::make_pair(side, ty.as_u32())).sent.size(),
                      config::runtime_reliable_max_pending());
        }
    }
}

#endif  // SEDSNET_FEATURE_STD
