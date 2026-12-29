// Shared helpers for the discovery / schema sync / route selection router
// tests (tests/router/routing_*.cpp): ports of the upstream src/tests/mod.rs
// helpers and `timeout_tests::StepClock` that those suites use.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet::routing_test {

using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;

/// Upstream `timeout_tests::StepClock`: returns the current time, then
/// advances it by `step` (wrapping).
class StepClock final : public router::Clock {
public:
    StepClock(uint64_t start, uint64_t step) : t_(start), step_(step) {}
    uint64_t now_ms() const override { return t_.fetch_add(step_, std::memory_order_relaxed); }

    /// `StepClock::new_box(start, step)`.
    static std::unique_ptr<router::Clock> new_box(uint64_t start, uint64_t step) {
        return std::make_unique<StepClock>(start, step);
    }
    /// `StepClock::new_default_box()`: pinned at zero.
    static std::unique_ptr<router::Clock> new_default_box() { return new_box(0, 0); }

private:
    mutable std::atomic<uint64_t> t_;
    uint64_t step_;
};

/// A clock the test moves by hand (`Arc<AtomicU64>` read by a closure clock
/// upstream). Copies share the time.
struct ManualClock {
    std::shared_ptr<std::atomic<uint64_t>> now = std::make_shared<std::atomic<uint64_t>>(0);

    std::unique_ptr<router::Clock> boxed() const {
        auto t = now;
        return router::make_fn_clock([t]() { return t->load(std::memory_order_relaxed); });
    }
    void set(uint64_t ms) const { now->store(ms, std::memory_order_relaxed); }
    void advance(uint64_t ms) const { now->fetch_add(ms, std::memory_order_relaxed); }
    uint64_t get() const { return now->load(std::memory_order_relaxed); }
};

/// `zero_clock()` of the discovery tests.
inline std::unique_ptr<router::Clock> zero_clock() { return StepClock::new_box(0, 0); }

/// Upstream `ensure_common_test_schema`.
inline void ensure_common_test_schema() { test::ensure_common_test_schema(); }

/// Upstream `CommonSchemaOnly`: keeps only the common test schema while it
/// lives and merges every removed definition back (same IDs) when destroyed.
class CommonSchemaOnly {
public:
    CommonSchemaOnly() {
        ensure_common_test_schema();
        auto fixture = config::schema_snapshot_from_json_str(test::read_file(test::data_path("legacy-test-schema.json")));
        if (fixture.is_err()) std::abort();
        saved_ = config::export_schema();
        for (const auto& ty : saved_.types) {
            bool keep = false;
            for (const auto& f : fixture.value().types) keep = keep || f.id == ty.id;
            if (!keep) (void)config::remove_data_type(ty.id);
        }
        for (const auto& ep : saved_.endpoints) {
            bool keep = false;
            for (const auto& f : fixture.value().endpoints) keep = keep || f.id == ep.id;
            if (!keep) (void)config::remove_endpoint(ep.id);
        }
    }
    CommonSchemaOnly(const CommonSchemaOnly&) = delete;
    CommonSchemaOnly& operator=(const CommonSchemaOnly&) = delete;
    ~CommonSchemaOnly() {
#if SEDSNET_FEATURE_STD
        (void)config::merge_owned_schema_snapshot(std::move(saved_));
#endif
    }

private:
    config::OwnedRuntimeSchemaSnapshot saved_;
};

/// Upstream `packed_frame_type`.
inline std::optional<DataType> packed_frame_type(std::span<const uint8_t> bytes) {
    auto env = wire_format::peek_envelope(bytes);
    if (env.is_err()) return std::nullopt;
    return env.value().ty;
}

/// Upstream `count_packed_frames_of_type`.
inline size_t count_packed_frames_of_type(const std::vector<std::vector<uint8_t>>& frames, DataType ty) {
    size_t n = 0;
    for (const auto& bytes : frames) {
        if (packed_frame_type(bytes) == ty) ++n;
    }
    return n;
}

/// Upstream `count_packets_of_type`.
inline size_t count_packets_of_type(const std::vector<Packet>& pkts, DataType ty) {
    size_t n = 0;
    for (const auto& pkt : pkts) {
        if (pkt.data_type() == ty) ++n;
    }
    return n;
}

/// Upstream `canonical_frame_with_payload`: a valid canonical frame carrying
/// `payload` incompressible bytes derived from `fill`.
inline sedsnet::SharedSlice<uint8_t> canonical_frame_with_payload(size_t payload, uint8_t fill) {
    ensure_common_test_schema();
    const DataEndpoint ep = *DataEndpoint::try_named("SD_CARD");
    const std::string name = "TEST_CANONICAL_BYTES_" + std::to_string(payload);
    std::optional<DataType> ty = DataType::try_named(name);
    if (!ty) {
        auto registered = config::register_data_type_with_description(
            name, "", MessageElement::Static(payload, MessageDataType::UInt8, MessageClass::Data),
            std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 0);
        ty = registered.is_ok() ? std::optional<DataType>(registered.value()) : DataType::try_named(name);
        if (!ty) std::abort();
    }
    uint32_t seed = 0x9E37'79B9u ^ static_cast<uint32_t>(fill);
    std::vector<uint8_t> bytes(payload);
    for (auto& b : bytes) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        b = static_cast<uint8_t>(seed);
    }
    auto packet = Packet::make(*ty, std::span<const DataEndpoint>(&ep, 1), "TEST", 1,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes)));
    if (packet.is_err()) std::abort();
    return wire_format::pack_packet(packet.value());
}

/// Thread-safe capture of the frames a packed side handler emitted
/// (`Arc<Mutex<Vec<Vec<u8>>>>` upstream). Copies share the log.
struct FrameLog {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<std::vector<uint8_t>>> frames = std::make_shared<std::vector<std::vector<uint8_t>>>();

    /// A packed side handler that appends every frame and succeeds.
    ArcFn<Result<void>(std::span<const uint8_t>)> handler() const {
        auto m = mu;
        auto f = frames;
        return ArcFn<Result<void>(std::span<const uint8_t>)>([m, f](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lock(*m);
            f->emplace_back(bytes.begin(), bytes.end());
            return Ok();
        });
    }
    std::vector<std::vector<uint8_t>> snapshot() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *frames;
    }
    std::vector<std::vector<uint8_t>> take() const {
        std::lock_guard<std::mutex> lock(*mu);
        std::vector<std::vector<uint8_t>> out;
        out.swap(*frames);
        return out;
    }
    size_t len() const {
        std::lock_guard<std::mutex> lock(*mu);
        return frames->size();
    }
    void clear() const {
        std::lock_guard<std::mutex> lock(*mu);
        frames->clear();
    }
};

/// Thread-safe capture of the packets a packet side handler received.
struct PacketLog {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<Packet>> packets = std::make_shared<std::vector<Packet>>();

    ArcFn<Result<void>(const Packet&)> handler() const {
        auto m = mu;
        auto p = packets;
        return ArcFn<Result<void>(const Packet&)>([m, p](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> lock(*m);
            p->push_back(pkt);
            return Ok();
        });
    }
    std::vector<Packet> snapshot() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *packets;
    }
    std::vector<Packet> take() const {
        std::lock_guard<std::mutex> lock(*mu);
        std::vector<Packet> out;
        out.swap(*packets);
        return out;
    }
    void clear() const {
        std::lock_guard<std::mutex> lock(*mu);
        packets->clear();
    }
};

/// `RouterSideOptions { reliable_enabled: true, ..Default::default() }`.
inline RouterSideOptions reliable_side() {
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    return opts;
}

/// `bytes.to_vec()` of a shared frame.
inline std::vector<uint8_t> to_vec(std::span<const uint8_t> bytes) { return {bytes.begin(), bytes.end()}; }

}  // namespace sedsnet::routing_test
