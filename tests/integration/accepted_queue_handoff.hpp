// Port of upstream tests/fixtures/accepted_queue/handoff.rs.
//
// Real packed transport failure and concurrent claim regressions; no hardware.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace accepted_queue::handoff {

using namespace sedsnet;
using namespace sedsnet::router;

/// `Arc<Mutex<VecDeque<Vec<u8>>>>`.
struct WireQueue {
    std::mutex mu;
    std::deque<std::vector<uint8_t>> frames;
};
using Wire = std::shared_ptr<WireQueue>;

inline std::vector<std::vector<uint8_t>> take(const Wire& w) {
    std::lock_guard<std::mutex> g(w->mu);
    std::vector<std::vector<uint8_t>> out(std::make_move_iterator(w->frames.begin()),
                                          std::make_move_iterator(w->frames.end()));
    w->frames.clear();
    return out;
}

inline void feed(const Wire& w, const Router& r, RouterSideId s) {
    for (const auto& b : take(w)) {
        ASSERT_TRUE(r.rx_packed_from_side(b, s).is_ok());
    }
}

inline void pump(const Router& a, RouterSideId ai, const Wire& aw, const Router& b, RouterSideId bi, const Wire& bw,
                 std::atomic<uint64_t>& clock) {
    clock.fetch_add(5, std::memory_order_seq_cst);
    ASSERT_TRUE(a.process_all_queues_with_timeout(0).is_ok());
    ASSERT_NO_FATAL_FAILURE(feed(aw, b, bi));
    ASSERT_TRUE(b.process_all_queues_with_timeout(0).is_ok());
    ASSERT_NO_FATAL_FAILURE(feed(bw, a, ai));
}

/// `Arc<Mutex<Vec<u8>>>`.
struct Effects {
    std::mutex mu;
    std::vector<uint8_t> values;
    std::vector<uint8_t> snapshot() {
        std::lock_guard<std::mutex> g(mu);
        return values;
    }
    void clear() {
        std::lock_guard<std::mutex> g(mu);
        values.clear();
    }
};

/// `Arc<(Mutex<(bool, bool)>, Condvar)>`: (first callback began, release it).
struct Gate {
    std::mutex mu;
    std::pair<bool, bool> state{false, false};
    std::condition_variable cv;
};

inline void run(const std::string& test_case) {
    const bool concurrent = test_case == "concurrent";
    const ReliableMode mode = test_case == "unordered-after-send" ? ReliableMode::Unordered : ReliableMode::Ordered;
    const DataEndpoint local = config::register_endpoint("PHASE_LOCAL", false).value();
    const DataEndpoint remote = config::register_endpoint("PHASE_REMOTE", false).value();
    const DataEndpoint both[2] = {local, remote};
    const DataType ty = config::register_data_type_with_description(
                            "PHASE_DATA", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                            both, mode, 200)
                            .value();
    const DataEndpoint only_local[1] = {local};
    const DataType other = config::register_data_type_with_description(
                               "PHASE_UNRELATED", "",
                               MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), only_local,
                               ReliableMode::None, 1)
                               .value();
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    auto locals = std::make_shared<Effects>();
    auto effects = locals;
    auto gate = std::make_shared<Gate>();
    auto local_gate = gate;
    auto now = clock;
    std::vector<EndpointHandler> source_handlers;
    source_handlers.push_back(EndpointHandler::new_packet_handler(
        local, [concurrent, ty, other, local_gate, effects](const Packet& p) -> Result<void> {
            const uint8_t value = p.payload()[0];
            if (concurrent && p.data_type() == ty && value == 1) {
                std::unique_lock<std::mutex> state(local_gate->mu);
                local_gate->state.first = true;
                local_gate->cv.notify_all();
                while (!local_gate->state.second) {
                    if (local_gate->cv.wait_for(state, std::chrono::seconds(5)) == std::cv_status::timeout &&
                        !local_gate->state.second) {
                        std::fprintf(stderr, "concurrent test gate timed out\n");
                        std::abort();
                    }
                }
            }
            if (p.payload().size() == 1 && (p.data_type() == ty || p.data_type() == other)) {
                std::lock_guard<std::mutex> g(effects->mu);
                effects->values.push_back(value);
            }
            return Ok();
        }));
    std::shared_ptr<Router> source = Router::new_with_clock(
        RouterConfig::make(std::move(source_handlers)).with_sender("PHASE_SOURCE"),
        make_fn_clock([now] { return now->load(std::memory_order_seq_cst); }));
    Wire outgoing = std::make_shared<WireQueue>();
    auto out = outgoing;
    auto fail = std::make_shared<std::atomic<bool>>(false);
    auto inject = fail;
    auto fault_hits = std::make_shared<std::atomic<size_t>>(0);
    auto hits = fault_hits;
    RouterSideOptions source_opts;
    source_opts.reliable_enabled = false;
    const RouterSideId source_side = source->add_side_packed_with_options(
        "packed",
        [ty, out, inject, hits](std::span<const uint8_t> bytes) -> Result<void> {
            auto env = wire_format::peek_envelope(bytes);
            const bool is_data = env.is_ok() && env.value().ty == ty;
            {
                std::lock_guard<std::mutex> g(out->mu);
                out->frames.emplace_back(bytes.begin(), bytes.end());
            }
            if (is_data && inject->load(std::memory_order_seq_cst)) {
                hits->fetch_add(1, std::memory_order_seq_cst);
                return Err(TelemetryError::HandlerError("injected after complete frame handoff"));
            }
            return Ok();
        },
        source_opts);
    auto remotes = std::make_shared<Effects>();
    auto remote_effects = remotes;
    now = clock;
    std::vector<EndpointHandler> sink_handlers;
    sink_handlers.push_back(
        EndpointHandler::new_packet_handler(remote, [ty, remote_effects](const Packet& p) -> Result<void> {
            if (p.data_type() == ty && p.payload().size() == 1) {
                std::lock_guard<std::mutex> g(remote_effects->mu);
                remote_effects->values.push_back(p.payload()[0]);
            }
            return Ok();
        }));
    std::shared_ptr<Router> sink =
        Router::new_with_clock(RouterConfig::make(std::move(sink_handlers)).with_sender("PHASE_SINK"),
                               make_fn_clock([now] { return now->load(std::memory_order_seq_cst); }));
    Wire incoming = std::make_shared<WireQueue>();
    auto in = incoming;
    const RouterSideId sink_side = sink->add_side_packed("packed", [in](std::span<const uint8_t> bytes) -> Result<void> {
        std::lock_guard<std::mutex> g(in->mu);
        in->frames.emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });
    ASSERT_TRUE(source->announce_discovery().is_ok());
    ASSERT_TRUE(sink->announce_discovery().is_ok());
    for (int i = 0; i < 40; ++i) {
        ASSERT_NO_FATAL_FAILURE(pump(*source, source_side, outgoing, *sink, sink_side, incoming, *clock));
    }
    source->clear_queues();
    sink->clear_queues();
    take(outgoing);
    take(incoming);
    locals->clear();
    remotes->clear();
    if (concurrent) {
        const uint8_t one[1] = {1};
        ASSERT_TRUE(source->log_queue<uint8_t>(ty, one).is_ok());
        auto s = source;
        Result<void> first_result = Ok();
        std::thread first([s, &first_result] { first_result = s->process_all_queues_with_timeout(0); });
        {
            std::unique_lock<std::mutex> state(gate->mu);
            const bool began =
                gate->cv.wait_for(state, std::chrono::seconds(5), [&] { return gate->state.first; });
            if (!began) {
                std::fprintf(stderr, "first callback did not begin\n");
                std::abort();
            }
        }
        const uint8_t two[1] = {2};
        const uint8_t nine[1] = {9};
        ASSERT_TRUE(source->log_queue<uint8_t>(ty, two).is_ok());
        ASSERT_TRUE(source->log_queue<uint8_t>(other, nine).is_ok());
        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        const std::vector<uint8_t> before = locals->snapshot();
        {
            std::lock_guard<std::mutex> state(gate->mu);
            gate->state.second = true;
            gate->cv.notify_all();
        }
        first.join();
        ASSERT_TRUE(first_result.is_ok());
        ASSERT_EQ(before, (std::vector<uint8_t>{9}))
            << "same-type successor overtook active predecessor or unrelated work starved";
        for (int i = 0; i < 100; ++i) {
            ASSERT_NO_FATAL_FAILURE(pump(*source, source_side, outgoing, *sink, sink_side, incoming, *clock));
        }
        ASSERT_EQ(locals->snapshot(), (std::vector<uint8_t>{9, 1, 2}));
        ASSERT_EQ(remotes->snapshot(), (std::vector<uint8_t>{1, 2}));
    } else {
        fail->store(true, std::memory_order_seq_cst);
        const uint8_t seven[1] = {7};
        ASSERT_TRUE(source->log_queue<uint8_t>(ty, seven).is_ok());
        Result<void> result = source->process_all_queues_with_timeout(0);
        fail->store(false, std::memory_order_seq_cst);
        ASSERT_GT(fault_hits->load(std::memory_order_seq_cst), 0u) << "fault never reached actual data transport";
        ASSERT_TRUE(result.is_err()) << "injected error did not propagate after registration";
        // Drain independent error/control notifications without advancing the
        // clock: a deferred original must remain observable if wrongly kept.
        ASSERT_TRUE(source->dispatch_tx_queue_with_timeout(0).is_ok());
        const size_t q = source->export_runtime_stats().queues.tx_len;
        const auto pending = source->export_reliable_pending_stats();
        std::printf("after-send result=Err(%s) queue=%zu pending=%zu rows\n", result.error().to_string().c_str(), q,
                    pending.size());
        // Positive control: destination consumes the already handed-off frame,
        // then a real E2E receipt retires it before the source can retry.
        ASSERT_NO_FATAL_FAILURE(feed(outgoing, *sink, sink_side));
        ASSERT_TRUE(sink->process_all_queues_with_timeout(0).is_ok());
        const auto actual_ack = take(incoming);
        bool any_ack = false;
        for (const auto& b : actual_ack) {
            auto env = wire_format::peek_envelope(b);
            if (env.is_ok() && env.value().ty == DataType::RELIABLE_ACK) any_ack = true;
        }
        ASSERT_TRUE(any_ack) << "no real receipt";
        ASSERT_FALSE(pending.empty()) << "no retained owner before receipt";
        for (const auto& b : actual_ack) {
            ASSERT_TRUE(source->rx_packed_from_side(b, source_side).is_ok());
        }
        for (int i = 0; i < 100; ++i) {
            ASSERT_NO_FATAL_FAILURE(pump(*source, source_side, outgoing, *sink, sink_side, incoming, *clock));
        }
        ASSERT_EQ(q, 0u) << "registered reliable owner must not also remain as an original queue retry";
        ASSERT_EQ(locals->snapshot(), (std::vector<uint8_t>{7}));
        ASSERT_EQ(remotes->snapshot(), (std::vector<uint8_t>{7}));
    }
    ASSERT_TRUE(source->export_reliable_pending_stats().empty());
    ASSERT_EQ(source->export_runtime_stats().queues.tx_len, 0u);
    std::printf("PASS %s: actual packed receipts, one effect and no stranded owner\n", test_case.c_str());
}

}  // namespace accepted_queue::handoff
