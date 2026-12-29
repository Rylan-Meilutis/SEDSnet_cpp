// Port check (no upstream file): the native-endian reads behind the C API's
// big-endian logging path, and the little-endian wire helpers, checked for
// both host byte orders independently of the build machine's.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

#include "macros.hpp"

using namespace sedsnet;

TEST(Endian, WriteLeIsHostIndependent) {
    uint8_t out[16] = {};
    write_le<uint32_t>(0x11223344u, out);
    EXPECT_EQ(out[0], 0x44);
    EXPECT_EQ(out[3], 0x11);
    write_le<uint16_t>(0xA1B2, out);
    EXPECT_EQ(out[0], 0xB2);
    EXPECT_EQ(out[1], 0xA1);
    write_le<u128>(u128{0x0102030405060708ull, 0x1112131415161718ull}, out);
    EXPECT_EQ(out[0], 0x08);
    EXPECT_EQ(out[7], 0x01);
    EXPECT_EQ(out[8], 0x18);
    EXPECT_EQ(out[15], 0x11);
    write_le<float>(1.0f, out);  // 0x3f800000
    EXPECT_EQ(out[0], 0x00);
    EXPECT_EQ(out[3], 0x3f);
    EXPECT_EQ(read_le<uint32_t>(out), 0x3f800000u);
    const uint8_t in[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_EQ(read_le<uint64_t>(in), 0x0807060504030201ull);
    EXPECT_EQ(read_le<int16_t>(in), 0x0201);
}

TEST(Endian, ReadNativeScalarsAreMemoryCopies) {
    const uint32_t v = 0xDEADBEEFu;
    uint8_t mem[4];
    std::memcpy(mem, &v, 4);
    EXPECT_EQ((read_native<uint32_t, false>(mem)), v);
    EXPECT_EQ((read_native<uint32_t, true>(mem)), v);
    const double d = -2.5;
    uint8_t dm[8];
    std::memcpy(dm, &d, 8);
    EXPECT_EQ(read_native<double>(dm), d);
}

TEST(Endian, ReadNative128FollowsHostHalfOrder) {
    // A u128 in native memory: halves in the host's order, each half itself
    // a native u64.
    const uint64_t lo = 0x0102030405060708ull, hi = 0xA1A2A3A4A5A6A7A8ull;
    uint8_t little[16], big[16];
    std::memcpy(little, &lo, 8);
    std::memcpy(little + 8, &hi, 8);
    std::memcpy(big, &hi, 8);
    std::memcpy(big + 8, &lo, 8);
    EXPECT_EQ((read_native<u128, false>(little)), (u128{lo, hi}));
    EXPECT_EQ((read_native<u128, true>(big)), (u128{lo, hi}));
    const i128 neg = read_native<i128, false>(little);
    EXPECT_EQ(neg.lo, lo);
    EXPECT_EQ(static_cast<uint64_t>(neg.hi), hi);
    EXPECT_EQ((read_native<i128, true>(big)).hi, static_cast<int64_t>(hi));
}
