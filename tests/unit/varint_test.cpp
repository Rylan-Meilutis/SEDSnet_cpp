// Port of the tests in src/varint.rs.
#include <gtest/gtest.h>

#include "varint.hpp"

using namespace sedsnet;

namespace {

std::vector<uint8_t> encoded(uint64_t value) {
    std::vector<uint8_t> out;
    while (true) {
        uint8_t byte = static_cast<uint8_t>(value % 128);
        value /= 128;
        out.push_back(byte | (value != 0 ? 128 : 0));
        if (value == 0) return out;
    }
}

using Reader = Result<uint64_t> (*)(std::span<const uint8_t>, size_t&);
const Reader kReaders[] = {&varint::read_u64, &varint::read_u64_32};

void roundtrip(uint64_t value) {
    std::vector<uint8_t> bytes{0x55};
    auto e = encoded(value);
    bytes.insert(bytes.end(), e.begin(), e.end());
    size_t end = bytes.size();
    bytes.push_back(0xaa);
    for (Reader read : kReaders) {
        size_t offset = 1;
        auto r = read(bytes, offset);
        ASSERT_TRUE(r.is_ok());
        ASSERT_EQ(r.value(), value);
        ASSERT_EQ(offset, end);
        ASSERT_EQ(bytes[offset], 0xaa);
    }
}

}  // namespace

TEST(Varint, ScalarIdsFullWidthTimestampsAndBitBoundariesRoundtrip) {
    for (uint64_t value = 0; value <= 65536; ++value) roundtrip(value);
    for (int bit = 0; bit < 64; ++bit) {
        uint64_t value = 1ull << bit;
        for (uint64_t neighbor : {value - 1, value, value == UINT64_MAX ? value : value + 1}) roundtrip(neighbor);
    }
    roundtrip(UINT64_MAX);
    uint64_t random = 0x7812cdaa691f002bull;
    for (int i = 0; i < 100000; ++i) {
        random = random * 6364136223846793005ull + 1;
        roundtrip(random);
    }
}

TEST(Varint, TruncatedAndOverflowingValuesNeverWrapOrReadPastInput) {
    for (Reader read : kReaders) {
        for (size_t size = 0; size < 10; ++size) {
            std::vector<uint8_t> bytes(size, 0x80);
            size_t offset = 0;
            auto r = read(bytes, offset);
            ASSERT_TRUE(r.is_err());
            EXPECT_EQ(r.error(), TelemetryError::Unpack("short read"));
            EXPECT_EQ(offset, size);
        }
        for (int last = 2; last <= 255; ++last) {
            std::vector<uint8_t> bytes(9, 0xff);
            bytes.push_back(static_cast<uint8_t>(last));
            bytes.push_back(0x55);
            size_t offset = 0;
            EXPECT_TRUE(read(bytes, offset).is_err()) << "overflow byte " << last;
            EXPECT_EQ(offset, 10u);
        }
        std::vector<uint8_t> bytes(9, 0x80);
        bytes.push_back(0);
        size_t offset = 0;
        EXPECT_EQ(read(bytes, offset).value(), 0u);
    }
}
