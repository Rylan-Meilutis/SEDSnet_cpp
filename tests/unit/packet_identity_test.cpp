// Port of upstream tests/packet_identity.rs and the router-free assertion of
// src/tests/sender_identity_match.rs. (tests/compact_sender_address.rs is
// ported whole in tests/alloc/compact_sender_address_test.cpp, with its
// counting allocator.)
//
// Fixed registry IDs: upstream runs each integration test file in its own
// process. Here every test shares one process, so the ID-canonicalisation
// test uses endpoints 183..185 / type 183 (any IDs prove the property).
#include <gtest/gtest.h>

#include <cstdint>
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
using sedsnet::test::unhex;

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
