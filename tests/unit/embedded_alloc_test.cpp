// Port of upstream src/embedded_alloc.rs behaviour (no upstream test): with
// SEDSNET_EMBEDDED_ALLOCATOR the library's global operator new/delete go to
// telemetryMalloc / telemetryFree with upstream's header-word alignment
// scheme. Built only when the option is on (for example an embedded host
// build with -DSEDSNET_EMBEDDED_ALLOCATOR=ON); this file then provides the
// two hooks for the whole test program, as a board would.
#if SEDSNET_EMBEDDED_ALLOCATOR

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <vector>

namespace {
size_t g_mallocs = 0;
size_t g_frees = 0;
size_t g_last_size = 0;
bool g_fail = false;
}  // namespace

extern "C" void* telemetryMalloc(size_t size) {
    if (g_fail) return nullptr;
    ++g_mallocs;
    g_last_size = size;
    return std::malloc(size);
}

extern "C" void telemetryFree(void* ptr) {
    if (ptr != nullptr) ++g_frees;
    std::free(ptr);
}

TEST(EmbeddedAlloc, NewGoesThroughTelemetryMallocWithHeader) {
    const size_t before = g_mallocs;
    auto* p = new uint32_t[10];
    EXPECT_EQ(g_mallocs, before + 1);
    // size + align (at least a word) + header word, as TelemetryAlloc::alloc.
    EXPECT_EQ(g_last_size, 10 * sizeof(uint32_t) + __STDCPP_DEFAULT_NEW_ALIGNMENT__ + sizeof(size_t));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % __STDCPP_DEFAULT_NEW_ALIGNMENT__, 0u);
    const size_t frees = g_frees;
    delete[] p;
    EXPECT_EQ(g_frees, frees + 1);
}

TEST(EmbeddedAlloc, OverAlignedAndContainers) {
    struct alignas(64) Wide {
        uint8_t b[64];
    };
    auto w = std::make_unique<Wide>();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(w.get()) % 64, 0u);
    EXPECT_EQ(g_last_size, sizeof(Wide) + 64 + sizeof(size_t));
    std::vector<uint64_t> v(1000, 7);
    EXPECT_EQ(v[999], 7u);
}

TEST(EmbeddedAlloc, NothrowReturnsNullWhenTheBoardHeapFails) {
    g_fail = true;
    void* p = ::operator new(128, std::nothrow);
    void* q = ::operator new(128, std::align_val_t(32), std::nothrow);
    g_fail = false;
    EXPECT_EQ(p, nullptr);
    EXPECT_EQ(q, nullptr);
    // Overflowing requests fail without calling telemetryMalloc.
    const size_t before = g_mallocs;
    EXPECT_EQ(::operator new(SIZE_MAX - 4, std::nothrow), nullptr);
    EXPECT_EQ(g_mallocs, before);
}

TEST(EmbeddedAllocDeathTest, InfallibleNewPanicsOnFailure) {
    EXPECT_DEATH(
        {
            g_fail = true;
            void* p = ::operator new(64);
            (void)p;
        },
        "sedsnet panic: memory allocation failed");
}

#endif  // SEDSNET_EMBEDDED_ALLOCATOR
