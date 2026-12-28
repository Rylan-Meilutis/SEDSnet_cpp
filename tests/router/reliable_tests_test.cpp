// Port of upstream src/tests/reliable_tests.rs: hop-by-hop reliable
// delivery between routers (ACK, partial ACK, packet requests, ordering).
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::test::ensure_common_test_schema;
using sedsnet::test::reliable::manual_clock;
using sedsnet::test::reliable::packed_frame_type;
using sedsnet::test::reliable::StepClock;
using sedsnet::test::reliable::zero_clock;

struct Frames {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> v;
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> lock(mu);
        v.emplace_back(b.begin(), b.end());
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return v;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        v.clear();
    }
};

void ensure_reliable_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto radio = DataEndpoint::try_named("RADIO");
        if (!radio) {
            auto r = config::register_endpoint_with_description("RADIO", "test radio endpoint", false);
            if (r.is_err()) std::abort();
            radio = r.value();
        }
        auto sd_card = DataEndpoint::try_named("SD_CARD");
        if (!sd_card) {
            auto r = config::register_endpoint_with_description("SD_CARD", "test sd endpoint", false);
            if (r.is_err()) std::abort();
            sd_card = r.value();
        }
        if (!DataType::try_named("RELIABLE_TEST_DATA")) {
            const DataEndpoint eps[] = {*radio, *sd_card};
            auto r = config::register_data_type_with_description(
                "RELIABLE_TEST_DATA", "test reliable data type",
                MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::Ordered, 1);
            if (r.is_err()) std::abort();
        }
    });
}

RouterSideOptions reliable_opts(bool link_local = true) {
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    if (!link_local) opts.link_local_enabled = false;
    return opts;
}

Packet f32_packet(const char* ty, std::initializer_list<float> values, std::initializer_list<DataEndpoint> eps,
                  uint64_t ts) {
    std::vector<float> v(values);
    std::vector<DataEndpoint> e(eps);
    auto pkt = Packet::from_f32_slice(DataType::named(ty), v, e, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

bool frame_is(std::span<const uint8_t> bytes, DataType ty) {
    auto env = wire_format::peek_envelope(bytes);
    return env.is_ok() && env.value().ty == ty;
}

Packet control_packet(DataType control, DataType ty, uint32_t seq, uint64_t ts) {
    const uint32_t words[2] = {ty.as_u32(), seq};
    auto pkt = Packet::make(control, message_meta(control).endpoints_ref(), "RX", ts,
                            encode_slice_le<uint32_t>(std::span<const uint32_t>(words, 2)));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

TEST(ReliableTests, ReliableRetransmitDeliversOnce) {
    ensure_common_test_schema();
    ensure_reliable_test_schema();
    auto rx_hits = std::make_shared<std::atomic<size_t>>(0);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"),
                                                           [rx_hits](const Packet&) -> Result<void> {
                                                               rx_hits->fetch_add(1);
                                                               return Ok();
                                                           }));
    auto sender = Router::new_with_clock(RouterConfig::make({}).with_reliable_enabled(true), StepClock::new_box(0, 250));
    auto receiver =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_reliable_enabled(true), zero_clock());

    auto sender_side_id = std::make_shared<std::atomic<long long>>(-1);
    auto receiver_side_id = std::make_shared<std::atomic<long long>>(-1);

    std::weak_ptr<Router> sender_weak = sender;
    RouterSideId receiver_side = receiver->add_side_packed_with_options(
        "TO_SENDER",
        [sender_weak, sender_side_id](std::span<const uint8_t> bytes) -> Result<void> {
            long long id = sender_side_id->load();
            if (id >= 0) {
                if (auto s = sender_weak.lock()) SEDS_TRY(s->rx_packed_from_side(bytes, static_cast<RouterSideId>(id)));
            }
            return Ok();
        },
        reliable_opts(false));
    receiver_side_id->store(static_cast<long long>(receiver_side));

    auto drop_first = std::make_shared<std::atomic<bool>>(true);
    std::weak_ptr<Router> receiver_weak = receiver;
    RouterSideId sender_side = sender->add_side_packed_with_options(
        "TO_RECEIVER",
        [receiver_weak, receiver_side_id, drop_first](std::span<const uint8_t> bytes) -> Result<void> {
            if (drop_first->exchange(false)) return Ok();
            long long id = receiver_side_id->load();
            if (id >= 0) {
                if (auto r = receiver_weak.lock()) SEDS_TRY(r->rx_packed_from_side(bytes, static_cast<RouterSideId>(id)));
            }
            return Ok();
        },
        reliable_opts(false));
    sender_side_id->store(static_cast<long long>(sender_side));

    ASSERT_TRUE(sender->tx(f32_packet("GPS_DATA", {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 0)).is_ok());
    for (int i = 0; i < 3; ++i) ASSERT_TRUE(sender->process_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(rx_hits->load(), 1u);
}

TEST(ReliableTests, ImmediateRxFromSideEmitsReliableAckWithoutQueueDrain) {
    ensure_reliable_test_schema();
    auto sent_frames = std::make_shared<Frames>();
    auto sender = Router::new_with_clock(RouterConfig().with_reliable_enabled(true), zero_clock());
    sender->add_side_packed_with_options(
        "to_receiver",
        [sent_frames](std::span<const uint8_t> bytes) -> Result<void> {
            sent_frames->push(bytes);
            return Ok();
        },
        reliable_opts());
    ASSERT_TRUE(
        sender->tx(f32_packet("RELIABLE_TEST_DATA", {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 7)).is_ok());
    auto snapshot = sent_frames->snapshot();
    ASSERT_FALSE(snapshot.empty());
    std::vector<uint8_t> frame = snapshot.front();

    auto controls = std::make_shared<Frames>();
    auto receiver = Router::new_with_clock(RouterConfig().with_reliable_enabled(true), zero_clock());
    RouterSideId receiver_side = receiver->add_side_packed_with_options(
        "to_sender",
        [controls](std::span<const uint8_t> bytes) -> Result<void> {
            controls->push(bytes);
            return Ok();
        },
        reliable_opts());
    ASSERT_TRUE(receiver->rx_packed_from_side(frame, receiver_side).is_ok());
    bool any_ack = false;
    for (const auto& bytes : controls->snapshot()) any_ack |= frame_is(bytes, DataType::RELIABLE_ACK);
    EXPECT_TRUE(any_ack) << "reliable ack should be emitted immediately on direct rx";
}

TEST(ReliableTests, DirectTxHandlerFailureEmitsErrorWithoutQueueDrain) {
    ensure_reliable_test_schema();
    auto seen = std::make_shared<Frames>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(
        DataEndpoint::named("SD_CARD"), [](const Packet&) -> Result<void> { return Err(TelemetryError::Io("boom")); }));
    auto router = Router::new_with_clock(RouterConfig::make(std::move(handlers)), zero_clock());
    router->add_side_packed("observer", [seen](std::span<const uint8_t> bytes) -> Result<void> {
        seen->push(bytes);
        return Ok();
    });
    Packet pkt = f32_packet("RELIABLE_TEST_DATA", {9.0f, 8.0f, 7.0f},
                            {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")}, 11);
    Result<void> r = router->rx(pkt);
    ASSERT_TRUE(r.is_err());
    EXPECT_TRUE(r.error().is(TelemetryError::Kind::HandlerError, "local handler failed"));
    bool any_error = false;
    for (const auto& bytes : seen->snapshot()) any_error |= frame_is(bytes, DataType::TELEMETRY_ERROR);
    EXPECT_TRUE(any_error) << "telemetry error should be emitted immediately on direct tx failure";
    // `debug_queue_lengths().1`: the transmit queue length.
    EXPECT_EQ(router->state.lock()->transmit_queue.len(), 0u);
}

TEST(ReliableTests, ConcurrentSideTxBusyIsQueuedForRetry) {
    ensure_common_test_schema();
    auto tx_hits = std::make_shared<std::atomic<size_t>>(0);
    struct Gate {
        std::mutex mu;
        std::condition_variable cv;
        bool entered = false;
        bool released = false;
    };
    auto gate = std::make_shared<Gate>();
    auto router = Router::new_with_clock(RouterConfig(), zero_clock());
    router->add_side_packed("BUS", [tx_hits, gate](std::span<const uint8_t> bytes) -> Result<void> {
        if (packed_frame_type(bytes) != std::optional<DataType>(DataType::named("BATTERY_STATUS"))) return Ok();
        size_t hit = tx_hits->fetch_add(1);
        if (hit == 0) {
            std::unique_lock<std::mutex> lock(gate->mu);
            gate->entered = true;
            gate->cv.notify_all();
            gate->cv.wait(lock, [&] { return gate->released; });
        }
        return Ok();
    });
    Packet first = f32_packet("BATTERY_STATUS", {1.0f, 2.0f}, {DataEndpoint::named("RADIO")}, 1);
    Packet second = f32_packet("BATTERY_STATUS", {3.0f, 4.0f}, {DataEndpoint::named("RADIO")}, 2);

    std::optional<Result<void>> first_result;
    std::thread first_handle([&] { first_result = router->tx(std::move(first)); });
    {
        std::unique_lock<std::mutex> lock(gate->mu);
        gate->cv.wait(lock, [&] { return gate->entered; });
    }
    ASSERT_TRUE(router->tx(std::move(second)).is_ok());
    EXPECT_EQ(tx_hits->load(), 1u) << "second TX should be queued while the side callback is busy";
    {
        std::lock_guard<std::mutex> lock(gate->mu);
        gate->released = true;
    }
    gate->cv.notify_all();
    first_handle.join();
    ASSERT_TRUE(first_result.has_value() && first_result->is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    EXPECT_EQ(tx_hits->load(), 2u) << "queued TX should flush after the side callback becomes available";
}

TEST(ReliableTests, PartialAckIsEmittedAndStillAllowsRequestedReplay) {
    ensure_common_test_schema();
    auto sent_frames = std::make_shared<Frames>();
    auto sender = Router::new_with_clock(RouterConfig().with_reliable_enabled(true), zero_clock());
    RouterSideId sender_side = sender->add_side_packed_with_options(
        "to_receiver",
        [sent_frames](std::span<const uint8_t> bytes) -> Result<void> {
            sent_frames->push(bytes);
            return Ok();
        },
        reliable_opts());
    ASSERT_TRUE(sender->tx(f32_packet("GPS_DATA", {1.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 1)).is_ok());
    ASSERT_TRUE(sender->tx(f32_packet("GPS_DATA", {2.0f, 0.0f, 0.0f}, {DataEndpoint::named("RADIO")}, 2)).is_ok());
    auto frames = sent_frames->snapshot();
    ASSERT_EQ(frames.size(), 2u);

    auto receiver_controls = std::make_shared<Frames>();
    auto receiver = Router::new_with_clock(RouterConfig().with_reliable_enabled(true), zero_clock());
    RouterSideId receiver_side = receiver->add_side_packed_with_options(
        "to_sender",
        [receiver_controls](std::span<const uint8_t> bytes) -> Result<void> {
            receiver_controls->push(bytes);
            return Ok();
        },
        reliable_opts());
    ASSERT_TRUE(receiver->rx_packed_from_side(frames[1], receiver_side).is_ok());
    ASSERT_TRUE(receiver->process_tx_queue().is_ok());
    auto controls = receiver_controls->snapshot();
    bool partial = false, request = false;
    for (const auto& f : controls) {
        partial |= frame_is(f, DataType::RELIABLE_PARTIAL_ACK);
        request |= frame_is(f, DataType::RELIABLE_PACKET_REQUEST);
    }
    EXPECT_TRUE(partial);
    EXPECT_TRUE(request);

    DataType gps = DataType::named("GPS_DATA");
    ASSERT_TRUE(sender->rx_from_side(control_packet(DataType::RELIABLE_ACK, gps, 1, 0), sender_side).is_ok());
    for (const auto& control : controls) {
        if (frame_is(control, DataType::RELIABLE_PARTIAL_ACK)) {
            ASSERT_TRUE(sender->rx_packed_from_side(control, sender_side).is_ok());
        }
    }
    sent_frames->clear();
    ASSERT_TRUE(
        sender->rx_from_side(control_packet(DataType::RELIABLE_PACKET_REQUEST, gps, 2, 0), sender_side).is_ok());
    ASSERT_TRUE(sender->process_tx_queue_with_timeout(0).is_ok());
    bool replayed = false;
    for (const auto& frame : sent_frames->snapshot()) {
        auto info = wire_format::peek_frame_info(frame);
        replayed |= info.is_ok() && info.value().reliable && info.value().reliable->seq == 2;
    }
    EXPECT_TRUE(replayed) << "requested packet should still retransmit";
}

TEST(ReliableTests, LostRequestAfterPartialAckResumesBoundedRetransmission) {
    ensure_reliable_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto sent_frames = std::make_shared<Frames>();
    auto sender = Router::new_with_clock(RouterConfig().with_reliable_enabled(true), manual_clock(now));
    RouterSideId side = sender->add_side_packed_with_options(
        "uplink",
        [sent_frames](std::span<const uint8_t> bytes) -> Result<void> {
            sent_frames->push(bytes);
            return Ok();
        },
        reliable_opts());
    ASSERT_TRUE(
        sender->tx(f32_packet("RELIABLE_TEST_DATA", {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("RADIO")}, 1)).is_ok());
    ASSERT_EQ(sent_frames->snapshot().size(), 1u);

    DataType ty = DataType::named("RELIABLE_TEST_DATA");
    ASSERT_TRUE(sender->rx_from_side(control_packet(DataType::RELIABLE_PARTIAL_ACK, ty, 1, 1), side).is_ok());
    auto reliable_data_frames = [&] {
        size_t n = 0;
        for (const auto& f : sent_frames->snapshot()) n += frame_is(f, ty) ? 1 : 0;
        return n;
    };
    size_t frames_after_partial_ack = reliable_data_frames();

    now->store(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    EXPECT_EQ(reliable_data_frames(), frames_after_partial_ack)
        << "partial ACK grants one interval for the explicit packet request";

    now->store(2 * config::RELIABLE_RETRANSMIT_MS + 2);
    ASSERT_TRUE(sender->process_all_queues().is_ok());
    EXPECT_EQ(reliable_data_frames(), frames_after_partial_ack + 1)
        << "a lost packet request must not pin reliable history forever";
}

TEST(ReliableTests, ReliableOrderedDeliversInOrder) {
    ensure_reliable_test_schema();
    auto mu = std::make_shared<std::mutex>();
    auto delivered = std::make_shared<std::vector<uint32_t>>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packed_handler(
        DataEndpoint::named("SD_CARD"), [mu, delivered](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo frame, wire_format::peek_frame_info(bytes));
            if (frame.envelope.ty == DataType::named("RELIABLE_TEST_DATA") && frame.reliable &&
                (frame.reliable->flags & wire_format::RELIABLE_FLAG_ACK_ONLY) == 0) {
                std::lock_guard<std::mutex> lock(*mu);
                delivered->push_back(frame.reliable->seq);
            }
            return Ok();
        }));
    auto router =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_reliable_enabled(true), zero_clock());
    RouterSideId side = router->add_side_packed_with_options(
        "SRC", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, reliable_opts(false));

    Packet pkt1 = f32_packet("RELIABLE_TEST_DATA", {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 0);
    Packet pkt2 = f32_packet("RELIABLE_TEST_DATA", {4.0f, 5.0f, 6.0f}, {DataEndpoint::named("SD_CARD")}, 0);
    sedsnet::SharedSlice<uint8_t> seq1 = wire_format::pack_packet_with_reliable(pkt1, wire_format::ReliableHeader{0, 1, 0});
    sedsnet::SharedSlice<uint8_t> seq2 = wire_format::pack_packet_with_reliable(pkt2, wire_format::ReliableHeader{0, 2, 0});

    // Out-of-order: seq2 arrives first, then seq1, then seq2 retransmit.
    ASSERT_TRUE(router->rx_packed_from_side(seq2.span(), side).is_ok());
    ASSERT_TRUE(router->rx_packed_from_side(seq1.span(), side).is_ok());
    ASSERT_TRUE(router->rx_packed_from_side(seq2.span(), side).is_ok());
    std::lock_guard<std::mutex> lock(*mu);
    EXPECT_EQ(*delivered, (std::vector<uint32_t>{1, 2})) << "ordered reliable delivery must reorder";
}

TEST(ReliableTests, ReliableSenderDoesNotBlockWhileWaitingForAck) {
    ensure_common_test_schema();
    auto mu = std::make_shared<std::mutex>();
    auto sent = std::make_shared<std::vector<uint32_t>>();
    auto router = Router::new_with_clock(RouterConfig::make({}).with_reliable_enabled(true), zero_clock());
    router->add_side_packed_with_options(
        "DST",
        [mu, sent](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo frame, wire_format::peek_frame_info(bytes));
            if (frame.envelope.ty == DataType::named("GPS_DATA") && frame.reliable) {
                std::lock_guard<std::mutex> lock(*mu);
                sent->push_back(frame.reliable->seq);
            }
            return Ok();
        },
        reliable_opts(false));
    ASSERT_TRUE(router->tx(f32_packet("GPS_DATA", {1.0f, 2.0f, 3.0f}, {DataEndpoint::named("SD_CARD")}, 0)).is_ok());
    ASSERT_TRUE(router->tx(f32_packet("GPS_DATA", {4.0f, 5.0f, 6.0f}, {DataEndpoint::named("SD_CARD")}, 1)).is_ok());
    ASSERT_TRUE(router->process_tx_queue_with_timeout(0).is_ok());
    std::lock_guard<std::mutex> lock(*mu);
    EXPECT_EQ(*sent, (std::vector<uint32_t>{1, 2}));
}

TEST(ReliableTests, ReliableDisabledSkipsAck) {
    ensure_common_test_schema();
    auto rx_hits = std::make_shared<std::atomic<size_t>>(0);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"),
                                                           [rx_hits](const Packet&) -> Result<void> {
                                                               rx_hits->fetch_add(1);
                                                               return Ok();
                                                           }));
    auto ack_count = std::make_shared<std::atomic<size_t>>(0);
    auto receiver =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_reliable_enabled(false), zero_clock());
    receiver->add_side_packed("ACK", [ack_count](std::span<const uint8_t>) -> Result<void> {
        ack_count->fetch_add(1);
        return Ok();
    });
    std::weak_ptr<Router> rx_weak = receiver;
    auto sender = Router::new_with_clock(RouterConfig::make({}).with_reliable_enabled(false), zero_clock());
    sender->add_side_packed("TO_RECEIVER", [rx_weak](std::span<const uint8_t> bytes) -> Result<void> {
        if (auto r = rx_weak.lock()) SEDS_TRY(r->rx_packed_from_side(bytes, 0));
        return Ok();
    });
    ASSERT_TRUE(sender->tx(f32_packet("GPS_DATA", {4.0f, 5.0f, 6.0f}, {DataEndpoint::named("SD_CARD")}, 0)).is_ok());
    EXPECT_EQ(rx_hits->load(), 1u);
    EXPECT_EQ(ack_count->load(), 0u);
}

}  // namespace
