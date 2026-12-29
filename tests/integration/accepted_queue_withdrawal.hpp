// Port of upstream tests/fixtures/accepted_queue/withdrawal.rs.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace accepted_queue::withdrawal {

using namespace sedsnet;
using namespace sedsnet::router;
using Bytes = std::vector<uint8_t>;

/// `Arc<Mutex<Vec<Vec<u8>>>>`.
struct Frames {
    std::mutex mu;
    std::vector<Bytes> values;
    std::vector<Bytes> drain() {
        std::lock_guard<std::mutex> g(mu);
        std::vector<Bytes> out = std::move(values);
        values.clear();
        return out;
    }
    void clear() {
        std::lock_guard<std::mutex> g(mu);
        values.clear();
    }
    std::vector<Bytes> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return values;
    }
};

/// `{mode:?}`.
inline const char* mode_name(ReliableMode mode) {
    switch (mode) {
        case ReliableMode::None:
            return "None";
        case ReliableMode::Ordered:
            return "Ordered";
        case ReliableMode::Unordered:
            return "Unordered";
    }
    return "?";
}

inline Bytes le_u64(uint64_t v) {
    Bytes out(8);
    for (size_t i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
    return out;
}

inline bool has_pending(const Router& source, uint64_t packet) {
    const auto rows = source.export_reliable_pending_stats();
    return std::any_of(rows.begin(), rows.end(), [packet](const auto& p) { return p.packet_id == packet; });
}

inline void run(ReliableMode mode) {
    const DataEndpoint ep = config::register_endpoint("PRESSURE_RECORDER", false).value();
    const DataEndpoint eps[1] = {ep};
    const DataType ty = config::register_data_type_with_description(
                            "PRESSURE_BATCH", "",
                            MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), eps, mode, 0)
                            .value();
    auto tick = std::make_shared<std::atomic<uint64_t>>(1000);
    auto clock = tick;
    std::shared_ptr<Router> source =
        Router::new_with_clock(RouterConfig::make({}).with_sender("VB"),
                               make_fn_clock([clock] { return clock->load(std::memory_order_seq_cst); }));
    auto wire = std::make_shared<Frames>();
    auto out = wire;
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.header_template_enabled = false;
    const RouterSideId side = source->add_side_packed_with_options(
        "CAN",
        [out](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> g(out->mu);
            out->values.emplace_back(b.begin(), b.end());
            return Ok();
        },
        opts);
    auto effects = std::make_shared<Frames>();
    auto seen = effects;
    clock = tick;
    std::vector<EndpointHandler> sink_handlers;
    sink_handlers.push_back(EndpointHandler::new_packet_handler(ep, [seen](const Packet& p) -> Result<void> {
        std::lock_guard<std::mutex> g(seen->mu);
        seen->values.emplace_back(p.payload().begin(), p.payload().end());
        return Ok();
    }));
    std::shared_ptr<Router> sink =
        Router::new_with_clock(RouterConfig::make(std::move(sink_handlers)).with_sender("DAQ"),
                               make_fn_clock([clock] { return clock->load(std::memory_order_seq_cst); }));
    auto receipts = std::make_shared<Frames>();
    auto receipts_out = receipts;
    const RouterSideId sink_side = sink->add_side_packed_with_options(
        "CAN",
        [receipts_out](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> g(receipts_out->mu);
            receipts_out->values.emplace_back(b.begin(), b.end());
            return Ok();
        },
        opts);
    source->clear_queues();
    sink->clear_queues();
    auto announce = [&](bool present) {
        std::vector<discovery::TopologyBoardNode> nodes;
        discovery::TopologyBoardNode gw;
        gw.sender_id = "GW";
        if (present) gw.connections = {"DAQ"};
        nodes.push_back(gw);
        if (present) {
            discovery::TopologyBoardNode daq;
            daq.sender_id = "DAQ";
            daq.reachable_endpoints = {ep};
            daq.connections = {"GW"};
            nodes.push_back(daq);
        }
        auto p = discovery::build_discovery_topology("GW", tick->load(std::memory_order_seq_cst), nodes);
        ASSERT_TRUE(p.is_ok());
        const auto packed = wire_format::pack_packet(p.value());
        ASSERT_TRUE(source->rx_packed_from_side(packed, side).is_ok());
    };
    ASSERT_NO_FATAL_FAILURE(announce(true));
    source->clear_queues();
    wire->clear();
    const uint32_t first_value[1] = {52};
    ASSERT_TRUE(source->log_queue<uint32_t>(ty, first_value).is_ok());
    ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
    const auto pending = source->export_reliable_pending_stats();
    auto found = std::find_if(pending.begin(), pending.end(), [ty](const auto& p) { return p.data_type == ty; });
    ASSERT_NE(found, pending.end()) << "actual packed publication must create pending owner";
    const uint64_t packet = found->packet_id;
    {
        const auto frames = wire->snapshot();
        ASSERT_TRUE(std::any_of(frames.begin(), frames.end(),
                                [packet](const Bytes& b) {
                                    auto id = wire_format::packet_id_from_wire(b);
                                    return id.is_ok() && id.value() == packet;
                                }))
            << "real frozen data never reached transport";
    }
    // Lose the first physical transmission, then receive a real packed bridge
    // snapshot which temporarily no longer lists DAQ. No receipt has arrived.
    wire->clear();
    tick->store(1010, std::memory_order_seq_cst);
    ASSERT_NO_FATAL_FAILURE(announce(false));
    ASSERT_TRUE(has_pending(*source, packet))
        << "route withdrawal retired " << mode_name(mode) << " without a destination ACK";
    tick->store(1020, std::memory_order_seq_cst);
    ASSERT_NO_FATAL_FAILURE(announce(true));
    bool actual_ack = false;
    const Bytes packet_le = le_u64(packet);
    for (int i = 0; i < 30; ++i) {
        tick->fetch_add(100, std::memory_order_seq_cst);
        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        for (const auto& b : wire->drain()) {
            ASSERT_TRUE(sink->rx_packed_from_side(b, sink_side).is_ok());
        }
        ASSERT_TRUE(sink->process_all_queues_with_timeout(0).is_ok());
        for (const auto& b : receipts->drain()) {
            auto p = wire_format::unpack_packet(b);
            if (p.is_ok() && p.value().data_type() == DataType::RELIABLE_ACK &&
                std::equal(p.value().payload().begin(), p.value().payload().end(), packet_le.begin(),
                           packet_le.end())) {
                actual_ack = true;
            }
            ASSERT_TRUE(source->rx_packed_from_side(b, side).is_ok());
        }
        if (actual_ack && !has_pending(*source, packet)) break;
    }
    ASSERT_EQ(effects->snapshot(), (std::vector<Bytes>{{52, 0, 0, 0}})) << "must deliver original batch exactly once";
    ASSERT_TRUE(actual_ack) << "test never delivered a real destination ACK";
    ASSERT_FALSE(has_pending(*source, packet)) << "real destination ACK did not retire pending";
    // Permanently absent owners must still release bounded retry state.
    const uint32_t second_value[1] = {56};
    ASSERT_TRUE(source->log_queue<uint32_t>(ty, second_value).is_ok());
    ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
    const auto second = source->export_reliable_pending_stats();
    auto second_found =
        std::find_if(second.begin(), second.end(), [ty](const auto& p) { return p.data_type == ty; });
    ASSERT_NE(second_found, second.end()) << "second pending publication";
    const uint64_t doomed = second_found->packet_id;
    wire->clear();
    ASSERT_NO_FATAL_FAILURE(announce(false));
    ASSERT_TRUE(has_pending(*source, doomed));
    const config::RuntimeTuningConfig tuning = config::runtime_tuning_config();
    for (uint32_t i = 0; i < tuning.reliable_max_retries + 4; ++i) {
        tick->fetch_add(static_cast<uint64_t>(tuning.reliable_retransmit_ms) + 1, std::memory_order_seq_cst);
        (void)source->process_all_queues_with_timeout(0);
        (void)source->process_all_queues_with_timeout(0);
        wire->clear();
    }
    ASSERT_FALSE(has_pending(*source, doomed)) << "permanently absent owner exceeded its retry bound";
    ASSERT_EQ(effects->snapshot().size(), 1u) << "absent-owner fixture accidentally delivered data";
    std::printf("ROUTE_WITHDRAWAL_PASS mode=%s packet=%llu bounded_timeout=true\n", mode_name(mode),
                static_cast<unsigned long long>(packet));
}

}  // namespace accepted_queue::withdrawal
