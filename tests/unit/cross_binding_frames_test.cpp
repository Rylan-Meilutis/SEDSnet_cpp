// Cross-binding golden data (tests/fixtures/cross_binding_vectors.txt):
// identity lines and the plaintext `frame` lines (XB_PLAIN).
#include <gtest/gtest.h>

#include <sstream>

#include "config.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

using namespace sedsnet;

namespace {

std::vector<std::vector<std::string>> vector_rows() {
    std::vector<std::vector<std::string>> rows;
    std::istringstream in(test::read_file(test::fixture_path("cross_binding_vectors.txt")));
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::vector<std::string> row;
        std::string w;
        while (ls >> w) row.push_back(w);
        rows.push_back(row);
    }
    return rows;
}

void register_vector_schema() {
    static bool done = false;
    if (done) return;
    done = true;
    DataEndpoint sink = DataEndpoint::identity("XB_SINK");
    for (const auto& row : vector_rows()) {
        if (row[0] == "endpoint") {
            ASSERT_TRUE(config::register_endpoint(row[1], false).is_ok());
        } else if (row[0] == "type") {
            auto policy = static_cast<E2eEncryptionPolicy>(std::stoi(row[3]));
            DataEndpoint eps[] = {sink};
            ASSERT_TRUE(config::register_data_type_with_description_and_e2e_encryption(
                            row[1], "", MessageElement::Static(std::stoul(row[2]), MessageDataType::UInt8,
                                                               MessageClass::Data),
                            eps, ReliableMode::None, 0, policy)
                            .is_ok());
        }
    }
}

}  // namespace

TEST(CrossBindingVectors, IdentityLines) {
    size_t checked = 0;
    for (const auto& row : vector_rows()) {
        if (row[0] != "identity") continue;
        uint32_t expected = static_cast<uint32_t>(std::stoul(row[3]));
        if (row[1] == "endpoint") {
            EXPECT_EQ(DataEndpoint::identity(row[2]).value, expected) << row[2];
        } else {
            EXPECT_EQ(DataType::identity(row[2]).value, expected) << row[2];
        }
        ++checked;
    }
    EXPECT_EQ(checked, 3u);
}

TEST(CrossBindingVectors, PlaintextFramesRoundTripByteForByte) {
    register_vector_schema();
    size_t checked = 0;
    for (const auto& row : vector_rows()) {
        if (row[0] != "frame" || row[1] != "XB_PLAIN") continue;
        auto frame = test::unhex(row[5]);
        auto packet = wire_format::unpack_packet(frame);
        ASSERT_TRUE(packet.is_ok()) << packet.error().to_string();
        EXPECT_EQ(packet->data_type(), DataType::named("XB_PLAIN"));
        EXPECT_EQ(packet->timestamp(), std::stoull(row[3]));
        EXPECT_EQ(test::hex(packet->payload()), row[4]);
        // A fresh process has not packed "XB_TX" yet: the sender is its numeric alias.
        EXPECT_EQ(packet::sender_address_u32(packet->sender()), packet::sender_address_u32("XB_TX"));
        ASSERT_TRUE(packet->reliable_origin().has_value());
        EXPECT_EQ(packet->reliable_origin()->epoch, 0x5EED);
        EXPECT_EQ(test::hex(wire_format::pack_packet(packet.value()).span()), row[5]);

        // Rebuild from the inputs alone.
        DataEndpoint eps[] = {DataEndpoint::named("XB_SINK")};
        auto rebuilt = Packet::new_with_nonce(DataType::named("XB_PLAIN"), eps, "XB_TX", std::stoull(row[3]), 0,
                                              SharedSlice<uint8_t>::from_vector(test::unhex(row[4])));
        ASSERT_TRUE(rebuilt.is_ok());
        rebuilt.value().set_reliable_origin(packet->reliable_origin());
        EXPECT_EQ(test::hex(wire_format::pack_packet(rebuilt.value()).span()), row[5]);
        EXPECT_EQ(wire_format::packet_id_from_wire(frame).value(), rebuilt->packet_id());
        ++checked;
    }
    EXPECT_EQ(checked, 1u);
}

#include "crypto.hpp"

TEST(CrossBindingVectors, SealedFramesMatchWithRegisteredKeys) {
    register_vector_schema();
    for (const auto& row : vector_rows()) {
        if (row[0] == "key") {
            auto key = test::unhex(row[2]);
            ASSERT_TRUE(crypto::register_software_key(static_cast<uint32_t>(std::stoul(row[1])), key).is_ok());
        }
    }
    size_t checked = 0;
    for (const auto& row : vector_rows()) {
        if (row[0] != "frame" || row[1] != "XB_SECRET") continue;
        auto frame = test::unhex(row[5]);
        auto packet = wire_format::unpack_packet(frame);
        ASSERT_TRUE(packet.is_ok()) << packet.error().to_string();
        EXPECT_EQ(test::hex(packet->payload()), row[4]);
        EXPECT_EQ(packet->timestamp(), std::stoull(row[3]));
        DataEndpoint eps[] = {DataEndpoint::named("XB_SINK")};
        auto rebuilt = Packet::new_with_nonce(DataType::named("XB_SECRET"), eps, "XB_TX", std::stoull(row[3]), 0,
                                              SharedSlice<uint8_t>::from_vector(test::unhex(row[4])));
        ASSERT_TRUE(rebuilt.is_ok());
        rebuilt.value().set_reliable_origin(packet->reliable_origin());
        auto sealed = wire_format::pack_routed_packet(
            rebuilt.value(), std::nullopt, std::nullopt, {},
            wire_format::E2eSealConfig{static_cast<uint32_t>(std::stoul(row[2]))});
        ASSERT_TRUE(sealed.is_ok()) << sealed.error().to_string();
        EXPECT_EQ(test::hex(sealed.value().span()), row[5]);
        EXPECT_EQ(wire_format::packet_id_from_wire(frame).value(), rebuilt->packet_id());
        ++checked;
    }
    EXPECT_EQ(checked, 2u);
    crypto::clear_software_keys();
}
