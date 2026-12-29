// Port of upstream src/wide_div.rs (its tests module).
#include <gtest/gtest.h>

#include "wide_div.hpp"

using namespace sedsnet;

TEST(WideDiv, DivWideMatches128BitDivision) {
    const uint64_t values[] = {0, 1, 2, 999, 1000000000, UINT32_MAX, 1ull << 63, UINT64_MAX - 1, UINT64_MAX};
    for (uint64_t d : {1ull, 2ull, 3ull, 1000ull, 1000000000ull, (1ull << 63) + 5, UINT64_MAX}) {
        for (uint64_t hi : values) {
            for (uint64_t lo : values) {
                auto got = wide_div::div_wide(hi, lo, d);
                if (hi >= d) {
                    EXPECT_FALSE(got.has_value());
                    continue;
                }
#if defined(__SIZEOF_INT128__)
                unsigned __int128 n = (static_cast<unsigned __int128>(hi) << 64) | lo;
                ASSERT_TRUE(got.has_value());
                EXPECT_EQ(got->first, static_cast<uint64_t>(n / d)) << hi << " " << lo << " " << d;
                EXPECT_EQ(got->second, static_cast<uint64_t>(n % d));
#endif
            }
        }
    }
    EXPECT_FALSE(wide_div::div_wide(0, 5, 0).has_value());
}
