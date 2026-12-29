// Port of upstream src/tests/timesync_nonce_e2e.rs (time sync nonces and end
// to end sealing).
//
// Time sync packets take their nonce from a short counter so a board's CAN
// time sync response fits one frame. The packet nonce feeds the AEAD nonce of
// a sealed frame (type, 48-bit timestamp, nonce), so a short nonce must never
// be sealed: time sync packets are internal control traffic the router never
// seals, and the frame encoder refuses to. Every other packet keeps its full
// nonce.
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <tuple>
#include <vector>

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "crypto.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;

Packet data_packet(uint16_t nonce) {
    test::ensure_common_test_schema();
    const DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataEndpoint endpoints[1] = {endpoint};
    auto ty = config::register_data_type(
        "TIMESYNC_NONCE_E2E_DATA", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), endpoints,
        ReliableMode::None, 10);
    EXPECT_TRUE(ty.is_ok());
    std::vector<uint8_t> payload(24, 'A');
    auto pkt = Packet::new_with_nonce(ty.value(), endpoints, "HOST", 1'793'000'000'000ULL, nonce,
                                      SharedSlice<uint8_t>::from_vector(std::move(payload)));
    EXPECT_TRUE(pkt.is_ok());
    return std::move(pkt).value();
}

/// The nonce of a canonical frame, read from its header.
std::optional<uint16_t> wire_nonce(std::span<const uint8_t> frame) {
    auto header = wire_format::parse_frame_header(frame.subspan(0, frame.size() - 4));
    if (header.is_err()) return std::nullopt;
    if ((header.value().flags & 0x08) == 0) return std::nullopt;
    return header.value().nonce;
}

std::shared_ptr<Router> sealing_router() {
    auto router = Router::new_with_clock(RouterConfig()
                                             .with_sender("HOST")
                                             .with_timesync(timesync::TimeSyncConfig{})
                                             .with_e2e_encryption(router::RouterE2eEncryptionMode::ForceAll)
                                             .with_e2e_key_id(0x7153),
                                         router::make_fn_clock([] { return uint64_t{100}; }));
    const char* key = "0123456789abcdef0123456789abcdef";
    EXPECT_TRUE(crypto::register_software_key(0x7153, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key), 32))
                    .is_ok());
    return router;
}

TEST(TimesyncNonceE2e, sealed_packets_keep_their_full_nonce_and_time_sync_is_never_sealed) {
    auto router = sealing_router();
    for (uint16_t nonce : {uint16_t{0xBEEF}, uint16_t{0xFFFF}, uint16_t{0x4001}}) {
        auto sealed = router->pack_packet_for_router(data_packet(nonce), std::nullopt);
        ASSERT_TRUE(sealed.is_ok());
        const auto bytes = sealed.value().span();
        EXPECT_NE(bytes[0] & 0x10, 0) << "sealed";
        EXPECT_EQ(wire_nonce(bytes), std::optional<uint16_t>(nonce)) << "a sealed packet keeps its full nonce";
    }
    for (DataType ty : {DataType::TIME_SYNC_ANNOUNCE, DataType::TIME_SYNC_REQUEST, DataType::TIME_SYNC_RESPONSE}) {
        const std::vector<uint64_t> words =
            ty == DataType::TIME_SYNC_RESPONSE ? std::vector<uint64_t>{1, 2, 3, 4} : std::vector<uint64_t>{1, 2};
        auto pkt = router->timesync_packet(ty, words, 1'793'000'000'000ULL, 1);
        ASSERT_TRUE(pkt.is_ok());
        EXPECT_GE(pkt.value().nonce(), 128);
        EXPECT_LE(pkt.value().nonce(), 16'383);
        // The router never seals time sync, even when it seals everything else.
        auto frame = router->pack_packet_for_router(pkt.value(), std::nullopt);
        ASSERT_TRUE(frame.is_ok());
        EXPECT_EQ(frame.value().span()[0] & 0x10, 0) << ty.as_u32() << " sealed";
        // The encoder refuses to, whoever asks.
        EXPECT_TRUE(wire_format::pack_routed_packet(pkt.value(), std::nullopt, std::nullopt, {},
                                                    wire_format::E2eSealConfig{0x7153})
                        .is_err())
            << ty.as_u32();
    }
}

/// No two time sync packets of one router stamped in the same millisecond
/// share a nonce until 16256 of them have been sent, so (type, timestamp,
/// nonce) never repeats within that span.
TEST(TimesyncNonceE2e, time_sync_nonces_do_not_repeat_within_their_cycle) {
    auto router = sealing_router();
    std::map<std::tuple<uint32_t, uint64_t, uint16_t>, uint32_t> seen;
    for (uint32_t i = 0; i < 40'000; ++i) {
        const uint64_t words[4] = {i, 2, 3, 4};
        auto pkt = router->timesync_packet(DataType::TIME_SYNC_RESPONSE, words, 1'793'000'000'000ULL, 1);
        ASSERT_TRUE(pkt.is_ok());
        const auto key = std::make_tuple(pkt.value().data_type().as_u32(), pkt.value().timestamp(), pkt.value().nonce());
        auto it = seen.find(key);
        if (it != seen.end()) {
            EXPECT_GE(i - it->second, 16'256u) << "nonce " << pkt.value().nonce() << " reused after " << i - it->second
                                               << " packets";
            it->second = i;
        } else {
            seen.emplace(key, i);
        }
    }
}

}  // namespace
