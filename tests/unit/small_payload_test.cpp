// Port of the tests in src/small_payload.rs and src/endpoint_list.rs.
#include <gtest/gtest.h>

#include "endpoint_list.hpp"
#include "small_payload.hpp"

using namespace sedsnet;

// Not ported: altered_inline_length_cannot_expose_uninitialized_bytes -- a
// #[should_panic] guard against Rust `MaybeUninit` reads after the test
// rewrites the public `Inline { len }` enum field; the C++ inline length is a
// private member and the inline buffer is value-initialised, so there is no
// field to corrupt and no uninitialised byte to expose.

TEST(SmallPayload, FromArcReusesLargePayloadAllocation) {
    std::vector<uint8_t> big(65, 0x5a);
    SharedSlice<uint8_t> original = SharedSlice<uint8_t>::from_vector(big);
    SharedSlice<uint8_t> retained = original;
    auto payload = SmallPayload<64>::from_arc(original);
    ASSERT_FALSE(payload.is_inline());
    ASSERT_NE(payload.heap(), nullptr);
    EXPECT_TRUE(payload.heap()->ptr_eq(retained));
}

TEST(SmallPayload, FromArcKeepsSmallPayloadInline) {
    auto payload = SmallPayload<64>::from_arc(SharedSlice<uint8_t>::copy_from({1, 2, 3}));
    EXPECT_TRUE(payload.is_inline());
    EXPECT_EQ(payload.as_slice().size(), 3u);
}

template <size_t N>
void check_costs() {
    for (size_t len : {size_t{0}, size_t{1}, N, N + 1, size_t{257}}) {
        std::vector<uint8_t> bytes(len, 0x7c);
        auto payload = SmallPayload<N>::make(bytes);
        size_t expected = payload.is_inline() ? len : len + 2 * sizeof(void*);
        EXPECT_EQ(payload.byte_cost_saturated(), expected);
        EXPECT_EQ(payload.byte_cost(), expected);
        EXPECT_TRUE(std::equal(bytes.begin(), bytes.end(), payload.as_slice().begin(), payload.as_slice().end()));
    }
}

TEST(SmallPayload, CanonicalSmallPayloadCostPreservesInlineAndHeapBoundaries) {
    check_costs<0>();
    check_costs<1>();
    check_costs<8>();
    check_costs<128>();
}

TEST(SmallPayload, LargeInlineConfigurationSpillsLengthsNotRepresentableByU8) {
    std::vector<uint8_t> bytes(256, 9);
    auto payload = SmallPayload<512>::make(bytes);
    EXPECT_FALSE(payload.is_inline());
}

TEST(SmallPayload, StandardLayoutMatchesUpstream) {
    EXPECT_EQ(config::STANDARD_INLINE_CAPACITY, 64u);
    std::vector<uint8_t> bytes(65, 1);
    auto heap = config::StandardSmallPayload::make(bytes);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    // `SmallPayload<64>` with the `Managed` variant (measured upstream:
    // 80 / 72 / 68 bytes on 64-bit std / 64-bit no_std / 32-bit), and the
    // `SmallPayload` heap cost (`len + size_of::<Arc<[u8]>>()`).
#if SEDSNET_FEATURE_STD
    EXPECT_EQ(config::STANDARD_SMALL_PAYLOAD_BYTES, sizeof(void*) == 8 ? 80u : 68u);
#else
    EXPECT_EQ(config::STANDARD_SMALL_PAYLOAD_BYTES, sizeof(void*) == 8 ? 72u : 68u);
#endif
    EXPECT_EQ(heap.byte_cost(), 65 + 2 * sizeof(void*));
#else
    EXPECT_EQ(config::STANDARD_SMALL_PAYLOAD_BYTES, sizeof(void*) == 8 ? 72u : 68u);
    EXPECT_EQ(heap.byte_cost(), config::STANDARD_SMALL_PAYLOAD_BYTES + 65);
#endif
    auto inl = config::StandardSmallPayload::make(std::span<const uint8_t>(bytes).first(64));
    EXPECT_EQ(inl.byte_cost(), 64u);
}

namespace {
std::vector<uint32_t> list(std::vector<uint32_t> values) {
    std::vector<DataEndpoint> eps;
    for (uint32_t v : values) eps.push_back(DataEndpoint(v));
    std::vector<uint32_t> out;
    for (DataEndpoint ep : EndpointList::sorted_unique(eps)) out.push_back(ep.value);
    return out;
}
}  // namespace

TEST(EndpointList, SortsAndDedupsInlineAndSpilledLists) {
    EXPECT_EQ(list({}), std::vector<uint32_t>{});
    EXPECT_EQ(list({7}), std::vector<uint32_t>{7});
    EXPECT_EQ(list({9, 3, 9, 3}), (std::vector<uint32_t>{3, 9}));
    EXPECT_EQ(list({5, 1, 4, 1, 3, 2, 5, 9}), (std::vector<uint32_t>{1, 2, 3, 4, 5, 9}));
    std::vector<uint32_t> expected;
    for (uint32_t i = 0; i < 20; ++i) expected.push_back(19 - i);
    std::vector<uint32_t> input = expected;
    input.insert(input.end(), expected.begin(), expected.end());
    std::reverse(expected.begin(), expected.end());
    EXPECT_EQ(list(input), expected);
}

TEST(EndpointList, CollectedKeepsOrderAndDuplicates) {
    auto collected = [](std::vector<uint32_t> values) {
        std::vector<DataEndpoint> eps;
        for (uint32_t v : values) eps.push_back(DataEndpoint(v));
        std::vector<uint32_t> out;
        for (DataEndpoint ep : EndpointList::collected(eps)) out.push_back(ep.value);
        return out;
    };
    EXPECT_EQ(collected({}), std::vector<uint32_t>{});
    EXPECT_EQ(collected({9, 3, 9}), (std::vector<uint32_t>{9, 3, 9}));
    EXPECT_EQ(collected({5, 1, 4, 1, 3, 2}), (std::vector<uint32_t>{5, 1, 4, 1, 3, 2}));
}
