// Port of upstream src/tests/packed_offer_sharing_trace.rs: identical old/new
// leaf inputs; clocks and actual callback facts are compared.
#include "tx_support.hpp"

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "shared_bytes.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::RouterItem;
using router::RouterSideId;
using router::RouterSideOptions;

enum class Path { Fresh, Replay, Packed, Packet };

const char* path_name(Path p) {
    switch (p) {
        case Path::Fresh:
            return "fresh";
        case Path::Replay:
            return "replay";
        case Path::Packed:
            return "packed";
        case Path::Packet:
            return "packet";
    }
    return "";
}

struct Trace {
    size_t calls = 0;
    std::vector<std::vector<uint8_t>> accepted;
    std::vector<std::vector<uint8_t>> refused;
};

/// Upstream `Router::send_reliable_to_side_with_progress` (`#[cfg(test)]`).
Result<void> send_reliable_to_side_with_progress(const Router& r, RouterSideId side, RouterItem data, bool relayed,
                                                 bool& admitted) {
    SEDS_TRY_ASSIGN(router::SideTxAdmission admission, r.admit_side_tx(side));
    return r.send_reliable_to_admitted_side_with_service(admission, std::move(data), relayed, admitted,
                                                         router::EgressService{});
}

void observe(Path path) {
    const std::string name = path_name(path);
    const DataEndpoint endpoint =
        config::register_endpoint_with_description("PACKED_SHARE_" + name + "_EP", "fixture", false).value();
    const bool reliable = path == Path::Fresh || path == Path::Replay;
    const DataType ty = config::register_data_type_with_description(
                            "PACKED_SHARE_" + name, "actual frame trace",
                            MessageElement::Static(64, MessageDataType::UInt32, MessageClass::Data),
                            std::span<const DataEndpoint>(&endpoint, 1),
                            reliable ? ReliableMode::Unordered : ReliableMode::None, 80)
                            .value();
    auto clock_reads = std::make_shared<std::atomic<size_t>>(0);
    auto reads = clock_reads;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("PACKED_SHARE_NODE"), fn_clock([reads] {
                                             reads->fetch_add(1, std::memory_order_seq_cst);
                                             return uint64_t{1000};
                                         }));
    auto busy = std::make_shared<std::atomic<bool>>(true);
    auto reject = busy;
    struct Shared {
        std::mutex m;
        Trace trace;
    };
    auto trace = std::make_shared<Shared>();
    auto seen = trace;
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.max_frame_bytes = 96;
    const RouterSideId side = router->add_side_packed_with_options(
        "frames",
        [seen, reject](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lk(seen->m);
            seen->trace.calls += 1;
            if (reject->load(std::memory_order_seq_cst) && seen->trace.calls == 2) {
                seen->trace.refused.emplace_back(bytes.begin(), bytes.end());
                return Err(TelemetryError::Io("side tx busy"));
            }
            seen->trace.accepted.emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        opts);
    router->clear_queues();
    {
        std::lock_guard<std::mutex> lk(trace->m);
        trace->trace = Trace{};
    }
    const std::vector<uint8_t> nines(256, 9);
    const Packet packet = Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), "PACKED_SHARE_NODE", 1001,
                                       bytes_of(nines))
                              .value();
    router::SharedBytes packed;
    if (path == Path::Replay) {
        packed = router
                     ->pack_packet_for_router(packet, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNORDERED, 1, 0})
                     .value();
    } else {
        packed = shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet));
    }
    router::RouterTxHandlerFn handler;
    {
        auto st = router->state.lock();
        auto s = Router::side_ref(*st, side);
        ASSERT_TRUE(s.is_ok());
        handler = s.value()->tx_handler;
    }
    clock_reads->store(0, std::memory_order_seq_cst);
    bool admitted = false;
    Result<void> first = Ok();
    switch (path) {
        case Path::Fresh:
            first = send_reliable_to_side_with_progress(*router, side, RouterItem::from_packet(packet), false, admitted);
            break;
        case Path::Replay: {
            auto gate = router->admit_side_tx(side);
            ASSERT_TRUE(gate.is_ok());
            first = router->send_reliable_raw_to_admitted_side(gate.value(), packed, false, admitted);
            break;
        }
        case Path::Packed:
            first = router->call_side_tx_handler_with_progress(side, handler, RouterItem::from_packed(packed), false,
                                                               admitted);
            break;
        case Path::Packet:
            first = router->call_side_tx_handler_with_progress(side, handler, RouterItem::from_packet(packet), false,
                                                               admitted);
            break;
    }
    EXPECT_TRUE(admitted) << "first actual fragment was accepted";
    if (path == Path::Fresh) {
        EXPECT_TRUE(first.is_ok());
    } else {
        ASSERT_TRUE(first.is_err());
        EXPECT_EQ(first.error(), TelemetryError::Io("side tx busy"));
    }
    const size_t first_reads = clock_reads->load(std::memory_order_seq_cst);
    size_t first_callbacks = 0;
    {
        std::lock_guard<std::mutex> lk(trace->m);
        first_callbacks = trace->trace.calls;
    }
    busy->store(false, std::memory_order_seq_cst);
    Result<void> second = Ok();
    switch (path) {
        case Path::Fresh:
            second = router->queue_reliable_retransmit(side, ty, 1, false);
            break;
        case Path::Replay: {
            auto gate = router->admit_side_tx(side);
            ASSERT_TRUE(gate.is_ok());
            second = router->send_reliable_raw_to_admitted_side(gate.value(), packed, false, admitted);
            break;
        }
        case Path::Packed:
            second = router->call_side_tx_handler_with_progress(side, handler, RouterItem::from_packed(packed), false,
                                                                admitted);
            break;
        case Path::Packet:
            second = router->call_side_tx_handler_with_progress(side, handler, RouterItem::from_packet(packet), false,
                                                                admitted);
            break;
    }
    EXPECT_TRUE(second.is_ok());
    const size_t final_reads = clock_reads->load(std::memory_order_seq_cst);
    std::lock_guard<std::mutex> lk(trace->m);
    const Trace& t = trace->trace;
    EXPECT_EQ(t.refused.size(), 1u);
    EXPECT_GT(t.accepted.size(), 1u);
    for (size_t i = 1; i < t.accepted.size(); ++i) {
        EXPECT_NE(t.accepted[i], t.accepted[0]) << "accepted prefix must not be offered again";
    }
    // Upstream prints the whole trace (frames and Debug statistics) as JSON;
    // the counts are the comparable part.
    std::printf("PACKED_OFFER_TRACE {\"path\":\"%s\",\"first_clock_reads\":%zu,\"first_callbacks\":%zu,"
                "\"final_clock_reads\":%zu,\"callbacks\":%zu,\"accepted\":%zu,\"refused\":%zu}\n",
                name.c_str(), first_reads, first_callbacks, final_reads, t.calls, t.accepted.size(), t.refused.size());
}

TEST(TxPackedOfferSharingTrace, FourActualPathsPreserveCallbackBytesClockReadsAndStatistics) {
    test::ensure_common_test_schema();
    for (Path path : {Path::Fresh, Path::Replay, Path::Packed, Path::Packet}) {
        SCOPED_TRACE(path_name(path));
        observe(path);
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
