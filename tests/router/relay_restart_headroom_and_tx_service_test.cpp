// Port of upstream src/tests/relay_restart_transport/headroom_and_tx_service.rs:
// reserved headroom, busy transports and receipt/transmit service
// (relay_restart_transport.rs is a #[cfg(test)] relay_legacy_contracts.rs
// submodule).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::FirstHopOffer;
using router::ReliableSent;
using router::ReliableTxState;
using side_transport::SIDE_TRANSPORT_KIND_COMPACT;
using side_transport::SIDE_TRANSPORT_KIND_FULL;

std::unique_ptr<router::Clock> fixed_clock(uint64_t t) {
    return router::make_fn_clock([t] { return t; });
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

bool same_bytes(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

}  // namespace

TEST(RelayRestartHeadroomAndTxService, SchemaReclaimsQueuedDataBeforeRefusingUpdate) {
    ensure_common_test_schema();
    Relay node(fixed_clock(1));
    const auto side = node.add_side_packed("CAN", ok_tx());
    {
        auto st = node.core.state.lock();
        ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side,
                                             RouterItem::from_packed(
                                                 shared_bytes::convert<router::SharedBytes>(filled(2048, 0))),
                                             254, 0})
                        .is_ok());
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    config::OwnedRuntimeSchemaSnapshot schema;
    schema.endpoints.push_back(
        config::OwnedEndpointDefinition{DataEndpoint(8891), "SCHEMA_RECLAIM_relay", std::string(512, 'x'), false});
    auto packet = discovery::build_discovery_schema_from_owned_snapshot("NEW_BOARD", 3, schema);
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(learn_discovery_item(node, side, RouterItem::from_packet(std::move(packet).value())).is_ok());
    {
        auto st = node.core.state.lock();
        EXPECT_TRUE(st->transmit_queue.is_empty()) << "queued data must give way to the new schema";
        EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
        EXPECT_EQ(DataEndpoint::try_from_u32(8891), std::optional<DataEndpoint>(DataEndpoint(8891)));
    }
    ASSERT_TRUE(config::remove_endpoint(DataEndpoint(8891)).is_ok());
}

TEST(RelayRestartHeadroomAndTxService, KeepaliveFitsReservedControlHeadroom) {
    ensure_common_test_schema();
    Relay node(RelayConfig{}.with_sender("RF"), fixed_clock(5000));
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const auto side = node.add_side_packet("UART", [sent](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::DISCOVERY_ANNOUNCE && pkt.payload().empty()) {
            sent->fetch_add(1, std::memory_order_relaxed);
        }
        return Ok();
    });
    node.core.state.lock()->discovery_side_throttle[side].set_has_sent_full(true);
    ProbeReset reset;
    memory_admission::set_probe([](size_t additional, size_t) { return additional <= 512; });
    ASSERT_TRUE(node.core.queue_discovery_announce(false, true).is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    EXPECT_EQ(sent->load(std::memory_order_relaxed), 1u);
    ASSERT_TRUE(node.core.queue_discovery_announce(false, true).is_ok());
    ASSERT_TRUE(node.process_tx_queue().is_ok());
    EXPECT_EQ(sent->load(std::memory_order_relaxed), 1u) << "keepalives were not rate limited";
}

TEST(RelayRestartHeadroomAndTxService, RelayBusyTransportRetainsWorkAndServicesHealthySide) {
    ensure_common_test_schema();
    ManualClock now;
    Relay relay(now.boxed());
    auto blocked = std::make_shared<std::atomic<bool>>(true);
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    RelaySideOptions opts{};
    opts.reliable_enabled = false;
    const auto busy = relay.add_side_packet_with_options(
        "busy",
        [blocked, attempts](const Packet&) -> Result<void> {
            attempts->fetch_add(1, std::memory_order_relaxed);
            if (blocked->load(std::memory_order_relaxed)) return Err(TelemetryError::Io("side tx busy"));
            return Ok();
        },
        opts);
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    const auto healthy = relay.add_side_packet_with_options(
        "healthy",
        [delivered](const Packet&) -> Result<void> {
            delivered->fetch_add(1, std::memory_order_relaxed);
            return Ok();
        },
        opts);
    relay.clear_tx_queue();
    auto packet = discovery::build_discovery_schema_request("GS", 0);
    ASSERT_TRUE(packet.is_ok());
    for (size_t dst : {busy, healthy}) {
        auto st = relay.core.state.lock();
        ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, dst, RouterItem::from_packet(packet.value()), 255, 0}).is_ok());
    }
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(delivered->load(std::memory_order_relaxed), 1u);
    const size_t first = attempts->load(std::memory_order_relaxed);
    EXPECT_GT(first, 0u);
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    }
    EXPECT_EQ(attempts->load(std::memory_order_relaxed), first);
    blocked->store(false, std::memory_order_relaxed);
    now.set(1);
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    EXPECT_EQ(attempts->load(std::memory_order_relaxed), first + 1);
    EXPECT_EQ(delivered->load(std::memory_order_relaxed), 1u);
}

TEST(RelayRestartHeadroomAndTxService, RejectedFirstTemplateFrameIsRetriedSelfDescribing) {
    ensure_common_test_schema();
    const DataEndpoint radio = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_BUSY_FIRST_TEMPLATE", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&radio, 1), ReliableMode::None, 1);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    Relay tx(fixed_clock(0));
    Relay rx(fixed_clock(0));
    const auto opts = RelaySideOptions{}.with_small_packet_transport(0).with_point_to_point();
    const auto a = tx.add_side_packed_with_options("wire", ok_tx(), opts);
    const auto b = rx.add_side_packed_with_options("wire", ok_tx(), opts);
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&radio, 1), "BUSY_PEER", 1, filled(1, 42));
    ASSERT_TRUE(packet.is_ok());
    const auto raw = wire_format::pack_packet(packet.value());
    auto encode = [&]() {
        auto frames = tx.core.encode_side_transport_frames(a, opts, shared_bytes::convert<router::SharedBytes>(raw));
        if (frames.is_err()) std::abort();
        return std::move(frames).value();
    };
    // No byte of the dictionary bootstrap reaches the receiver.
    EXPECT_TRUE(tx.core
                    .send_side_frames_resumable(
                        a, encode(),
                        [](std::span<const uint8_t>) -> Result<void> { return Err(TelemetryError::Io("side tx busy")); })
                    .is_err());
    std::optional<router::SharedBytes> received;
    ASSERT_TRUE(tx.core
                    .send_side_frames_resumable(a, encode(),
                                                [&](std::span<const uint8_t> frame) -> Result<void> {
                                                    EXPECT_EQ(frame[0], SIDE_TRANSPORT_KIND_FULL)
                                                        << "retry requires the unaccepted dictionary bootstrap";
                                                    SEDS_TRY_ASSIGN(received,
                                                                    rx.core.decode_side_transport_frame(b, frame));
                                                    return Ok();
                                                })
                    .is_ok());
    ASSERT_TRUE(received.has_value());
    EXPECT_TRUE(same_bytes(received->span(), raw.span()));
    // Compression resumes once a full frame has actually been accepted.
    ASSERT_TRUE(tx.core
                    .send_side_frames_resumable(a, encode(),
                                                [&](std::span<const uint8_t> frame) -> Result<void> {
                                                    EXPECT_EQ(frame[0] & 0xFC, SIDE_TRANSPORT_KIND_COMPACT);
                                                    SEDS_TRY_ASSIGN(auto decoded,
                                                                    rx.core.decode_side_transport_frame(b, frame));
                                                    EXPECT_TRUE(decoded.has_value() &&
                                                                same_bytes(decoded->span(), raw.span()));
                                                    return Ok();
                                                })
                    .is_ok());
}

TEST(RelayRestartHeadroomAndTxService, RelayTxServiceConsumesQueuedReceiptBeforeRetry) {
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    auto reg = config::register_data_type_with_description(
        "RELAY_QUEUED_RECEIPT", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 1);
    ASSERT_TRUE(reg.is_ok());
    const DataType ty = reg.value();
    ManualClock now;
    Relay relay(now.boxed());
    RelaySideOptions opts{};
    opts.reliable_enabled = true;
    const auto side = relay.add_side_packed_with_options("CAN", ok_tx(), opts);
    auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "PEER", 1, filled(1, 42));
    ASSERT_TRUE(packet.is_ok());
    ReliableTxState state;
    state.next_seq = 2;
    state.sent_order.push_back(1);
    ReliableSent sent;
    sent.bytes = shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet.value()));
    sent.offer_stamp = 0;
    sent.first_offer = FirstHopOffer::Complete;
    sent.retries = 0;
    sent.queued = false;
    sent.partial_acked = false;
    state.sent.emplace(1, std::move(sent));
    state.resync = std::nullopt;
    relay.core.state.lock()->reliable_tx.insert_or_assign(std::make_pair(side, ty.as_u32()), std::move(state));
    std::vector<uint8_t> payload;
    for (int i = 0; i < 4; ++i) payload.push_back(static_cast<uint8_t>(ty.as_u32() >> (8 * i)));
    for (int i = 0; i < 4; ++i) payload.push_back(static_cast<uint8_t>(uint32_t{1} >> (8 * i)));
    const DataEndpoint eps[] = {DataEndpoint::TELEMETRY_ERROR};
    auto ack = Packet::make(DataType::RELIABLE_ACK, eps, "PEER", 2,
                            sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
    ASSERT_TRUE(ack.is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(side, wire_format::pack_packet(ack.value()).span()).is_ok());
    now.set(config::runtime_reliable_retransmit_ms());
    ASSERT_TRUE(relay.process_tx_queue_with_timeout(1).is_ok());
    EXPECT_TRUE(relay.core.state.lock()->reliable_tx.at(std::make_pair(side, ty.as_u32())).sent.empty())
        << "TX service must read an already-queued ACK before replaying data";
}

TEST(RelayRestartHeadroomAndTxService, ReceiptBudgetDoesNotStarveTransmit) {
    ensure_common_test_schema();
    auto count = std::make_shared<std::atomic<size_t>>(0);
    Relay node(StepClock::new_box(0, 1));
    const auto side = node.add_side_packed("wire", [count](std::span<const uint8_t>) -> Result<void> {
        count->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    node.clear_queues();
    const DataEndpoint eps[] = {DataEndpoint::TELEMETRY_ERROR};
    auto packet = Packet::make(DataType::RELIABLE_ACK, eps, "E2EACK:PEER", 1, filled(8, 0));
    ASSERT_TRUE(packet.is_ok());
    {
        auto st = node.core.state.lock();
        ASSERT_TRUE(push_tx(*st, RelayTxItem{std::nullopt, side, RouterItem::from_packet(packet.value()), 250, 0}).is_ok());
    }
    auto rx_ack = Packet::make(DataType::RELIABLE_ACK, eps, "RX_PEER", 2, filled(8, 0));
    ASSERT_TRUE(rx_ack.is_ok());
    ASSERT_TRUE(node.rx_packed_from_side(side, wire_format::pack_packet(rx_ack.value()).span()).is_ok());
    ASSERT_TRUE(node.drain_queues_with_timeout(1).is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 1u)
        << "control RX exhausting its cooperative budget must still allow one queued TX";
}
