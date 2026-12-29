// Port of upstream tests/fixtures/accepted_queue/route_churn.rs.
//
// True end-to-end reliable causal fixture: packed transports only.
// Known unrelated GB, accepted close, no-owner drains, then real GS discovery.
// Hold actual GS E2E receipt bytes to prove pending ownership before retirement.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace accepted_queue::route_churn {

using namespace sedsnet;
using namespace sedsnet::router;

/// `Arc<Mutex<VecDeque<Vec<u8>>>>`.
struct WireQueue {
    std::mutex mu;
    std::deque<std::vector<uint8_t>> frames;
};
using Wire = std::shared_ptr<WireQueue>;
using Bytes = std::vector<uint8_t>;

inline std::vector<Bytes> take(const Wire& wire) {
    std::lock_guard<std::mutex> g(wire->mu);
    std::vector<Bytes> out(std::make_move_iterator(wire->frames.begin()),
                           std::make_move_iterator(wire->frames.end()));
    wire->frames.clear();
    return out;
}

inline void push(const Wire& wire, std::span<const uint8_t> bytes) {
    std::lock_guard<std::mutex> g(wire->mu);
    wire->frames.emplace_back(bytes.begin(), bytes.end());
}

inline void endpoint(const Router& router, RouterSideId side, const Bytes& bytes) {
    if (router.rx_packed_from_side(bytes, side).is_err()) {
        // `.unwrap()` upstream.
        std::fprintf(stderr, "rx_packed_from_side failed\n");
        std::abort();
    }
}

inline std::optional<uint64_t> e2e_ack_id(const Bytes& bytes) {
    auto envelope = wire_format::peek_envelope(bytes);
    if (envelope.is_err()) return std::nullopt;
    if (envelope.value().ty != DataType::RELIABLE_ACK || envelope.value().target_senders.size() < 2) {
        return std::nullopt;
    }
    auto packet = wire_format::unpack_packet(bytes);
    if (packet.is_err()) return std::nullopt;
    const auto payload = packet.value().payload();
    if (payload.size() != 8) return std::nullopt;
    uint64_t id = 0;
    for (size_t i = 0; i < 8; ++i) id |= static_cast<uint64_t>(payload[i]) << (8 * i);
    return id;
}

inline bool count_type(std::span<const uint8_t> bytes, DataType ty) {
    auto env = wire_format::peek_envelope(bytes);
    return env.is_ok() && env.value().ty == ty;
}

inline void require(std::vector<std::string>& failures, bool condition, std::string message) {
    if (!condition) failures.push_back(std::move(message));
}

/// `{:?}` of a `Vec<Vec<u8>>`.
inline std::string debug(const std::vector<Bytes>& v) {
    std::ostringstream os;
    os << '[';
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) os << ", ";
        os << '[';
        for (size_t j = 0; j < v[i].size(); ++j) os << (j ? ", " : "") << unsigned(v[i][j]);
        os << ']';
    }
    os << ']';
    return os.str();
}

template <class T>
std::string debug_ints(const std::vector<T>& v) {
    std::ostringstream os;
    os << '[';
    for (size_t i = 0; i < v.size(); ++i) os << (i ? ", " : "") << v[i];
    os << ']';
    return os.str();
}

/// `Arc<Mutex<Vec<Vec<u8>>>>`.
struct Effects {
    std::mutex mu;
    std::vector<Bytes> values;
    std::vector<Bytes> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return values;
    }
};

inline void run() {
    const DataEndpoint local = config::register_endpoint("PACKED_CHURN_LOCAL", false).value();
    const DataEndpoint remote = config::register_endpoint("PACKED_CHURN_REMOTE", false).value();
    const DataEndpoint unrelated = config::register_endpoint("PACKED_CHURN_GB_ONLY", false).value();
    const DataEndpoint both[2] = {local, remote};
    const DataType ty = config::register_data_type_with_description(
                            "PACKED_CHURN_CLOSE_OPEN", "",
                            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), both,
                            ReliableMode::Ordered, 255)
                            .value();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto now = clock;
    auto locals = std::make_shared<Effects>();
    auto local_effects = locals;
    std::vector<EndpointHandler> source_handlers;
    source_handlers.push_back(
        EndpointHandler::new_packet_handler(local, [local_effects](const Packet& packet) -> Result<void> {
            std::lock_guard<std::mutex> g(local_effects->mu);
            local_effects->values.emplace_back(packet.payload().begin(), packet.payload().end());
            return Ok();
        }));
    std::shared_ptr<Router> source =
        Router::new_with_clock(RouterConfig::make(std::move(source_handlers)).with_sender("VB"),
                               make_fn_clock([now] { return now->load(std::memory_order_seq_cst); }));
    Wire outgoing = std::make_shared<WireQueue>();
    auto tx = outgoing;
    auto data_transmits = std::make_shared<std::atomic<size_t>>(0);
    auto count = data_transmits;
    const RouterSideId source_side =
        source->add_side_packed("shared-can", [ty, count, tx](std::span<const uint8_t> bytes) -> Result<void> {
            if (count_type(bytes, ty)) count->fetch_add(1, std::memory_order_seq_cst);
            push(tx, bytes);
            return Ok();
        });
    now = clock;
    std::vector<EndpointHandler> gb_handlers;
    gb_handlers.push_back(EndpointHandler::new_packet_handler(unrelated, [](const Packet&) -> Result<void> { return Ok(); }));
    std::shared_ptr<Router> gb =
        Router::new_with_clock(RouterConfig::make(std::move(gb_handlers)).with_sender("GB"),
                               make_fn_clock([now] { return now->load(std::memory_order_seq_cst); }));
    Wire gb_out = std::make_shared<WireQueue>();
    auto gb_tx = gb_out;
    const RouterSideId gb_side = gb->add_side_packed("shared-can", [gb_tx](std::span<const uint8_t> bytes) -> Result<void> {
        push(gb_tx, bytes);
        return Ok();
    });
    source->clear_queues();
    gb->clear_queues();
    ASSERT_TRUE(gb->announce_discovery().is_ok());
    for (int i = 0; i < 15; ++i) {
        (void)gb->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(gb_out)) endpoint(*source, source_side, bytes);
        (void)source->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(outgoing)) endpoint(*gb, gb_side, bytes);
    }
    source->clear_queues();
    gb->clear_queues();
    take(outgoing);
    take(gb_out);
    data_transmits->store(0, std::memory_order_seq_cst);
    std::vector<std::string> failures;
    const uint8_t close_cmd[1] = {0};
    ASSERT_TRUE(source->log_queue<uint8_t>(ty, close_cmd).is_ok()) << "close must be accepted";
    std::vector<size_t> no_route_queue_lens;
    for (int i = 0; i < 3; ++i) {
        clock->fetch_add(300, std::memory_order_seq_cst);
        (void)source->process_all_queues_with_timeout(0);
        no_route_queue_lens.push_back(source->export_runtime_stats().queues.tx_len);
        for (const auto& bytes : take(outgoing)) endpoint(*gb, gb_side, bytes);
        (void)gb->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(gb_out)) endpoint(*source, source_side, bytes);
    }
    const std::vector<Bytes> locals_without_owner = locals->snapshot();
    const size_t sent_without_owner = data_transmits->load(std::memory_order_seq_cst);
    require(failures, locals_without_owner == std::vector<Bytes>{{0}},
            "accepted close local effects after no-route drains: " + debug(locals_without_owner));
    require(failures,
            std::all_of(no_route_queue_lens.begin(), no_route_queue_lens.end(), [](size_t len) { return len > 0; }),
            "accepted close owner not retained across no-route drains: " + debug_ints(no_route_queue_lens));
    require(failures, sent_without_owner == 0,
            "command sent before any peer owned requested endpoint: " + std::to_string(sent_without_owner));
    // New peer is a real Router whose actual handler owns the formerly missing endpoint.
    auto remote_effects = std::make_shared<Effects>();
    auto effects = remote_effects;
    now = clock;
    std::vector<EndpointHandler> sink_handlers;
    sink_handlers.push_back(
        EndpointHandler::new_packet_handler(remote, [effects](const Packet& packet) -> Result<void> {
            std::lock_guard<std::mutex> g(effects->mu);
            effects->values.emplace_back(packet.payload().begin(), packet.payload().end());
            return Ok();
        }));
    std::shared_ptr<Router> sink =
        Router::new_with_clock(RouterConfig::make(std::move(sink_handlers)).with_sender("GS"),
                               make_fn_clock([now] { return now->load(std::memory_order_seq_cst); }));
    Wire sink_out = std::make_shared<WireQueue>();
    auto sink_tx = sink_out;
    const RouterSideId sink_side =
        sink->add_side_packed("shared-can", [sink_tx](std::span<const uint8_t> bytes) -> Result<void> {
            push(sink_tx, bytes);
            return Ok();
        });
    sink->clear_queues();
    ASSERT_TRUE(sink->announce_discovery().is_ok());
    std::vector<std::pair<uint64_t, Bytes>> held_receipts;
    for (int i = 0; i < 12; ++i) {
        clock->fetch_add(10, std::memory_order_seq_cst);
        (void)sink->process_all_queues_with_timeout(0);
        for (auto& bytes : take(sink_out)) {
            if (auto id = e2e_ack_id(bytes)) {
                held_receipts.emplace_back(*id, std::move(bytes));
            } else {
                endpoint(*source, source_side, bytes);
                endpoint(*gb, gb_side, bytes);
            }
        }
        (void)source->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(outgoing)) {
            endpoint(*gb, gb_side, bytes);
            endpoint(*sink, sink_side, bytes);
        }
        (void)gb->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(gb_out)) {
            endpoint(*source, source_side, bytes);
            endpoint(*sink, sink_side, bytes);
        }
    }
    const uint8_t open_cmd[1] = {1};
    ASSERT_TRUE(source->log_queue<uint8_t>(ty, open_cmd).is_ok()) << "open must be accepted behind retained close";
    for (int i = 0; i < 5; ++i) {
        clock->fetch_add(10, std::memory_order_seq_cst);
        (void)source->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(outgoing)) {
            endpoint(*gb, gb_side, bytes);
            endpoint(*sink, sink_side, bytes);
        }
        (void)sink->process_all_queues_with_timeout(0);
        for (auto& bytes : take(sink_out)) {
            if (auto id = e2e_ack_id(bytes)) {
                held_receipts.emplace_back(*id, std::move(bytes));
            } else {
                endpoint(*source, source_side, bytes);
                endpoint(*gb, gb_side, bytes);
            }
        }
    }
    const auto before_ack = source->export_reliable_pending_stats();
    std::vector<diagnostics::ReliablePendingStats> status_pending;
    for (const auto& row : before_ack) {
        if (row.data_type == ty) status_pending.push_back(row);
    }
    std::vector<uint64_t> matched_ack_ids;
    for (const auto& [id, bytes] : held_receipts) {
        (void)bytes;
        if (std::any_of(status_pending.begin(), status_pending.end(),
                        [id = id](const auto& row) { return row.packet_id == id; })) {
            matched_ack_ids.push_back(id);
        }
    }
    require(failures, !status_pending.empty(),
            "packed status did not create true E2E pending ownership before peer ACK");
    require(failures, !matched_ack_ids.empty(), "no actual GS owner ACK bytes matched a pending status packet");
    const std::vector<Bytes> before_ack_remote = remote_effects->snapshot();
    require(failures, before_ack_remote == std::vector<Bytes>{{0}},
            "before first owner ACK, remote Ordered effects must be close only: " + debug(before_ack_remote));
    std::vector<uint64_t> pending_ids_before;
    for (const auto& row : status_pending) pending_ids_before.push_back(row.packet_id);
    for (const auto& [id, bytes] : held_receipts) {
        (void)id;
        endpoint(*source, source_side, bytes);
    }
    held_receipts.clear();
    (void)source->process_all_queues_with_timeout(0);
    const auto after_first_ack = source->export_reliable_pending_stats();
    require(failures,
            std::all_of(matched_ack_ids.begin(), matched_ack_ids.end(),
                        [&](uint64_t id) {
                            return std::none_of(after_first_ack.begin(), after_first_ack.end(),
                                                [id](const auto& row) { return row.packet_id == id; });
                        }),
            "delivering actual GS owner ACK bytes did not retire matching pending packet");
    size_t delivered_receipts = matched_ack_ids.size();
    for (int i = 0; i < 60; ++i) {
        clock->fetch_add(20, std::memory_order_seq_cst);
        (void)source->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(outgoing)) {
            endpoint(*gb, gb_side, bytes);
            endpoint(*sink, sink_side, bytes);
        }
        (void)gb->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(gb_out)) {
            endpoint(*source, source_side, bytes);
            endpoint(*sink, sink_side, bytes);
        }
        (void)sink->process_all_queues_with_timeout(0);
        for (const auto& bytes : take(sink_out)) {
            if (e2e_ack_id(bytes).has_value()) delivered_receipts += 1;
            endpoint(*source, source_side, bytes);
            endpoint(*gb, gb_side, bytes);
        }
        const auto pending_now = source->export_reliable_pending_stats();
        if (remote_effects->snapshot() == std::vector<Bytes>{{0}, {1}} &&
            std::all_of(pending_now.begin(), pending_now.end(), [ty](const auto& row) { return row.data_type != ty; }) &&
            source->export_runtime_stats().queues.tx_len == 0) {
            break;
        }
    }
    const std::vector<Bytes> received = remote_effects->snapshot();
    const std::vector<Bytes> local_seen = locals->snapshot();
    const auto pending = source->export_reliable_pending_stats();
    const size_t pending_of_ty = static_cast<size_t>(
        std::count_if(pending.begin(), pending.end(), [ty](const auto& row) { return row.data_type == ty; }));
    require(failures, received == std::vector<Bytes>{{0}, {1}},
            "accepted close/open lost, duplicated or reordered remotely: " + debug(received));
    require(failures, local_seen == std::vector<Bytes>{{0}, {1}},
            "local close/open effects repeated or lost: " + debug(local_seen));
    require(failures, pending_of_ty == 0,
            "status E2E pending remains after real receipts: " + std::to_string(pending.size()) + " rows");
    std::printf(
        "TRACE no_route_tx=%s local_before_owner=%s status_wire_before_owner=%zu pending_status_ids_before_ack=%s "
        "matching_actual_gs_ack_ids=%s ack_deliveries=%zu before_ack_remote=%s remote=%s local=%s pending_after=%zu\n",
        debug_ints(no_route_queue_lens).c_str(), debug(locals_without_owner).c_str(), sent_without_owner,
        debug_ints(pending_ids_before).c_str(), debug_ints(matched_ack_ids).c_str(), delivered_receipts,
        debug(before_ack_remote).c_str(), debug(received).c_str(), debug(local_seen).c_str(), pending_of_ty);
    if (!failures.empty()) {
        for (const auto& failure : failures) std::fprintf(stderr, "FAIL %s\n", failure.c_str());
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(1);
    }
    std::printf(
        "PASS packed transport: accepted close survives three no-owner drains; real GS discovery restores ordered "
        "close/open exactly once; pending exists before actual peer receipt bytes retire it\n");
}

}  // namespace accepted_queue::route_churn
