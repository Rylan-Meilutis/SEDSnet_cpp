// Port of upstream src/tests/payload_codec_relay.rs: payload-codec
// negotiation through the Relay facade (a relay_legacy_contracts.rs
// submodule, gated on `std`).
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;

discovery::AddressAdvertisement advertisement(const std::string& name, uint64_t owner_hash, DataEndpoint endpoint,
                                              discovery::LinkCapabilities caps) {
    discovery::AddressAdvertisement ad;
    ad.hostname = name;
    ad.address = sender_address_u32(name);
    ad.requested_address = 0;
    ad.mode = discovery::ADDRESS_MODE_STATIC;
    ad.state = discovery::ADDRESS_STATE_APPROVED;
    ad.birth_ms = 1;
    ad.owner_hash = owner_hash;
    ad.reachable_endpoints = {endpoint};
    ad.link_capabilities = caps;
    return ad;
}

}  // namespace

TEST(RelayPayloadCodec, PackedForwardingAndReliableReplayFollowSideCapabilities) {
    ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type("RELAY_CODEC_REPLAY",
                                          MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data),
                                          std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::Unordered, 10);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), "SOURCE", 123,
                               sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(4096, 'A')));
    ASSERT_TRUE(packet.is_ok());
    const auto packed = wire_format::pack_packet(packet.value());
    ASSERT_NE(packed.span()[0] & 1, 0);
    FrameLog output;
    Relay relay(router::make_fn_clock([] { return uint64_t{100}; }));
    RelaySideOptions options{};
    options.reliable_enabled = true;
    const auto side = relay.add_side_packed_with_options("wire", output.handler(), options);
    // Unknown peer: forwarding must transcode without knowing the dynamic schema.
    ASSERT_TRUE(send_reliable_to_side(relay, side,
                                      RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(packed)), true)
                    .is_ok());
    ASSERT_FALSE(output.snapshot().empty());
    EXPECT_EQ(output.snapshot().back()[0] & 1, 0);
    router::SharedBytes retained;
    {
        auto state = relay.core.state.lock();
        retained = state->reliable_tx.at(std::make_pair(side, ty.as_u32())).sent.begin()->second.bytes;
    }
    EXPECT_EQ(retained.span()[0] & 1, 0);
    auto caps = RelaySideOptions{}.link_capabilities();
    caps.flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
    auto ad = discovery::build_discovery_address(
        "PEER", 100, advertisement("PEER", 3, endpoint, caps));
    ASSERT_TRUE(ad.is_ok());
    ASSERT_TRUE(relay.rx_from_side(side, std::move(ad).value()).is_ok());
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    EXPECT_TRUE(relay.core.state.lock()->side_transport.at(side)->payload_codec.allowed(100));
    const router::RouterTxHandlerFn handler = relay.core.state.lock()->sides.get()[side]->tx_handler;
    ASSERT_TRUE(relay.core.call_side_tx_handler(side, handler, RouterItem::from_packed(retained), true).is_ok());
    EXPECT_NE(output.snapshot().back()[0] & 1, 0);
    caps.flags &= ~discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
    {
        auto lc = discovery::build_discovery_link_capabilities("PEER", 100, caps);
        ASSERT_TRUE(lc.is_ok());
        ASSERT_TRUE(relay.rx_from_side(side, std::move(lc).value()).is_ok());
    }
    ASSERT_TRUE(relay.process_rx_queue().is_ok());
    ASSERT_TRUE(relay.core.call_side_tx_handler(side, handler, RouterItem::from_packed(retained), true).is_ok());
    EXPECT_EQ(output.snapshot().back()[0] & 1, 0);
    const auto frames = output.snapshot();
    const auto& last = frames.back();
    auto last_info = wire_format::peek_routing_frame_info(last);
    auto retained_info = wire_format::peek_routing_frame_info(retained.span());
    ASSERT_TRUE(last_info.is_ok());
    ASSERT_TRUE(retained_info.is_ok());
    EXPECT_EQ(last_info.value().reliable, retained_info.value().reliable);
}

TEST(RelayPayloadCodec, OptionalCodecLedgerIsReclaimedBeforeRelayRouteAdmission) {
    ensure_common_test_schema();
    Relay relay(router::make_fn_clock([] { return uint64_t{100}; }));
    const auto side = relay.add_side_packed("wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto caps = RelaySideOptions{}.link_capabilities();
    caps.flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
    for (uint64_t index = 0; index < 32; ++index) {
        char name[32];
        std::snprintf(name, sizeof(name), "RELAY_CODEC_PEER_%03llu", static_cast<unsigned long long>(index));
        auto packet = discovery::build_discovery_address(
            name, 100, advertisement(name, index + 1, DataEndpoint::named("RADIO"), caps));
        ASSERT_TRUE(packet.is_ok());
        ASSERT_TRUE(learn_discovery_item(relay, side, RouterItem::from_packet(std::move(packet).value())).is_ok());
    }
    auto state = relay.core.state.lock();
    const router::DiscoverySideState before = state->discovery_routes.get().at(side);
    router::DiscoverySideState updated = before;
    auto tmpl = std::make_unique<router::DiscoverySenderState>(*updated.announcers.begin()->second);
    updated.announcers.insert_or_assign("NEW_RELAY_REQUIRED_PEER", std::move(tmpl));
    const size_t growth = RouterInner::discovery_route_byte_cost(side, updated) -
                          RouterInner::discovery_route_byte_cost(side, before);
    const size_t cached = state->side_transport.at(side)->payload_codec.heap_bytes();
    EXPECT_GT(cached, growth);
    const size_t used = state->shared_queue_bytes_used();
    state->memory.max_queue_budget = used - cached + growth + 1;
    EXPECT_GT(used + growth, state->memory.max_queue_budget);
    ASSERT_TRUE(state->commit_discovery_route(side, updated).is_ok());
    EXPECT_TRUE(state->discovery_routes.get().at(side) == updated);
    EXPECT_EQ(state->side_transport.at(side)->payload_codec.heap_bytes(), 0u);
    EXPECT_FALSE(state->side_transport.at(side)->payload_codec.allowed(100));
    EXPECT_FALSE(state->reclaim_codec_metadata());
    EXPECT_LE(state->shared_queue_bytes_used(), state->memory.max_queue_budget);
}

#endif  // SEDSNET_FEATURE_STD
