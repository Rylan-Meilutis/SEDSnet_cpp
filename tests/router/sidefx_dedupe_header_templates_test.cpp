// Port of upstream src/tests/dedupe_tests/header_templates.rs.
//
// Packed side header templates and timestamp omission.
#include <algorithm>
#include <cstring>
#include <utility>

#include "dedupe_support.hpp"
#include "side_transport_test_support.hpp"

namespace sedsnet::dedupe_test {
namespace {

using FrameList = std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>;

FrameList new_frame_list() { return std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>(); }

ArcFn<Result<void>(std::span<const uint8_t>)> capture_into(FrameList frames) {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([frames](std::span<const uint8_t> bytes) -> Result<void> {
        std::lock_guard<std::mutex> lock(frames->first);
        frames->second.emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });
}

std::vector<std::vector<uint8_t>> snapshot(const FrameList& frames) {
    std::lock_guard<std::mutex> lock(frames->first);
    return frames->second;
}

/// Packet handler recording each delivered packet's sender.
EndpointHandler sender_recorder(std::shared_ptr<std::pair<std::mutex, std::vector<std::string>>> out) {
    return EndpointHandler::new_packet_handler(sd_card(), [out](const Packet& packet) -> Result<void> {
        std::lock_guard<std::mutex> lock(out->first);
        out->second.emplace_back(packet.sender());
        return Ok();
    });
}

TEST(SidefxHeaderTemplates, PackedSideHeaderTemplatesReduceFollowupFrameSize) {
    ensure_common_test_schema();
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make({counting_handler(sd_card(), delivered)}), zero_clock());
    SideSlot receiver_side_id;
    auto frames = std::make_shared<std::pair<std::mutex, std::vector<size_t>>>();

    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId small_side = sender->add_side_packed_small_packets(
        "link",
        [frames, receiver, receiver_side_id](std::span<const uint8_t> bytes) -> Result<void> {
            {
                std::lock_guard<std::mutex> lock(frames->first);
                frames->second.push_back(bytes.size());
            }
            return receiver->rx_packed_from_side(bytes, receiver_side_id.get());
        },
        0);
    ASSERT_TRUE(sender->set_side_point_to_point(small_side, true).is_ok());
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, template_p2p_side());
    receiver_side_id.set(rx_side);

    Packet pkt_a = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 10'000).with_nonce(11);
    Packet pkt_b = f32_packet(best_effort_type(), {4.0f, 5.0f, 6.0f}, {sd_card()}, 10'001).with_nonce(12);

    ASSERT_TRUE(sender->tx(std::move(pkt_a)).is_ok());
    ASSERT_TRUE(sender->tx(std::move(pkt_b)).is_ok());

    std::vector<size_t> lens;
    {
        std::lock_guard<std::mutex> lock(frames->first);
        lens = frames->second;
    }
    EXPECT_EQ(delivered->load(), 2u);
    ASSERT_EQ(lens.size(), 2u);
    EXPECT_LT(lens[1], lens[0]) << "second frame should use compact header";

    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "link");
    EXPECT_TRUE(side.header_template_enabled);
    EXPECT_STREQ(side.side_transport_profile, "ipv6_like");
    EXPECT_EQ(side.side_transport_full_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_delta_frames, 0u);
    EXPECT_GT(side.side_transport_bytes_saved, 0u);
    EXPECT_EQ(side.compact_header_target_bytes, router::IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES);
    ASSERT_TRUE(side.side_transport_min_compact_overhead_bytes.has_value()) << "compact overhead";
    EXPECT_LE(*side.side_transport_min_compact_overhead_bytes, side.compact_header_target_bytes)
        << "simple compact follow-up frames should fit the configured overhead target";
    EXPECT_EQ(side.side_transport_compact_target_misses, 0u);
}

TEST(SidefxHeaderTemplates, CompactTemplatesFromMultipleBusProducersDoNotAlias) {
    ensure_common_test_schema();
    auto delivered = std::make_shared<std::pair<std::mutex, std::vector<std::string>>>();
    auto receiver = Router::new_with_clock(RouterConfig::make({sender_recorder(delivered)}), zero_clock());
    RouterSideOptions bus_opts;
    bus_opts.header_template_enabled = true;
    bus_opts.max_side_transport_templates = 8;
    const RouterSideId receiver_side = receiver->add_side_packed_with_options(
        "shared-can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, bus_opts);

    const FrameList frames_a = new_frame_list();
    const FrameList frames_b = new_frame_list();
    auto make_sender = [&](std::string_view name, FrameList frames) {
        auto router = Router::new_with_clock(RouterConfig{}.with_sender(name), zero_clock());
        router->add_side_packed_with_options("shared-can", capture_into(std::move(frames)), bus_opts);
        return router;
    };
    auto sender_a = make_sender("PRODUCER_A", frames_a);
    auto sender_b = make_sender("PRODUCER_B", frames_b);

    const std::tuple<Router*, const char*, uint16_t> producers[] = {
        {sender_a.get(), "PRODUCER_A", 10},
        {sender_b.get(), "PRODUCER_B", 20},
    };
    for (const auto& [router, sender, base] : producers) {
        for (uint16_t offset = 0; offset < 2; ++offset) {
            Packet pkt = new_packet(best_effort_type(), {sd_card()}, sender, uint64_t{base} + offset,
                                    f32_le_payload({static_cast<float>(offset), 0.0f, 0.0f}))
                             .with_nonce(static_cast<uint16_t>(base + offset));
            ASSERT_TRUE(router->tx(std::move(pkt)).is_ok());
        }
    }

    const auto a = snapshot(frames_a);
    const auto b = snapshot(frames_b);
    ASSERT_EQ(a.size(), 2u);
    ASSERT_EQ(b.size(), 2u);
    for (const auto* frame : {&a[0], &b[0], &a[1], &b[1]}) {
        ASSERT_TRUE(receiver->rx_packed_from_side(*frame, receiver_side).is_ok());
    }
    std::lock_guard<std::mutex> lock(delivered->first);
    EXPECT_EQ(delivered->second, (std::vector<std::string>{"PRODUCER_A", "PRODUCER_B", "PRODUCER_A", "PRODUCER_B"}));
}

TEST(SidefxHeaderTemplates, CompactTemplatesAreDisabledAfterSharedBusDiscovery) {
    ensure_common_test_schema();
    const FrameList frames = new_frame_list();
    auto sender = Router::new_with_clock(RouterConfig{}.with_sender("LOCAL"), zero_clock());
    RouterSideOptions opts = template_p2p_side();
    opts.max_side_transport_templates = 8;
    const RouterSideId side = sender->add_side_packed_with_options("shared-can", capture_into(frames), opts);
    const DataEndpoint sd = sd_card();
    for (const char* peer : {"PEER_A", "PEER_B"}) {
        auto announce = discovery::build_discovery_announce(peer, 0, std::span<const DataEndpoint>(&sd, 1));
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(sender->rx_from_side(announce.value(), side).is_ok());
    }
    {
        std::lock_guard<std::mutex> lock(frames->first);
        frames->second.clear();
    }

    for (uint16_t nonce = 1; nonce <= 2; ++nonce) {
        Packet pkt = f32_packet(best_effort_type(), {static_cast<float>(nonce), 0.0f, 0.0f}, {sd_card()}, nonce)
                         .with_nonce(nonce);
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }
    const auto stats = sender->export_runtime_stats();
    const auto& stats_side = side_named(stats, "shared-can");
    EXPECT_EQ(stats_side.side_transport_tx_template_count, 0u);
    EXPECT_EQ(stats_side.side_transport_compact_frames, 0u);
}

TEST(SidefxHeaderTemplates, ChunkTransferIdsDoNotCollideAcrossBusProducers) {
    ensure_common_test_schema();
    std::optional<DataType> found = DataType::try_named("SHARED_BUS_CHUNK_TEST");
    if (!found) {
        const DataEndpoint sd = sd_card();
        auto registered = config::register_data_type_with_description(
            "SHARED_BUS_CHUNK_TEST", "multi-producer chunk reassembly regression test",
            MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), std::span<const DataEndpoint>(&sd, 1),
            ReliableMode::None, 1);
        ASSERT_TRUE(registered.is_ok());
        found = registered.value();
    }
    const DataType ty = *found;
    using Delivery = std::pair<std::string, std::vector<uint8_t>>;
    auto delivered = std::make_shared<std::pair<std::mutex, std::vector<Delivery>>>();
    auto receiver = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(sd_card(),
                                                                [delivered](const Packet& packet) -> Result<void> {
                                                                    std::lock_guard<std::mutex> lock(delivered->first);
                                                                    delivered->second.emplace_back(
                                                                        std::string(packet.sender()),
                                                                        std::vector<uint8_t>(packet.payload().begin(),
                                                                                             packet.payload().end()));
                                                                    return Ok();
                                                                })}),
        zero_clock());
    RouterSideOptions chunk_opts;
    chunk_opts.max_frame_bytes = 64;
    const RouterSideId receiver_side = receiver->add_side_packed_with_options(
        "shared-can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, chunk_opts);

    auto payload_for = [](uint8_t salt) {
        std::vector<uint8_t> out;
        for (uint16_t value = 0; value < 180; ++value) out.push_back(static_cast<uint8_t>(static_cast<uint8_t>(value) + salt));
        return out;
    };
    auto chunk = [](std::span<const uint8_t> frame) -> std::optional<uint32_t> {
        auto parsed = test::test_parse_chunk_frame(frame);
        if (!parsed) return std::nullopt;
        return std::get<0>(*parsed);
    };
    auto capture = [&](std::string_view sender, uint8_t salt) {
        const FrameList frames = new_frame_list();
        auto router = Router::new_with_clock(RouterConfig{}.with_sender(sender), zero_clock());
        router->add_side_packed_with_options("shared-can", capture_into(frames), chunk_opts);
        const auto payload = payload_for(salt);
        Packet pkt = new_packet(ty, {sd_card()}, sender, salt, SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
                         .with_nonce(salt);
        EXPECT_TRUE(router->tx(std::move(pkt)).is_ok());
        auto captured = snapshot(frames);
        EXPECT_GT(captured.size(), 1u);
        const std::optional<uint32_t> application_transfer_id = chunk(captured.back());
        EXPECT_TRUE(application_transfer_id.has_value());
        std::vector<std::vector<uint8_t>> out;
        for (auto& frame : captured) {
            if (chunk(frame) == application_transfer_id) out.push_back(std::move(frame));
        }
        return out;
    };
    const auto a = capture("PRODUCER_A", 0x11);
    const auto b = capture("PRODUCER_B", 0x77);
    ASSERT_FALSE(a.empty());
    ASSERT_FALSE(b.empty());
    auto transfer_id = [](std::span<const uint8_t> frame) {
        auto parsed = test::test_parse_chunk_frame(frame);
        if (!parsed) std::abort();
        return std::get<0>(*parsed);
    };
    EXPECT_NE(transfer_id(a[0]), transfer_id(b[0]));
    for (size_t index = 0; index < std::max(a.size(), b.size()); ++index) {
        if (index < a.size()) ASSERT_TRUE(receiver->rx_packed_from_side(a[index], receiver_side).is_ok());
        if (index < b.size()) ASSERT_TRUE(receiver->rx_packed_from_side(b[index], receiver_side).is_ok());
    }
    std::lock_guard<std::mutex> lock(delivered->first);
    const auto& got = delivered->second;
    ASSERT_EQ(got.size(), 2u);
    const Delivery expected_a{"PRODUCER_A", payload_for(0x11)};
    const Delivery expected_b{"PRODUCER_B", payload_for(0x77)};
    EXPECT_NE(std::find(got.begin(), got.end(), expected_a), got.end());
    EXPECT_NE(std::find(got.begin(), got.end(), expected_b), got.end());
}

/// `RouterSideOptions { header_template_enabled: true, point_to_point: true,
/// compact_header_target_bytes: 20,
/// ..with_omitted_unchanged_compact_timestamps_for_type(best_effort_type()) }`.
RouterSideOptions omitting_side() {
    RouterSideOptions opts = RouterSideOptions{}.with_omitted_unchanged_compact_timestamps_for_type(best_effort_type());
    opts.header_template_enabled = true;
    opts.point_to_point = true;
    opts.compact_header_target_bytes = 20;
    return opts;
}

TEST(SidefxHeaderTemplates, PackedSideHeaderTemplatesPreserveAbsoluteUnchangedTimestamps) {
    ensure_common_test_schema();
    auto delivered_payloads = std::make_shared<std::pair<std::mutex, std::vector<std::vector<float>>>>();
    auto receiver = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(
            sd_card(),
            [delivered_payloads](const Packet& pkt) -> Result<void> {
                std::vector<float> payload;
                const auto bytes = pkt.payload();
                for (size_t i = 0; i + 4 <= bytes.size(); i += 4) payload.push_back(read_le<float>(bytes.data() + i));
                std::lock_guard<std::mutex> lock(delivered_payloads->first);
                delivered_payloads->second.push_back(std::move(payload));
                return Ok();
            })}),
        zero_clock());
    SideSlot receiver_side_id;
    auto frames = std::make_shared<std::pair<std::mutex, std::vector<size_t>>>();

    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options(
        "link",
        [frames, receiver, receiver_side_id](std::span<const uint8_t> bytes) -> Result<void> {
            {
                std::lock_guard<std::mutex> lock(frames->first);
                frames->second.push_back(bytes.size());
            }
            return receiver->rx_packed_from_side(bytes, receiver_side_id.get());
        },
        omitting_side());
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, omitting_side());
    receiver_side_id.set(rx_side);

    Packet pkt_a = f32_packet(best_effort_type(), {1.0f, 2.0f, 3.0f}, {sd_card()}, 10'000).with_nonce(21);
    Packet pkt_b = f32_packet(best_effort_type(), {4.0f, 5.0f, 6.0f}, {sd_card()}, 10'000).with_nonce(22);

    ASSERT_TRUE(sender->tx(std::move(pkt_a)).is_ok());
    ASSERT_TRUE(sender->tx(std::move(pkt_b)).is_ok());

    {
        std::lock_guard<std::mutex> lock(frames->first);
        const auto& lens = frames->second;
        ASSERT_EQ(lens.size(), 2u);
        EXPECT_LT(lens[1], lens[0]) << "second frame should use compact header";
    }

    {
        std::lock_guard<std::mutex> lock(delivered_payloads->first);
        const auto& delivered = delivered_payloads->second;
        ASSERT_EQ(delivered.size(), 2u);
        EXPECT_EQ(delivered[0], (std::vector<float>{1.0f, 2.0f, 3.0f}));
        EXPECT_EQ(delivered[1], (std::vector<float>{4.0f, 5.0f, 6.0f}));
    }

    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "link");
    EXPECT_EQ(side.side_transport_full_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_delta_frames, 0u);
    EXPECT_EQ(side.side_transport_compact_omitted_timestamp_frames, 0u);
    EXPECT_GT(side.side_transport_bytes_saved, 0u);
    EXPECT_EQ(side.side_transport_compact_target_misses, 0u);
}

TEST(SidefxHeaderTemplates, PackedSideTimestampOmissionPolicyDoesNotApplyToOtherTypes) {
    ensure_common_test_schema();
    std::optional<DataType> other = DataType::try_named("POLICY_OTHER_DATA");
    if (!other) {
        const DataEndpoint sd = sd_card();
        auto registered = config::register_data_type_with_description(
            "POLICY_OTHER_DATA", "test type that should not inherit GPS timestamp omission policy",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
            std::span<const DataEndpoint>(&sd, 1), ReliableMode::None, 1);
        ASSERT_TRUE(registered.is_ok()) << "register POLICY_OTHER_DATA";
        other = registered.value();
    }
    const DataType other_ty = *other;
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(RouterConfig::make({counting_handler(sd_card(), delivered)}), zero_clock());
    SideSlot receiver_side_id;

    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options("link", forward_to(receiver, receiver_side_id), omitting_side());
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, omitting_side());
    receiver_side_id.set(rx_side);

    Packet pkt_a = f32_packet(other_ty, {1.0f, 2.0f, 3.0f}, {sd_card()}, 10'000).with_nonce(31);
    Packet pkt_b = f32_packet(other_ty, {4.0f, 5.0f, 6.0f}, {sd_card()}, 10'000).with_nonce(32);

    ASSERT_TRUE(sender->tx(std::move(pkt_a)).is_ok());
    ASSERT_TRUE(sender->tx(std::move(pkt_b)).is_ok());

    EXPECT_EQ(delivered->load(), 2u);
    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "link");
    EXPECT_EQ(side.side_transport_full_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_frames, 1u);
    EXPECT_EQ(side.side_transport_compact_delta_frames, 0u);
    EXPECT_EQ(side.side_transport_compact_omitted_timestamp_frames, 0u);
}

TEST(SidefxHeaderTemplates, PackedSideTemplateDictionaryIsBounded) {
    ensure_common_test_schema();
    auto receiver = Router::new_with_clock(RouterConfig{}, zero_clock());
    SideSlot receiver_side_id;

    RouterSideOptions bounded = template_p2p_side();
    bounded.max_side_transport_templates = 1;
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options("bounded-link", forward_to(receiver, receiver_side_id), bounded);
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "bounded-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, bounded);
    receiver_side_id.set(rx_side);

    const std::tuple<const char*, uint64_t, uint16_t> sends[] = {{"SRC_A", 1, 1}, {"SRC_B", 2, 2}, {"SRC_A", 3, 3}};
    for (const auto& [sender_id, ts, nonce] : sends) {
        Packet pkt = new_packet(best_effort_type(), {sd_card()}, sender_id, ts,
                                f32_le_payload({static_cast<float>(ts), 0.0f, 0.0f}))
                         .with_nonce(nonce);
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }

    const auto stats = sender->export_runtime_stats();
    const auto& side = side_named(stats, "bounded-link");
    EXPECT_EQ(side.max_side_transport_templates, 1u);
    EXPECT_STREQ(side.side_transport_profile, "template");
    EXPECT_EQ(side.side_transport_tx_template_count, 1u);
    EXPECT_EQ(side.side_transport_full_frames, 3u);
    EXPECT_EQ(side.side_transport_compact_frames, 0u);
    EXPECT_GE(side.side_transport_template_evictions, 2u);
}

TEST(SidefxHeaderTemplates, BoundedSideTemplateDictionariesRemainSynchronized) {
    ensure_common_test_schema();
    // Compare one-way template evictions only; generated ACKs use their own
    // templates and legitimately add to the receiver side eviction counter.
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    auto receiver = Router::new_with_clock(
        RouterConfig::make({counting_handler(sd_card(), delivered)}).with_reliable_enabled(false), zero_clock());
    SideSlot receiver_side_id;

    RouterSideOptions bounded = template_p2p_side();
    bounded.max_side_transport_templates = 2;
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options("bounded-link", forward_to(receiver, receiver_side_id), bounded);
    const RouterSideId rx_side = receiver->add_side_packed_with_options(
        "bounded-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, bounded);
    receiver_side_id.set(rx_side);

    const char* sources[] = {"SRC_A", "SRC_B", "SRC_C", "SRC_A", "SRC_B", "SRC_C"};
    for (size_t index = 0; index < std::size(sources); ++index) {
        Packet pkt = new_packet(best_effort_type(), {sd_card()}, sources[index], index,
                                f32_le_payload({static_cast<float>(index), 0.0f, 0.0f}))
                         .with_nonce(static_cast<uint16_t>(index + 1));
        ASSERT_TRUE(sender->tx(std::move(pkt)).is_ok());
    }

    EXPECT_EQ(delivered->load(), std::size(sources));
    const auto tx_stats = sender->export_runtime_stats();
    const auto& tx_side = side_named(tx_stats, "bounded-link");
    const auto rx_stats = receiver->export_runtime_stats();
    const auto& rx_side_stats = side_named(rx_stats, "bounded-link");
    EXPECT_EQ(tx_side.side_transport_tx_template_count, 2u);
    EXPECT_EQ(rx_side_stats.side_transport_rx_template_count, 2u);
    EXPECT_GT(tx_side.side_transport_template_evictions, 0u);
    EXPECT_EQ(tx_side.side_transport_template_evictions, rx_side_stats.side_transport_template_evictions);
}

}  // namespace
}  // namespace sedsnet::dedupe_test
