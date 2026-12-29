// Helpers shared by the ports of upstream tests/rust-system-test/*.rs
// (rust_system_test.rs, full_system_test.rs, single_threaded_test.rs):
// each upstream file defines the same `ensure_common_test_schema`,
// `make_series`, `make_packet` and counting handlers locally, and talks over
// `std::sync::mpsc` channels, which `system_test::Channel` stands in for.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"

namespace sedsnet::system_test {

/// `Box::new(|| 0u64)`.
inline std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

/// Upstream `ensure_common_test_schema` of the system tests: registers
/// RADIO, SD_CARD, GPS_DATA and BATTERY_STATUS (identity IDs) when absent.
inline void ensure_common_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!config::endpoint_definition_by_name("RADIO")) {
            if (config::register_endpoint_with_description(
                    "RADIO", "Radio or external link (telemetry uplink/downlink).", false)
                    .is_err())
                std::abort();
        }
        if (!config::endpoint_definition_by_name("SD_CARD")) {
            if (config::register_endpoint_with_description("SD_CARD", "On-board storage (e.g. SD card / flash).",
                                                           false)
                    .is_err())
                std::abort();
        }
        const DataEndpoint eps[2] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
        if (!config::data_type_definition_by_name("GPS_DATA")) {
            if (config::register_data_type_with_description(
                    "GPS_DATA", "GPS data (typically 3x f32: latitude, longitude, altitude).",
                    MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                    std::span<const DataEndpoint>(eps, 2), ReliableMode::Ordered, 80)
                    .is_err())
                std::abort();
        }
        if (!config::data_type_definition_by_name("BATTERY_STATUS")) {
            if (config::register_data_type_with_description(
                    "BATTERY_STATUS", "Battery status (e.g. voltage, current, etc.).",
                    MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data),
                    std::span<const DataEndpoint>(eps, 2), ReliableMode::None, 60)
                    .is_err())
                std::abort();
        }
    });
}

/// `make_series`: `buf[i] = base + i * 0.25`.
inline void make_series(std::span<float> buf, float base) {
    for (size_t i = 0; i < buf.size(); ++i) buf[i] = base + static_cast<float>(i) * 0.25f;
}

/// The `[SD_CARD, RADIO]` endpoint list every system-test packet targets.
inline std::vector<DataEndpoint> sd_and_radio() { return {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}; }

/// `make_packet`: f32 values to `[SD_CARD, RADIO]`.
inline Packet make_packet(DataType ty, std::span<const float> vals, uint64_t ts) {
    const auto eps = sd_and_radio();
    auto pkt = Packet::from_f32_slice(ty, vals, eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `Packet::from_str_slice(.., &[SD_CARD, RADIO], ts).unwrap()`.
inline Packet make_str_packet(DataType ty, std::string_view msg, uint64_t ts) {
    const auto eps = sd_and_radio();
    auto pkt = Packet::from_str_slice(ty, msg, eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `EndpointHandler::new_packet_handler(endpoint, |_| { counter += 1; Ok(()) })`.
inline router::EndpointHandler make_counter_handler(DataEndpoint endpoint,
                                                    std::shared_ptr<std::atomic<size_t>> counter) {
    return router::EndpointHandler::new_packet_handler(endpoint, [counter](const Packet&) -> Result<void> {
        counter->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    });
}

/// Upstream `count_packets_of_type`.
inline size_t count_packets_of_type(const std::vector<Packet>& pkts, DataType ty) {
    size_t n = 0;
    for (const auto& pkt : pkts) n += pkt.data_type() == ty ? 1 : 0;
    return n;
}

/// An unbounded multi-producer queue standing in for `std::sync::mpsc`.
/// The system tests keep a sender alive for the whole run, so the
/// `Disconnected` outcomes never occur and are not modelled.
template <class T>
class Channel {
public:
    void send(T value) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            items_.push_back(std::move(value));
        }
        cv_.notify_one();
    }

    /// `recv_timeout`: `nullopt` on timeout.
    std::optional<T> recv_timeout(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        if (!cv_.wait_for(lock, timeout, [this] { return !items_.empty(); })) return std::nullopt;
        T out = std::move(items_.front());
        items_.pop_front();
        return out;
    }

    /// `try_recv`: `nullopt` when empty.
    std::optional<T> try_recv() {
        std::lock_guard<std::mutex> lock(mu_);
        if (items_.empty()) return std::nullopt;
        T out = std::move(items_.front());
        items_.pop_front();
        return out;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<T> items_;
};

inline std::vector<uint8_t> to_vec(std::span<const uint8_t> bytes) { return {bytes.begin(), bytes.end()}; }

}  // namespace sedsnet::system_test
