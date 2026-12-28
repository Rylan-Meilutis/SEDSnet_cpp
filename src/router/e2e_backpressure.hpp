// Port of the types of src/router/e2e_backpressure.rs: end-to-end child
// claim unwinding and parent send leases. Bodies (including both `Drop`s)
// are in router/e2e_backpressure.cpp.
#pragma once

#include <cstdint>
#include <utility>

#include "router/common.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// `ChildUnwind<'a>`: restores an end-to-end child claim unless disarmed.
struct ChildUnwind {
    const Router* router = nullptr;
    TxClaim claim;
    bool armed = false;

    ChildUnwind(const Router* r, TxClaim c, bool a) : router(r), claim(c), armed(a) {}
    ChildUnwind(ChildUnwind&& o) noexcept : router(std::exchange(o.router, nullptr)), claim(o.claim), armed(o.armed) {}
    ChildUnwind(const ChildUnwind&) = delete;
    ChildUnwind& operator=(const ChildUnwind&) = delete;
    ChildUnwind& operator=(ChildUnwind&&) = delete;
    /// `Drop`.
    ~ChildUnwind();
};

/// `ParentLease<'a>`: an end-to-end parent leased for one send.
struct ParentLease {
    const Router* router = nullptr;
    uint64_t id = 0;

    ParentLease(const Router* r, uint64_t i) : router(r), id(i) {}
    ParentLease(ParentLease&& o) noexcept : router(std::exchange(o.router, nullptr)), id(o.id) {}
    ParentLease(const ParentLease&) = delete;
    ParentLease& operator=(const ParentLease&) = delete;
    ParentLease& operator=(ParentLease&&) = delete;
    /// `Drop`.
    ~ParentLease();
};

}  // namespace sedsnet::router
