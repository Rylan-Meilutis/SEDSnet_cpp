// Port of upstream src/tests/relay_legacy_contracts/frozen_control_delivery_tests.rs:
// foreign frozen controls keep their priority and reserved admission, and a
// best-effort frozen contract retries through a standalone relay (a
// relay_legacy_contracts.rs submodule, gated on `std`).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "memory_admission.hpp"
#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

/// `control`.
Packet control() {
    auto ep_reg = config::register_endpoint("FROZEN_RELAY_CONTROL", false);
    if (ep_reg.is_err()) std::abort();
    const DataEndpoint ep = ep_reg.value();
    auto ty_reg = config::register_data_type_with_description(
        "FROZEN_RELAY_CONTROL", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 16);
    if (ty_reg.is_err()) std::abort();
    const uint8_t one[] = {1};
    const uint64_t fc[] = {Router::sender_hash("FC")};
    auto p = Packet::new_with_wire_contract(ty_reg.value(), std::span<const DataEndpoint>(&ep, 1), "GS", 1, 7,
                                            bytes_of(one), std::nullopt,
                                            SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(fc)));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

bool protected_only(size_t additional, size_t largest, uint32_t kind) {
    return kind == memory_admission::WORK_SMALL_PROTECTED && additional >= 2048 && additional <= 2432 &&
           largest <= 160;
}

struct ResetProbeV2 {
    ~ResetProbeV2() { memory_admission::set_probe_v2(nullptr); }
};

bool payload_is(std::span<const uint8_t> payload, uint64_t id) {
    if (payload.size() != 8) return false;
    for (size_t i = 0; i < 8; ++i) {
        if (payload[i] != static_cast<uint8_t>(id >> (8 * i))) return false;
    }
    return true;
}

}  // namespace

TEST(RelayFrozenControlDelivery, ForeignFrozenControlRetainsPriorityAndFullReservedAdmission) {
    const Packet packet = control();
    const auto bytes = wire_format::pack_packet(packet);
    Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto side = relay.add_side_packed("radio", ok_tx());
    ASSERT_TRUE(relay.rx_packed_from_side(side, bytes.span()).is_ok());
    relay.clear_queues();
    auto foreign = Router::make(RouterConfig::make({}).with_sender("FOREIGN"));
    const auto foreign_side = foreign->add_side_packed("radio", ok_tx());
    ASSERT_TRUE(foreign->rx_packed_queue_from_side(bytes.span(), foreign_side).is_ok());
    foreign->clear_queues();
    auto prio_packet = Router::router_item_priority(RouterItem::from_packet(packet));
    ASSERT_TRUE(prio_packet.is_ok());
    EXPECT_EQ(prio_packet.value(), 254);
    auto prio_packed =
        Router::router_item_priority(RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(bytes)));
    ASSERT_TRUE(prio_packed.is_ok());
    EXPECT_EQ(prio_packed.value(), 254);
    ResetProbeV2 reset;
    memory_admission::set_probe_v2(&protected_only);
    auto unpacked = wire_format::unpack_packet(bytes.span());
    ASSERT_TRUE(unpacked.is_ok());
    EXPECT_EQ(to_vec(unpacked.value().payload()), std::vector<uint8_t>{1});
    EXPECT_TRUE(relay.rx_packed_from_side(side, bytes.span()).is_ok());
    EXPECT_TRUE(foreign->rx_packed_queue_from_side(bytes.span(), foreign_side).is_ok());
    auto corrupt = to_vec(bytes.span());
    corrupt.back() ^= 1;
    EXPECT_TRUE(relay.rx_packed_from_side(side, corrupt).is_err());
}

TEST(RelayFrozenControlDelivery, BestEffortSchemaFrozenContractRetriesThroughStandaloneRelay) {
    const Packet packet = control();
    const auto bytes = wire_format::pack_packet(packet);
    ManualClock now;
    Relay relay(now.boxed());
    FrameLog upstream;
    RelaySideOptions plain{};
    plain.header_template_enabled = false;
    plain.reliable_enabled = false;
    const auto radio = relay.add_side_packed_with_options("radio", upstream.handler(), plain);
    FrameLog downstream;
    const auto can = relay.add_side_packed_with_options("CAN", downstream.handler(), plain);
    ASSERT_TRUE(relay.set_route(radio, can, true).is_ok());
    ASSERT_TRUE(relay.set_route(can, radio, true).is_ok());
    auto child = Router::make(RouterConfig::make({}).with_sender("FC"));
    ASSERT_TRUE(child->enable_network_variable(packet.data_type(), NetworkVariablePermissions::READ_ONLY).is_ok());
    auto effects = std::make_shared<std::atomic<size_t>>(0);
    ASSERT_TRUE(child
                    ->on_network_variable_update(packet.data_type(),
                                                 [effects](const Packet&) -> Result<void> {
                                                     effects->fetch_add(1, std::memory_order_relaxed);
                                                     return Ok();
                                                 })
                    .is_ok());
    FrameLog receipts;
    RouterSideOptions child_opts{};
    child_opts.header_template_enabled = false;
    child_opts.reliable_enabled = false;
    const auto child_side = child->add_side_packed_with_options("CAN", receipts.handler(), child_opts);
    relay.clear_queues();
    child->clear_queues();
    for (uint64_t attempt = 0; attempt < 3; ++attempt) {
        now.set(uint64_t{config::runtime_tuning_config().reliable_retransmit_ms} * attempt);
        ASSERT_TRUE(relay.rx_packed_from_side(radio, bytes.span()).is_ok());
        ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
        std::vector<std::vector<uint8_t>> values;
        for (auto& frame : downstream.take()) {
            auto env = wire_format::peek_envelope(frame);
            ASSERT_TRUE(env.is_ok());
            if (env.value().ty == packet.data_type()) values.push_back(std::move(frame));
        }
        ASSERT_FALSE(values.empty()) << "frozen Off-schema retry was swallowed by relay dedupe";
        if (attempt == 0) {
            continue;
        }  // The first data transmission is lost.
        for (const auto& frame : values) {
            ASSERT_TRUE(child->rx_packed_queue_from_side(frame, child_side).is_ok());
        }
        ASSERT_TRUE(child->drain_queues_with_timeout(0).is_ok());
        for (const auto& frame : receipts.take()) {
            ASSERT_TRUE(relay.rx_packed_from_side(can, frame).is_ok());
        }
        ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(effects->load(std::memory_order_relaxed), 1u) << "receipt retry repeated application effect";
        bool returned = false;
        for (const auto& frame : upstream.take()) {
            auto ack = wire_format::unpack_packet(frame);
            ASSERT_TRUE(ack.is_ok());
            returned = returned || (ack.value().data_type() == DataType::RELIABLE_ACK &&
                                    payload_is(ack.value().payload(), packet.packet_id()));
        }
        EXPECT_TRUE(returned) << "the endpoint receipt did not return through the relay";
    }
}

#endif  // SEDSNET_FEATURE_STD
