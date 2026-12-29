// Port of upstream tests/memory_pressure.rs (the crate root): the shared
// test lock, admission probes, `Reset` guard and wire/topology fixtures the
// tests/memory_pressure/*.rs submodules use (`use super::*`).
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "counting_allocator.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "side_chunk.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

namespace memory_pressure {

using namespace sedsnet;
using config::DataEndpoint;
using config::DataType;
using relay::Relay;
using relay::RelaySideOptions;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;
using std::memory_order_relaxed;

/// `TEST_LOCK`: the tests share process-wide admission state.
std::mutex& test_lock();
/// `let _lock = TEST_LOCK.lock().unwrap();`
#define MEMORY_PRESSURE_LOCK() const std::lock_guard<std::mutex> _lock(::memory_pressure::test_lock())

/// `ALLOW`, read by `probe`.
extern std::atomic<bool> ALLOW;
/// `probe`: the legacy admission probe answering `ALLOW`.
bool probe(size_t additional, size_t largest);

/// `Reset`: clears the probe (and the default packet store) on scope exit.
struct Reset {
    Reset() = default;
    Reset(const Reset&) = delete;
    Reset& operator=(const Reset&) = delete;
    ~Reset();
};

/// `.unwrap()` of a `Result`: aborts the test binary with the error.
template <class T>
T unwrap(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << "unwrap on Err: " << r.error().message();
        std::abort();
    }
    return std::move(r).value();
}
inline void unwrap(Result<void> r) {
    if (r.is_err()) {
        ADD_FAILURE() << "unwrap on Err: " << r.error().message();
        std::abort();
    }
}

/// `matches!(r, Err(TelemetryError::Io("memory pressure")))`.
template <class R>
bool is_memory_pressure(const R& r) {
    return r.is_err() && r.error().is(TelemetryError::Kind::Io, "memory pressure");
}

/// A closure clock over a shared `AtomicU64` (`Box::new(move || tick.load(..))`).
std::unique_ptr<router::Clock> atomic_clock(std::shared_ptr<std::atomic<uint64_t>> clock);
/// `Box::new(|| 0)`.
std::unique_ptr<router::Clock> zero_clock();

/// `register_endpoint_with_description(name, "", false).unwrap()`.
DataEndpoint endpoint(const std::string& name);
/// `register_data_type_with_description(name, "", element, endpoints, reliable, priority).unwrap()`.
DataType data_type(const std::string& name, MessageElement element, std::span<const DataEndpoint> endpoints,
                   ReliableMode reliable, uint8_t priority);
/// `MessageElement::Static(count, ty, MessageClass::Data)`.
MessageElement static_data(size_t count, MessageDataType ty);
/// `MessageElement::Dynamic(ty, MessageClass::Data)`.
MessageElement dynamic_data(MessageDataType ty);

/// `Arc::<[u8]>::from(bytes)`.
inline SharedSlice<uint8_t> bytes_of(std::span<const uint8_t> bytes) { return SharedSlice<uint8_t>::copy_from(bytes); }
/// `Arc::from([value; n])`.
SharedSlice<uint8_t> filled(uint8_t value, size_t n);
/// `Arc::from(value.to_le_bytes())` for an `f32`.
SharedSlice<uint8_t> f32_bytes(float value);
/// `std::span` view of a `SharedSlice`.
inline std::span<const uint8_t> view(const SharedSlice<uint8_t>& s) { return s.span(); }

/// `TopologyBoardNode { sender_id, reachable_endpoints, [], connections }`.
discovery::TopologyBoardNode board_node(std::string sender_id, std::vector<DataEndpoint> reachable_endpoints,
                                        std::vector<std::string> connections = {});

/// Bytes of the per-packet fields before the payload (timestamp and nonce):
/// a contract is inserted before them, at the end of the static header.
size_t per_packet_field_len(const Packet& packet);

/// Build a real migration-safe wire frame without exposing private Packet
/// constructors. Protocol codes: static flag64, Float32=1, UInt8=2, Data=0.
std::vector<uint8_t> cached_inline_test_wire(const Packet& packet, std::optional<std::pair<uint8_t, uint8_t>> shape);

extern std::atomic<size_t> CACHED_ACCEPTS;
bool fragmented_cached_probe(size_t additional, size_t largest, uint32_t work);

void cached_relay_endpoint_count(size_t endpoint_count, bool inline_contract, bool wrapped);

std::pair<std::vector<uint8_t>, std::vector<uint8_t>> compact_status_frames(const Packet& packet);

/// A compact wrapper first allocates only bounded reconstruction buffers. Full
/// routing/decoder admission must still run when the owned frame is dispatched.
bool compact_cached_probe(size_t additional, size_t largest, uint32_t work);

std::vector<discovery::TopologyBoardNode> large_snapshot_graph();

}  // namespace memory_pressure
#endif
