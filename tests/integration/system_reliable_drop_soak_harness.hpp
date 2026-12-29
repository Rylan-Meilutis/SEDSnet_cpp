// Port of the non-test items of upstream
// tests/rust-system-test/reliable_drop_tests/soak_harness.rs: the soak
// link policy, the soak pump and the compact side-transport exercise,
// shared by system_reliable_drop_soak_harness_test.cpp and
// system_reliable_drop_churn_soak_test.cpp (upstream's churn_soak.rs does
// `use super::soak_harness::*`).
#pragma once

#include "system_reliable_drop_support.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <cstring>
#include <sstream>

namespace sedsnet::system_reliable_drop {

/// `SOAK_REPLY_OUTAGE_TICK`.
inline constexpr size_t SOAK_REPLY_OUTAGE_TICK = 200;

/// `SoakLinkPolicy`.
struct SoakLinkPolicy {
    bool inject_loss = true;
    /// Frame loss. A separate stream from `outage_rng`, so a change in how
    /// many frames cross a link cannot move where the outages fall.
    uint64_t rng = 0x5ED52026CAFEBABEull;
    /// Outage placement and length.
    uint64_t outage_rng = 0x0A7A6E5EED5D2026ull;
    std::array<size_t, 14> down_until_tick{};
    size_t delivered = 0;
    size_t dropped = 0;
    size_t random_disconnects = 0;
    size_t planned_disconnects = 0;

    static uint32_t lcg(uint64_t& state) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(state >> 32);
    }

    uint32_t next_u32() { return lcg(rng); }

    uint32_t next_outage_u32() { return lcg(outage_rng); }

    size_t budget(size_t link) const { return original_link_quantum(link); }

    void maybe_churn(size_t tick) {
        if (tick == 90) {
            down_until_tick[0] = tick + 20;
            down_until_tick[1] = tick + 20;
            planned_disconnects += 1;
        }
        if (tick == 180) {
            down_until_tick[4] = tick + 15;
            down_until_tick[5] = tick + 15;
            planned_disconnects += 1;
        }
        if (tick == 320) {
            down_until_tick[2] = tick + 45;
            down_until_tick[3] = tick + 45;
            planned_disconnects += 1;
        }
        // Only the Gateway's replies to the station are lost, for longer
        // than the hop retry window: the station's Ordered Schema frames
        // reach the Gateway but their ACKs do not, so that stream gives up
        // on its frames and must resynchronise once the link returns. The
        // window is 8 retries 200 ms apart, each timer started when the
        // frame is modelled to have left the wire (path-estimation): about
        // 3 s for a 2.8 KB Schema frame, 4 s at this 250 ms tick. 6 s
        // clears it with margin.
        if (tick == SOAK_REPLY_OUTAGE_TICK) {
            down_until_tick[1] = tick + 24;
            planned_disconnects += 1;
        }
        // Random outages last 3-11 ticks (0.75-2.75 s): some outlast the
        // hop retry window too.
        if (tick % 37 == 0) {
            const size_t link = static_cast<size_t>(next_outage_u32()) % down_until_tick.size();
            down_until_tick[link] = tick + 3 + (static_cast<size_t>(next_outage_u32()) % 9);
            random_disconnects += 1;
        }
    }

    bool is_up(size_t link, size_t tick) const { return tick >= down_until_tick[link]; }

    bool should_drop(size_t link, std::span<const uint8_t> frame) {
        if (!inject_loss) return false;
        uint32_t divisor = 29;
        if (link == 2 || link == 3) {
            divisor = 5;
        } else if (link >= 8 && link <= 13) {
            divisor = 11;
        }
        const auto env = wire_format::peek_envelope(frame);
        const bool control_bias = env.is_ok() && (env.value().ty == DataType::RELIABLE_ACK ||
                                                  env.value().ty == DataType::RELIABLE_PACKET_REQUEST ||
                                                  env.value().ty == DataType::RELIABLE_PARTIAL_ACK);
        const uint32_t threshold = control_bias ? divisor * 2 : divisor;
        return next_u32() % threshold == 0;
    }

    void account_delivered() { delivered += 1; }

    void account_dropped() { dropped += 1; }

    /// `{:?}` of the policy.
    std::string debug() const {
        std::ostringstream out;
        out << "SoakLinkPolicy { inject_loss: " << (inject_loss ? "true" : "false") << ", rng: " << rng
            << ", outage_rng: " << outage_rng << ", down_until_tick: [";
        for (size_t i = 0; i < down_until_tick.size(); ++i) out << (i ? ", " : "") << down_until_tick[i];
        out << "], delivered: " << delivered << ", dropped: " << dropped
            << ", random_disconnects: " << random_disconnects << ", planned_disconnects: " << planned_disconnects
            << " }";
        return out.str();
    }
};

/// `deliver_soak_link`.
template <class F>
void deliver_soak_link(const FrameQueue& q, size_t link, size_t tick, SoakLinkPolicy& policy, F deliver) {
    if (!policy.is_up(link, tick)) return;
    for (auto& frame : drain_queue_limited(q, policy.budget(link))) {
        if (policy.should_drop(link, frame)) {
            policy.account_dropped();
            continue;
        }
        policy.account_delivered();
        deliver(std::move(frame));
    }
}

/// `SOAK_ORDERED_FAILURES`.
inline std::atomic<uint64_t> SOAK_ORDERED_FAILURES{0};

/// `SOAK_HOP_EXHAUSTED`.
inline std::atomic<uint64_t> SOAK_HOP_EXHAUSTED{0};

/// `tolerate_soak_backpressure`.
inline void tolerate_soak_backpressure(const Result<void>& result) {
    if (result.is_ok()) return;
    const TelemetryError& err = result.error();
    if (err.is(TelemetryError::Kind::PacketTooLarge) &&
        err.message().find("reliable history full") != std::string_view::npos) {
        return;
    }
    if (err.is(TelemetryError::Kind::HandlerError) &&
        err.message().find("ingress disabled") != std::string_view::npos) {
        return;
    }
    if (err.is(TelemetryError::Kind::HandlerError, "ordered end-to-end delivery exhausted retries")) {
        SOAK_ORDERED_FAILURES.fetch_add(1, std::memory_order_seq_cst);
        return;
    }
    // An outage longer than a hop's retry window gives up on the
    // frames in flight (reported once). The stream must resume: a
    // later "ordered hop stream failed" / "tx handler failed" is not
    // tolerated, and the recovery checks below require it to flow.
    if (err.is(TelemetryError::Kind::HandlerError, "ordered hop delivery exhausted retries")) {
        SOAK_HOP_EXHAUSTED.fetch_add(1, std::memory_order_seq_cst);
        return;
    }
    throw std::runtime_error("unexpected soak processing error: " + err.to_string());
}

/// `pump_soak_topology`.
inline void pump_soak_topology(const RocketTopology& topology, size_t tick, SoakLinkPolicy& policy) {
    const RocketTopology& t = topology;
    tolerate_soak_backpressure(t.gs->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.gw->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.rf->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.actuator->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.valve->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.daq->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.power->process_all_queues_with_timeout(0));
    tolerate_soak_backpressure(t.flight->process_all_queues_with_timeout(0));

    using Frame = std::vector<uint8_t>;
    deliver_soak_link(t.gs_gw_tx, 0, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.gw->rx_packed_from_side(t.gw_gs_side, frame)); });
    deliver_soak_link(t.gw_gs_tx, 1, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.gs->rx_packed_queue_from_side(frame, t.gs_gw_side));
    });
    deliver_soak_link(t.gs_rf_tx, 2, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.rf->rx_packed_from_side(t.rf_gs_side, frame)); });
    deliver_soak_link(t.rf_gs_tx, 3, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.gs->rx_packed_queue_from_side(frame, t.gs_rf_side));
    });
    deliver_soak_link(t.gw_ab_tx, 4, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.actuator->rx_packed_queue_from_side(frame, t.actuator_side));
    });
    deliver_soak_link(t.ab_gw_tx, 5, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.gw->rx_packed_from_side(t.gw_ab_side, frame)); });
    deliver_soak_link(t.gw_vb_tx, 6, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.valve->rx_packed_queue_from_side(frame, t.valve_side));
    });
    deliver_soak_link(t.vb_gw_tx, 7, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.gw->rx_packed_from_side(t.gw_vb_side, frame)); });
    deliver_soak_link(t.gw_daq_tx, 8, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.daq->rx_packed_queue_from_side(frame, t.daq_side));
    });
    deliver_soak_link(t.daq_gw_tx, 9, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.gw->rx_packed_from_side(t.gw_daq_side, frame));
    });
    deliver_soak_link(t.rf_pb_tx, 10, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.power->rx_packed_queue_from_side(frame, t.power_side));
    });
    deliver_soak_link(t.pb_rf_tx, 11, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.rf->rx_packed_from_side(t.rf_pb_side, frame)); });
    deliver_soak_link(t.rf_fc_tx, 12, tick, policy, [&](Frame frame) {
        tolerate_soak_backpressure(t.flight->rx_packed_queue_from_side(frame, t.flight_side));
    });
    deliver_soak_link(t.fc_rf_tx, 13, tick, policy,
                      [&](Frame frame) { tolerate_soak_backpressure(t.rf->rx_packed_from_side(t.rf_fc_side, frame)); });
}

/// `exercise_compact_side_transport_in_soak`.
inline void exercise_compact_side_transport_in_soak(const SharedNow& now) {
    const Hits received;
    auto receiver = Router::new_with_clock(
        RouterConfig::make({received.handler(DataEndpoint::named("RADIO"))}).with_sender("COMPACT_RX"),
        shared_clock(now));

    const FrameQueue link = new_queue();
    const FrameQueue ack_link = new_queue();
    auto sender = Router::new_with_clock(RouterConfig().with_sender("COMPACT_TX"), shared_clock(now));
    auto compact_options = [] {
        RouterSideOptions opts = RouterSideOptions()
                                     .with_ipv4_like_compact_header_target()
                                     .with_omitted_unchanged_compact_timestamps_for_type(DataType::named("GPS_DATA"));
        opts.reliable_enabled = true;
        opts.max_frame_bytes = 48;
        opts.max_side_transport_templates = 4;
        return opts;
    };
    const RouterSideId tx_side = sender->add_side_packed_with_options("compact-can-fd", push_to(link), compact_options());
    const RouterSideId rx_side =
        receiver->add_side_packed_with_options("compact-can-fd", push_to(ack_link), compact_options());
    unwrap(sender->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted));
    unwrap(sender->set_route_weight(std::nullopt, tx_side, 3));
    unwrap(sender->set_route_priority(std::nullopt, tx_side, 1));

    for (uint32_t seq = 0; seq < 12; ++seq) {
        std::vector<uint8_t> bytes;
        for (float v : {static_cast<float>(seq), 1.0f, 2.0f}) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof bits);
            for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(bits >> (8 * i)));
        }
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
        Packet pkt = unwrap(Packet::make(DataType::named("GPS_DATA"), eps, "COMPACT_TX", 77'000,
                                         SharedSlice<uint8_t>::from_vector(std::move(bytes))))
                         .with_nonce(static_cast<uint16_t>(seq + 1));
        unwrap(sender->tx(std::move(pkt)));
        unwrap(sender->process_all_queues_with_timeout(0));
        for (const auto& frame : drain_queue(link)) unwrap(receiver->rx_packed_queue_from_side(frame, rx_side));
        unwrap(receiver->process_all_queues_with_timeout(0));
        for (const auto& frame : drain_queue(ack_link)) unwrap(sender->rx_packed_queue_from_side(frame, tx_side));
        unwrap(sender->process_all_queues_with_timeout(0));
    }

    // ACK-gated sending may release the next queued message at the end of
    // a pump round; drain both directions after the final producer call.
    for (int i = 0; i < 100; ++i) {
        unwrap(sender->process_all_queues_with_timeout(0));
        for (const auto& frame : drain_queue(link)) unwrap(receiver->rx_packed_queue_from_side(frame, rx_side));
        unwrap(receiver->process_all_queues_with_timeout(0));
        for (const auto& frame : drain_queue(ack_link)) unwrap(sender->rx_packed_queue_from_side(frame, tx_side));
        if (received.len() == 12) break;
    }
    const auto stats = sender->export_runtime_stats();
    const auto side_it = std::find_if(stats.sides.begin(), stats.sides.end(),
                                      [](const auto& side) { return side.side_name == "compact-can-fd"; });
    ASSERT_NE(side_it, stats.sides.end()) << "missing compact side stats";
    const auto& side = *side_it;
    EXPECT_EQ(side.side_transport_compact_frames, 0u)
        << "compact=" << side.side_transport_compact_frames
        << ", omitted=" << side.side_transport_compact_omitted_timestamp_frames
        << ", full=" << side.side_transport_full_frames << ", received=" << received.len();
    // Template support stays enabled on the link, but reliable messages
    // must decode without prior dictionary state (including retransmits).
    EXPECT_GE(side.side_transport_full_frames, 12u);
    EXPECT_EQ(side.side_transport_compact_omitted_timestamp_frames, 0u);
    EXPECT_EQ(side.side_transport_compact_delta_frames, 0u);
    EXPECT_GT(side.side_transport_chunk_frames, 0u);
    std::vector<uint32_t> expected;
    for (uint32_t i = 0; i < 12; ++i) expected.push_back(i);
    EXPECT_EQ(received.snapshot(), expected);
}

}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
