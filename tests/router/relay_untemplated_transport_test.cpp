// Port of upstream src/tests/untemplated_transport.rs as included by
// relay_legacy_contracts.rs (`mod untemplated_transport_tests`, std-gated):
// the relay instance, with `untemplated_test_node()` a Relay and physical
// announcements received through the relay facade.
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;

/// `untemplated_test_node` (relay_legacy_contracts.rs).
std::unique_ptr<Relay> untemplated_test_node() {
    return std::make_unique<Relay>(router::make_fn_clock([] { return uint64_t{0}; }));
}

/// `untemplated_test_options` (relay_legacy_contracts.rs).
RelaySideOptions untemplated_test_options() {
    return RelaySideOptions{}.with_small_packet_transport(64).with_point_to_point();
}

/// `UntemplatedPhysicalReceive for Relay`.
Result<void> receive_physical_announcement(const Relay& relay, Packet announcement, size_t side) {
    SEDS_TRY(relay.rx_from_side(side, std::move(announcement)));
    return relay.process_rx_queue();
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

/// `canonical_frame`: a dedicated best-effort type (the compiled
/// qualification schema configures GPS_DATA as reliable).
router::SharedBytes canonical_frame() {
    auto ep = config::register_endpoint_with_description("UNTEMPLATED_TEST_DEST", "", false);
    if (ep.is_err()) std::abort();
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type_with_description(
        "UNTEMPLATED_TEST_DATA", "", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps,
        ReliableMode::None, 0);
    if (ty.is_err()) std::abort();
    auto packet = Packet::make(ty.value(), eps, "FRAME_SOURCE", 100, filled(12, 0));
    if (packet.is_err()) std::abort();
    return shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet.value()));
}

}  // namespace

TEST(RelayUntemplatedTransport, DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory) {
    auto sender = untemplated_test_node();
    const auto opts = untemplated_test_options();
    const auto side = sender->add_side_packed_with_options("wire", ok_tx(), opts);
    for (uint64_t timestamp = 100; timestamp < 104; ++timestamp) {
        auto packet = discovery::build_discovery_announce("DISCOVERY_SOURCE", timestamp, std::span<const DataEndpoint>());
        ASSERT_TRUE(packet.is_ok());
        const auto raw = shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet.value()));
        auto frames = sender->core.encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(frames.is_ok());
        ASSERT_EQ(frames.value().len(), 1u);
        // A restarted peer has no dictionary, even though the sender's link
        // and discovery history survived. Its first announcement must work.
        auto receiver = untemplated_test_node();
        const auto rx_side = receiver->add_side_packed_with_options("wire", ok_tx(), opts);
        auto encoded = frames.value().next();
        ASSERT_TRUE(encoded.has_value());
        auto decoded = receiver->core.decode_side_transport_frame(rx_side, encoded->span());
        ASSERT_TRUE(decoded.is_ok());
        ASSERT_TRUE(decoded.value().has_value()) << "a cold peer must receive discovery without a template refresh";
        EXPECT_EQ(to_vec(decoded.value()->span()), to_vec(raw.span()));
    }
}

TEST(RelayUntemplatedTransport, ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc) {
    auto node = untemplated_test_node();
    auto opts = untemplated_test_options();
    opts.max_side_transport_templates = 0;
    const auto side = node->add_side_packed_with_options("wire", ok_tx(), opts);
    const auto raw = canonical_frame();
    EXPECT_LE(raw.span().size(), opts.max_frame_bytes);
    for (int i = 0; i < 64; ++i) {
        auto frames = node->core.encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(frames.is_ok());
        ASSERT_EQ(frames.value().len(), 1u);
        auto first = frames.value().next();
        ASSERT_TRUE(first.has_value());
        EXPECT_EQ(to_vec(first->span()), to_vec(raw.span()));
        EXPECT_EQ(node->core.state.lock()->side_transport.at(side)->tx_template_count(), 0u);
    }
    // Egress encodes only admitted frames; a bad CRC is refused where it
    // would enter the router.
    auto bad = to_vec(raw.span());
    bad[3] ^= 1;
    auto r = node->core.decode_side_transport_frame(side, bad);
    EXPECT_TRUE(r.is_err() && r.error() == TelemetryError::Unpack("crc32 mismatch"));
}

TEST(RelayUntemplatedTransport, SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary) {
    auto node = untemplated_test_node();
    const auto opts = untemplated_test_options();
    const auto side = node->add_side_packed_with_options("wire", ok_tx(), opts);
    const auto raw = canonical_frame();
    // Establish the point-to-point dictionary before a second producer joins.
    ASSERT_TRUE(node->core.encode_side_transport_frames(side, opts, raw).is_ok());
    {
        auto st = node->core.state.lock();
        EXPECT_EQ(st->side_transport.at(side)->tx_template_count(), 1u);
        auto tmpl = side_transport::extract_side_header_template(raw.span());
        ASSERT_TRUE(tmpl.is_ok());
        st->side_transport.at(side)->insert_rx_template(123, tmpl.value().template_, 8);
    }
    // A shared physical bus requires actual hop-local advertisements. Logical
    // Address17 publishers alone must not change point-to-point framing.
    for (const char* peer : {"PEER_A", "PEER_B"}) {
        auto announcement = discovery::build_discovery_announce(peer, 0, std::span<const DataEndpoint>());
        ASSERT_TRUE(announcement.is_ok());
        ASSERT_TRUE(receive_physical_announcement(*node, std::move(announcement).value(), side).is_ok());
    }
    for (int i = 0; i < 64; ++i) {
        auto frames = node->core.encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(frames.is_ok());
        ASSERT_EQ(frames.value().len(), 1u);
        auto first = frames.value().next();
        ASSERT_TRUE(first.has_value());
        EXPECT_EQ(to_vec(first->span()), to_vec(raw.span()));
    }
    auto st = node->core.state.lock();
    EXPECT_EQ(st->side_transport.at(side)->tx_template_count(), 0u);
    EXPECT_EQ(st->side_transport.at(side)->rx_template_count(), 1u);
    EXPECT_TRUE(st->side_transport.at(side)->rx_templates_by_id.contains(123));
}

#endif  // SEDSNET_FEATURE_STD
