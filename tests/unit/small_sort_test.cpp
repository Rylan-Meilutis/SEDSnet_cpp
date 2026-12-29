// Port of upstream src/small_sort.rs (tests and string_heap_equivalence).
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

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

// Upstream mod string_heap_equivalence.
namespace {

std::vector<std::string> string_samples(size_t length) {
    const std::string_view words[] = {"", "a", "aa", "A", "\xc3\xa9", "\xce\xbb", std::string_view("a\0b", 3), "z", "same"};
    constexpr size_t kWords = sizeof(words) / sizeof(words[0]);
    std::vector<std::string> out;
    for (size_t index = 0; index < length; ++index) {
        std::string_view word = words[(index * 7 + length) % kWords];
        std::string value;
        value.reserve(word.size() + (index % 2 == 0 ? 4096 : 0));
        value.append(word);
        out.push_back(std::move(value));
    }
    return out;
}

// `(s.as_ptr(), s.len(), s.capacity())`. A short std::string keeps its bytes
// inside the object (SSO), so its buffer address moves with the object and
// is not an allocation; it is recorded as address 0.
std::vector<std::tuple<uintptr_t, size_t, size_t>> string_allocations(const std::vector<std::string>& values) {
    std::vector<std::tuple<uintptr_t, size_t, size_t>> out;
    for (const auto& s : values) {
        auto data = reinterpret_cast<uintptr_t>(s.data());
        auto object = reinterpret_cast<uintptr_t>(&s);
        bool inline_buffer = data >= object && data < object + sizeof(std::string);
        out.emplace_back(inline_buffer ? 0 : data, s.size(), s.capacity());
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

TEST(SmallSort, StringHeapSortLargeTiesEmptyUnicodeAndCapacitiesMatchValues) {
    for (size_t length : {0, 1, 2, 3, 7, 8, 16, 64, 255, 1024}) {
        auto values = string_samples(length);
        auto expected = values;
        std::sort(expected.begin(), expected.end());
        auto allocations = string_allocations(values);
        small_sort::heap_sort(std::span<std::string>(values));
        EXPECT_EQ(values, expected);
        EXPECT_EQ(string_allocations(values), allocations)
            << "sort moves owners without duplicating/dropping allocations";
        values.erase(std::unique(values.begin(), values.end()), values.end());
        expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
        EXPECT_EQ(values, expected);
        // Equal-value allocation choice is intentionally not asserted.
    }
}

TEST(SmallSort, BorrowedStringHeapSortMatchesLexicalDedupValues) {
    for (size_t length : {0, 1, 2, 7, 16, 255, 1024}) {
        auto owners = string_samples(length);
        std::vector<std::string_view> values(owners.begin(), owners.end());
        auto expected = values;
        std::sort(expected.begin(), expected.end());
        small_sort::heap_sort(std::span<std::string_view>(values));
        EXPECT_EQ(values, expected);
        values.erase(std::unique(values.begin(), values.end()), values.end());
        expected.erase(std::unique(expected.begin(), expected.end()), expected.end());
        EXPECT_EQ(values, expected);
    }
}
