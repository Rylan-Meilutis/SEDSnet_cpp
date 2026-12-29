// Port of upstream src/tests/untemplated_transport.rs.
//
// Upstream includes this fixture twice: from src/router.rs against `Router`
// (`untemplated_test_node` = `Router::new_with_clock(default, || 0)`) and
// from src/tests/relay_legacy_contracts.rs against the legacy `Relay`
// facade (`Relay::new(|| 0)`, its own `add_side_packed_with_options` and
// its queued `rx_from_side`). Both instantiations are ported: each test
// body is a template run once per node type (suites
// SidefxUntemplatedTransport and SidefxUntemplatedTransportRelay).
#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "routing_support.hpp"
#include "shared_bytes.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"

namespace sedsnet::routing_test {
namespace {

Result<void> ignore_frames(std::span<const uint8_t>) { return Ok(); }

/// The `Router` instantiation (src/router.rs).
struct RouterNode {
    std::shared_ptr<Router> node = Router::new_with_clock(RouterConfig{}, router::make_fn_clock([] { return uint64_t{0}; }));

    const Router& core() const { return *node; }
    RouterSideId add_side(RouterSideOptions opts) const {
        return node->add_side_packed_with_options("wire", ignore_frames, std::move(opts));
    }
    /// `UntemplatedPhysicalReceive for Router`.
    Result<void> receive_physical_announcement(Packet announcement, RouterSideId side) const {
        return node->rx_from_side(announcement, side);
    }
    static RouterSideOptions options() {
        return RouterSideOptions{}.with_small_packet_transport(64).with_point_to_point();
    }
};

/// The legacy `Relay` instantiation (src/tests/relay_legacy_contracts.rs).
struct RelayNode {
    std::shared_ptr<relay::Relay> node =
        std::make_shared<relay::Relay>(router::make_fn_clock([] { return uint64_t{0}; }));

    /// The test's `Deref` to the shared routing engine.
    const Router& core() const { return node->core; }
    RouterSideId add_side(RouterSideOptions opts) const {
        return node->add_side_packed_with_options("wire", ignore_frames, std::move(opts));
    }
    /// `UntemplatedPhysicalReceive for Relay`.
    Result<void> receive_physical_announcement(Packet announcement, RouterSideId side) const {
        SEDS_TRY(node->rx_from_side(side, std::move(announcement)));
        return node->process_rx_queue();
    }
    static relay::RelaySideOptions options() {
        return relay::RelaySideOptions{}.with_small_packet_transport(64).with_point_to_point();
    }
};

SharedBytes canonical_frame() {
    // Use a dedicated best-effort type: the compiled qualification schema
    // configures GPS_DATA as reliable, unlike the fallback unit-test schema.
    auto ep = config::register_endpoint_with_description("UNTEMPLATED_TEST_DEST", "", false);
    if (ep.is_err()) std::abort();
    const DataEndpoint e = ep.value();
    auto ty = config::register_data_type_with_description(
        "UNTEMPLATED_TEST_DATA", "", MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
        std::span<const DataEndpoint>(&e, 1), ReliableMode::None, 0);
    if (ty.is_err()) std::abort();
    const uint8_t zeros[12] = {};
    auto packet = Packet::make(ty.value(), std::span<const DataEndpoint>(&e, 1), "FRAME_SOURCE", 100,
                               SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(zeros)));
    if (packet.is_err()) std::abort();
    return shared_bytes::convert<SharedBytes>(wire_format::pack_packet(packet.value()));
}

std::vector<uint8_t> bytes_of(std::span<const uint8_t> b) { return {b.begin(), b.end()}; }

template <class TypeParam>
void run_DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory() {
    const TypeParam sender;
    const auto opts = TypeParam::options();
    const RouterSideId side = sender.add_side(opts);
    for (uint64_t timestamp = 100; timestamp < 104; ++timestamp) {
        auto packet = discovery::build_discovery_announce("DISCOVERY_SOURCE", timestamp, {});
        ASSERT_TRUE(packet.is_ok());
        const SharedBytes raw = shared_bytes::convert<SharedBytes>(wire_format::pack_packet(packet.value()));
        auto encoded_frames = sender.core().encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(encoded_frames.is_ok());
        auto frames = std::move(encoded_frames).value();
        EXPECT_EQ(frames.len(), 1u);
        // A restarted peer has no dictionary, even though the sender's link
        // and discovery history survived. Its first announcement must work.
        const TypeParam receiver;
        const RouterSideId rx_side = receiver.add_side(opts);
        auto encoded = frames.next();
        ASSERT_TRUE(encoded.has_value());
        auto decoded = receiver.core().decode_side_transport_frame(rx_side, *encoded);
        ASSERT_TRUE(decoded.is_ok());
        ASSERT_TRUE(decoded.value().has_value()) << "a cold peer must receive discovery without a template refresh";
        EXPECT_EQ(bytes_of(*decoded.value()), bytes_of(raw));
    }
}

template <class TypeParam>
void run_ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc() {
    const TypeParam node;
    auto opts = TypeParam::options();
    opts.max_side_transport_templates = 0;
    const RouterSideId side = node.add_side(opts);
    const SharedBytes raw = canonical_frame();
    EXPECT_LE(raw.size(), opts.max_frame_bytes);
    for (int i = 0; i < 64; ++i) {
        auto encoded_frames = node.core().encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(encoded_frames.is_ok());
        auto frames = std::move(encoded_frames).value();
        EXPECT_EQ(frames.len(), 1u);
        auto next = frames.next();
        ASSERT_TRUE(next.has_value());
        EXPECT_EQ(bytes_of(*next), bytes_of(raw));
        EXPECT_EQ(node.core().state.lock()->side_transport.at(side)->tx_template_count(), 0u);
    }
    // Egress encodes only admitted frames; a bad CRC is refused where it
    // would enter the router.
    std::vector<uint8_t> bad = bytes_of(raw);
    bad[3] ^= 1;
    auto decoded = node.core().decode_side_transport_frame(side, bad);
    ASSERT_TRUE(decoded.is_err());
    EXPECT_TRUE(decoded.error().is(TelemetryError::Kind::Unpack, "crc32 mismatch"));
}

template <class TypeParam>
void run_SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary() {
    const TypeParam node;
    const auto opts = TypeParam::options();
    const RouterSideId side = node.add_side(opts);
    const SharedBytes raw = canonical_frame();
    // Establish the point-to-point dictionary before a second producer joins.
    ASSERT_TRUE(node.core().encode_side_transport_frames(side, opts, raw).is_ok());
    {
        auto st = node.core().state.lock();
        EXPECT_EQ(st->side_transport.at(side)->tx_template_count(), 1u);
        auto extracted = side_transport::extract_side_header_template(raw);
        ASSERT_TRUE(extracted.is_ok());
        st->side_transport.at(side)->insert_rx_template(123, extracted.value().template_, 8);
    }
    // A shared physical bus requires actual hop-local advertisements. Logical
    // Address17 publishers alone must not change point-to-point framing.
    for (const char* peer : {"PEER_A", "PEER_B"}) {
        auto announcement = discovery::build_discovery_announce(peer, 0, {});
        ASSERT_TRUE(announcement.is_ok());
        ASSERT_TRUE(node.receive_physical_announcement(std::move(announcement).value(), side).is_ok());
    }
    for (int i = 0; i < 64; ++i) {
        auto encoded_frames = node.core().encode_side_transport_frames(side, opts, raw);
        ASSERT_TRUE(encoded_frames.is_ok());
        auto frames = std::move(encoded_frames).value();
        EXPECT_EQ(frames.len(), 1u);
        auto next = frames.next();
        ASSERT_TRUE(next.has_value());
        EXPECT_EQ(bytes_of(*next), bytes_of(raw));
    }
    auto st = node.core().state.lock();
    EXPECT_EQ(st->side_transport.at(side)->tx_template_count(), 0u);
    EXPECT_EQ(st->side_transport.at(side)->rx_template_count(), 1u);
    EXPECT_TRUE(st->side_transport.at(side)->rx_templates_by_id.contains(123));
}

TEST(SidefxUntemplatedTransport, DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory) {
    run_DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory<RouterNode>();
}
TEST(SidefxUntemplatedTransportRelay, DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory) {
    run_DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory<RelayNode>();
}

TEST(SidefxUntemplatedTransport, ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc) {
    run_ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc<RouterNode>();
}
TEST(SidefxUntemplatedTransportRelay, ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc) {
    run_ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc<RelayNode>();
}

TEST(SidefxUntemplatedTransport, SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary) {
    run_SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary<RouterNode>();
}
TEST(SidefxUntemplatedTransportRelay, SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary) {
    run_SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary<RelayNode>();
}

}  // namespace
}  // namespace sedsnet::routing_test
