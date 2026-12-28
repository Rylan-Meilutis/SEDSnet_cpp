// Shared vocabulary of the router port (src/router.rs and src/router/**).
//
// Not an upstream file: it holds the few router.rs items every other router
// header needs (`RouterSideId`, the `RouterSideOptions` re-export) plus the
// C++ helpers the router headers share, so the per-file headers can be
// included in dependency order by router.hpp without cycles.
//
// Include "router.hpp", never an individual router/*.hpp header: the type
// headers are not self-sufficient (several refer to each other) and
// router.hpp includes them in the one order that compiles.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "../config.hpp"
#include "dyn_fn.hpp"
#include "error.hpp"
#include "lock.hpp"
#include "routing_config.hpp"
#include "shared_bytes.hpp"
#include "shared_slice.hpp"
#include "vec_deque.hpp"

namespace sedsnet::router {

class Router;
struct RouterInner;

/// `RouterSideId` (router.rs): logical side index (CAN, UART, RADIO, etc.).
using RouterSideId = size_t;

/// `pub use crate::routing_config::SideOptions as RouterSideOptions`.
using RouterSideOptions = routing_config::SideOptions;

/// `crate::SharedBytes` (= `crate::shared_bytes::SharedBytes`): the router's
/// queued wire bytes. Rust `Arc<[u8]>` is spelled `sedsnet::SharedBytes`.
using SharedBytes = sedsnet::shared_bytes::SharedBytes;

/// `Box<T>` with Rust value semantics: owning, nullable (so it also stands
/// for `Option<Box<T>>`), deep-copied by copy (`Box: Clone` when `T: Clone`)
/// and compared by pointee (`Box: PartialEq`). Used for boxed fields of
/// `#[derive(Clone)]` router types; plain `std::unique_ptr` is used where
/// the Rust owner is never cloned, and `peer_record::PeerMap` for
/// `OrdMap<String, Box<T>>` peer indexes.
template <class T>
class Box {
public:
    Box() = default;
    Box(std::nullptr_t) {}  // NOLINT(google-explicit-constructor)
    explicit Box(T value) : p_(std::make_unique<T>(std::move(value))) {}
    explicit Box(std::unique_ptr<T> owned) : p_(std::move(owned)) {}
    /// `Box::new`.
    static Box make(T value) { return Box(std::move(value)); }

    Box(const Box& other) : p_(other.p_ ? std::make_unique<T>(*other.p_) : nullptr) {}
    Box& operator=(const Box& other) {
        if (this != &other) p_ = other.p_ ? std::make_unique<T>(*other.p_) : nullptr;
        return *this;
    }
    Box(Box&&) noexcept = default;
    Box& operator=(Box&&) noexcept = default;

    explicit operator bool() const { return p_ != nullptr; }
    T* get() const { return p_.get(); }
    T& operator*() const { return *p_; }
    T* operator->() const { return p_.get(); }
    void reset() { p_.reset(); }
    std::unique_ptr<T> into_unique() && { return std::move(p_); }

    friend bool operator==(const Box& a, const Box& b)
        requires requires(const T& x) { x == x; }
    {
        if (!a.p_ || !b.p_) return !a.p_ && !b.p_;
        return *a.p_ == *b.p_;
    }

private:
    std::unique_ptr<T> p_;
};

/// `Result<T, E>` for router APIs whose error is not `TelemetryError`
/// (`TryManagedBatchError`, `PrepareTargetedPacketError`, `(TelemetryError,
/// usize)`, ...). `Expected<void, E>` is `Result<(), E>`.
template <class T, class E>
class [[nodiscard]] Expected {
public:
    static Expected ok(T value) { return Expected(std::in_place_index<0>, std::move(value)); }
    static Expected err(E error) { return Expected(std::in_place_index<1>, std::move(error)); }

    bool is_ok() const { return v_.index() == 0; }
    bool is_err() const { return v_.index() == 1; }
    T& value() & { return std::get<0>(v_); }
    const T& value() const& { return std::get<0>(v_); }
    T&& value() && { return std::get<0>(std::move(v_)); }
    E& error() & { return std::get<1>(v_); }
    const E& error() const& { return std::get<1>(v_); }
    E&& error() && { return std::get<1>(std::move(v_)); }

private:
    template <size_t I, class V>
    Expected(std::in_place_index_t<I> tag, V&& v) : v_(tag, std::forward<V>(v)) {}
    std::variant<T, E> v_;
};

template <class E>
class [[nodiscard]] Expected<void, E> {
public:
    static Expected ok() { return Expected(); }
    static Expected err(E error) {
        Expected out;
        out.e_.emplace(std::move(error));
        return out;
    }

    bool is_ok() const { return !e_.has_value(); }
    bool is_err() const { return e_.has_value(); }
    E& error() & { return *e_; }
    const E& error() const& { return *e_; }
    E&& error() && { return std::move(*e_); }

private:
    std::optional<E> e_;
};

/// `usize::saturating_add` and friends, for the byte accounting.
constexpr size_t sat_add(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }
constexpr size_t sat_sub(size_t a, size_t b) { return a > b ? a - b : 0; }
constexpr size_t sat_mul(size_t a, size_t b) { return (a != 0 && b > SIZE_MAX / a) ? SIZE_MAX : a * b; }
constexpr uint64_t sat_add_u64(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
constexpr uint64_t sat_sub_u64(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }
constexpr uint64_t sat_mul_u64(uint64_t a, uint64_t b) { return (a != 0 && b > UINT64_MAX / a) ? UINT64_MAX : a * b; }

}  // namespace sedsnet::router
