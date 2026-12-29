// Port of upstream src/tests/relay_ack_recovery.rs: the router's return-route
// cache contract applied independently to relay state (a
// relay_legacy_contracts.rs submodule).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::Router;

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

Packet announce(std::string_view sender, DataEndpoint ep) {
    auto pkt = discovery::build_discovery_announce(sender, 0, std::span<const DataEndpoint>(&ep, 1));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

DataType register_u8_ordered(const char* name, DataEndpoint ep) {
    if (auto existing = DataType::try_named(name)) return *existing;
    auto reg = config::register_data_type_with_description(
        name, "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 200);
    if (reg.is_err()) std::abort();
    return reg.value();
}

}  // namespace

TEST(RelayAckRecovery, CompactAckUsesFrozenOwnerAndReturnsAfterCacheChurn) {
    ensure_common_test_schema();
    for (bool original : {false, true}) {
        for (bool packed : {false, true}) {
            for (bool extra_side : {false, true}) {
                Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
                FrameLog output;
                const auto uart = relay.add_side_packed("uart", output.handler());
                const auto can = relay.add_side_packed("can", ok_tx());
                if (extra_side) {
                    relay.add_side_packed("other", ok_tx());
                }
                ASSERT_TRUE(relay.rx_from_side(uart, announce("GS", DataEndpoint::named("RADIO"))).is_ok());
                ASSERT_TRUE(relay.process_all_queues().is_ok());
                output.clear();
                const uint64_t packet_id = 1234;
                (void)note_reliable_return_route(relay, uart, packet_id);
                const size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
                for (size_t index = 0; index < cap; ++index) {
                    (void)note_reliable_return_route(relay, can, 10000 + static_cast<uint64_t>(index));
                }
                EXPECT_FALSE(relay.core.state.lock()->reliable_return_routes.contains(packet_id));
                const DataEndpoint discovery_ep[] = {DataEndpoint::DISCOVERY};
                auto ack = Packet::make(DataType::RELIABLE_ACK, discovery_ep, "@addr:305441741", 1, le_u64(packet_id));
                ASSERT_TRUE(ack.is_ok());
                std::vector<uint64_t> targets = {Router::sender_hash("VB")};
                if (original) targets.push_back(Router::sender_hash("GS"));
                auto raw = wire_format::pack_packet_with_wire_contract(ack.value(), std::nullopt, std::nullopt, targets);
                ASSERT_TRUE(raw.is_ok());
                {
                    auto unpacked = wire_format::unpack_packet(raw.value().span());
                    ASSERT_TRUE(unpacked.is_ok());
                    EXPECT_TRUE(unpacked.value().sender().starts_with("@addr:"));
                }
                if (packed) {
                    ASSERT_TRUE(relay.rx_packed_from_side(can, raw.value().span()).is_ok());
                } else {
                    auto unpacked = wire_format::unpack_packet(raw.value().span());
                    ASSERT_TRUE(unpacked.is_ok());
                    ASSERT_TRUE(relay.rx_from_side(can, std::move(unpacked).value()).is_ok());
                }
                ASSERT_TRUE(relay.process_all_queues().is_ok());
                size_t count = 0;
                for (const auto& bytes : output.snapshot()) {
                    auto p = wire_format::unpack_packet(bytes);
                    if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK) ++count;
                }
                EXPECT_EQ(count, static_cast<size_t>(original || !extra_side))
                    << "use the frozen publisher route or an unambiguous bridge path (original=" << original
                    << " packed=" << packed << " extra_side=" << extra_side << ")";
            }
        }
    }
}

TEST(RelayAckRecovery, ReliableDataRetrySurvivesReturnRouteCacheChurn) {
    ensure_common_test_schema();
    for (bool packed : {false, true}) {
        ManualClock now;
        now.set(10'000);
        Relay router(now.boxed());
        FrameLog forwarded;
        const auto uart = router.add_side_packed("uart", forwarded.handler());
        const auto can = router.add_side_packed("can", ok_tx());
        const DataEndpoint ep = DataEndpoint::named("RADIO");
        ASSERT_TRUE(router.rx_from_side(uart, announce("GS", ep)).is_ok());
        ASSERT_TRUE(router.process_all_queues().is_ok());
        // Upstream registers this name once per loop iteration.
        const DataType ty = register_u8_ordered("RETURN_CACHE_RETRY_DATA", ep);
        const uint8_t one[] = {1};
        auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1, bytes_of(one));
        ASSERT_TRUE(packet.is_ok());
        const uint64_t targets[] = {Router::sender_hash("GS")};
        auto raw = wire_format::pack_packet_with_wire_contract(packet.value(), std::nullopt, std::nullopt, targets);
        ASSERT_TRUE(raw.is_ok());
        auto deliver = [&]() {
            if (packed) {
                ASSERT_TRUE(router.rx_packed_from_side(can, raw.value().span()).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(raw.value().span());
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router.rx_from_side(can, std::move(unpacked).value()).is_ok());
            }
            ASSERT_TRUE(router.process_all_queues().is_ok());
        };
        auto count = [&]() {
            size_t n = 0;
            for (const auto& b : forwarded.snapshot()) {
                auto p = wire_format::unpack_packet(b);
                if (p.is_ok() && p.value().data_type() == ty) ++n;
            }
            return n;
        };
        deliver();
        EXPECT_EQ(count(), 1u);
        now.advance(config::runtime_reliable_retransmit_ms());
        const size_t cap = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1);
        for (size_t index = 0; index < cap; ++index) {
            (void)note_reliable_return_route(router, can, 10000 + static_cast<uint64_t>(index));
        }
        deliver();
        EXPECT_EQ(count(), 2u) << "cache churn must not restart the retry delay";
        deliver();
        EXPECT_EQ(count(), 2u) << "immediate echoes remain suppressed";
    }
}

TEST(RelayAckRecovery, OriginStampedRetrySurvivesReturnRouteCacheChurn) {
    ensure_common_test_schema();
    for (bool packed : {false, true}) {
        ManualClock now;
        now.set(10'000);
        Relay router(now.boxed());
        FrameLog forwarded;
        const auto uart = router.add_side_packed("uart", forwarded.handler());
        const auto can = router.add_side_packed("can", ok_tx());
        const DataEndpoint ep = DataEndpoint::named("RADIO");
        ASSERT_TRUE(router.rx_from_side(uart, announce("GS", ep)).is_ok());
        ASSERT_TRUE(router.process_all_queues().is_ok());
        const DataType ty = register_u8_ordered("RETURN_CACHE_ORIGIN_RETRY_DATA", ep);
        const uint8_t one[] = {1};
        auto packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "VB", 1, bytes_of(one));
        ASSERT_TRUE(packet.is_ok());
        const uint64_t targets[] = {Router::sender_hash("GS")};
        // SEDSnet 10: the sender stamps its origin, so the relay judges the
        // retry by the source's anti-replay window and recent_rx never holds
        // its packet ID.
        auto contract = wire_format::pack_packet_with_wire_contract(packet.value(), std::nullopt, std::nullopt, targets);
        ASSERT_TRUE(contract.is_ok());
        auto stamped = wire_format::with_reliable_origin(contract.value().span(), wire_format::ReliableOrigin{7, 1});
        ASSERT_TRUE(stamped.is_ok());
        ASSERT_TRUE(stamped.value().has_value());
        const std::vector<uint8_t> raw = to_vec(stamped.value()->span());
        auto deliver = [&]() {
            if (packed) {
                ASSERT_TRUE(router.rx_packed_from_side(can, raw).is_ok());
            } else {
                auto unpacked = wire_format::unpack_packet(raw);
                ASSERT_TRUE(unpacked.is_ok());
                ASSERT_TRUE(router.rx_from_side(can, std::move(unpacked).value()).is_ok());
            }
            ASSERT_TRUE(router.process_all_queues().is_ok());
        };
        auto count = [&]() {
            size_t n = 0;
            for (const auto& b : forwarded.snapshot()) {
                auto p = wire_format::unpack_packet(b);
                if (p.is_ok() && p.value().data_type() == ty && p.value().sender() == "VB") ++n;
            }
            return n;
        };
        deliver();
        EXPECT_EQ(count(), 1u);
        now.advance(config::runtime_reliable_retransmit_ms());
        // Real traffic churns the relay: other sources' targeted reliable
        // frames, each with its own origin, take every return route and roll
        // the recent-ID cache (the gateway hears ~80 such frames a second).
        const size_t churn = std::max<size_t>(config::runtime_reliable_max_return_routes(), 1) +
                             config::RuntimeMemoryConfig{}.max_recent_rx_ids + 8;
        for (size_t index = 0; index < churn; ++index) {
            const uint8_t two[] = {2};
            auto other = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "DAQ", 100 + index, bytes_of(two));
            ASSERT_TRUE(other.is_ok());
            auto other_contract =
                wire_format::pack_packet_with_wire_contract(other.value(), std::nullopt, std::nullopt, targets);
            ASSERT_TRUE(other_contract.is_ok());
            auto frame = wire_format::with_reliable_origin(
                other_contract.value().span(),
                wire_format::ReliableOrigin{9, static_cast<uint16_t>(1 + static_cast<uint16_t>(index))});
            ASSERT_TRUE(frame.is_ok());
            ASSERT_TRUE(frame.value().has_value());
            ASSERT_TRUE(router.rx_packed_from_side(can, frame.value()->span()).is_ok());
            ASSERT_TRUE(router.process_all_queues().is_ok());
        }
        deliver();
        EXPECT_EQ(count(), 2u)
            << "a retry whose evicted route it relearns is forwarded, not rate-limited against itself";
        deliver();
        EXPECT_EQ(count(), 2u) << "immediate echoes remain suppressed";
    }
}
