// Port of src/tests/accepted_tx_ownership.rs: host-only inspection of
// accepted TX ownership, including the popped retry gap.
#include "tx_support.hpp"

#include <array>
#include <stdexcept>
#include <thread>

#include "discovery.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::QueuedDelivery;
using router::RouterItem;
using router::RouterTxItem;
using router::TxQueued;

/// Upstream `register_*` returns the existing id when the same definition is
/// registered again; this keeps repeated test runs in one process safe.
std::pair<DataType, DataEndpoint> schema(std::string_view name) {
    auto ep = config::register_endpoint(name, false);
    if (ep.is_err()) std::abort();
    const DataEndpoint eps[] = {ep.value()};
    auto ty = config::register_data_type(name, MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                                         ReliableMode::Unordered, 255);
    if (ty.is_err()) std::abort();
    return {ty.value(), ep.value()};
}

bool frame_has_type(std::span<const uint8_t> wire, DataType ty) {
    auto f = wire_format::peek_frame_info(wire);
    return f.is_ok() && f.value().envelope.ty == ty;
}

Result<void> log_one(const Router& r, DataType ty, uint8_t value) {
    const uint8_t data[] = {value};
    return r.log_queue<uint8_t>(ty, std::span<const uint8_t>(data));
}

void retry_gap(bool all_queues) {
    const DataType ty = schema(all_queues ? "TX_OWNER_ALL" : "TX_OWNER_ONLY").first;
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), fn_clock([now] { return now->load(); }));
    auto phase = std::make_shared<std::atomic<size_t>>(0);
    auto entered = std::make_shared<Barrier>(2);
    auto release = std::make_shared<Barrier>(2);
    router->add_side_packed("unknown_peer", [ty, phase, entered, release](std::span<const uint8_t> wire) -> Result<void> {
        if (frame_has_type(wire, ty)) {
            if (phase->load() == 0) return Err(TelemetryError::Io("side tx busy"));
            entered->wait();
            release->wait();
        }
        return Ok();
    });
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(log_one(*router, ty, 1).is_ok());
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    ASSERT_TRUE(router->has_pending_reliable_tx_type(ty));
    phase->store(1);
    now->store(2);
    std::thread worker([router, all_queues] {
        auto result = all_queues ? router->process_all_queues_with_timeout(0) : router->dispatch_tx_queue_with_timeout(0);
        EXPECT_TRUE(result.is_ok());
    });
    entered->wait();
    // The historical queue/pending query pair both missed this exact interval.
    const bool old_queued = router->has_queued_work();
    bool old_pending = false;
    for (const auto& row : router->export_reliable_pending_stats()) old_pending = old_pending || row.data_type == ty;
    const bool observed = router->has_pending_reliable_tx_type(ty);
    release->wait();
    worker.join();
    EXPECT_TRUE(!old_queued && !old_pending) << "fixture must exercise the untracked retry pop gap";
    EXPECT_TRUE(observed) << "accepted retry remains owned while its callback is running";
    EXPECT_EQ(router->active_queued_tx.load(std::memory_order_acquire), 0u);
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
}

TEST(TxAcceptedTxOwnership, TransmitOnlyRetryStaysVisibleDuringCallback) { retry_gap(false); }

TEST(TxAcceptedTxOwnership, CombinedWorkerRetryStaysVisibleDuringCallback) { retry_gap(true); }

#if defined(__cpp_exceptions)
// Upstream panics inside the side callback and catches the unwind with
// `catch_unwind`; here the callback throws and the test catches the
// exception (the host library is built with exceptions, so the unwind runs
// the router's scope guards exactly like Rust's drop glue).
TEST(TxAcceptedTxOwnership, DispatchUnwindReleasesHostActivityCounter) {
    const DataType ty = schema("TX_OWNER_UNWIND").first;
    auto router = Router::new_with_clock(RouterConfig::make({}), fn_clock([] { return uint64_t{0}; }));
    router->add_side_packed("panic_side", [ty](std::span<const uint8_t> wire) -> Result<void> {
        if (frame_has_type(wire, ty)) throw std::runtime_error("intentional transport panic");
        return Ok();
    });
    ASSERT_TRUE(log_one(*router, ty, 1).is_ok());
    bool unwound = false;
    try {
        auto result = router->dispatch_tx_queue_with_timeout(0);
        if (result.is_err()) throw std::runtime_error("called `Result::unwrap()` on an `Err` value");
    } catch (...) {
        unwound = true;
    }
    EXPECT_TRUE(unwound);
    EXPECT_EQ(router->active_queued_tx.load(std::memory_order_acquire), 0u);
    // The original remains owned: clearing the activity count must not erase it.
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
}
#endif

TEST(TxAcceptedTxOwnership, UnrelatedTypedQueueDoesNotBlockAndPackedUnknownFailsClosed) {
    const auto [ty, ep] = schema("TX_OWNER_TARGET");
    const DataType other = schema("TX_OWNER_UNRELATED").first;
    auto router = Router::new_with_clock(RouterConfig::make({}), fn_clock([] { return uint64_t{0}; }));
    ASSERT_TRUE(log_one(*router, other, 2).is_ok());
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
    EXPECT_TRUE(router->has_pending_reliable_tx_type(other));
    router->clear_tx_queue();
    const DataEndpoint eps[] = {ep};
    auto packet = Packet::make(ty, eps, "GS", 0, bytes_of({1}));
    ASSERT_TRUE(packet.is_ok());
    ASSERT_TRUE(router->tx_queue(packet.value()).is_ok());
    for (int i = 0; i < 64; ++i) EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    router->clear_tx_queue();
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
    // Unknown packed work is inspected only through cached metadata. Even an
    // unreadable frame conservatively blocks without unpacking/pinning it.
    ASSERT_TRUE(router->state.lock()
                    ->push_transmit(TxQueued{
                        0,
                        RouterTxItem(RouterTxItem::ToSide{
                            std::nullopt, 0,
                            RouterItem::from_packed(shared_bytes::convert<router::SharedBytes>(
                                bytes_of(std::vector<uint8_t>(64, 0xff))))}),
                        true, 255, QueuedDelivery::Untracked, 0, 0, 0})
                    .is_ok());
    for (int i = 0; i < 64; ++i) EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    router->clear_tx_queue();
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
}

TEST(TxAcceptedTxOwnership, AdvertisedOwnerAndReplayRemainPendingUntilActualAck) {
    const auto [ty, ep] = schema("TX_OWNER_ACK");
    auto now = std::make_shared<std::atomic<uint64_t>>(1);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), fn_clock([now] { return now->load(); }));
    const auto side = router->add_side_packed("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const DataEndpoint eps[] = {ep};
    auto announce = discovery::build_discovery_announce("FC", 1, eps);
    ASSERT_TRUE(announce.is_ok());
    ASSERT_TRUE(router->rx_from_side(announce.value(), side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    auto packet = Packet::make(ty, eps, "GS", 1, bytes_of({1}));
    ASSERT_TRUE(packet.is_ok());
    const uint64_t id = packet.value().packet_id();
    ASSERT_TRUE(router->tx_queue(packet.value()).is_ok());
    ASSERT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
    bool listed = false;
    for (const auto& row : router->export_reliable_pending_stats()) listed = listed || row.packet_id == id;
    EXPECT_TRUE(listed);
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
    now->store(config::runtime_reliable_retransmit_ms() + 2);
    ASSERT_TRUE(router->process_tx_queue_with_timeout(0).is_ok());
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty)) << "replay handoff keeps reliable owner";
    std::array<uint8_t, 8> id_le{};
    for (size_t i = 0; i < 8; ++i) id_le[i] = static_cast<uint8_t>(id >> (8 * i));
    const uint64_t owners[] = {Router::sender_hash("FC"), Router::sender_hash("GS")};
    auto ack = Packet::new_with_wire_contract(DataType::RELIABLE_ACK, message_meta(DataType::RELIABLE_ACK).endpoints_ref(),
                                              "E2EACK:FC", 1, 1, sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(id_le)),
                                              std::nullopt, SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owners)));
    ASSERT_TRUE(ack.is_ok());
    const sedsnet::SharedSlice<uint8_t> ack_wire = wire_format::pack_packet(ack.value());
    ASSERT_TRUE(router->rx_packed_queue_from_side(ack_wire.span(), side).is_ok());
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    EXPECT_FALSE(router->has_pending_reliable_tx_type(ty));
    EXPECT_EQ(router->active_queued_tx.load(std::memory_order_acquire), 0u);
}

TEST(TxAcceptedTxOwnership, CodecChunkCallbackAndBusyRetryKeepAcceptedOwnership) {
    auto ep = config::register_endpoint("TX_OWNER_CODEC", false);
    ASSERT_TRUE(ep.is_ok());
    const DataEndpoint eps[] = {ep.value()};
    auto registered = config::register_data_type("TX_OWNER_CODEC",
                                                 MessageElement::Static(512, MessageDataType::UInt8, MessageClass::Data),
                                                 eps, ReliableMode::Unordered, 255);
    ASSERT_TRUE(registered.is_ok());
    const DataType ty = registered.value();
    auto router = Router::new_with_clock(RouterConfig::make({}), fn_clock([] { return uint64_t{0}; }));
    auto phase = std::make_shared<std::atomic<size_t>>(0);
    auto entered = std::make_shared<Barrier>(2);
    auto release = std::make_shared<Barrier>(2);
    auto seen = std::make_shared<std::atomic<size_t>>(0);
    router->add_side_packed_small_packets(
        "codec",
        [phase, entered, release, seen](std::span<const uint8_t> wire) -> Result<void> {
            if (phase->load() == 1) {
                EXPECT_LE(wire.size(), 64u);
                if (seen->fetch_add(1) == 0) {
                    entered->wait();
                    release->wait();
                    return Err(TelemetryError::Io("side tx busy"));
                }
            }
            return Ok();
        },
        64);
    ASSERT_TRUE(router->process_all_queues_with_timeout(0).is_ok());
    phase->store(1);
    std::array<uint8_t, 512> zeros{};
    ASSERT_TRUE(router->log_queue<uint8_t>(ty, std::span<const uint8_t>(zeros)).is_ok());
    std::thread worker([router] { EXPECT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok()); });
    entered->wait();
    const bool pending = router->has_pending_reliable_tx_type(ty);
    release->wait();
    worker.join();
    EXPECT_TRUE(pending);
    EXPECT_TRUE(router->has_pending_reliable_tx_type(ty)) << "busy codec retains work after active callback ends";
    EXPECT_EQ(router->active_queued_tx.load(std::memory_order_acquire), 0u);
}

}  // namespace
