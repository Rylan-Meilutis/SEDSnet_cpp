// Port of upstream src/tests/dedupe_tests/template_recovery.rs.
//
// Template capacity negotiation, loss recovery and chunking. The file's
// last test, `packed_side_chunking_reassembles_for_fixed_size_links`, is
// already ported as tests/router/p2p_relay_test.cpp:
// P2pRelay.PackedSideChunkingReassemblesForFixedSizeLinks.
#include "dedupe_support.hpp"

namespace sedsnet::dedupe_test {
namespace {

Result<void> ignore_frames(std::span<const uint8_t>) { return Ok(); }

/// A handler that drops the first frame (lost on the link) and forwards the
/// rest to `receiver`.
ArcFn<Result<void>(std::span<const uint8_t>)> lossy_forward(std::shared_ptr<Router> receiver, SideSlot slot,
                                                             std::shared_ptr<std::atomic<size_t>> transmitted) {
    return ArcFn<Result<void>(std::span<const uint8_t>)>(
        [receiver, slot, transmitted](std::span<const uint8_t> bytes) -> Result<void> {
            if (transmitted->fetch_add(1) == 0) return Ok();
            return receiver->rx_packed_from_side(bytes, slot.get());
        });
}

TEST(SidefxTemplateRecovery, PackedSenderHonorsSmallerDiscoveredPeerTemplateCapacity) {
    ensure_common_test_schema();
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make({counting_handler(sd_card(), delivered)}), zero_clock());
    SideSlot receiver_side_id;

    RouterSideOptions sender_opts = template_p2p_side();
    sender_opts.max_side_transport_templates = 8;
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId sender_side =
        sender->add_side_packed_with_options("mismatched-link", forward_to(receiver, receiver_side_id), sender_opts);
    RouterSideOptions receiver_opts = template_p2p_side();
    receiver_opts.max_side_transport_templates = 4;
    const RouterSideId rx_side = receiver->add_side_packed_with_options("mismatched-link", ignore_frames, receiver_opts);
    receiver_side_id.set(rx_side);

    /* Populate the larger sender dictionary before discovery so learning
     * the constrained peer must actively shrink existing state. */
    const char* first_sources[] = {"SRC_A", "SRC_B", "SRC_C", "SRC_D", "SRC_E", "SRC_F"};
    for (size_t index = 0; index < std::size(first_sources); ++index) {
        Packet pkt = new_packet(best_effort_type(), {sd_card()}, first_sources[index], index + 1,
                                f32_le_payload({static_cast<float>(index), 0.0f, 0.0f}))
                         .with_nonce(static_cast<uint16_t>(index + 100));
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }
    {
        const auto before_discovery = sender->export_runtime_stats();
        const auto& before_side = side_named(before_discovery, "mismatched-link");
        EXPECT_EQ(before_side.side_transport_tx_template_count, 6u);
    }

    discovery::AddressAdvertisement peer_advertisement;
    peer_advertisement.hostname = "RECEIVER";
    peer_advertisement.address = 42;
    peer_advertisement.requested_address = 0;
    peer_advertisement.mode = discovery::ADDRESS_MODE_DYNAMIC;
    peer_advertisement.state = discovery::ADDRESS_STATE_APPROVED;
    peer_advertisement.birth_ms = 0;
    peer_advertisement.owner_hash = 42;
    peer_advertisement.reachable_endpoints = {sd_card()};
    peer_advertisement.link_capabilities = discovery::LinkCapabilities{
        1, discovery::LINK_CAPABILITY_HEADER_TEMPLATES, discovery::LINK_PROFILE_TEMPLATE, 0, 0, 4};
    auto discovery_pkt = discovery::build_discovery_address("RECEIVER", 0, peer_advertisement);
    ASSERT_TRUE(discovery_pkt.is_ok());
    ASSERT_TRUE(sender->rx_from_side(discovery_pkt.value(), sender_side).is_ok());
    ASSERT_TRUE(sender->process_all_queues().is_ok());

    const char* sources[] = {"SRC_A", "SRC_B", "SRC_C", "SRC_D", "SRC_E", "SRC_F",
                             "SRC_A", "SRC_B", "SRC_C", "SRC_D", "SRC_E", "SRC_F"};
    for (size_t index = 0; index < std::size(sources); ++index) {
        Packet pkt = new_packet(best_effort_type(), {sd_card()}, sources[index], index + 1,
                                f32_le_payload({static_cast<float>(index), 0.0f, 0.0f}))
                         .with_nonce(static_cast<uint16_t>(index + 1));
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
        ASSERT_TRUE(sender->process_all_queues().is_ok());
        ASSERT_TRUE(receiver->process_all_queues().is_ok());
    }

    const auto receiver_stats = receiver->export_runtime_stats();
    const auto& receiver_side = side_named(receiver_stats, "mismatched-link");
    const auto& received_values = type_named(receiver_side, best_effort_type());
    EXPECT_EQ(received_values.rx_packets, std::size(sources) + 6);
    EXPECT_EQ(receiver_side.side_transport_rx_template_count, 4u);
    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "mismatched-link");
    EXPECT_EQ(side.side_transport_tx_template_count, 4u);
}

TEST(SidefxTemplateRecovery, CompactSideRecoversWhenInitialFullTemplateIsLost) {
    ensure_common_test_schema();
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make({counting_handler(sd_card(), delivered)}), zero_clock());
    SideSlot receiver_side_id;
    auto transmitted = std::make_shared<std::atomic<size_t>>(0);

    RouterSideOptions opts = template_p2p_side();
    opts.max_side_transport_templates = 2;
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options("lossy-link", lossy_forward(receiver, receiver_side_id, transmitted), opts);
    const RouterSideId rx_side = receiver->add_side_packed_with_options("lossy-link", ignore_frames, opts);
    receiver_side_id.set(rx_side);

    for (uint16_t index = 0; index < 11; ++index) {
        Packet pkt = f32_packet(best_effort_type(), {static_cast<float>(index), 0.0f, 0.0f}, {sd_card()}, index)
                         .with_nonce(static_cast<uint16_t>(index + 1));
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }

    EXPECT_EQ(transmitted->load(), 11u);
    EXPECT_EQ(delivered->load(), 2u);
    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "lossy-link");
    EXPECT_EQ(side.side_transport_full_frames, 2u);
    EXPECT_EQ(side.side_transport_compact_frames, 9u);
}

TEST(SidefxTemplateRecovery, TopologyChangeResynchronizesAMissingCompactTemplateImmediately) {
    ensure_common_test_schema();
    // This test drops best-effort data to exercise compact-template recovery.
    // Reliable frames are self-describing and tested separately.
    const DataEndpoint sd = sd_card();
    auto registered = config::register_data_type_with_description(
        "TEMPLATE_RESET_DATA", "best-effort template recovery fixture",
        MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), std::span<const DataEndpoint>(&sd, 1),
        ReliableMode::None, 1);
    ASSERT_TRUE(registered.is_ok());
    const DataType template_type = registered.value();
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(
        RouterConfig::make({counting_handler(sd_card(), delivered)}).with_sender("RECEIVER"), zero_clock());
    SideSlot receiver_side_id;
    auto transmitted = std::make_shared<std::atomic<size_t>>(0);

    auto sender = Router::new_with_clock(RouterConfig{}.with_sender("SENDER"), zero_clock());
    const RouterSideId lossy = sender->add_side_packed_with_options(
        "lossy-link", lossy_forward(receiver, receiver_side_id, transmitted), template_p2p_side());
    const RouterSideId ingress =
        sender->add_side_packet("new-peer", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterSideId rx_side = receiver->add_side_packed_with_options("lossy-link", ignore_frames, template_p2p_side());
    receiver_side_id.set(rx_side);

    {
        auto announce = discovery::build_discovery_announce("STORAGE_NODE", 0, std::span<const DataEndpoint>(&sd, 1));
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(sender->rx_from_side(announce.value(), lossy).is_ok());
    }

    auto packet = [&](uint16_t nonce) {
        return f32_packet(template_type, {static_cast<float>(nonce), 0.0f, 0.0f}, {sd_card()}, nonce).with_nonce(nonce);
    };
    ASSERT_TRUE(sender->tx(packet(1)).is_ok());  // Full template is lost.
    ASSERT_TRUE(sender->tx(packet(2)).is_ok());  // Compact frame cannot be decoded.
    EXPECT_EQ(delivered->load(), 0u);

    {
        const DataEndpoint radio = DataEndpoint::named("RADIO");
        auto announce = discovery::build_discovery_announce("NEW_PEER", 2, std::span<const DataEndpoint>(&radio, 1));
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(sender->rx_from_side(announce.value(), ingress).is_ok());
    }
    ASSERT_TRUE(sender->tx(packet(3)).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());

    EXPECT_EQ(transmitted->load(), 3u);
    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "lossy-link");
    EXPECT_EQ(side.side_transport_full_frames, 2u);
    EXPECT_EQ(side.side_transport_compact_frames, 1u);
    const auto received = receiver->export_runtime_stats();
    ASSERT_FALSE(received.sides.empty());
    const auto& received_gps = type_named(received.sides[0], template_type);
    EXPECT_EQ(received_gps.rx_packets, 1u) << "post-topology-change full frame must decode as GPS_DATA";
}

TEST(SidefxTemplateRecovery, CompactHeaderTargetMissesAreCounted) {
    ensure_common_test_schema();
    auto receiver = Router::new_with_clock(RouterConfig{}, zero_clock());
    SideSlot receiver_side_id;

    RouterSideOptions tight = template_p2p_side();
    tight.compact_header_target_bytes = 1;
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options("tight-target", forward_to(receiver, receiver_side_id), tight);
    const RouterSideId rx_side = receiver->add_side_packed_with_options("tight-target", ignore_frames, template_p2p_side());
    receiver_side_id.set(rx_side);

    const std::pair<float, uint16_t> sends[] = {{1.0f, 11}, {2.0f, 12}};
    for (const auto& [value, nonce] : sends) {
        Packet pkt = f32_packet(best_effort_type(), {value, 0.0f, 0.0f}, {sd_card()}, nonce).with_nonce(nonce);
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }

    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "tight-target");
    EXPECT_EQ(side.side_transport_compact_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_target_misses, 1u);
}

}  // namespace
}  // namespace sedsnet::dedupe_test
