// Shared helpers for the Relay test ports (tests/router/relay_*.cpp): the
// private items upstream's src/tests/relay_legacy_contracts.rs defines for
// its submodules (`RelayTxItem`, `RouterInner::push_tx` / `push_rx`,
// `Relay::learn_discovery_item`, `queued_data`, `queued_destination`,
// `drain_originals_without_reliable_timeouts`), on top of routing_support.hpp.
#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>
#include <vector>

#include "discovery.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "reliable_support.hpp"
#include "routing_support.hpp"
#include "wire_format.hpp"

namespace sedsnet::relay_test {

using namespace sedsnet::routing_test;
using relay::Relay;
using relay::RelayConfig;
using relay::RelaySideId;
using relay::RelaySideOptions;
using router::QueuedDelivery;
using router::RouterInner;
using router::RouterItem;
using router::RouterRxItem;
using router::Router;
using router::RouterTxItem;
using router::TxQueued;
using router::TxWork;
using packet::sender_address_u32;
using queue::BoundedDeque;
using test::reliable::bytes_of;
using test::reliable::filled;
using test::reliable::le_u64;

/// `struct RelayTxItem` (relay_legacy_contracts.rs).
struct RelayTxItem {
    std::optional<size_t> src;
    size_t dst = 0;
    RouterItem data;
    uint8_t priority = 0;
    uint64_t retry_after_ms = 0;

    /// `RelayTxItem::into_shared`.
    TxQueued into_shared() const {
        TxQueued q;
        q.disposable = router::TX_DISPOSABLE;
        q.item = RouterTxItem::ToSide{src, dst, data};
        q.ignore_local = true;
        q.priority = priority;
        q.delivery_state = QueuedDelivery::Untracked;
        q.accepted_type = 0;
        q.deferred_since_ms = 0;
        q.retry_after_ms = retry_after_ms;
        return q;
    }
    /// `ByteCost for RelayTxItem`.
    size_t byte_cost() const { return into_shared().byte_cost(); }
};

/// `RouterInner::push_tx`.
inline Result<void> push_tx(RouterInner& st, const RelayTxItem& item) { return st.push_transmit(item.into_shared()); }
/// `RouterInner::push_rx`.
inline Result<void> push_rx(RouterInner& st, RouterRxItem item) { return st.push_received(std::move(item)); }

/// `Relay::learn_discovery_item`.
inline Result<void> learn_discovery_item(const Relay& relay, size_t side, const RouterItem& data) {
    if (const Packet* packet = data.as_packet()) {
        auto r = relay.core.learn_discovery_packet(*packet, side, true);
        if (r.is_err()) return Err(r.error());
        return Ok();
    }
    auto unpacked = wire_format::unpack_packet(data.as_packed()->span());
    if (unpacked.is_err()) return Err(unpacked.error());
    auto r = relay.core.learn_discovery_packet(unpacked.value(), side, true);
    if (r.is_err()) return Err(r.error());
    return Ok();
}

/// `#[cfg(test)] Router::send_reliable_to_side`, reached through the relay.
inline Result<void> send_reliable_to_side(const Relay& relay, size_t side, RouterItem data, bool relayed) {
    return test::reliable::send_reliable_to_side(relay.core, side, std::move(data), relayed);
}

/// `#[cfg(test)] Router::note_reliable_return_route`: acquire and
/// immediately retire the admission lease.
inline bool note_reliable_return_route(const Relay& relay, size_t side, uint64_t packet_id) {
    auto guard = relay.core.begin_reliable_local_admission(side, packet_id);
    return guard.is_ok() && guard.value().has_value();
}

/// `#[cfg(test)] Router::test_hop_history_retired` (router.rs).
inline bool test_hop_history_retired(const Router& router, size_t side, DataType ty) {
    auto st = router.state.lock();
    auto it = st->reliable_tx.find(Router::reliable_key(side, ty));
    return it != st->reliable_tx.end() && it->second.next_seq != 0 && it->second.sent.empty() &&
           it->second.sent_order.is_empty();
}

/// `#[cfg(test)] Router::test_hold_schema_owner` (reliable_tx.rs): send a
/// real schema packet reliably on `side` and return the retained (seq,
/// bytes) of its original.
inline Result<std::pair<uint32_t, router::SharedBytes>> test_hold_schema_owner(const Router& router, size_t side,
                                                                                uint64_t at) {
    SEDS_TRY_ASSIGN(Packet packet, discovery::build_discovery_schema(router.sender_arc().view(), at));
    SEDS_TRY(test::reliable::send_reliable_to_side(router, side, RouterItem::from_packet(std::move(packet)), false));
    std::pair<uint32_t, router::SharedBytes> retained;
    {
        auto state = router.state.lock();
        auto stream = state->reliable_tx.find(std::make_pair(side, DataType::DISCOVERY_SCHEMA.as_u32()));
        if (stream == state->reliable_tx.end()) return Err(TelemetryError::HandlerError("fixture schema stream absent"));
        if (stream->second.sent_order.empty()) return Err(TelemetryError::HandlerError("fixture schema owner absent"));
        const uint32_t seq = *stream->second.sent_order.back();
        auto sent = stream->second.sent.find(seq);
        if (sent == stream->second.sent.end()) return Err(TelemetryError::HandlerError("fixture schema history absent"));
        retained = std::make_pair(seq, sent->second.bytes);
    }
    SEDS_TRY_ASSIGN(const wire_format::TelemetryFrameInfo frame,
                    wire_format::peek_frame_info_unchecked(std::span<const uint8_t>(retained.second)));
    if (frame.envelope.ty != DataType::DISCOVERY_SCHEMA || frame.envelope.timestamp_ms != at ||
        !(frame.reliable && frame.reliable->seq == retained.first && frame.reliable->seq > 0 &&
          frame.reliable->flags == 0)) {
        return Err(TelemetryError::HandlerError("fixture schema is not sequenced original"));
    }
    return retained;
}

/// `frames.collect::<Vec<_>>()` of a `SideTransportFrames` iterator.
inline std::vector<std::vector<uint8_t>> collect_frames(side_transport::SideTransportFrames frames) {
    std::vector<std::vector<uint8_t>> out;
    while (auto frame = frames.next()) {
        const std::span<const uint8_t> bytes(*frame);
        out.emplace_back(bytes.begin(), bytes.end());
    }
    return out;
}

/// `queued_data`: the original publication of a queued item (panics on a
/// replay marker).
inline const RouterItem& queued_data(const TxQueued& queued) {
    if (const auto* to_side = std::get_if<RouterTxItem::ToSide>(&queued.item.v)) return to_side->data;
    if (const auto* broadcast = std::get_if<RouterTxItem::Broadcast>(&queued.item.v)) return broadcast->data;
    ADD_FAILURE() << "expected original publication, found replay marker";
    std::abort();
}

/// `queued_destination`.
inline size_t queued_destination(const TxQueued& queued) {
    if (const auto* to_side = std::get_if<RouterTxItem::ToSide>(&queued.item.v)) return to_side->dst;
    ADD_FAILURE() << "expected side-owned original publication";
    std::abort();
}

/// `drain_originals_without_reliable_timeouts`: keep the baseline ACK
/// outstanding: dispatch actual queued originals but do not generate retries
/// or consume shared replay markers in this cadence test.
inline Result<void> drain_originals_without_reliable_timeouts(const Relay& relay) {
    for (;;) {
        std::optional<TxQueued> queued;
        {
            auto state = relay.core.state.lock();
            std::optional<size_t> at;
            size_t i = 0;
            for (const auto& q : state->transmit_queue.iter()) {
                if (std::holds_alternative<RouterTxItem::ToSide>(q.item.v) &&
                    q.retry_after_ms <= relay.core.clock->now_ms()) {
                    at = i;
                    break;
                }
                ++i;
            }
            if (at) queued = state->transmit_queue.remove_pos(*at);
        }
        if (!queued) return Ok();
        TxWork work;
        work.queued = std::move(*queued);
        work.claim = std::nullopt;
        work.owed_turn = false;
        SEDS_TRY(relay.core.dispatch_queued_item(std::move(work)));
    }
}

}  // namespace sedsnet::relay_test
