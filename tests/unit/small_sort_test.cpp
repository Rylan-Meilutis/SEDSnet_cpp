// Port of the tests in src/small_sort.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <string>

#include "small_sort.hpp"

using namespace sedsnet;

TEST(SmallSort, ComparatorSortMatchesStandardOrdering) {
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    std::vector<std::pair<uint8_t, uint16_t>> values;
    for (uint16_t i = 0; i < 300; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        values.emplace_back(static_cast<uint8_t>(seed % 9), i);
    }
    auto expected = values;
    std::sort(expected.begin(), expected.end(), [](auto& a, auto& b) { return b < a; });
    small_sort::heap_sort_by(std::span<std::pair<uint8_t, uint16_t>>(values), [](auto& a, auto& b) { return b < a; });
    EXPECT_EQ(values, expected);
}

TEST(SmallSort, EmbeddedSortMatchesStandardForRoutingLists) {
    for (size_t length : {0, 1, 2, 3, 7, 8, 13, 16, 31, 32, 255, 256, 1024}) {
        for (int pattern = 0; pattern < 5; ++pattern) {
            uint64_t seed = 0x123456789abcdefull;
            std::vector<uint64_t> values;
            for (size_t i = 0; i < length; ++i) {
                seed ^= seed << 13;
                seed ^= seed >> 7;
                seed ^= seed << 17;
                switch (pattern) {
                    case 0: values.push_back(i); break;
                    case 1: values.push_back(length - i); break;
                    case 2: values.push_back(seed % 7); break;
                    case 3: values.push_back(i % 2 == 0 ? UINT64_MAX : 0); break;
                    default: values.push_back(seed);
                }
            }
            auto expected = values;
            std::sort(expected.begin(), expected.end());
            small_sort::heap_sort(std::span<uint64_t>(values));
            EXPECT_EQ(values, expected) << "length=" << length << ", pattern=" << pattern;
        }
    }
}

TEST(SmallSort, StringHeapSortMatchesValues) {
    const char* words[] = {"", "a", "aa", "A", "é", "λ", "z", "same"};
    for (size_t length : {0, 1, 2, 3, 7, 8, 16, 64, 255, 1024}) {
        std::vector<std::string> values;
        for (size_t index = 0; index < length; ++index) values.push_back(words[(index * 7 + length) % 8]);
        values.push_back(std::string("a\0b", 3));
        auto expected = values;
        std::sort(expected.begin(), expected.end());
        small_sort::heap_sort(std::span<std::string>(values));
        EXPECT_EQ(values, expected);
    }
}
