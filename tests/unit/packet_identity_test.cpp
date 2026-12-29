// Port of upstream tests/packet_identity.rs, tests/compact_sender_address.rs
// (wire-level parts) and the router-free assertion of
// src/tests/sender_identity_match.rs.
//
// Fixed registry IDs: upstream runs each integration test file in its own
// process. Here every test shares one process, so the ID-canonicalisation
// test uses endpoints 183..185 / type 183 (any IDs prove the property) while
// the compact-sender tests keep upstream's 180 so their golden frame matches.
#include <gtest/gtest.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::wire_format;
using sedsnet::packet::sender_address_u32;
using sedsnet::test::hex;
using sedsnet::test::unhex;

std::vector<uint8_t> to_vec(const SharedSlice<uint8_t>& b) { return std::vector<uint8_t>(b.begin(), b.end()); }

void ensure_endpoint_id(uint32_t id, const char* name) {
    if (!DataEndpoint::try_from_u32(id)) {
        ASSERT_TRUE(config::register_endpoint_id(DataEndpoint(id), name, false).is_ok()) << name;
    }
}

// --- tests/packet_identity.rs ---------------------------------------------

TEST(PacketIdentity, CapturedMcuStartupWarningKeepsCanonicalReceiptIdentity) {
    // The frame carries endpoint IDs 100/101 and type 114. Upstream keeps
    // the common fixture's names at 100/101 when they are preloaded; here
    // they always are (SD_CARD, RADIO), since every test shares one
    // registry. Names do not reach the wire. Type 114 is unused by the
    // fixture and is registered under a test-unique name.
    test::ensure_common_test_schema();
    std::vector<DataEndpoint> endpoints{DataEndpoint(100), DataEndpoint(101)};
    if (!DataType::try_from_u32(114)) {
        auto r = config::register_data_type_id(
            DataType(114), "IDT_WARNING", MessageElement::Dynamic(MessageDataType::String, MessageClass::Warning),
            endpoints, ReliableMode::Ordered, 0);
        ASSERT_TRUE(r.is_ok()) << r.error().to_string();
    }
    // A captured frame, given the SEDSnet 10 origin field (unstamped: 00 00).
    auto bytes = unhex(
        "4e7296fde8e1030264650b072d015f43929e12bbfca7f903e7d802800000534420756e617661696c61626c653b20666c696768742f"
        "6e6574776f726b20636f6e74696e75650b502d56");
    auto packet = unpack_packet(bytes);
    ASSERT_TRUE(packet.is_ok()) << packet.error().to_string();
    std::string text(reinterpret_cast<const char*>(packet.value().payload().data()), packet.value().payload().size());
    EXPECT_EQ(text, "SD unavailable; flight/network continue");
    auto canonical = packet_id_from_wire(bytes);
    ASSERT_TRUE(canonical.is_ok());
    EXPECT_EQ(packet.value().packet_id(), canonical.value());
    auto repacked = pack_packet(packet.value());
    EXPECT_EQ(packet_id_from_wire(repacked).value(), canonical.value());
}

TEST(PacketIdentity, EndpointOrderAndDuplicatesDoNotChangeWireReceiptIdentity) {
    std::vector<DataEndpoint> endpoints{DataEndpoint(183), DataEndpoint(184), DataEndpoint(185)};
    const char* names[] = {"IDT_CANON_A", "IDT_CANON_B", "IDT_CANON_C"};
    for (size_t i = 0; i < 3; ++i) ensure_endpoint_id(endpoints[i].value, names[i]);
    DataType ty(183);
    if (!DataType::try_from_u32(183)) {
        auto r = config::register_data_type_id(ty, "IDT_CANON_VALUE",
                                               MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
                                               endpoints, ReliableMode::Ordered, 0);
        ASSERT_TRUE(r.is_ok()) << r.error().to_string();
    }
    const float v[] = {1.25f};
    auto reference = Packet::from_f32_slice(ty, v, endpoints, 123);
    ASSERT_TRUE(reference.is_ok()) << reference.error().to_string();
    const Packet& ref = reference.value();
    for (const auto& selection : {std::vector<DataEndpoint>{endpoints[2], endpoints[0], endpoints[1]},
                                  std::vector<DataEndpoint>{endpoints[1], endpoints[2], endpoints[0], endpoints[1]}}) {
        auto packet = Packet::new_with_nonce(ty, selection, ref.sender(), ref.timestamp(), ref.nonce(),
                                             SharedSlice<uint8_t>::copy_from(ref.payload()));
        ASSERT_TRUE(packet.is_ok()) << packet.error().to_string();
        auto wire = pack_packet(packet.value());
        EXPECT_EQ(packet.value().packet_id(), ref.packet_id());
        EXPECT_EQ(packet_id_from_wire(wire).value(), ref.packet_id());
        EXPECT_EQ(unpack_packet(wire).value().packet_id(), ref.packet_id());
    }
}

// --- tests/compact_sender_address.rs --------------------------------------

void register_sender_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        DataEndpoint target(180);
        ASSERT_TRUE(config::register_endpoint_id(target, "SENDER_API_TEST_TARGET", false).is_ok());
        std::vector<DataEndpoint> eps{target};
        ASSERT_TRUE(config::register_data_type_id(DataType(180), "SENDER_API_TEST_VALUE",
                                                  MessageElement::Static(8, MessageDataType::UInt8, MessageClass::Data),
                                                  eps, ReliableMode::None, 0)
                        .is_ok());
    });
}

Packet sender_packet(std::string_view sender) {
    register_sender_schema();
    std::vector<DataEndpoint> eps{DataEndpoint(180)};
    auto r = Packet::new_with_nonce(DataType(180), eps, sender, 200, 9,
                                    SharedSlice<uint8_t>::copy_from({1, 2, 3, 4, 5, 6, 7, 8}));
    EXPECT_TRUE(r.is_ok());
    return r.is_ok() ? r.value() : Packet();
}

TEST(CompactSenderAddress, PublicFunctionPreservesLiteralAndNumericAliasContract) {
    const std::pair<const char*, uint32_t> cases[] = {
        {"sender-api-alpha", 980'322'278u},
        {"sender-api-beta", 2'508'323'153u},
        {"", 1'266'620'901u},
        {"sensor-\xc2\xb5", 3'321'715'545u},
        {"@addr:0", 0u},
        {"@addr:17", 17u},
        {"@addr:00017", 17u},
        {"@addr:+17", 17u},
        {"@addr:4294967295", UINT32_MAX},
    };
    for (const auto& [name, expected] : cases) EXPECT_EQ(sender_address_u32(name), expected) << name;
}

TEST(CompactSenderAddress, PublicIdentityMatchesActualCanonicalHeaderAndAliasPacketId) {
    Packet named = sender_packet("sender-api-wire-contract");
    uint32_t compact = sender_address_u32(named.sender());
    EXPECT_EQ(compact, 1761355817u);  // upstream value
    Packet numeric = sender_packet("@addr:" + std::to_string(compact));
    auto named_wire = pack_packet(named);
    auto numeric_wire = pack_packet(numeric);
    EXPECT_EQ(peek_envelope(named_wire).value().source_address, compact);
    EXPECT_EQ(numeric.packet_id(), named.packet_id());
    EXPECT_EQ(to_vec(numeric_wire), to_vec(named_wire));
    for (const char* malformed : {"@addr:", "@addr:-1", "@addr:4294967296", "@addr: 17", "@addr:17 ", "@ADDR:17"}) {
        auto wire = pack_packet(sender_packet(malformed));
        EXPECT_EQ(peek_envelope(wire).value().source_address, sender_address_u32(malformed)) << malformed;
        EXPECT_NE(sender_address_u32(malformed), 0u) << malformed;
    }
}

// Upstream runs the producer in a child process so the parent never packs
// NAME before the checks. The canonical frame is pinned here instead (from
// upstream: `pack_packet(&packet(NAME))`), which keeps the same property:
// sender_address_u32 alone never teaches the wire address book a name.
// Std only, as upstream: sender names come from the hosted wire address book
// (embedded builds report `@addr:N`) and the hosted registry supports removal.
#if SEDSNET_FEATURE_STD
TEST(CompactSenderAddress, HelperDoesNotPopulateWireCacheButActualPackDoes) {
    constexpr std::string_view NAME = "sender-api-pure-cache-causal";
    register_sender_schema();
    auto wire = unhex("28b401b4c6add409b401c8010900000102030405060708db95387e");
    uint32_t actual_source = peek_envelope(wire).value().source_address;
    std::string unresolved = "@addr:" + std::to_string(actual_source);
    if (unpack_packet(wire).value().sender() == NAME) {
        // Only on a --gtest_repeat rerun: this test's own final pack already
        // taught the process-global address book the name.
        GTEST_SKIP() << "address book already learned NAME earlier in this process";
    }
    EXPECT_EQ(unpack_packet(wire).value().sender(), unresolved);
    EXPECT_EQ(sender_address_u32(NAME), actual_source);
    EXPECT_EQ(unpack_packet(wire).value().sender(), unresolved) << "pure helper must not learn a sender name";
    Packet named = sender_packet(NAME);
    EXPECT_EQ(named.packet_id(), 3295868323945817319ull);
    auto packed = pack_packet(named);
    EXPECT_EQ(hex(packed), hex(wire));
    EXPECT_EQ(unpack_packet(wire).value().sender(), NAME)
        << "packing is the actual cache-populating positive control";
}
#endif

// --- src/tests/sender_identity_match.rs (router-free part) ----------------

TEST(SenderIdentity, KnownCompactCollisionPair) {
    const char* a = "identity-collision-51666";
    const char* b = "identity-collision-117548";
    EXPECT_EQ(sender_address_u32(a), 2711038533u);
    EXPECT_EQ(sender_address_u32(a), sender_address_u32(b));
}

TEST(SenderIdentity, NumericAliasOnlyParsesCanonicalDecimal) {
    // The sources upstream rejects as identity aliases hash like any name
    // (never 0) unless they are a valid `@addr:<u32>`.
    for (const char* source : {"", "other-source", "@addr:", "@addr:-1", "@addr: 101", "@addr:101 ",
                               "@addr:4294967296", "@addr:abc", "@addr:unknown"}) {
        EXPECT_NE(sender_address_u32(source), 0u) << source;
    }
    EXPECT_EQ(sender_address_u32("@addr:+101"), 101u);
    EXPECT_EQ(sender_address_u32("@addr:101"), 101u);
    EXPECT_EQ(sender_address_u32("@addr:0"), 0u);
    std::string with_nul("identity-source\0", 16);
    EXPECT_NE(sender_address_u32(with_nul), sender_address_u32("identity-source"));
}

}  // namespace
