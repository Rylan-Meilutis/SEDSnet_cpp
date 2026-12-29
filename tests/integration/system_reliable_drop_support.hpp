// Port of upstream tests/rust-system-test/reliable_drop_test.rs: the shared
// harness of the reliable_drop_test crate (its tests live in
// reliable_drop_tests/*.rs, ported as
// tests/integration/system_reliable_drop_*_test.cpp).
//
// Upstream builds the crate with required-features ["std", "timesync"]
// against the public API only, so the ports link the shipped library.
#pragma once

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet::system_reliable_drop {

using config::DataEndpoint;
using config::DataType;
using config::RELIABLE_RETRANSMIT_MS;
using discovery::build_discovery_announce;
using relay::Relay;
using relay::RelaySideId;
using relay::RelaySideOptions;
using router::Clock;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;

/// `.unwrap()` / `.expect()`: a failed result panics (fails the test).
template <class T>
T unwrap(Result<T> r, const char* what = "called `Result::unwrap()` on an `Err` value") {
    if (r.is_err()) throw std::runtime_error(std::string(what) + ": " + r.error().to_string());
    return std::move(r).value();
}
inline void unwrap(Result<void> r, const char* what = "called `Result::unwrap()` on an `Err` value") {
    if (r.is_err()) throw std::runtime_error(std::string(what) + ": " + r.error().to_string());
}

/// `Arc<AtomicU64>`.
using SharedNow = std::shared_ptr<std::atomic<uint64_t>>;
inline SharedNow new_now() { return std::make_shared<std::atomic<uint64_t>>(0); }

/// `Arc<Mutex<VecDeque<Vec<u8>>>>`.
struct FrameQueueState {
    std::mutex mutex;
    std::deque<std::vector<uint8_t>> frames;
};
using FrameQueue = std::shared_ptr<FrameQueueState>;
inline FrameQueue new_queue() { return std::make_shared<FrameQueueState>(); }

/// The side tx closure every test writes inline upstream:
/// `move |bytes| { q.lock().unwrap().push_back(bytes.to_vec()); Ok(()) }`.
inline auto push_to(const FrameQueue& q) {
    return [q](std::span<const uint8_t> bytes) -> Result<void> {
        std::lock_guard<std::mutex> guard(q->mutex);
        q->frames.emplace_back(bytes.begin(), bytes.end());
        return Ok();
    };
}

/// `shared_clock`.
inline std::unique_ptr<Clock> shared_clock(SharedNow now) {
    return router::make_fn_clock([now = std::move(now)] { return now->load(std::memory_order_seq_cst); });
}

/// `drain_queue`.
inline std::vector<std::vector<uint8_t>> drain_queue(const FrameQueue& q) {
    std::vector<std::vector<uint8_t>> out;
    std::lock_guard<std::mutex> guard(q->mutex);
    while (!q->frames.empty()) {
        out.push_back(std::move(q->frames.front()));
        q->frames.pop_front();
    }
    return out;
}

/// `drain_queue_limited`.
inline std::vector<std::vector<uint8_t>> drain_queue_limited(const FrameQueue& q, size_t limit) {
    std::vector<std::vector<uint8_t>> out;
    std::lock_guard<std::mutex> guard(q->mutex);
    for (size_t i = 0; i < limit; ++i) {
        if (q->frames.empty()) break;
        out.push_back(std::move(q->frames.front()));
        q->frames.pop_front();
    }
    return out;
}

/// `ensure_common_test_schema`.
inline void ensure_common_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!config::endpoint_definition_by_name("RADIO")) {
            unwrap(config::register_endpoint_with_description(
                "RADIO", "Radio or external link (telemetry uplink/downlink).", false));
        }
        if (!config::endpoint_definition_by_name("SD_CARD")) {
            unwrap(config::register_endpoint_with_description("SD_CARD", "On-board storage (e.g. SD card / flash).",
                                                              false));
        }
        if (!config::endpoint_definition_by_name("GROUND_STATION")) {
            unwrap(config::register_endpoint_with_description(
                "GROUND_STATION", "Ground-station command and telemetry endpoint.", false));
        }
        if (!config::data_type_definition_by_name("GPS_DATA")) {
            const DataEndpoint eps[] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
            unwrap(config::register_data_type_with_description(
                "GPS_DATA", "GPS data (typically 3x f32: latitude, longitude, altitude).",
                MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::Ordered,
                80));
        }
    });
}

/// `RouterSideOptions { reliable_enabled, link_local_enabled: false, ..default }`
/// (the same type serves as `RelaySideOptions`).
inline RouterSideOptions side_options(bool reliable_enabled) {
    RouterSideOptions opts;
    opts.reliable_enabled = reliable_enabled;
    opts.link_local_enabled = false;
    return opts;
}

/// `Packet::from_f32_slice(GPS_DATA, values, endpoints, ts).unwrap()`.
inline Packet gps_packet(std::initializer_list<float> values, std::initializer_list<DataEndpoint> endpoints,
                         uint64_t timestamp) {
    return unwrap(Packet::from_f32_slice(DataType::named("GPS_DATA"),
                                         std::span<const float>(values.begin(), values.size()),
                                         std::span<const DataEndpoint>(endpoints.begin(), endpoints.size()),
                                         timestamp));
}

/// `build_discovery_announce(sender, ts, endpoints).unwrap()`.
inline Packet announce(std::string_view sender, uint64_t ts, std::initializer_list<DataEndpoint> endpoints) {
    return unwrap(
        build_discovery_announce(sender, ts, std::span<const DataEndpoint>(endpoints.begin(), endpoints.size())));
}

/// The packet handler every test writes upstream: record the first f32 as
/// a u32.
inline EndpointHandler first_f32_recorder(DataEndpoint endpoint, std::shared_ptr<std::mutex> lock,
                                          std::shared_ptr<std::vector<uint32_t>> hits) {
    return EndpointHandler::new_packet_handler(endpoint, [lock, hits](const Packet& pkt) -> Result<void> {
        SEDS_TRY_ASSIGN(std::vector<float> vals, pkt.data_as_f32());
        if (!vals.empty()) {
            std::lock_guard<std::mutex> guard(*lock);
            hits->push_back(static_cast<uint32_t>(vals.front()));
        }
        return Ok();
    });
}

/// `Arc<Mutex<Vec<u32>>>`.
struct Hits {
    std::shared_ptr<std::mutex> lock = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<uint32_t>> values = std::make_shared<std::vector<uint32_t>>();

    EndpointHandler handler(DataEndpoint endpoint) const { return first_f32_recorder(endpoint, lock, values); }
    std::vector<uint32_t> snapshot() const {
        std::lock_guard<std::mutex> guard(*lock);
        return *values;
    }
    size_t len() const {
        std::lock_guard<std::mutex> guard(*lock);
        return values->size();
    }
    bool contains(uint32_t v) const {
        std::lock_guard<std::mutex> guard(*lock);
        for (uint32_t x : *values)
            if (x == v) return true;
        return false;
    }
};

/// One unchanged ORIGINAL global-round drain quantum. The bounded profile
/// refuses before accept; it does not evict accepted frames or accelerate a
/// link (`original_link_quantum`).
inline size_t original_link_quantum(size_t link) {
    switch (link) {
        case 0:
        case 1:
            return 12;
        case 2:
        case 3:
            return 3;
        case 4:
        case 5:
        case 6:
        case 7:
            return 6;
        default:
            return 4;
    }
}

/// `CallbackAdmissionFacts`.
struct CallbackAdmissionFacts {
    std::array<std::atomic<uint64_t>, 14> accepted{};
    std::array<std::atomic<uint64_t>, 14> refused{};
    std::array<std::atomic<uint64_t>, 14> max_queued{};
};

/// `accept_callback_frame`.
inline Result<void> accept_callback_frame(const FrameQueue& q, CallbackAdmissionFacts& facts, size_t link,
                                          bool bounded, std::span<const uint8_t> bytes) {
    std::lock_guard<std::mutex> guard(q->mutex);
    if (bounded && q->frames.size() >= original_link_quantum(link)) {
        facts.refused[link].fetch_add(1, std::memory_order_relaxed);
        return Err(TelemetryError::Io("side tx busy"));
    }
    q->frames.emplace_back(bytes.begin(), bytes.end());
    facts.accepted[link].fetch_add(1, std::memory_order_relaxed);
    // `fetch_max`.
    const uint64_t len = q->frames.size();
    uint64_t prev = facts.max_queued[link].load(std::memory_order_relaxed);
    while (prev < len && !facts.max_queued[link].compare_exchange_weak(prev, len, std::memory_order_relaxed)) {
    }
    return Ok();
}

/// `RocketTopology`.
struct RocketTopology {
    SharedNow now;
    std::shared_ptr<CallbackAdmissionFacts> callback_admission;
    std::shared_ptr<Router> gs;
    std::unique_ptr<Relay> gw;
    std::unique_ptr<Relay> rf;
    Hits actuator_hits;
    FrameQueue gs_gw_tx = new_queue();
    FrameQueue gw_gs_tx = new_queue();
    FrameQueue gs_rf_tx = new_queue();
    FrameQueue rf_gs_tx = new_queue();
    FrameQueue gw_ab_tx = new_queue();
    FrameQueue ab_gw_tx = new_queue();
    FrameQueue gw_vb_tx = new_queue();
    FrameQueue vb_gw_tx = new_queue();
    FrameQueue gw_daq_tx = new_queue();
    FrameQueue daq_gw_tx = new_queue();
    FrameQueue rf_pb_tx = new_queue();
    FrameQueue pb_rf_tx = new_queue();
    FrameQueue rf_fc_tx = new_queue();
    FrameQueue fc_rf_tx = new_queue();
    RouterSideId gs_gw_side = 0;
    RouterSideId gs_rf_side = 0;
    RelaySideId gw_gs_side = 0;
    RelaySideId gw_ab_side = 0;
    RelaySideId gw_vb_side = 0;
    RelaySideId gw_daq_side = 0;
    RelaySideId rf_gs_side = 0;
    RelaySideId rf_pb_side = 0;
    RelaySideId rf_fc_side = 0;
    std::shared_ptr<Router> actuator;
    RouterSideId actuator_side = 0;
    std::shared_ptr<Router> valve;
    RouterSideId valve_side = 0;
    std::shared_ptr<Router> daq;
    RouterSideId daq_side = 0;
    std::shared_ptr<Router> power;
    RouterSideId power_side = 0;
    std::shared_ptr<Router> flight;
    RouterSideId flight_side = 0;

    /// `RocketTopology::new`.
    static std::unique_ptr<RocketTopology> make() { return with_callback_backpressure(false); }

    /// `RocketTopology::with_callback_backpressure`.
    static std::unique_ptr<RocketTopology> with_callback_backpressure(bool bounded) {
        ensure_common_test_schema();
        auto t = std::make_unique<RocketTopology>();
        t->callback_admission = std::make_shared<CallbackAdmissionFacts>();
        t->now = new_now();
        const SharedNow& now = t->now;
        t->gs = Router::new_with_clock(RouterConfig().with_sender("GS").with_static_address(0x1001),
                                       shared_clock(now));
        t->gw = std::make_unique<Relay>(shared_clock(now));
        t->rf = std::make_unique<Relay>(shared_clock(now));
        t->gw->set_sender("GB");
        t->rf->set_sender("RF");

        t->actuator = Router::new_with_clock(
            RouterConfig::make({t->actuator_hits.handler(DataEndpoint::named("RADIO"))})
                .with_sender("AB")
                .with_static_address(0x2001),
            shared_clock(now));
        t->valve = Router::new_with_clock(
            RouterConfig::make({EndpointHandler::new_packet_handler(
                                   DataEndpoint::named("SD_CARD"), [](const Packet&) -> Result<void> { return Ok(); })})
                .with_sender("VB")
                .with_requested_address(0x2001),
            shared_clock(now));
        t->daq = Router::new_with_clock(RouterConfig().with_sender("DAQ").with_dynamic_address(), shared_clock(now));
        t->power =
            Router::new_with_clock(RouterConfig().with_sender("PB").with_requested_address(0x3001), shared_clock(now));
        t->flight =
            Router::new_with_clock(RouterConfig().with_sender("FC").with_dynamic_address(), shared_clock(now));

        const RouterSideOptions side_opts = side_options(true);
        const RelaySideOptions relay_side_opts = side_options(true);
        const RouterSideOptions leaf_side_opts = side_options(false);
        const RelaySideOptions leaf_relay_side_opts = side_options(false);
        const RouterSideOptions topology_side_opts = side_options(false);
        const RelaySideOptions topology_relay_side_opts = side_options(false);

        auto facts = t->callback_admission;
        auto tx = [facts, bounded](const FrameQueue& q, size_t link) {
            return [q, facts, link, bounded](std::span<const uint8_t> bytes) -> Result<void> {
                return accept_callback_frame(q, *facts, link, bounded, bytes);
            };
        };

        t->gs_gw_side = t->gs->add_side_packed_with_options("gw", tx(t->gs_gw_tx, 0), side_opts);
        t->gs_rf_side = t->gs->add_side_packed_with_options("rf", tx(t->gs_rf_tx, 2), topology_side_opts);

        t->gw_gs_side = t->gw->add_side_packed_with_options("gs", tx(t->gw_gs_tx, 1), relay_side_opts);
        t->gw_ab_side = t->gw->add_side_packed_with_options("ab", tx(t->gw_ab_tx, 4), relay_side_opts);
        t->gw_vb_side = t->gw->add_side_packed_with_options("vb", tx(t->gw_vb_tx, 6), leaf_relay_side_opts);
        t->gw_daq_side = t->gw->add_side_packed_with_options("daq", tx(t->gw_daq_tx, 8), leaf_relay_side_opts);

        t->rf_gs_side = t->rf->add_side_packed_with_options("gs", tx(t->rf_gs_tx, 3), topology_relay_side_opts);
        t->rf_pb_side = t->rf->add_side_packed_with_options("pb", tx(t->rf_pb_tx, 10), leaf_relay_side_opts);
        t->rf_fc_side = t->rf->add_side_packed_with_options("fc", tx(t->rf_fc_tx, 12), leaf_relay_side_opts);

        t->actuator_side = t->actuator->add_side_packed_with_options("gw", tx(t->ab_gw_tx, 5), side_opts);
        t->valve_side = t->valve->add_side_packed_with_options("gw", tx(t->vb_gw_tx, 7), leaf_side_opts);
        t->daq_side = t->daq->add_side_packed_with_options("gw", tx(t->daq_gw_tx, 9), leaf_side_opts);
        t->power_side = t->power->add_side_packed_with_options("rf", tx(t->pb_rf_tx, 11), leaf_side_opts);
        t->flight_side = t->flight->add_side_packed_with_options("rf", tx(t->fc_rf_tx, 13), leaf_side_opts);
        return t;
    }

    /// `pump_once`.
    void pump_once() const {
        unwrap(gs->process_all_queues_with_timeout(0));
        unwrap(gw->process_all_queues_with_timeout(0));
        unwrap(rf->process_all_queues_with_timeout(0));
        unwrap(actuator->process_all_queues_with_timeout(0));
        unwrap(valve->process_all_queues_with_timeout(0));
        unwrap(daq->process_all_queues_with_timeout(0));
        unwrap(power->process_all_queues_with_timeout(0));
        unwrap(flight->process_all_queues_with_timeout(0));

        for (const auto& frame : drain_queue(gs_gw_tx)) unwrap(gw->rx_packed_from_side(gw_gs_side, frame));
        for (const auto& frame : drain_queue(gw_gs_tx)) unwrap(gs->rx_packed_queue_from_side(frame, gs_gw_side));
        for (const auto& frame : drain_queue(gs_rf_tx)) unwrap(rf->rx_packed_from_side(rf_gs_side, frame));
        for (const auto& frame : drain_queue(rf_gs_tx)) unwrap(gs->rx_packed_queue_from_side(frame, gs_rf_side));
        for (const auto& frame : drain_queue(gw_ab_tx))
            unwrap(actuator->rx_packed_queue_from_side(frame, actuator_side));
        for (const auto& frame : drain_queue(ab_gw_tx)) unwrap(gw->rx_packed_from_side(gw_ab_side, frame));
        for (const auto& frame : drain_queue(gw_vb_tx)) unwrap(valve->rx_packed_queue_from_side(frame, valve_side));
        for (const auto& frame : drain_queue(vb_gw_tx)) unwrap(gw->rx_packed_from_side(gw_vb_side, frame));
        for (const auto& frame : drain_queue(gw_daq_tx)) unwrap(daq->rx_packed_queue_from_side(frame, daq_side));
        for (const auto& frame : drain_queue(daq_gw_tx)) unwrap(gw->rx_packed_from_side(gw_daq_side, frame));
        for (const auto& frame : drain_queue(rf_pb_tx)) unwrap(power->rx_packed_queue_from_side(frame, power_side));
        for (const auto& frame : drain_queue(pb_rf_tx)) unwrap(rf->rx_packed_from_side(rf_pb_side, frame));
        for (const auto& frame : drain_queue(rf_fc_tx))
            unwrap(flight->rx_packed_queue_from_side(frame, flight_side));
        for (const auto& frame : drain_queue(fc_rf_tx)) unwrap(rf->rx_packed_from_side(rf_fc_side, frame));
    }

    /// `advance`.
    void advance(uint64_t delta_ms) const { now->fetch_add(delta_ms, std::memory_order_seq_cst); }

    /// `settle`.
    void settle(size_t rounds) const {
        for (size_t i = 0; i < rounds; ++i) pump_once();
    }
};

/// `SharedBus`.
class SharedBus {
public:
    /// `tx_handler`.
    auto tx_handler(size_t node_id) const {
        auto state = state_;
        return [state, node_id](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> guard(state->mutex);
            state->frames.emplace_back(node_id, std::vector<uint8_t>(bytes.begin(), bytes.end()));
            return Ok();
        };
    }

    /// `drain`.
    std::vector<std::pair<size_t, std::vector<uint8_t>>> drain() const {
        std::vector<std::pair<size_t, std::vector<uint8_t>>> out;
        std::lock_guard<std::mutex> guard(state_->mutex);
        while (!state_->frames.empty()) {
            out.push_back(std::move(state_->frames.front()));
            state_->frames.pop_front();
        }
        return out;
    }

private:
    struct State {
        std::mutex mutex;
        std::deque<std::pair<size_t, std::vector<uint8_t>>> frames;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// `wire_format::peek_frame_info(frame).unwrap()`.
inline wire_format::TelemetryFrameInfo peek_info(std::span<const uint8_t> frame) {
    return unwrap(wire_format::peek_frame_info(frame), "peek frame failed");
}

/// `wire_format::peek_envelope(frame).unwrap().ty`.
inline DataType envelope_type(std::span<const uint8_t> frame) {
    return unwrap(wire_format::peek_envelope(frame)).ty;
}

/// `topology.routers.iter().any(|board| board.sender_id == sender)`.
inline bool topology_has(const discovery::TopologySnapshot& topology, std::string_view sender) {
    return std::any_of(topology.routers.begin(), topology.routers.end(),
                       [&](const auto& board) { return board.sender_id == sender; });
}

/// `EndpointHandler::new_packet_handler(ep, |_pkt| Ok(()))`.
inline EndpointHandler accept_all(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); });
}

}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
