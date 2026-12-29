// Shared helpers for the tx group's router tests (upstream src/tests/mod.rs
// and src/tests/timeout_tests.rs helpers), group-local.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../unit/test_support.hpp"
#include "lib.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet::test::tx {

using router::Clock;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;

/// `StepClock`: steps forward by `step` ms on each `now_ms()` call, starting
/// from `start` (returns the current time, then advances; wraps in u64).
class StepClock final : public Clock {
public:
    StepClock(uint64_t start, uint64_t step) : t_(start), step_(step) {}
    uint64_t now_ms() const override { return t_.fetch_add(step_, std::memory_order_relaxed); }

    /// `new_box`.
    static std::unique_ptr<Clock> new_box(uint64_t start, uint64_t step) {
        return std::make_unique<StepClock>(start, step);
    }
    /// `new_default_box`: pinned at zero.
    static std::unique_ptr<Clock> new_default_box() { return new_box(0, 0); }

private:
    mutable std::atomic<uint64_t> t_;
    uint64_t step_;
};

/// `Box::new(|| value)` / `Box::new(move || clock.load())`.
template <class F>
std::unique_ptr<Clock> fn_clock(F f) {
    return router::make_fn_clock(std::move(f));
}

/// `test_payload_len_for`.
inline size_t test_payload_len_for(DataType ty) {
    const MessageElement element = message_meta(ty).element;
    if (element.is_static()) return get_needed_message_size(ty);
    switch (get_data_type(ty)) {
        case MessageDataType::String:
            return config::STATIC_STRING_LENGTH;
        case MessageDataType::Binary:
            return config::STATIC_HEX_LENGTH;
        default:
            break;
    }
    size_t w = 0;
    switch (get_data_type(ty)) {
        case MessageDataType::UInt8:
        case MessageDataType::Int8:
        case MessageDataType::Bool:
            w = 1;
            break;
        case MessageDataType::UInt16:
        case MessageDataType::Int16:
            w = 2;
            break;
        case MessageDataType::UInt32:
        case MessageDataType::Int32:
        case MessageDataType::Float32:
            w = 4;
            break;
        case MessageDataType::UInt64:
        case MessageDataType::Int64:
        case MessageDataType::Float64:
            w = 8;
            break;
        case MessageDataType::UInt128:
        case MessageDataType::Int128:
            w = 16;
            break;
        case MessageDataType::String:
        case MessageDataType::Binary:
            w = 1;
            break;
        case MessageDataType::NoData:
            w = 0;
            break;
    }
    const size_t elems = std::max<size_t>(config::get_message_meta(ty).element.into(), 1);
    return w * elems;
}

/// `get_handler`: counts packets seen on `SD_CARD`.
inline EndpointHandler get_handler(std::shared_ptr<std::atomic<size_t>> rx_count) {
    return EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"), [rx_count](const Packet&) -> Result<void> {
        rx_count->fetch_add(1);
        return Ok();
    });
}

/// `packed_frame_type`.
inline std::optional<DataType> packed_frame_type(std::span<const uint8_t> bytes) {
    auto env = wire_format::peek_envelope(bytes);
    if (env.is_err()) return std::nullopt;
    return env.value().ty;
}

/// `handle_errors`: `result` must be a `HandlerError`.
inline void handle_errors(const Result<void>& result) {
    ASSERT_TRUE(result.is_err()) << "Expected router.send to return Err due to handler failure";
    EXPECT_EQ(result.error().kind(), TelemetryError::Kind::HandlerError)
        << "Expected TelemetryError::HandlerError, got " << result.error().to_string();
}

/// `std::sync::Barrier`.
class Barrier {
public:
    explicit Barrier(size_t n) : n_(n) {}
    void wait() {
        std::unique_lock<std::mutex> lk(m_);
        const size_t gen = gen_;
        if (++count_ == n_) {
            count_ = 0;
            ++gen_;
            cv_.notify_all();
            return;
        }
        cv_.wait(lk, [&] { return gen != gen_; });
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t n_;
    size_t count_ = 0;
    size_t gen_ = 0;
};

/// `Arc::<[u8]>::from(bytes)`.
inline sedsnet::SharedSlice<uint8_t> bytes_of(std::initializer_list<uint8_t> bytes) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes.begin(), bytes.size()));
}
inline sedsnet::SharedSlice<uint8_t> bytes_of(const std::vector<uint8_t>& bytes) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes));
}

/// Upstream `Router::send_reliable_to_side` (`#[cfg(test)]` in
/// router/reliable_tx.rs): admit the side, then send with the default
/// egress service.
inline Result<void> send_reliable_to_side(const Router& r, router::RouterSideId side, router::RouterItem data,
                                          bool relayed) {
    bool admitted = false;
    SEDS_TRY_ASSIGN(router::SideTxAdmission admission, r.admit_side_tx(side));
    return r.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                         router::EgressService{});
}

}  // namespace sedsnet::test::tx
