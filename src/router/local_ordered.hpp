// Port of the types of src/router/local_ordered.rs: claim and local group
// unwinding for locally ordered side delivery. Bodies (including both
// `Drop`s) are in router/local_ordered.cpp.
#pragma once

#include <optional>
#include <span>
#include <utility>

#include "router/common.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// `ClaimUnwind<'a>`.
struct ClaimUnwind {
    const Router* router = nullptr;
    std::optional<TxClaim> claim;
    bool armed = false;
    bool cancel_original = false;

    ClaimUnwind(const Router* r, std::optional<TxClaim> c, bool a, bool cancel)
        : router(r), claim(c), armed(a), cancel_original(cancel) {}
    ClaimUnwind(ClaimUnwind&& o) noexcept
        : router(std::exchange(o.router, nullptr)), claim(o.claim), armed(o.armed), cancel_original(o.cancel_original) {}
    ClaimUnwind(const ClaimUnwind&) = delete;
    ClaimUnwind& operator=(const ClaimUnwind&) = delete;
    ClaimUnwind& operator=(ClaimUnwind&&) = delete;
    /// `Drop`.
    ~ClaimUnwind();
};

/// `LocalGroupUnwind<'a>`.
struct LocalGroupUnwind {
    const Router* router = nullptr;
    std::span<const std::pair<RouterTxItem, TxClaim>> work;
    bool armed = false;

    LocalGroupUnwind(const Router* r, std::span<const std::pair<RouterTxItem, TxClaim>> w, bool a)
        : router(r), work(w), armed(a) {}
    LocalGroupUnwind(LocalGroupUnwind&& o) noexcept : router(std::exchange(o.router, nullptr)), work(o.work), armed(o.armed) {}
    LocalGroupUnwind(const LocalGroupUnwind&) = delete;
    LocalGroupUnwind& operator=(const LocalGroupUnwind&) = delete;
    LocalGroupUnwind& operator=(LocalGroupUnwind&&) = delete;
    /// `Drop`.
    ~LocalGroupUnwind();
};

}  // namespace sedsnet::router
