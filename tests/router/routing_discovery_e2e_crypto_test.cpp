// Port of upstream src/tests/router_tests/discovery_tests/e2e_crypto.rs:
// end-to-end payload encryption policy and sealing.
#include <algorithm>
#include <cstring>

#include "crc32.hpp"
#include "routing_discovery_helpers.hpp"
#include "routing_relay_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;
using router::RouterE2eEncryptionMode;

void register_type(DataType ty, std::string_view name, MessageElement element, E2eEncryptionPolicy policy) {
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    (void)config::remove_data_type(ty);
    ASSERT_TRUE(config::register_data_type_id_with_description_and_e2e_encryption(
                    ty, name, "", element, std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 10, policy)
                    .is_ok());
}

bool contains_window(const std::vector<uint8_t>& wire, std::span<const uint8_t> payload) {
    return std::search(wire.begin(), wire.end(), payload.begin(), payload.end()) != wire.end();
}

SedsResult test_crypto_seal(uint32_t key_id, const uint8_t*, size_t, const uint8_t* aad, size_t aad_len,
                            const uint8_t* plaintext, size_t plaintext_len, uint8_t* ciphertext_out,
                            size_t ciphertext_cap, size_t* ciphertext_len_out, uint8_t* tag_out, size_t tag_cap,
                            size_t* tag_len_out, void*) {
    if (ciphertext_cap < plaintext_len || tag_cap < 4) return static_cast<SedsResult>(-1);
    for (size_t idx = 0; idx < plaintext_len; ++idx) {
        ciphertext_out[idx] = static_cast<uint8_t>(plaintext[idx] ^ static_cast<uint8_t>(key_id) ^ 0xA5);
    }
    uint8_t tag[4] = {0, 0, 0, 0};
    for (size_t idx = 0; idx < aad_len; ++idx) tag[idx % 4] ^= aad[idx];
    for (size_t idx = 0; idx < plaintext_len; ++idx) tag[idx % 4] ^= ciphertext_out[idx];
    tag[0] ^= static_cast<uint8_t>(key_id);
    std::memcpy(tag_out, tag, 4);
    *ciphertext_len_out = plaintext_len;
    *tag_len_out = 4;
    return static_cast<SedsResult>(0);
}

SedsResult test_crypto_open(uint32_t key_id, const uint8_t*, size_t, const uint8_t* aad, size_t aad_len,
                            const uint8_t* ciphertext, size_t ciphertext_len, const uint8_t* tag, size_t tag_len,
                            uint8_t* plaintext_out, size_t plaintext_cap, size_t* plaintext_len_out, void*) {
    if (plaintext_cap < ciphertext_len || tag_len != 4) return static_cast<SedsResult>(-1);
    uint8_t expected[4] = {0, 0, 0, 0};
    for (size_t idx = 0; idx < aad_len; ++idx) expected[idx % 4] ^= aad[idx];
    for (size_t idx = 0; idx < ciphertext_len; ++idx) expected[idx % 4] ^= ciphertext[idx];
    expected[0] ^= static_cast<uint8_t>(key_id);
    if (std::memcmp(tag, expected, 4) != 0) return static_cast<SedsResult>(-1);
    for (size_t idx = 0; idx < ciphertext_len; ++idx) {
        plaintext_out[idx] = static_cast<uint8_t>(ciphertext[idx] ^ static_cast<uint8_t>(key_id) ^ 0xA5);
    }
    *plaintext_len_out = ciphertext_len;
    return static_cast<SedsResult>(0);
}

void refresh_crc32(std::vector<uint8_t>& bytes) {
    const size_t data_len = bytes.size() - 4;
    const uint32_t crc = crc32::crc32(std::span<const uint8_t>(bytes.data(), data_len));
    for (size_t i = 0; i < 4; ++i) bytes[data_len + i] = static_cast<uint8_t>(crc >> (8 * i));
}

void register_test_encryption() {
    crypto::CCryptographyProvider provider;
    provider.seal = test_crypto_seal;
    provider.open = test_crypto_open;
    provider.user = nullptr;
    crypto::register_c_cryptography_provider(provider);
}

/// A packed side handler that keeps the last frame.
struct LastFrame {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<uint8_t>> bytes = std::make_shared<std::vector<uint8_t>>();

    ArcFn<Result<void>(std::span<const uint8_t>)> handler() const {
        auto m = mu;
        auto b = bytes;
        return [m, b](std::span<const uint8_t> frame) -> Result<void> {
            std::lock_guard<std::mutex> lock(*m);
            b->assign(frame.begin(), frame.end());
            return Ok();
        };
    }
    std::vector<uint8_t> get() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *bytes;
    }
};

TEST(RoutingDiscoveryE2eCrypto, RequiredE2eTypeRejectsTxWithoutCryptoSupport) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    const DataType ty(3'901);
    register_type(ty, "E2E_REQUIRED_TEST", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                  E2eEncryptionPolicy::RequireOn);

    auto router = Router::new_with_clock(RouterConfig{}, zero_clock());
    const uint8_t data[] = {7};
    const Result<void> result = router->log<uint8_t>(ty, data);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.error(), TelemetryError::BadArg());

    (void)config::remove_data_type(ty);
}

TEST(RoutingDiscoveryE2eCrypto, ForcedE2eRouterRejectsPlainUserDataWithoutCryptoSupport) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    auto router =
        Router::new_with_clock(RouterConfig{}.with_e2e_encryption(RouterE2eEncryptionMode::ForceAll), zero_clock());
    const float data[] = {1.0f, 2.0f, 3.0f};
    const Result<void> result = router->log<float>(ty, data);
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.error(), TelemetryError::BadArg());
}

TEST(RoutingDiscoveryE2eCrypto, PreferredE2eTypeSealsPackedSidePayloadAndRoundtrips) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    register_test_encryption();
    const DataType ty(3'902);
    register_type(ty, "E2E_PREFERRED_TEST", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                  E2eEncryptionPolicy::PreferOn);

    LastFrame captured;
    auto router = Router::new_with_clock(
        RouterConfig{}.with_e2e_encryption(RouterE2eEncryptionMode::Preferred).with_e2e_key_id(0x5A), zero_clock());
    router->add_side_packed("crypto-link", captured.handler());

    const uint8_t payload[] = {1, 2, 3, 4, 5, 6};
    ASSERT_TRUE(router->log<uint8_t>(ty, payload).is_ok());
    const std::vector<uint8_t> wire = captured.get();
    EXPECT_FALSE(contains_window(wire, payload));
    auto decoded = wire_format::unpack_packet(wire);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->data_type(), ty);
    EXPECT_TRUE(std::ranges::equal(decoded->payload(), std::span<const uint8_t>(payload)));

    (void)config::remove_data_type(ty);
    crypto::clear_c_cryptography_provider();
}

TEST(RoutingDiscoveryE2eCrypto, SoftwareCryptoFallbackSealsPayloadWhenNoShimIsRegistered) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    const std::string_view key = "0123456789abcdef0123456789abcdef";
    ASSERT_TRUE(crypto::register_software_key(
                    0x91, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key.data()), key.size()))
                    .is_ok());
    const DataType ty(3'905);
    register_type(ty, "E2E_SOFTWARE_FALLBACK_TEST",
                  MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), E2eEncryptionPolicy::PreferOn);

    LastFrame captured;
    auto router = Router::new_with_clock(
        RouterConfig{}.with_e2e_encryption(RouterE2eEncryptionMode::Preferred).with_e2e_key_id(0x91), zero_clock());
    router->add_side_packed("software-crypto-link", captured.handler());

    const uint8_t payload[] = {3, 1, 4, 1, 5, 9, 2, 6};
    ASSERT_TRUE(router->log<uint8_t>(ty, payload).is_ok());
    const std::vector<uint8_t> wire = captured.get();
    EXPECT_FALSE(contains_window(wire, payload));
    auto decoded = wire_format::unpack_packet(wire);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->data_type(), ty);
    EXPECT_TRUE(std::ranges::equal(decoded->payload(), std::span<const uint8_t>(payload)));

    std::vector<uint8_t> tampered = wire;
    const size_t data_len = tampered.size() - 4;
    tampered[data_len - 1] ^= 0x20;
    refresh_crc32(tampered);
    EXPECT_TRUE(wire_format::unpack_packet(tampered).is_err());

    (void)config::remove_data_type(ty);
}

TEST(RoutingDiscoveryE2eCrypto, EncryptedPayloadRejectsAuthenticatedHeaderTamper) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    register_test_encryption();
    const DataType ty(3'903);
    register_type(ty, "E2E_TAMPER_TEST", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                  E2eEncryptionPolicy::RequireOn);

    LastFrame captured;
    auto router = Router::new_with_clock(
        RouterConfig{}.with_e2e_encryption(RouterE2eEncryptionMode::RequiredOnly).with_e2e_key_id(0x33),
        zero_clock());
    router->add_side_packed("crypto-link", captured.handler());

    const uint8_t data[] = {9, 8, 7, 6};
    ASSERT_TRUE(router->log<uint8_t>(ty, data).is_ok());
    std::vector<uint8_t> wire = captured.get();
    ASSERT_GT(wire.size(), 1u);
    wire[1] ^= 0x01;
    refresh_crc32(wire);
    EXPECT_TRUE(wire_format::unpack_packet(wire).is_err());

    (void)config::remove_data_type(ty);
    crypto::clear_c_cryptography_provider();
}

TEST(RoutingDiscoveryE2eCrypto, PreferredE2eFanoutReachesThreeBoardsWithSameEndpointAndRejectsMods) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    register_test_encryption();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty(3'904);
    register_type(ty, "E2E_THREE_BOARD_RADIO_TEST",
                  MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), E2eEncryptionPolicy::PreferOn);

    using Seen = std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>;
    auto seen_len = [](const Seen& seen) {
        std::lock_guard<std::mutex> lock(seen->first);
        return seen->second.size();
    };
    auto seen_get = [](const Seen& seen) {
        std::lock_guard<std::mutex> lock(seen->first);
        return seen->second;
    };
    auto mk_board = [&](std::string_view name, Seen seen) {
        auto handler = EndpointHandler::new_packet_handler(ep, [seen](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> lock(seen->first);
            seen->second.emplace_back(pkt.payload().begin(), pkt.payload().end());
            return Ok();
        });
        return Router::new_with_clock(RouterConfig::make({handler}).with_sender(name).with_e2e_key_id(0x44),
                                      zero_clock());
    };

    Seen seen_a = std::make_shared<Seen::element_type>();
    Seen seen_b = std::make_shared<Seen::element_type>();
    Seen seen_c = std::make_shared<Seen::element_type>();
    auto board_a = mk_board("BOARD_A", seen_a);
    auto board_b = mk_board("BOARD_B", seen_b);
    auto board_c = mk_board("BOARD_C", seen_c);
    LastFrame captured;

    auto source = Router::new_with_clock(RouterConfig{}.with_sender("SOURCE").with_e2e_key_id(0x44), zero_clock());
    auto capture = captured.handler();
    source->add_side_packed("shared-radio",
                            [board_a, board_b, board_c, capture](std::span<const uint8_t> bytes) -> Result<void> {
                                SEDS_TRY(capture(bytes));
                                SEDS_TRY(board_a->rx_packed(bytes));
                                SEDS_TRY(board_b->rx_packed(bytes));
                                SEDS_TRY(board_c->rx_packed(bytes));
                                return Ok();
                            });

    const std::vector<uint8_t> payload = {42, 9, 7, 1};
    ASSERT_TRUE(source->log<uint8_t>(ty, payload).is_ok());
    EXPECT_EQ(seen_get(seen_a), std::vector<std::vector<uint8_t>>{payload});
    EXPECT_EQ(seen_get(seen_b), std::vector<std::vector<uint8_t>>{payload});
    EXPECT_EQ(seen_get(seen_c), std::vector<std::vector<uint8_t>>{payload});

    const std::vector<uint8_t> wire = captured.get();
    EXPECT_FALSE(contains_window(wire, payload));

    // A tampered copy keeps the delivered frame's origin: dropped as a copy,
    // never delivered.
    std::vector<uint8_t> header_tampered = wire;
    header_tampered[1] ^= 0x01;
    refresh_crc32(header_tampered);
    (void)board_a->rx_packed(header_tampered);
    EXPECT_EQ(seen_len(seen_a), 1u);
    // With a fresh origin it reaches authentication, which rejects it (the
    // origin is authenticated data too).
    auto fresh = [](const std::vector<uint8_t>& frame) {
        auto info = wire_format::peek_routing_frame_info(frame);
        if (info.is_err()) std::abort();
        auto origin = info->origin(frame);
        if (!origin) std::abort();
        auto rewritten = wire_format::with_reliable_origin(
            frame, wire_format::ReliableOrigin{origin->epoch, static_cast<uint16_t>(origin->seq + 7)});
        if (rewritten.is_err() || !rewritten.value()) std::abort();
        return to_vec(*rewritten.value());
    };
    EXPECT_TRUE(board_a->rx_packed(fresh(header_tampered)).is_err());

    std::vector<uint8_t> payload_tampered = wire;
    const size_t data_len = payload_tampered.size() - 4;
    payload_tampered[data_len - 1] ^= 0x55;
    refresh_crc32(payload_tampered);
    (void)board_b->rx_packed(payload_tampered);
    EXPECT_EQ(seen_len(seen_b), 1u);
    EXPECT_TRUE(board_b->rx_packed(fresh(payload_tampered)).is_err());

    (void)config::remove_data_type(ty);
    crypto::clear_c_cryptography_provider();
}

TEST(RoutingDiscoveryE2eCrypto, RelayAndHandlerlessRouterForwardSealedFramesWithoutTheKey) {
    auto crypto_guard = crypto_test_guard();
    ensure_common_test_schema();
    const DataEndpoint ep = DataEndpoint::named("RADIO");
    const DataType ty(3'907);
    register_type(ty, "E2E_RELAY_OPAQUE_TEST", MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data),
                  E2eEncryptionPolicy::RequireOn);

    // Seal one frame, then drop every key: transit nodes hold none.
    const std::string_view key = "0123456789abcdef0123456789abcdef";
    ASSERT_TRUE(crypto::register_software_key(
                    0x92, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key.data()), key.size()))
                    .is_ok());
    LastFrame sealed_out;
    auto sender = Router::new_with_clock(
        RouterConfig{}.with_e2e_encryption(RouterE2eEncryptionMode::RequiredOnly).with_e2e_key_id(0x92),
        zero_clock());
    sender->add_side_packed("tx", sealed_out.handler());
    const uint8_t data[] = {1, 2, 3, 4};
    ASSERT_TRUE(sender->log<uint8_t>(ty, data).is_ok());
    const std::vector<uint8_t> sealed = sealed_out.get();
    EXPECT_TRUE(wire_format::frame_is_sealed(sealed));
    crypto::clear_software_keys();

    FrameLog forwarded;
    auto relay = new_relay(zero_clock());
    const RelaySideId ingress = relay->add_side_packed("in", drop_frames());
    relay->add_side_packed("out", forwarded.handler());
    ASSERT_TRUE(relay->rx_packed_from_side(ingress, sealed).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    const auto forwarded_frames = forwarded.snapshot();
    EXPECT_NE(std::find(forwarded_frames.begin(), forwarded_frames.end(), sealed), forwarded_frames.end());

    // A router with no handler for the endpoint forwards it the same way.
    FrameLog transit_out;
    auto transit = Router::new_with_clock(RouterConfig{}, zero_clock());
    const RouterSideId transit_in = transit->add_side_packed("in", drop_frames());
    transit->add_side_packed("out", transit_out.handler());
    ASSERT_TRUE(transit->rx_packed_from_side(sealed, transit_in).is_ok());
    ASSERT_TRUE(transit->process_all_queues().is_ok());
    const auto transit_frames = transit_out.snapshot();
    EXPECT_NE(std::find(transit_frames.begin(), transit_frames.end(), sealed), transit_frames.end());

    // A consumer without the key still fails closed.
    auto consumer = Router::new_with_clock(RouterConfig::make({noop_packet_handler(ep)}), zero_clock());
    const RouterSideId side = consumer->add_side_packed("in", drop_frames());
    Result<void> result = consumer->rx_packed_from_side(sealed, side);
    if (result.is_ok()) result = consumer->process_all_queues();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.error(), TelemetryError::BadArg());

    (void)config::remove_data_type(ty);
}

}  // namespace
}  // namespace sedsnet::routing_test
