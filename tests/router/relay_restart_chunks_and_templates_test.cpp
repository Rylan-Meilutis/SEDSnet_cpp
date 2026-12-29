// Port of upstream src/tests/relay_restart_transport/chunks_and_templates.rs:
// chunk identity, schema liveness, template capacity and restarting peers
// (relay_restart_transport.rs is a #[cfg(test)] relay_legacy_contracts.rs
// submodule).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using side_transport::SIDE_TRANSPORT_KIND_FULL;
using side_transport::SideChunkAssembly;

std::unique_ptr<router::Clock> fixed_clock(uint64_t t) {
    return router::make_fn_clock([t] { return t; });
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

std::vector<std::vector<uint8_t>> encode(const Relay& relay, size_t side, const RelaySideOptions& opts,
                                         const sedsnet::SharedSlice<uint8_t>& raw) {
    auto frames = relay.core.encode_side_transport_frames(side, opts, shared_bytes::convert<router::SharedBytes>(raw));
    if (frames.is_err()) {
        ADD_FAILURE() << "encode_side_transport_frames failed";
        return {};
    }
    return collect_frames(std::move(frames).value());
}

}  // namespace

TEST(RelayRestartChunksAndTemplates, RelayChunkIdentityAndLossAreBounded) {
    ensure_common_test_schema();
    Relay relay(fixed_clock(0));
    const auto side = relay.add_side_packed_with_options(
        "CAN", ok_tx(), RelaySideOptions{}.with_template_transport().with_point_to_point());
    // Relay full frames include a leading one-byte template ID, then a real
    // frame: a reassembled FULL body is CRC-checked as it enters.
    auto body = [](uint8_t fill) {
        std::vector<uint8_t> out{fill};
        const auto frame = canonical_frame_with_payload(160, fill);
        out.insert(out.end(), frame.span().begin(), frame.span().end());
        return out;
    };
    const auto a = test::wrap_side_transport_frame(SIDE_TRANSPORT_KIND_FULL, body(1));
    const auto b = test::wrap_side_transport_frame(SIDE_TRANSPORT_KIND_FULL, body(2));
    auto split = [&](const router::SharedBytes& frame) {
        auto frames = relay.core.split_side_transport_frame(side, frame, 128);
        if (frames.is_err()) std::abort();
        return collect_frames(std::move(frames).value());
    };
    const auto first = split(a);
    const auto repeat = split(a);
    const auto second = split(b);
    auto id_of = [](const std::vector<uint8_t>& f) { return std::vector<uint8_t>(f.begin() + 1, f.begin() + 3); };
    EXPECT_EQ(id_of(first[0]), id_of(repeat[0]));
    EXPECT_NE(id_of(first[0]), id_of(second[0]));
    {
        auto r = relay.core.decode_side_transport_frame(side, first[0]);
        ASSERT_TRUE(r.is_ok());
        EXPECT_FALSE(r.value().has_value());
    }
    std::optional<router::SharedBytes> decoded;
    for (const auto& frame : second) {
        auto r = relay.core.decode_side_transport_frame(side, frame);
        ASSERT_TRUE(r.is_ok());
        decoded = r.value();
    }
    const auto b_frame = body(2);
    auto packet = [](std::span<const uint8_t> bytes) {
        auto p = wire_format::unpack_packet(bytes);
        if (p.is_err()) std::abort();
        return std::make_pair(p.value().data_type(), to_vec(p.value().payload()));
    };
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(packet(decoded->span()), packet(std::span<const uint8_t>(b_frame).subspan(1)));
    for (uint32_t i = 0; i < 1000; ++i) {
        std::vector<uint8_t> data(180, 0);
        for (int k = 0; k < 4; ++k) data[k] = static_cast<uint8_t>(i >> (8 * k));
        const auto frame = test::wrap_side_transport_frame(SIDE_TRANSPORT_KIND_FULL, data);
        const auto chunks = split(frame);
        ASSERT_TRUE(relay.core.decode_side_transport_frame(side, chunks[0]).is_ok());
        EXPECT_LE(relay.core.state.lock()->side_transport.at(side)->rx_chunks.size(), 4u);
    }
}

TEST(RelayRestartChunksAndTemplates, UnacknowledgedSchemaDoesNotSilenceRelayLiveness) {
    ensure_common_test_schema();
    ManualClock now;
    FrameLog emitted;
    Relay relay(now.boxed());
    RelaySideOptions opts{};
    opts.reliable_enabled = true;
    const auto side = relay.add_side_packed_with_options("CAN", emitted.handler(), opts);
    ASSERT_TRUE(relay.announce_discovery().is_ok());
    ASSERT_TRUE(relay.process_tx_queue().is_ok());
    auto held = test_hold_schema_owner(relay.core, side, 0);
    ASSERT_TRUE(held.is_ok());
    const auto held_schema = held.value();
    auto schema_owner_retained = [&]() {
        auto st = relay.core.state.lock();
        auto stream = st->reliable_tx.find(std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32()));
        if (stream == st->reliable_tx.end()) return false;
        auto sent = stream->second.sent.find(held_schema.first);
        return sent != stream->second.sent.end() && to_vec(sent->second.bytes.span()) == to_vec(held_schema.second.span());
    };
    {
        auto st = relay.core.state.lock();
        bool pending = false;
        for (const auto& [key, tx] : st->reliable_tx) {
            pending = pending ||
                      (key.first == side && key.second == DataType::DISCOVERY_SCHEMA.as_u32() && !tx.sent.empty());
        }
        EXPECT_TRUE(pending);
    }
    EXPECT_TRUE(schema_owner_retained());
    emitted.clear();
    for (uint64_t ms = 1'000; ms <= 60'000; ms += 1'000) {
        now.set(ms);
        ASSERT_TRUE(relay.poll_discovery().is_ok());
        // Hold the schema ACK outstanding; drain only new advertisements.
        ASSERT_TRUE(drain_originals_without_reliable_timeouts(relay).is_ok());
    }
    EXPECT_TRUE(schema_owner_retained());
    std::vector<DataType> types;
    for (const auto& frame : emitted.snapshot()) {
        auto env = wire_format::peek_envelope(frame);
        ASSERT_TRUE(env.is_ok());
        types.push_back(env.value().ty);
    }
    size_t pings = 0;
    for (const auto& ty : types) pings += ty == DataType::DISCOVERY_ANNOUNCE;
    EXPECT_TRUE(pings >= 3 && pings <= 5)
        << "keepalives must continue at a bounded rate despite a lost schema ACK; got " << pings;
    for (const auto& ty : types) EXPECT_NE(ty, DataType::DISCOVERY_TOPOLOGY);
}

TEST(RelayRestartChunksAndTemplates, ZeroTemplateCapacityDoesNotRetainTimestampEntries) {
    ensure_common_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_ZERO_TEMPLATE_CAPACITY", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&radio, 1), ReliableMode::None, 1);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    Relay tx(fixed_clock(0));
    Relay rx(fixed_clock(0));
    auto opts = RelaySideOptions{}.with_small_packet_transport(0).with_point_to_point();
    opts.max_side_transport_templates = 0;
    const auto a = tx.add_side_packed_with_options("wire", ok_tx(), opts);
    const auto b = rx.add_side_packed_with_options("wire", ok_tx(), opts);
    for (uint64_t index = 0; index < 32; ++index) {
        const std::string sender = "PEER" + std::to_string(index);
        auto packet = Packet::make(ty, std::span<const DataEndpoint>(&radio, 1), sender, index, filled(1, 0));
        ASSERT_TRUE(packet.is_ok());
        const auto raw = wire_format::pack_packet(packet.value());
        const auto frames = encode(tx, a, opts, raw);
        ASSERT_FALSE(frames.empty());
        auto decoded = rx.core.decode_side_transport_frame(b, frames[0]);
        ASSERT_TRUE(decoded.is_ok());
        ASSERT_TRUE(decoded.value().has_value());
        EXPECT_EQ(to_vec(decoded.value()->span()), to_vec(raw.span()));
    }
    {
        auto st = tx.core.state.lock();
        EXPECT_TRUE(st->side_transport.at(a)->tx_template_ids.empty());
        EXPECT_TRUE(st->side_transport.at(a)->tx_last_timestamps.empty())
            << "disabled compression must not leak one timestamp entry per header";
    }
    auto st = rx.core.state.lock();
    EXPECT_EQ(st->side_transport.at(b)->rx_template_count(), 0u);
    EXPECT_TRUE(st->side_transport.at(b)->rx_last_timestamps.empty())
        << "zero-capacity RX must not retain timestamps without templates";
}

TEST(RelayRestartChunksAndTemplates, ReliableControlSurvivesAMissingCompactDictionary) {
    ensure_common_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_RELIABLE_HEADER_RECOVERY", "ordered status header recovery",
        MessageElement::Static(2, MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&radio, 1),
        ReliableMode::Ordered, 200);
    ASSERT_TRUE(reg.is_ok());
    const DataType status = reg.value();
    for (DataType ty : {DataType::RELIABLE_ACK, DataType::RELIABLE_PARTIAL_ACK, DataType::RELIABLE_PACKET_REQUEST, status}) {
        Relay tx(fixed_clock(0));
        Relay rx(fixed_clock(0));
        const auto opts = RelaySideOptions{}.with_small_packet_transport(0).with_point_to_point();
        const auto a = tx.add_side_packed_with_options("wire", ok_tx(), opts);
        const auto b = rx.add_side_packed_with_options("wire", ok_tx(), opts);
        auto packet = Packet::make(ty, message_meta(ty).endpoints_ref(), "GS", 100,
                                   filled(get_needed_message_size(ty), 0));
        ASSERT_TRUE(packet.is_ok());
        const auto raw = wire_format::pack_packet(packet.value());
        (void)encode(tx, a, opts, raw);
        // Lose the initial header (or restart the receiver), then send control.
        const auto frames = encode(tx, a, opts, raw);
        ASSERT_FALSE(frames.empty());
        auto decoded = rx.core.decode_side_transport_frame(b, frames[0]);
        ASSERT_TRUE(decoded.is_ok());
        ASSERT_TRUE(decoded.value().has_value()) << "reliability control cannot depend on a possibly lost template";
        EXPECT_EQ(to_vec(decoded.value()->span()), to_vec(raw.span()))
            << "reliability control cannot depend on a possibly lost template";
        EXPECT_TRUE(tx.core.state.lock()->side_transport.at(a)->tx_template_ids.empty())
            << "self-describing reliable frames must not retain unused TX templates";
        EXPECT_EQ(rx.core.state.lock()->side_transport.at(b)->rx_template_count(), 0u)
            << "self-describing reliable frames must not consume the RX dictionary";
    }
}

TEST(RelayRestartChunksAndTemplates, RestartingPeerRefreshesRelayApplicationHeadersWithoutErasingRx) {
    ensure_common_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_RESTART_BEST_EFFORT", "", MessageElement::Static(12, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&radio, 1), ReliableMode::None, 1);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    for (bool schema_request : {false, true}) {
        Relay tx(fixed_clock(100));
        const auto opts = RelaySideOptions{}.with_small_packet_transport(0).with_point_to_point();
        const auto side = tx.add_side_packed_with_options("uart", ok_tx(), opts);
        const auto unrelated = tx.add_side_packed_with_options("radio", ok_tx(), opts);
        auto packet = Packet::make(ty, std::span<const DataEndpoint>(&radio, 1), "AB", 50, filled(12, 0));
        ASSERT_TRUE(packet.is_ok());
        const auto raw = wire_format::pack_packet(packet.value());
        const auto initial = encode(tx, side, opts, raw);
        ASSERT_FALSE(initial.empty());
        {
            auto r = tx.core.decode_side_transport_frame(side, initial[0]);
            ASSERT_TRUE(r.is_ok());
            ASSERT_TRUE(r.value().has_value());
        }
        (void)encode(tx, unrelated, opts, raw);
        auto request = schema_request ? discovery::build_discovery_schema_request("GS", 2)
                                      : discovery::build_discovery_topology_request("GS", 2);
        ASSERT_TRUE(request.is_ok());
        ASSERT_TRUE(learn_discovery_item(tx, side, RouterItem::from_packet(std::move(request).value())).is_ok());
        Relay restarted(fixed_clock(100));
        const auto rx = restarted.add_side_packed_with_options("uart", ok_tx(), opts);
        {
            const auto frames = encode(tx, side, opts, raw);
            ASSERT_FALSE(frames.empty());
            auto r = restarted.core.decode_side_transport_frame(rx, frames[0]);
            ASSERT_TRUE(r.is_ok());
            EXPECT_TRUE(r.value().has_value());
        }
        EXPECT_EQ(tx.core.state.lock()->side_transport.at(side)->rx_template_count(), 1u);
        const auto frames = encode(tx, unrelated, opts, raw);
        ASSERT_FALSE(frames.empty());
        Relay empty(fixed_clock(100));
        const auto empty_rx = empty.add_side_packed_with_options("uart", ok_tx(), opts);
        auto r = empty.core.decode_side_transport_frame(empty_rx, frames[0]);
        EXPECT_TRUE(r.is_err() && r.error() == TelemetryError::Unpack("unknown side compact template"));
    }
}

// Upstream holds a `Weak` to the retained fragment as a witness of its
// release; `SharedBytes` here offers no weak reference, so the witness is the
// assembly's presence in `rx_chunks` (the only owner of the fragment).
TEST(RelayRestartChunksAndTemplates, QueueServiceExpiresIncompleteTransfersWithoutNewFragments) {
    ensure_common_test_schema();
    ManualClock now;
    Relay router(now.boxed());
    const auto side = router.add_side_packed("CAN", ok_tx());
    {
        auto st = router.core.state.lock();
        SideChunkAssembly assembly;
        assembly.last_seen_ms = 0;
        assembly.total = 2;
        assembly.received_count = 1;
        assembly.received.push_back(filled(128, 42));
        assembly.received.push_back(std::nullopt);
        st->side_transport.at(side)->rx_chunks.insert_or_assign(7, std::move(assembly));
        st->side_transport.at(side)->refresh_rx_chunk_bytes();
    }
    auto witness = [&]() { return router.core.state.lock()->side_transport.at(side)->rx_chunks.contains(7); };
    now.set(2000);
    ASSERT_TRUE(router.process_tx_queue_with_timeout(1).is_ok());
    EXPECT_TRUE(witness()) << "live transfer expired early";
    ProbeReset reset;
    memory_admission::set_probe([](size_t, size_t) { return false; });
    now.set(2001);
    ASSERT_TRUE(router.process_tx_queue_with_timeout(1).is_ok());
    EXPECT_FALSE(witness()) << "abandoned transfer pinned its payload without new ingress";
    EXPECT_TRUE(router.core.state.lock()->side_transport.at(side)->rx_chunks.empty());
}
