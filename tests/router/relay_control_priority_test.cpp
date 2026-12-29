// Port of upstream src/tests/relay_control_priority.rs: control priority and
// return-path ownership through a relay (a relay_legacy_contracts.rs
// submodule, gated on `std`).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::Router;

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

/// `control_type`.
DataType control_type() {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_FROZEN_CONTROL_PRIORITY", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 16);
    if (reg.is_err()) std::abort();
    return reg.value();
}

bool same_bytes(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

}  // namespace

TEST(RelayControlPriority, FrozenOwnerControlsRemainCanonicalAcrossRelayTransport) {
    const DataType ty = control_type();
    Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto opts = RelaySideOptions{}.with_small_packet_transport(256);
    const auto side = relay.add_side_packed_with_options("radio", ok_tx(), opts);
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    const uint8_t one[] = {1};
    const uint64_t owner[] = {0x1234};
    auto packet = Packet::new_with_wire_contract(ty, eps, "GS", 1, 1, bytes_of(one), std::nullopt,
                                                 SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owner)));
    ASSERT_TRUE(packet.is_ok());
    const auto raw = wire_format::pack_packet(packet.value());
    for (int i = 0; i < 3; ++i) {
        auto frames = relay.core.encode_side_transport_frames(side, opts, shared_bytes::convert<router::SharedBytes>(raw));
        ASSERT_TRUE(frames.is_ok());
        size_t count = 0;
        ASSERT_TRUE(relay.core
                        .send_side_frames_resumable(side, std::move(frames).value(),
                                                    [&](std::span<const uint8_t> bytes) -> Result<void> {
                                                        EXPECT_TRUE(same_bytes(bytes, raw.span()));
                                                        count += 1;
                                                        return Ok();
                                                    })
                        .is_ok());
        EXPECT_EQ(count, 1u);
    }
}

TEST(RelayControlPriority, RelayBackpressureRetainsTheOriginalQueuePriority) {
    const DataType ty = control_type();
    for (bool combined : {false, true}) {
        Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
        const auto side = relay.add_side_packed(
            "radio", [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("side tx busy")); });
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
        const uint8_t one[] = {1};
        auto packet = Packet::make(ty, eps, "GS", 1, bytes_of(one));
        ASSERT_TRUE(packet.is_ok());
        {
            auto st = relay.core.state.lock();
            ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side, RouterItem::from_packet(packet.value()), 254, 0})
                            .is_ok());
        }
        if (combined) {
            ASSERT_TRUE(relay.drain_queues_with_timeout(1).is_ok());
        } else {
            ASSERT_TRUE(relay.process_tx_queue_with_timeout(1).is_ok());
        }
        std::optional<std::pair<uint8_t, uint64_t>> found;
        {
            auto st = relay.core.state.lock();
            for (const auto& queued : st->transmit_queue.iter()) {
                const Packet* p = queued_data(queued).as_packet();
                if (p && p->data_type() == ty) {
                    found = std::make_pair(queued.priority, queued.retry_after_ms);
                    break;
                }
            }
        }
        ASSERT_TRUE(found.has_value()) << "control is retained after backpressure";
        EXPECT_EQ(found->first, 254) << "backpressure must not demote a service-priority control";
        EXPECT_EQ(found->second, 1u);
    }
}

TEST(RelayControlPriority, RelayRetainsOriginalReturnSideForEchoesButAllowsDisabledSideFailover) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_ECHO_RETURN_PATH", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    ManualClock now;
    Relay relay(now.boxed());
    const auto radio = relay.add_side_packed("radio", ok_tx());
    const auto can = relay.add_side_packed("can", ok_tx());
    const uint8_t one[] = {1};
    auto made = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "GS", 123, bytes_of(one));
    ASSERT_TRUE(made.is_ok());
    const Packet packet = made.value();
    ASSERT_TRUE(relay.rx_from_side(radio, packet).is_ok());
    ASSERT_TRUE(relay.rx_from_side(can, packet).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    EXPECT_EQ(relay.core.state.lock()->reliable_return_routes.at(packet.packet_id()).side, radio);
    now.set(config::runtime_reliable_retransmit_ms() + 1);
    ASSERT_TRUE(relay.rx_from_side(can, packet).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    EXPECT_EQ(relay.core.state.lock()->reliable_return_routes.at(packet.packet_id()).side, can);
    ASSERT_TRUE(relay.set_side_egress_enabled(can, false).is_ok());
    ASSERT_TRUE(relay.rx_from_side(radio, packet).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    EXPECT_EQ(relay.core.state.lock()->reliable_return_routes.at(packet.packet_id()).side, radio);
}

TEST(RelayControlPriority, RelayQueuedReceiptKeepsItsDestinationAfterReturnCacheChurn) {
    const DataType ty = control_type();
    FrameLog radio_frames;
    Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto radio = relay.add_side_packed("radio", radio_frames.handler());
    const auto can = relay.add_side_packed("can", ok_tx());
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    const uint8_t one[] = {1};
    const uint64_t vb[] = {Router::sender_hash("VB")};
    auto packet = Packet::new_with_wire_contract(ty, eps, "GS", 1, 1, bytes_of(one), std::nullopt,
                                                 SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(vb)));
    ASSERT_TRUE(packet.is_ok());
    const uint64_t id = packet.value().packet_id();
    ASSERT_TRUE(relay.rx_from_side(radio, std::move(packet).value()).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    const uint64_t owners[] = {Router::sender_hash("VB"), Router::sender_hash("GS")};
    auto ack = Packet::new_with_wire_contract(DataType::RELIABLE_ACK, eps, "E2EACK:VB", 2, 2, le_u64(id), std::nullopt,
                                              SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owners)));
    ASSERT_TRUE(ack.is_ok());
    ASSERT_TRUE(relay.rx_from_side(can, std::move(ack).value()).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    const size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
    for (size_t index = 0; index < cap; ++index) {
        (void)note_reliable_return_route(relay, can, 10000 + static_cast<uint64_t>(index));
    }
    (void)note_reliable_return_route(relay, can, id);
    ASSERT_TRUE(relay.process_tx_queue().is_ok());
    const auto expected = le_u64(id);
    bool any = false;
    for (const auto& wire : radio_frames.snapshot()) {
        auto p = wire_format::unpack_packet(wire);
        if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK &&
            same_bytes(p.value().payload(), expected.span())) {
            any = true;
        }
    }
    EXPECT_TRUE(any) << "queued receipt must retain the radio destination selected at admission";
}

#endif  // SEDSNET_FEATURE_STD
