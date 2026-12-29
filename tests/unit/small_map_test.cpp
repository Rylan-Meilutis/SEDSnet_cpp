// Port of upstream src/small_map.rs tests, run against SmallMap / SmallSet
// on every build (upstream runs them on std test builds).
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "small_map.hpp"

namespace {

using sedsnet::SmallMap;
using sedsnet::SmallSet;

template <class A, class B>
bool same_entries(const A& a, const B& b) {
    if (a.size() != b.size()) return false;
    auto ia = a.begin();
    for (auto ib = b.begin(); ib != b.end(); ++ib, ++ia) {
        if (ia->first != ib->first || ia->second != ib->second) return false;
    }
    auto ra = a.rbegin();
    for (auto rb = b.rbegin(); rb != b.rend(); ++rb, ++ra) {
        if (ra->first != rb->first || ra->second != rb->second) return false;
    }
    return true;
}

TEST(SmallMap, RandomizedBtreeEquivalence) {
    SmallMap<uint32_t, uint64_t> a;
    std::map<uint32_t, uint64_t> b;
    uint64_t seed = 123456789u;
    for (uint64_t step = 0; step < 100000; ++step) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        const uint32_t key = static_cast<uint32_t>(seed % 1024);
        const uint64_t value = step;
        switch (seed % 7) {
            case 0: {
                auto ra = a.insert_or_assign(key, value);
                auto rb = b.insert_or_assign(key, value);
                ASSERT_EQ(ra.second, rb.second);
                break;
            }
            case 1:
                ASSERT_EQ(a.erase(key), b.erase(key));
                break;
            case 2: {
                auto fa = a.find(key);
                auto fb = b.find(key);
                ASSERT_EQ(fa == a.end(), fb == b.end());
                if (fb != b.end()) ASSERT_EQ(fa->second, fb->second);
                break;
            }
            case 3:
                a[key] += 1;
                b[key] += 1;
                break;
            case 4: {
                auto ra = a.try_emplace(key, value);
                if (!ra.second) ra.first->second += 5;
                auto rb = b.try_emplace(key, value);
                if (!rb.second) rb.first->second += 5;
                break;
            }
            case 5: {
                auto pred = [](auto& e) {
                    e.second += 1;
                    return e.first % 5 == 0;
                };
                ASSERT_EQ(sedsnet::erase_if(a, pred), std::erase_if(b, pred));
                break;
            }
            default:
                if (!b.empty()) {
                    ASSERT_FALSE(a.empty());
                    ASSERT_EQ(a.begin()->first, b.begin()->first);
                    ASSERT_EQ(a.begin()->second, b.begin()->second);
                    a.erase(a.begin());
                    b.erase(b.begin());
                } else {
                    ASSERT_TRUE(a.empty());
                }
                break;
        }
        ASSERT_TRUE(same_entries(a, b));
        auto la = a.lower_bound(key);
        auto lb = b.lower_bound(key);
        ASSERT_EQ(la - a.begin(), std::distance(b.begin(), lb));
        auto ua = a.upper_bound(key);
        auto ub = b.upper_bound(key);
        ASSERT_EQ(ua - a.begin(), std::distance(b.begin(), ub));
    }
    SmallMap<uint32_t, uint64_t> copy = a;
    EXPECT_TRUE(copy == a);
    EXPECT_TRUE(same_entries(copy, b));
}

TEST(SmallMap, EntryLazinessKeyRetentionAndBorrow) {
    SmallMap<std::string, int, std::less<>> m;
    m.insert_or_assign(std::string("hello"), 1);
    // `entry(k).or_insert_with(..)` on a present key: nothing is built and
    // the stored key and value are kept.
    struct MustNotBuild {
        operator int() const {
            ADD_FAILURE() << "must not evaluate";
            return 0;
        }
    };
    auto r = m.try_emplace(std::string("hello"), MustNotBuild{});
    EXPECT_FALSE(r.second);
    EXPECT_EQ(r.first->first, "hello");
    EXPECT_EQ(m.at(std::string_view("hello")), 1);
    m.find(std::string_view("hello"))->second += 1;
    EXPECT_EQ(m.find(std::string_view("hello"))->second, 2);
    // Non-trivially-copyable keys are relocated through the per-type move.
    for (int i = 0; i < 64; ++i) m.insert_or_assign("k" + std::to_string(i), i);
    for (int i = 0; i < 64; i += 2) EXPECT_EQ(m.erase("k" + std::to_string(i)), 1u);
    EXPECT_EQ(m.size(), 33u);
    std::vector<std::string> keys;
    for (const auto& [k, v] : m) keys.push_back(k);
    EXPECT_TRUE(std::is_sorted(keys.begin(), keys.end()));
    EXPECT_EQ(m.erase(std::string_view("hello")), 1u);
    sedsnet::erase_if(m, [](const auto&) { return true; });
    EXPECT_TRUE(m.empty());
    EXPECT_EQ(m.begin(), m.end());
}

TEST(SmallMap, NoValueLeaks) {
    auto counter = std::make_shared<int>(0);
    struct Count {
        std::shared_ptr<int> c;
        explicit Count(std::shared_ptr<int> c) : c(std::move(c)) {}
        Count(Count&&) = default;
        Count& operator=(Count&&) = default;
        ~Count() {
            if (c) ++*c;
        }
    };
    {
        SmallMap<int, Count> m;
        for (int i = 0; i < 256; ++i) m.try_emplace(i, counter);
        sedsnet::erase_if(m, [](const auto& e) { return e.first % 2 != 0; });
        EXPECT_EQ(*counter, 128);
        m.clear();
        EXPECT_EQ(*counter, 256);
    }
    EXPECT_EQ(*counter, 256);
}

TEST(SmallSet, MatchesStdSet) {
    SmallSet<uint64_t> a;
    std::set<uint64_t> b;
    uint64_t seed = 42;
    for (int step = 0; step < 20000; ++step) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        const uint64_t v = seed % 300;
        if (seed % 3 == 0) {
            ASSERT_EQ(a.erase(v), b.erase(v));
        } else {
            ASSERT_EQ(a.insert(v).second, b.insert(v).second);
        }
        ASSERT_EQ(a.count(v), b.count(v));
        ASSERT_TRUE(std::equal(a.begin(), a.end(), b.begin(), b.end()));
    }
}

}  // namespace
