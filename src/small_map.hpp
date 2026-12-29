// Port of src/small_map.rs: the compact ordered map/set upstream's embedded
// no_std build uses for every crate-internal ordered table (`crate::OrdMap` /
// `crate::OrdSet`), and the `OrdMap` / `OrdSet` aliases themselves.
//
// Upstream keeps `BTreeMap` / `BTreeSet` on std builds and switches to one
// sorted-`Vec` implementation when `embedded` is on without `std`, because
// B-tree code monomorphized per key/value pair costs a lot of flash. The port
// does the same: `OrdMap` / `OrdSet` are `std::map` / `std::set` on hosted
// builds and `SmallMap` / `SmallSet` on no-std embedded builds. Both iterate
// in ascending key order, so behaviour is identical.
//
// The C++ side goes one step further than the Rust `Vec`: the storage,
// growth and shifting code is not a template at all (`SortedVecBase`, in
// small_map.cpp). Element moves are plain `memmove` for trivially copyable
// types and one small per-type relocation function otherwise, so each new
// key/value pair adds only its comparisons, constructors and destructors.
//
// Unlike `std::map`, inserting or erasing invalidates iterators, pointers and
// references into the table (as with upstream's `Vec`); code that uses
// `OrdMap` must not keep them across a mutation of the same table.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <new>
#include <set>
#include <type_traits>
#include <utility>

#include "platform.hpp"

// Upstream's tests also run on the embedded tables; define
// SEDSNET_SMALL_MAP=1 to do the same on a hosted build.
#ifndef SEDSNET_SMALL_MAP
#if SEDSNET_FEATURE_EMBEDDED && !SEDSNET_FEATURE_STD
#define SEDSNET_SMALL_MAP 1
#else
#define SEDSNET_SMALL_MAP 0
#endif
#endif

namespace sedsnet {

namespace small_map_detail {
/// Moves one element from `src` into the uninitialised slot `dst` and
/// destroys `src`.
using RelocFn = void (*)(void* dst, void* src);

template <class T>
void relocate_one(void* dst, void* src) {
    T* s = static_cast<T*>(src);
    ::new (dst) T(std::move(*s));
    s->~T();
}

template <class T>
constexpr RelocFn reloc_for() {
    if constexpr (std::is_trivially_copyable_v<T>) {
        return nullptr;
    } else {
        return &relocate_one<T>;
    }
}
}  // namespace small_map_detail

/// Type-independent storage of a sorted vector: one contiguous allocation
/// that grows like Rust's `Vec` (doubling, `MIN_NON_ZERO_CAP` floor) and is
/// released when the table becomes empty.
class SortedVecBase {
public:
    size_t size() const { return len_; }
    bool empty() const { return len_ == 0; }

protected:
    SortedVecBase() = default;
    SortedVecBase(SortedVecBase&& o) noexcept : data_(o.data_), len_(o.len_), cap_(o.cap_) {
        o.data_ = nullptr;
        o.len_ = 0;
        o.cap_ = 0;
    }
    void swap_base(SortedVecBase& o) noexcept {
        std::swap(data_, o.data_);
        std::swap(len_, o.len_);
        std::swap(cap_, o.cap_);
    }

    /// Opens an uninitialised slot at `index` (shifting later elements up,
    /// growing when full) and returns it; `len_` already counts it.
    void* open_gap(size_t index, size_t elem, small_map_detail::RelocFn reloc);
    /// Closes the (already destroyed) slot at `index`; frees the buffer when
    /// the table becomes empty.
    void close_gap(size_t index, size_t elem, small_map_detail::RelocFn reloc);
    /// Removes `count` (already destroyed) slots starting at `index`.
    void close_gaps(size_t index, size_t count, size_t elem, small_map_detail::RelocFn reloc);
    /// Sets the length to `len` (the slots past it are already destroyed);
    /// frees the buffer when it becomes zero.
    void truncate_destroyed(size_t len);
    /// Allocates exactly `cap` slots for an empty table (clone).
    void allocate_exact(size_t cap, size_t elem);
    /// Frees the buffer (elements must already be destroyed).
    void release();

    void* data_ = nullptr;
    uint32_t len_ = 0;
    uint32_t cap_ = 0;
};

/// Sorted vector of `T` ordered by `KeyOf(T)` under `Cmp`; the shared body
/// of `SmallMap` and `SmallSet`.
template <class T, class Key, class KeyOf, class Cmp>
class SortedVec : public SortedVecBase {
public:
    using value_type = T;
    using size_type = size_t;
    using iterator = T*;
    using const_iterator = const T*;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    using key_compare = Cmp;

    static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);

    SortedVec() = default;
    ~SortedVec() { clear(); }
    SortedVec(const SortedVec& o) : SortedVecBase() { copy_from(o); }
    SortedVec(SortedVec&& o) noexcept = default;
    SortedVec& operator=(const SortedVec& o) {
        if (this != &o) {
            clear();
            copy_from(o);
        }
        return *this;
    }
    SortedVec& operator=(SortedVec&& o) noexcept {
        if (this != &o) {
            clear();
            swap_base(o);
        }
        return *this;
    }
    void swap(SortedVec& o) noexcept { swap_base(o); }
    friend void swap(SortedVec& a, SortedVec& b) noexcept { a.swap(b); }

    iterator begin() { return static_cast<T*>(data_); }
    iterator end() { return begin() + len_; }
    const_iterator begin() const { return static_cast<const T*>(data_); }
    const_iterator end() const { return begin() + len_; }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }
    reverse_iterator rbegin() { return reverse_iterator(end()); }
    reverse_iterator rend() { return reverse_iterator(begin()); }
    const_reverse_iterator rbegin() const { return const_reverse_iterator(end()); }
    const_reverse_iterator rend() const { return const_reverse_iterator(begin()); }

    void clear() {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (T* p = begin(), *e = end(); p != e; ++p) p->~T();
        }
        release();
    }

    template <class Q = Key>
    iterator lower_bound(const Q& key) {
        return begin() + lower_index(key);
    }
    template <class Q = Key>
    const_iterator lower_bound(const Q& key) const {
        return begin() + lower_index(key);
    }
    template <class Q = Key>
    iterator upper_bound(const Q& key) {
        return begin() + upper_index(key);
    }
    template <class Q = Key>
    const_iterator upper_bound(const Q& key) const {
        return begin() + upper_index(key);
    }
    template <class Q = Key>
    iterator find(const Q& key) {
        const size_t i = lower_index(key);
        return (i < len_ && !Cmp{}(key, KeyOf{}(begin()[i]))) ? begin() + i : end();
    }
    template <class Q = Key>
    const_iterator find(const Q& key) const {
        return const_cast<SortedVec*>(this)->find(key);
    }
    template <class Q = Key>
    size_t count(const Q& key) const {
        return find(key) != end() ? 1 : 0;
    }
    template <class Q = Key>
    bool contains(const Q& key) const {
        return find(key) != end();
    }

    iterator erase(const_iterator pos) {
        const size_t i = static_cast<size_t>(pos - begin());
        begin()[i].~T();
        close_gap(i, sizeof(T), small_map_detail::reloc_for<T>());
        return begin() + i;
    }
    iterator erase(iterator pos) { return erase(const_iterator(pos)); }
    iterator erase(const_iterator first, const_iterator last) {
        const size_t i = static_cast<size_t>(first - begin());
        const size_t n = static_cast<size_t>(last - first);
        if (n == 0) return begin() + i;
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (T* p = begin() + i, *e = p + n; p != e; ++p) p->~T();
        }
        close_gaps(i, n, sizeof(T), small_map_detail::reloc_for<T>());
        return begin() + i;
    }
    template <class Q = Key>
    size_t erase(const Q& key) {
        const_iterator it = find(key);
        if (it == end()) return 0;
        erase(it);
        return 1;
    }

    /// `retain(|e| !pred(e))`: removed entries are destroyed in order, kept
    /// ones slide down; frees the buffer when nothing is left.
    template <class Pred>
    size_t erase_if(Pred pred) {
        T* out = begin();
        T* const e = end();
        for (T* p = begin(); p != e; ++p) {
            if (pred(*p)) {
                p->~T();
            } else {
                if (out != p) {
                    ::new (static_cast<void*>(out)) T(std::move(*p));
                    p->~T();
                }
                ++out;
            }
        }
        const size_t kept = static_cast<size_t>(out - begin());
        const size_t removed = len_ - kept;
        truncate_destroyed(kept);
        return removed;
    }

    friend bool operator==(const SortedVec& a, const SortedVec& b) {
        if (a.len_ != b.len_) return false;
        for (size_t i = 0; i < a.len_; ++i) {
            if (!(a.begin()[i] == b.begin()[i])) return false;
        }
        return true;
    }
    friend bool operator!=(const SortedVec& a, const SortedVec& b) { return !(a == b); }

protected:
    template <class Q = Key>
    size_t lower_index(const Q& key) const {
        size_t lo = 0, hi = len_;
        const T* d = begin();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (Cmp{}(KeyOf{}(d[mid]), key)) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }
    template <class Q = Key>
    size_t upper_index(const Q& key) const {
        size_t lo = 0, hi = len_;
        const T* d = begin();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (Cmp{}(key, KeyOf{}(d[mid]))) {
                hi = mid;
            } else {
                lo = mid + 1;
            }
        }
        return lo;
    }
    bool found_at(size_t i, const Key& key) const { return i < len_ && !Cmp{}(key, KeyOf{}(begin()[i])); }

    /// Constructs a `T` from `args` in a new slot at `index`.
    template <class... Args>
    T* emplace_at(size_t index, Args&&... args) {
        void* slot = open_gap(index, sizeof(T), small_map_detail::reloc_for<T>());
        return ::new (slot) T(std::forward<Args>(args)...);
    }

private:
    void copy_from(const SortedVec& o) {
        if (o.len_ == 0) return;
        allocate_exact(o.len_, sizeof(T));
        T* d = begin();
        for (const T* p = o.begin(), *e = o.end(); p != e; ++p) {
            ::new (d + len_) T(*p);
            ++len_;
        }
    }
};

namespace small_map_detail {
struct MapKeyOf {
    template <class P>
    const auto& operator()(const P& p) const {
        return p.first;
    }
};
struct SetKeyOf {
    template <class T>
    const T& operator()(const T& v) const {
        return v;
    }
};
}  // namespace small_map_detail

/// `SmallMap<K, V>`: the `std::map` subset the port uses, over a sorted
/// vector of `std::pair<K, V>`.
template <class K, class V, class Cmp = std::less<K>>
class SmallMap : public SortedVec<std::pair<K, V>, K, small_map_detail::MapKeyOf, Cmp> {
    using Base = SortedVec<std::pair<K, V>, K, small_map_detail::MapKeyOf, Cmp>;

public:
    using key_type = K;
    using mapped_type = V;
    using typename Base::const_iterator;
    using typename Base::iterator;
    using typename Base::value_type;

    SmallMap() = default;
    SmallMap(std::initializer_list<value_type> init) {
        for (const value_type& v : init) insert(v);
    }
    template <class It>
    SmallMap(It first, It last) {
        insert(first, last);
    }

    template <class... Args>
    std::pair<iterator, bool> try_emplace(const K& key, Args&&... args) {
        const size_t i = this->lower_index(key);
        if (this->found_at(i, key)) return {this->begin() + i, false};
        return {this->emplace_at(i, std::piecewise_construct, std::forward_as_tuple(key),
                                 std::forward_as_tuple(std::forward<Args>(args)...)),
                true};
    }
    template <class... Args>
    std::pair<iterator, bool> try_emplace(K&& key, Args&&... args) {
        const size_t i = this->lower_index(key);
        if (this->found_at(i, key)) return {this->begin() + i, false};
        return {this->emplace_at(i, std::piecewise_construct, std::forward_as_tuple(std::move(key)),
                                 std::forward_as_tuple(std::forward<Args>(args)...)),
                true};
    }
    template <class M>
    std::pair<iterator, bool> insert_or_assign(const K& key, M&& value) {
        auto r = try_emplace(key, std::forward<M>(value));
        if (!r.second) r.first->second = std::forward<M>(value);
        return r;
    }
    template <class M>
    std::pair<iterator, bool> insert_or_assign(K&& key, M&& value) {
        const size_t i = this->lower_index(key);
        if (this->found_at(i, key)) {
            this->begin()[i].second = std::forward<M>(value);
            return {this->begin() + i, false};
        }
        return {this->emplace_at(i, std::move(key), std::forward<M>(value)), true};
    }
    std::pair<iterator, bool> insert(const value_type& v) { return try_emplace(v.first, v.second); }
    std::pair<iterator, bool> insert(value_type&& v) { return try_emplace(std::move(v.first), std::move(v.second)); }
    iterator insert(const_iterator, const value_type& v) { return insert(v).first; }
    iterator insert(const_iterator, value_type&& v) { return insert(std::move(v)).first; }
    template <class It>
    void insert(It first, It last) {
        for (; first != last; ++first) insert(value_type(*first));
    }
    template <class... Args>
    std::pair<iterator, bool> emplace(Args&&... args) {
        value_type v(std::forward<Args>(args)...);
        return insert(std::move(v));
    }

    V& operator[](const K& key) { return try_emplace(key).first->second; }
    V& operator[](K&& key) { return try_emplace(std::move(key)).first->second; }
    template <class Q = K>
    V& at(const Q& key) {
        iterator it = this->find(key);
        if (it == this->end()) SEDSNET_PANIC("SmallMap::at: missing key");
        return it->second;
    }
    template <class Q = K>
    const V& at(const Q& key) const {
        return const_cast<SmallMap*>(this)->at(key);
    }
};

/// `SmallSet<T>`: the `std::set` subset the port uses, over a sorted vector.
template <class T, class Cmp = std::less<T>>
class SmallSet : public SortedVec<T, T, small_map_detail::SetKeyOf, Cmp> {
    using Base = SortedVec<T, T, small_map_detail::SetKeyOf, Cmp>;

public:
    using key_type = T;
    using typename Base::const_iterator;
    using typename Base::iterator;

    SmallSet() = default;
    SmallSet(std::initializer_list<T> init) {
        for (const T& v : init) insert(v);
    }
    template <class It>
    SmallSet(It first, It last) {
        insert(first, last);
    }

    // Set elements are keys: expose them read-only, as std::set does.
    const_iterator begin() const { return Base::begin(); }
    const_iterator end() const { return Base::end(); }

    std::pair<const_iterator, bool> insert(const T& v) {
        const size_t i = this->lower_index(v);
        if (this->found_at(i, v)) return {Base::begin() + i, false};
        return {this->emplace_at(i, v), true};
    }
    std::pair<const_iterator, bool> insert(T&& v) {
        const size_t i = this->lower_index(v);
        if (this->found_at(i, v)) return {Base::begin() + i, false};
        return {this->emplace_at(i, std::move(v)), true};
    }
    const_iterator insert(const_iterator, const T& v) { return insert(v).first; }
    template <class It>
    void insert(It first, It last) {
        for (; first != last; ++first) insert(T(*first));
    }
    template <class... Args>
    std::pair<const_iterator, bool> emplace(Args&&... args) {
        return insert(T(std::forward<Args>(args)...));
    }
};

#if SEDSNET_SMALL_MAP
template <class K, class V, class Cmp = std::less<K>>
using OrdMap = SmallMap<K, V, Cmp>;
template <class T, class Cmp = std::less<T>>
using OrdSet = SmallSet<T, Cmp>;
#else
template <class K, class V, class Cmp = std::less<K>>
using OrdMap = std::map<K, V, Cmp>;
template <class T, class Cmp = std::less<T>>
using OrdSet = std::set<T, Cmp>;
#endif

/// `retain` with the predicate negated, for `OrdMap` / `OrdSet` (and the
/// `std` containers they alias on hosted builds); returns the number of
/// removed entries.
template <class T, class Key, class KeyOf, class Cmp, class Pred>
size_t erase_if(SortedVec<T, Key, KeyOf, Cmp>& table, Pred pred) {
    return table.erase_if(pred);
}

}  // namespace sedsnet
