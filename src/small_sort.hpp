// Port of src/small_sort.rs: constant-scratch sorting for routing IDs.
//
// Host builds use the standard unstable sort; embedded builds use the
// allocation-free heapsort. Both give the same order for a total order;
// only the arrangement of equal elements may differ (as upstream).
#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <span>
#include <utility>

namespace sedsnet::small_sort {

/// `heap_sort_by`: `less(a, b)` is `compare(a, b) == Less`.
template <class T, class Less>
void heap_sort_by(std::span<T> values, Less less) {
    auto sift = [&](size_t root, size_t end) {
        while (root < end / 2) {
            size_t child = root * 2 + 1;
            if (child + 1 < end && less(values[child], values[child + 1])) child += 1;
            if (!less(values[root], values[child])) break;
            std::swap(values[root], values[child]);
            root = child;
        }
    };
    size_t len = values.size();
    for (size_t root = len / 2; root-- > 0;) sift(root, len);
    for (size_t end = len; end-- > 1;) {
        std::swap(values[0], values[end]);
        sift(0, end);
    }
}

/// `heap_sort`.
template <class T>
void heap_sort(std::span<T> values) {
    heap_sort_by(values, std::less<T>());
}

/// `sort`.
template <class T>
void sort(std::span<T> values) {
#if SEDSNET_FEATURE_EMBEDDED
    heap_sort(values);
#else
    std::sort(values.begin(), values.end());
#endif
}

/// `sort_by` with a strict-weak-order `less` predicate.
template <class T, class Less>
void sort_by(std::span<T> values, Less less) {
#if SEDSNET_FEATURE_EMBEDDED
    heap_sort_by(values, less);
#else
    std::sort(values.begin(), values.end(), less);
#endif
}

}  // namespace sedsnet::small_sort
