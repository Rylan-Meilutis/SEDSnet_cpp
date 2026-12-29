// Relay-role helpers for the router tests that drive upstream's `Relay`
// facade (src/relay.rs), plus the `#[cfg(test)]` `Router::debug_*`
// accessors of upstream src/router/memory_stats.rs that those tests read.
// Upstream's relay tests reach the shared engine through a cfg(test)
// `Deref<Target = Router>`; here that is the public `Relay::core`.
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

#include <algorithm>

#include "discovery.hpp"
#include "message_meta.hpp"
#include "relay.hpp"
#include "wire_format.hpp"
#include "router.hpp"

namespace sedsnet::routing_test {

using relay::Relay;
using relay::RelayConfig;
using relay::RelaySideId;
using relay::RelaySideOptions;

/// `Relay::new(clock)`.
inline std::unique_ptr<Relay> new_relay(std::unique_ptr<router::Clock> clock) {
    return std::make_unique<Relay>(std::move(clock));
}

/// `Relay::new_with_config(cfg, clock)`.
inline std::unique_ptr<Relay> new_relay_with_config(RelayConfig cfg, std::unique_ptr<router::Clock> clock) {
    return std::make_unique<Relay>(std::move(cfg), std::move(clock));
}

/// A packet side handler that accepts and drops everything (`|_pkt| Ok(())`).
inline ArcFn<Result<void>(const Packet&)> ignore_packets() {
    return ArcFn<Result<void>(const Packet&)>([](const Packet&) -> Result<void> { return Ok(); });
}

// ---- router/memory_stats.rs #[cfg(test)] accessors ----

/// `Router::debug_end_to_end_tracked_count`.
inline size_t debug_end_to_end_tracked_count(const router::Router& r) {
    auto st = r.state.lock();
    return st->end_to_end_reliable_tx.size();
}

/// `Router::debug_side_storage`: `(sides.len(), sides.capacity())`.
inline std::pair<size_t, size_t> debug_side_storage(const router::Router& r) {
    auto st = r.state.lock();
    return {st->sides.get().size(), st->sides.get().capacity()};
}

/// `Router::debug_queue_lengths`: `(received, transmit, recent_rx)`.
inline std::tuple<size_t, size_t, size_t> debug_queue_lengths(const router::Router& r) {
    auto st = r.state.lock();
    return {st->received_queue.len(), st->transmit_queue.len(), st->recent_rx.len()};
}

/// `Router::debug_shared_queue_bytes_used`.
inline size_t debug_shared_queue_bytes_used(const router::Router& r) {
    auto st = r.state.lock();
    return st->shared_queue_bytes_used();
}

/// `Router::debug_recent_rx_capacity`: `(recent_rx.capacity(), max_bytes())`.
inline std::pair<size_t, size_t> debug_recent_rx_capacity(const router::Router& r) {
    auto st = r.state.lock();
    return {st->recent_rx.capacity(), st->recent_rx.max_bytes()};
}

/// `Router::debug_reliable_return_route_count`.
inline size_t debug_reliable_return_route_count(const router::Router& r) {
    auto st = r.state.lock();
    return st->reliable_return_routes.size();
}

// ---- router/public_io.rs #[cfg(test)] accessors ----

/// `Router::debug_end_to_end_acked_destination_count`.
inline std::optional<size_t> debug_end_to_end_acked_destination_count(const router::Router& r, uint64_t id) {
    auto st = r.state.lock();
    const auto& cache = st->forwarded_receipts.get();
    if (!cache) return std::nullopt;
    auto it = cache->destinations.find(id);
    if (it == cache->destinations.end()) return std::nullopt;
    return it->second.size();
}

/// `Router::debug_end_to_end_acked_packet_count`.
inline size_t debug_end_to_end_acked_packet_count(const router::Router& r) {
    auto st = r.state.lock();
    const auto& cache = st->forwarded_receipts.get();
    return cache ? cache->destinations.size() : 0;
}

/// A `RELIABLE_ACK` end-to-end receipt `Packet::new(ReliableAck, schema
/// endpoints, sender, ts, packet_id.to_le_bytes())`.
inline Packet e2e_ack_packet(std::string_view sender, uint64_t ts, uint64_t packet_id) {
    uint8_t raw[8];
    for (size_t i = 0; i < 8; ++i) raw[i] = static_cast<uint8_t>(packet_id >> (8 * i));
    const auto meta = message_meta(DataType::RELIABLE_ACK);
    auto pkt = Packet::make(DataType::RELIABLE_ACK, meta.endpoints.span(), sender, ts,
                            sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(raw, 8)));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

// ---- router/reliable_tx.rs #[cfg(test)] fixtures ----

/// `Router::test_hold_schema_owner`: a real valid schema packet and real
/// transport retention (the side's retained sequenced original).
inline Result<std::pair<uint32_t, router::SharedBytes>> test_hold_schema_owner(const router::Router& r,
                                                                               router::RouterSideId side,
                                                                               uint64_t at) {
    SEDS_TRY_ASSIGN(Packet packet, discovery::build_discovery_schema(r.sender_arc().view(), at));
    {
        // `send_reliable_to_side` -> `send_reliable_to_side_with_service`.
        bool admitted = false;
        SEDS_TRY_ASSIGN(router::SideTxAdmission admission, r.admit_side_tx(side));
        SEDS_TRY(r.send_reliable_to_admitted_side_with_service(admission, router::RouterItem::from_packet(std::move(packet)),
                                                               false, admitted, router::EgressService{}));
    }
    std::pair<uint32_t, router::SharedBytes> retained;
    {
        auto state = r.state.lock();
        auto stream = state->reliable_tx.find({side, DataType::DISCOVERY_SCHEMA.as_u32()});
        if (stream == state->reliable_tx.end()) return Err(TelemetryError::HandlerError("fixture schema stream absent"));
        const uint32_t* seq = stream->second.sent_order.back();
        if (seq == nullptr) return Err(TelemetryError::HandlerError("fixture schema owner absent"));
        auto sent = stream->second.sent.find(*seq);
        if (sent == stream->second.sent.end()) return Err(TelemetryError::HandlerError("fixture schema history absent"));
        retained = {*seq, sent->second.bytes};
    }
    SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo frame,
                    wire_format::peek_frame_info_unchecked(static_cast<std::span<const uint8_t>>(retained.second)));
    if (frame.envelope.ty != DataType::DISCOVERY_SCHEMA || frame.envelope.timestamp_ms != at ||
        !(frame.reliable && frame.reliable->seq == retained.first && frame.reliable->seq > 0 &&
          frame.reliable->flags == 0)) {
        return Err(TelemetryError::HandlerError("fixture schema is not sequenced original"));
    }
    return retained;
}

/// `Router::test_schema_owner_current`.
inline bool test_schema_owner_current(const router::Router& r, router::RouterSideId side,
                                      const std::pair<uint32_t, router::SharedBytes>& original) {
    auto state = r.state.lock();
    auto stream = state->reliable_tx.find({side, DataType::DISCOVERY_SCHEMA.as_u32()});
    if (stream == state->reliable_tx.end()) return false;
    auto sent = stream->second.sent.find(original.first);
    if (sent == stream->second.sent.end()) return false;
    const auto a = static_cast<std::span<const uint8_t>>(sent->second.bytes);
    const auto b = static_cast<std::span<const uint8_t>>(original.second);
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
}

}  // namespace sedsnet::routing_test
