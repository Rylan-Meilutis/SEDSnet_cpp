// Port of the tests in src/crc32.rs (the frame interop test lives with the
// wire format tests).
#include <gtest/gtest.h>

#include <mutex>

#include "crc32.hpp"

using namespace sedsnet;

namespace {

uint32_t reference(uint32_t crc, std::span<const uint8_t> data) {
    uint32_t state = ~crc;
    for (uint8_t byte : data) {
        state ^= byte;
        for (int i = 0; i < 8; ++i) state = (state >> 1) ^ (0xEDB88320u & (0u - (state & 1)));
    }
    return ~state;
}

thread_local size_t g_hook_calls = 0;
uint32_t reference_hook(uint32_t crc, const uint8_t* data, size_t len) {
    g_hook_calls += 1;
    return reference(crc, len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(data, len));
}

std::mutex g_hook_lock;

std::vector<std::vector<uint8_t>> buffers() {
    uint64_t seed = 0x2545F4914F6CDD1Dull;
    auto next = [&]() {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return static_cast<uint8_t>(seed);
    };
    std::vector<std::vector<uint8_t>> out;
    std::vector<size_t> lens{0, 1, 2, 3, 4, 5, 6, 7, 8, 63, 64, 1500};
    for (size_t len : lens) {
        std::vector<uint8_t> b;
        for (size_t i = 0; i < len; ++i) b.push_back(next());
        out.push_back(b);
    }
    for (int k = 0; k < 200; ++k) {
        size_t len = static_cast<size_t>(next()) * 7 % 1600;
        std::vector<uint8_t> b;
        for (size_t i = 0; i < len; ++i) b.push_back(next());
        out.push_back(b);
    }
    return out;
}

std::span<const uint8_t> bytes_of(const char* s) { return {reinterpret_cast<const uint8_t*>(s), std::strlen(s)}; }

}  // namespace

TEST(Crc32, ParametersMatchIeeeCheckValue) {
    std::lock_guard<std::mutex> guard(g_hook_lock);
    EXPECT_EQ(crc32::crc32_software(bytes_of("123456789")), 0xCBF43926u);
    EXPECT_EQ(reference(0, bytes_of("123456789")), 0xCBF43926u);
    EXPECT_EQ(crc32::crc32_software({}), 0u);
}

TEST(Crc32, InstalledReferenceCrcMatchesSoftwareOnBoundariesAndRandomBuffers) {
    std::lock_guard<std::mutex> guard(g_hook_lock);
    auto bufs = buffers();
    std::vector<uint32_t> software;
    for (const auto& b : bufs) software.push_back(crc32::crc32_software(b));
    crc32::set_crc32_fn(&reference_hook);
    size_t before = g_hook_calls;
    for (size_t i = 0; i < bufs.size(); ++i) {
        const auto& buf = bufs[i];
        EXPECT_EQ(crc32::crc32(buf), software[i]) << "one-shot, len " << buf.size();
        std::vector<size_t> splits;
        if (buf.size() <= 16) {
            for (size_t s = 0; s <= buf.size(); ++s) splits.push_back(s);
        } else {
            splits = {0, 1, 3, buf.size() / 2, buf.size() - 1, buf.size()};
        }
        for (size_t split : splits) {
            crc32::Crc32 crc;
            crc.update(std::span<const uint8_t>(buf).first(split));
            crc.update(std::span<const uint8_t>(buf).subspan(split));
            EXPECT_EQ(crc.finalize(), software[i]) << "split " << split << " of " << buf.size();
        }
    }
    EXPECT_GT(g_hook_calls, before);
    crc32::set_crc32_fn(nullptr);
    for (size_t i = 0; i < bufs.size(); ++i) EXPECT_EQ(crc32::crc32(bufs[i]), software[i]);
}
