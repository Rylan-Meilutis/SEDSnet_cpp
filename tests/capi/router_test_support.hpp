// Shared callbacks and fixtures for the router-group C API tests (upstream
// src/c_api/tests.rs helpers: TestClock, pkt_counter_cb, PackedTxState, ...).
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "sedsnet.h"
#include "c_api/router_handle.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet::capi_test {

/// `status_from_result_code(SedsResult::SedsOk)` / `SedsErr` (upstream's
/// generic error is 1, not the header's SEDS_ERR).
inline constexpr int32_t RUST_OK = 0;
inline constexpr int32_t RUST_ERR = 1;

inline int32_t status(const TelemetryError& e) { return static_cast<int32_t>(e.to_error_code()); }

/// `TestClock`.
class TestClock final : public router::Clock {
public:
    explicit TestClock(std::shared_ptr<std::atomic<uint64_t>> now) : now_(std::move(now)) {}
    uint64_t now_ms() const override { return now_->load(); }

private:
    std::shared_ptr<std::atomic<uint64_t>> now_;
};

/// `Box::into_raw(Box::new(SedsRouter { inner: Arc::from(router) }))`; free
/// with `seds_router_free`.
inline SedsRouter* wrap(std::shared_ptr<router::Router> r) { return new SedsRouter{std::move(r)}; }

/// A router with `handlers` and a `TestClock` at `now`.
inline SedsRouter* router_with_clock(std::vector<router::EndpointHandler> handlers,
                                     std::shared_ptr<std::atomic<uint64_t>> now) {
    return wrap(router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                               std::make_unique<TestClock>(std::move(now))));
}

/// The upstream tests' `EndpointHandler::new_packet_handler(DataEndpoint(101), |_| Ok(()))`.
inline std::vector<router::EndpointHandler> endpoint_101_handler() {
    std::vector<router::EndpointHandler> v;
    v.push_back(router::EndpointHandler::new_packet_handler(DataEndpoint(101),
                                                            [](const Packet&) -> Result<void> { return Ok(); }));
    return v;
}

inline SedsResult pkt_counter_cb(const SedsPacketView* pkt, void* user) {
    if (pkt == nullptr || user == nullptr) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    static_cast<std::atomic<size_t>*>(user)->fetch_add(1);
    return static_cast<SedsResult>(RUST_OK);
}

struct PacketTypeCounter {
    std::atomic<size_t> hits{0};
    DataType ty;
};

inline SedsResult pkt_type_counter_cb(const SedsPacketView* pkt, void* user) {
    if (pkt == nullptr || user == nullptr) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    auto* counter = static_cast<PacketTypeCounter*>(user);
    if (pkt->ty == counter->ty.as_u32()) {
        counter->hits.fetch_add(1);
    }
    return static_cast<SedsResult>(RUST_OK);
}

struct PackedTxState {
    std::atomic<size_t> attempts{0};
    std::mutex mu;
    std::vector<std::vector<uint8_t>> delivered;
};

inline size_t count_packed_frames_of_type(const std::vector<std::vector<uint8_t>>& frames, DataType ty) {
    size_t n = 0;
    for (const auto& bytes : frames) {
        auto env = wire_format::peek_envelope(std::span<const uint8_t>(bytes.data(), bytes.size()));
        if (env.is_ok() && env->ty == ty) {
            ++n;
        }
    }
    return n;
}

inline SedsResult packed_retry_once_cb(const uint8_t* bytes, size_t len, void* user) {
    if (bytes == nullptr || user == nullptr) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    auto* state = static_cast<PackedTxState*>(user);
    if (state->attempts.fetch_add(1) == 0) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    std::lock_guard<std::mutex> g(state->mu);
    state->delivered.emplace_back(bytes, bytes + len);
    return static_cast<SedsResult>(RUST_OK);
}

inline SedsResult packed_ok_cb(const uint8_t* bytes, size_t, void*) {
    if (bytes == nullptr) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    return static_cast<SedsResult>(RUST_OK);
}

struct PriorityLog {
    std::mutex mu;
    std::vector<uint8_t> priorities;
};

inline SedsResult packed_priority_cb(const uint8_t* bytes, size_t, uint8_t priority, void* user) {
    if (bytes == nullptr || user == nullptr) {
        return static_cast<SedsResult>(RUST_ERR);
    }
    auto* log = static_cast<PriorityLog*>(user);
    std::lock_guard<std::mutex> g(log->mu);
    log->priorities.push_back(priority);
    return static_cast<SedsResult>(RUST_OK);
}

/// `Packet::from_f32_slice(DataType(100), values, &[DataEndpoint(101)], ts)`.
inline Packet f32_packet(std::initializer_list<float> values, uint64_t ts, DataType ty = DataType(100)) {
    const std::vector<float> v(values);
    const DataEndpoint ep(101);
    return Packet::from_f32_slice(ty, v, std::span<const DataEndpoint>(&ep, 1), ts).value();
}

}  // namespace sedsnet::capi_test
