// Checks the Rust `size_of` values the port charges in place of C++ sizes
// (small_payload.hpp `rust_layout`, router/rust_sizes.hpp) against values
// measured with rustc 1.99.1 on upstream 6b8f12a for aarch64-apple-darwin.
// Not an upstream test. The 32-bit values are pinned by static_asserts in
// router/rust_sizes.hpp and were checked by compiling for Cortex-M4.
#include <gtest/gtest.h>

#include <utility>

#include "router/rust_sizes.hpp"
#include "small_payload.hpp"

using namespace sedsnet;

namespace {

// `size_of::<SmallPayload<K>>()`: without compact-packet-store, and with it
// for `std` and for `--no-default-features --features embedded`.
constexpr std::pair<size_t, size_t> PLAIN[] = {{0, 16}, {1, 16}, {2, 16}, {3, 16}, {4, 16}, {5, 16}, {6, 16}, {7, 16}, {8, 24}, {9, 24}, {10, 24}, {11, 24}, {12, 24}, {13, 24}, {14, 24}, {15, 24}, {16, 24}, {17, 24}, {18, 24}, {19, 24}, {20, 24}, {21, 24}, {22, 24}, {23, 32}, {24, 32}, {25, 32}, {26, 32}, {27, 32}, {28, 32}, {29, 32}, {30, 32}, {31, 40}, {32, 40}, {33, 40}, {34, 40}, {35, 40}, {36, 40}, {37, 40}, {38, 40}, {39, 48}, {40, 48}, {41, 48}, {42, 48}, {43, 48}, {44, 48}, {45, 48}, {46, 48}, {47, 56}, {48, 56}, {49, 56}, {50, 56}, {51, 56}, {52, 56}, {53, 56}, {54, 56}, {55, 64}, {56, 64}, {57, 64}, {58, 64}, {59, 64}, {60, 64}, {61, 64}, {62, 64}, {63, 72}, {64, 72}, {65, 72}, {66, 72}, {67, 72}, {68, 72}, {69, 72}, {70, 72}, {71, 80}, {72, 80}, {73, 80}, {74, 80}, {75, 80}, {76, 80}, {77, 80}, {78, 80}, {79, 88}, {100, 104}, {127, 136}, {128, 136}, {129, 136}, {200, 208}, {254, 256}, {255, 264}, {256, 264}, {300, 304}};
constexpr std::pair<size_t, size_t> MANAGED_STD[] = {{0, 80}, {1, 80}, {2, 80}, {3, 80}, {4, 80}, {5, 80}, {6, 80}, {7, 80}, {8, 80}, {9, 80}, {10, 80}, {11, 80}, {12, 80}, {13, 80}, {14, 80}, {15, 80}, {16, 80}, {17, 80}, {18, 80}, {19, 80}, {20, 80}, {21, 80}, {22, 80}, {23, 80}, {24, 80}, {25, 80}, {26, 80}, {27, 80}, {28, 80}, {29, 80}, {30, 80}, {31, 80}, {32, 80}, {33, 80}, {34, 80}, {35, 80}, {36, 80}, {37, 80}, {38, 80}, {39, 80}, {40, 80}, {41, 80}, {42, 80}, {43, 80}, {44, 80}, {45, 80}, {46, 80}, {47, 80}, {48, 80}, {49, 80}, {50, 80}, {51, 80}, {52, 80}, {53, 80}, {54, 80}, {55, 80}, {56, 80}, {57, 80}, {58, 80}, {59, 80}, {60, 80}, {61, 80}, {62, 80}, {63, 80}, {64, 80}, {65, 80}, {66, 80}, {67, 80}, {68, 80}, {69, 80}, {70, 80}, {71, 88}, {72, 88}, {73, 88}, {74, 88}, {75, 88}, {76, 88}, {77, 88}, {78, 88}, {79, 88}, {100, 104}, {127, 136}, {128, 136}, {129, 136}, {200, 208}, {254, 264}, {255, 264}, {256, 264}, {300, 304}};
constexpr std::pair<size_t, size_t> MANAGED_NOSTD[] = {{0, 64}, {1, 64}, {2, 64}, {3, 64}, {4, 64}, {5, 64}, {6, 64}, {7, 64}, {8, 64}, {9, 64}, {10, 64}, {11, 64}, {12, 64}, {13, 64}, {14, 64}, {15, 64}, {16, 64}, {17, 64}, {18, 64}, {19, 64}, {20, 64}, {21, 64}, {22, 64}, {23, 64}, {24, 64}, {25, 64}, {26, 64}, {27, 64}, {28, 64}, {29, 64}, {30, 64}, {31, 64}, {32, 64}, {33, 64}, {34, 64}, {35, 64}, {36, 64}, {37, 64}, {38, 64}, {39, 64}, {40, 64}, {41, 64}, {42, 64}, {43, 64}, {44, 64}, {45, 64}, {46, 64}, {47, 64}, {48, 64}, {49, 64}, {50, 64}, {51, 64}, {52, 64}, {53, 64}, {54, 64}, {55, 72}, {56, 72}, {57, 72}, {58, 72}, {59, 72}, {60, 72}, {61, 72}, {62, 72}, {63, 72}, {64, 72}, {65, 72}, {66, 72}, {67, 72}, {68, 72}, {69, 72}, {70, 80}, {71, 80}, {72, 80}, {73, 80}, {74, 80}, {75, 80}, {76, 80}, {77, 80}, {78, 88}, {79, 88}, {100, 104}, {127, 136}, {128, 136}, {129, 136}, {200, 208}, {254, 264}, {255, 264}, {256, 264}, {300, 304}};
// `size_of::<StandardSmallPayload>()` without compact-packet-store, by
// `MAX_STACK_PAYLOAD`.
constexpr std::pair<size_t, size_t> STANDARD_PLAIN[] = {{1, 24},  {2, 24},   {4, 24},   {8, 24},   {16, 32},  {32, 40},
                                                        {48, 40}, {64, 72},  {128, 136}, {200, 136}, {255, 136}, {300, 264}};

}  // namespace

TEST(RustLayout, SmallPayloadSizesMatchRustc64) {
    if (sizeof(void*) != 8) GTEST_SKIP() << "tables are for 64-bit targets";
    for (auto [k, size] : PLAIN) EXPECT_EQ(rust_layout::small_payload_plain(k), size) << "K=" << k;
#if SEDSNET_FEATURE_STD
    for (auto [k, size] : MANAGED_STD) EXPECT_EQ(rust_layout::small_payload_managed(k), size) << "K=" << k;
#else
    for (auto [k, size] : MANAGED_NOSTD) EXPECT_EQ(rust_layout::small_payload_managed(k), size) << "K=" << k;
#endif
}

TEST(RustLayout, StandardSmallPayloadSizesMatchRustc64) {
    if (sizeof(void*) != 8) GTEST_SKIP() << "tables are for 64-bit targets";
    for (auto [n, size] : STANDARD_PLAIN) EXPECT_EQ(rust_layout::standard_small_payload_plain(n), size) << "N=" << n;
}

TEST(RustLayout, RouterSizesMatchRustc64) {
    if (sizeof(void*) != 8 || config::STACK_PAYLOAD_SIZE != 64) GTEST_SKIP() << "measured for 64-bit, default payload";
    namespace rs = router::rust_size;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE && SEDSNET_FEATURE_STD
    constexpr size_t packet = 168;
#else
    constexpr size_t packet = 160;
#endif
    EXPECT_EQ(rs::PACKET, packet);
    EXPECT_EQ(rs::ROUTER_RX_ITEM, packet + 24);
    EXPECT_EQ(rs::TX_QUEUED, packet + 48);
    EXPECT_EQ(rs::TX_QUEUED_USIZE, packet + 56);
    EXPECT_EQ(rs::ROUTER_TX_ITEM_CLAIM, packet + 32);
#if SEDSNET_FEATURE_STD
    EXPECT_EQ(rs::END_TO_END_RELIABLE_SENT, packet + 64);
    EXPECT_EQ(rs::LOCAL_SERVICES_STATE, 200u);
#else
    EXPECT_EQ(rs::END_TO_END_RELIABLE_SENT, 208u);
    EXPECT_EQ(rs::LOCAL_SERVICES_STATE, 184u);
#endif
}
