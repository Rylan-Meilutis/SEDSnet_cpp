// Port of upstream src/tests/hop_first_offer_ownership.rs: real
// refusal-before-accept ownership: no invented wire/clock or handler ACK.
#include <gtest/gtest.h>

#include <atomic>
#include <latch>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "discovery.hpp"
#include "packet_store.hpp"
#include "reliable_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::reliable;

using Frames = std::shared_ptr<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>;

Frames new_frames() { return std::make_shared<std::pair<std::mutex, std::vector<std::vector<uint8_t>>>>(); }

void push(const Frames& f, std::span<const uint8_t> b) {
    std::lock_guard<std::mutex> g(f->first);
    f->second.emplace_back(b.begin(), b.end());
}

std::vector<std::vector<uint8_t>> snapshot(const Frames& f) {
    std::lock_guard<std::mutex> g(f->first);
    return f->second;
}

bool frame_is(std::span<const uint8_t> b, DataType ty) {
    auto f = wire_format::peek_frame_info(b);
    return f.is_ok() && f.value().envelope.ty == ty;
}

RouterSideOptions reliable_opts() {
    RouterSideOptions o;
    o.reliable_enabled = true;
    return o;
}

sedsnet::SharedSlice<uint8_t> le_u32(uint32_t v) {
    const uint8_t b[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
                          static_cast<uint8_t>(v >> 24)};
    return bytes_of(b);
}

std::shared_ptr<Router> fixed_node(std::string_view sender, uint64_t t) {
    return Router::new_with_clock(RouterConfig::make({}).with_sender(sender), make_fn_clock([t] { return t; }));
}

// Not ported: actual_hop_owner_layout only prints Rust's size_of/align_of of
// ReliableSent (no assertion; the Rust size lives in rust_size::RELIABLE_SENT).

std::pair<DataType, DataEndpoint> application(const std::string& name) {
    DataEndpoint ep = config::register_endpoint_with_description(name + "_EP", "app-owned", false).value();
    const DataEndpoint eps[1] = {ep};
    DataType ty = config::register_data_type_with_description(
                      name, "owned ordered message", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
                      eps, ReliableMode::Ordered, 80)
                      .value();
    return {ty, ep};
}

const ReliableTxState& stream_of(const RouterInner& st, RouterSideId side, DataType ty) {
    return st.reliable_tx.at(Router::reliable_key(side, ty));
}

TEST(ReliableHopFirstOfferOwnership, FirstRefusalRetriesSameOriginalSequenceWithoutWireAcceptanceClaim) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("FIRST_OFFER_BUSY");
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("FIRST_PUBLISHER"), manual_clock(now));
    auto busy = std::make_shared<std::atomic<bool>>(true);
    Frames wire = new_frames();
    auto attempts = std::make_shared<std::atomic<size_t>>(0);
    DataType t = ty;
    RouterSideId side = node->add_side_packed_with_options(
        "bounded",
        [t, busy, wire, attempts](std::span<const uint8_t> b) -> Result<void> {
            if (frame_is(b, t)) {
                attempts->fetch_add(1);
                if (busy->load()) return Err(TelemetryError::Io("side tx busy"));
                push(wire, b);
            }
            return Ok();
        },
        reliable_opts());
    node->clear_queues();
    const DataEndpoint eps[1] = {ep};
    Packet packet = Packet::make(ty, eps, "FIRST_PUBLISHER", 1001, le_u32(7)).value();
    uint64_t original = packet.packet_id();
    bool admitted = false;
    Result<void> first = send_reliable_to_side_with_progress(*node, side, RouterItem::from_packet(packet), false, admitted);
    ASSERT_FALSE(admitted);
    ASSERT_TRUE(snapshot(wire).empty());
    if (first.is_ok()) {
        // LocalOk is valid only if the SDK now actually owns the exact frame.
        ASSERT_EQ(stream_of(node->state.lock().get(), side, ty).sent.size(), 1u);
        size_t before = attempts->load();
        ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(packet), false).is_ok());
        ASSERT_EQ(attempts->load(), before) << "same pending original must not allocate/offer another owner";
        busy->store(false);
        now->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
        ASSERT_TRUE(node->process_all_queues().is_ok());
    } else {
        ASSERT_TRUE(first.error().is(TelemetryError::Kind::Io, "side tx busy"));
        busy->store(false);
        ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(packet), false).is_ok());
    }
    auto accepted = snapshot(wire);
    ASSERT_FALSE(accepted.empty());
    for (const auto& bytes : accepted) {
        auto frame = wire_format::peek_frame_info(bytes).value();
        ASSERT_EQ(frame.reliable->seq, 1u) << "a refusal cannot leave an unfillable hop sequence hole";
        ASSERT_EQ(wire_format::packet_id_from_wire(bytes).value(), original);
        ASSERT_EQ(frame.envelope.timestamp_ms, 1001u);
    }
}

struct PendingNode {
    std::shared_ptr<Router> node;
    RouterSideId side;
    DataType ty;
    DataEndpoint ep;
    std::shared_ptr<std::atomic<uint64_t>> now;
    std::shared_ptr<std::atomic<bool>> busy;
    Frames wire;
};

PendingNode pending_node(const std::string& name) {
    test::ensure_common_test_schema();
    PendingNode p;
    std::tie(p.ty, p.ep) = application(name);
    p.now = std::make_shared<std::atomic<uint64_t>>(1000);
    p.node = Router::new_with_clock(RouterConfig::make({}).with_sender("PENDING_PUBLISHER"), manual_clock(p.now));
    p.busy = std::make_shared<std::atomic<bool>>(true);
    p.wire = new_frames();
    DataType t = p.ty;
    auto busy = p.busy;
    auto wire = p.wire;
    p.side = p.node->add_side_packed_with_options(
        "pending",
        [t, busy, wire](std::span<const uint8_t> bytes) -> Result<void> {
            if (frame_is(bytes, t)) {
                if (busy->load()) return Err(TelemetryError::Io("side tx busy"));
                push(wire, bytes);
            }
            return Ok();
        },
        reliable_opts());
    p.node->clear_queues();
    return p;
}

Packet packet(DataType ty, DataEndpoint ep, uint32_t value) {
    const DataEndpoint eps[1] = {ep};
    return Packet::make(ty, eps, "PENDING_PUBLISHER", 1001, le_u32(value)).value();
}

bool same_bytes(const router::SharedBytes& a, const router::SharedBytes& b) {
    auto x = a.span();
    auto y = b.span();
    return std::equal(x.begin(), x.end(), y.begin(), y.end());
}

TEST(ReliableHopFirstOfferOwnership, ForcedFilterCollisionDifferentPayloadNeverCoalesces) {
    PendingNode p = pending_node("PENDING_COLLISION");
    Packet first = packet(p.ty, p.ep, 1);
    Packet second = packet(p.ty, p.ep, 2);
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(first), false).is_ok());
    // Deliberately collide ONLY the non-authoritative filter, not the
    // immutable owner.
    p.node->state.lock()->reliable_tx.at(Router::reliable_key(p.side, p.ty)).sent.at(1).offer_stamp =
        second.packet_id();
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(second), false).is_ok());
    auto st = p.node->state.lock();
    const auto& stream = stream_of(st.get(), p.side, p.ty);
    ASSERT_EQ(stream.next_seq, 3u);
    ASSERT_EQ(stream.sent.size(), 2u);
    ASSERT_FALSE(same_bytes(stream.sent.at(1).bytes, stream.sent.at(2).bytes));
    ASSERT_EQ(wire_format::packet_id_from_wire(stream.sent.at(2).bytes.span()).value(), second.packet_id());
}

TEST(ReliableHopFirstOfferOwnership, SamePidDifferentFrozenRecipientsNeverCoalesces) {
    test::ensure_common_test_schema();
    DataEndpoint ep = config::register_endpoint_with_description("PENDING_RECIP_EP", "test", false).value();
    const DataEndpoint eps[1] = {ep};
    DataType ty = config::register_data_type_with_description(
                      "PENDING_RECIP", "test", MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data),
                      eps, ReliableMode::Unordered, 80)
                      .value();
    auto node = fixed_node("PENDING_PUBLISHER", 1000);
    RouterSideId side = node->add_side_packed_with_options(
        "pending",
        [ty](std::span<const uint8_t> bytes) -> Result<void> {
            if (frame_is(bytes, ty)) return Err(TelemetryError::Io("side tx busy"));
            return Ok();
        },
        reliable_opts());
    node->clear_queues();
    auto build = [&](uint64_t owner) {
        const uint64_t owners[1] = {owner};
        return Packet::new_with_wire_contract(ty, eps, "PENDING_PUBLISHER", 1001, 0, le_u32(9), std::nullopt,
                                              SharedSlice<uint64_t>::copy_from(std::span<const uint64_t>(owners)))
            .value();
    };
    Packet a = build(100);
    Packet b = build(200);
    ASSERT_EQ(a.packet_id(), b.packet_id()) << "frozen recipients are deliberately outside original PID";
    ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(a), false).is_ok());
    ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(b), false).is_ok());
    auto st = node->state.lock();
    const auto& stream = stream_of(st.get(), side, ty);
    ASSERT_EQ(stream.sent.size(), 2u);
    ASSERT_FALSE(same_bytes(stream.sent.at(1).bytes, stream.sent.at(2).bytes));
}

TEST(ReliableHopFirstOfferOwnership, BusyAndRefusedReplayAdmissionDoNotSpendRetryBudgetOrTimestampKey) {
    PendingNode p = pending_node("PENDING_ATTEMPTS");
    Packet pk = packet(p.ty, p.ep, 3);
    uint64_t key = pk.packet_id();
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(pk), false).is_ok());
    for (int i = 0; i < 12; ++i) {
        p.now->fetch_add(1000);
        ASSERT_TRUE(p.node->process_all_queues().is_ok());
        auto st = p.node->state.lock();
        const ReliableSent& sent = stream_of(st.get(), p.side, p.ty).sent.at(1);
        ASSERT_TRUE(first_hop_offer_pending(sent.first_offer));
        ASSERT_EQ(sent.offer_stamp, key);
        ASSERT_EQ(sent.retries, 0u);
    }
    p.busy->store(false);
    p.now->fetch_add(config::RELIABLE_RETRANSMIT_MS + 1);
    ASSERT_TRUE(p.node->process_all_queues().is_ok());
    ASSERT_FALSE(snapshot(p.wire).empty());
    auto st = p.node->state.lock();
    const ReliableSent& sent = stream_of(st.get(), p.side, p.ty).sent.at(1);
    ASSERT_FALSE(first_hop_offer_pending(sent.first_offer));
    ASSERT_EQ(sent.retries, 0u);
    ASSERT_EQ(sent.offer_stamp, p.now->load());
}

TEST(ReliableHopFirstOfferOwnership, MemoryRefusalHasNoCallbackOrSequenceCommit) {
    PendingNode p = pending_node("PENDING_MEMORY");
    p.node->state.lock()->memory.max_queue_budget = 0;
    Result<void> result = send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(packet(p.ty, p.ep, 4)), false);
    ASSERT_TRUE(result.is_err() && result.error().is(TelemetryError::Kind::Io, "memory pressure"));
    ASSERT_TRUE(snapshot(p.wire).empty());
    ASSERT_EQ(p.node->state.lock()->reliable_tx.count(Router::reliable_key(p.side, p.ty)), 0u);
}

TEST(ReliableHopFirstOfferOwnership, SideRetirementCannotResurrectRetainedPendingOwner) {
    PendingNode p = pending_node("PENDING_ABA");
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(packet(p.ty, p.ep, 5)), false).is_ok());
    ASSERT_TRUE(p.node->remove_side(p.side).is_ok());
    p.busy->store(false);
    auto accepted = std::make_shared<std::atomic<size_t>>(0);
    RouterSideId reused = p.node->add_side_packed_with_options(
        "replacement",
        [accepted](std::span<const uint8_t>) -> Result<void> {
            accepted->fetch_add(1);
            return Ok();
        },
        reliable_opts());
    ASSERT_EQ(reused, p.side);
    p.node->clear_queues();
    p.now->fetch_add(1000);
    ASSERT_TRUE(process_reliable_timeouts(*p.node).is_ok());
    ASSERT_TRUE(snapshot(p.wire).empty());
    ASSERT_EQ(accepted->load(), 0u);
    ASSERT_EQ(p.node->state.lock()->reliable_tx.count(Router::reliable_key(p.side, p.ty)), 0u);
}

TEST(ReliableHopFirstOfferOwnership, ConcurrentAndReentrantProducersCannotRollbackOrConsumeSequences) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("PENDING_CONCURRENT");
    auto node = fixed_node("PENDING_PUBLISHER", 1000);
    auto entered = std::make_shared<std::latch>(1);
    auto release = std::make_shared<std::latch>(1);
    std::weak_ptr<Router> weak = node;
    auto sid = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    auto reentrant = std::make_shared<std::atomic<bool>>(false);
    DataType t = ty;
    DataEndpoint e = ep;
    RouterSideId side = node->add_side_packed_with_options(
        "concurrent",
        [=](std::span<const uint8_t> wire) -> Result<void> {
            if (frame_is(wire, t)) {
                auto n = weak.lock();
                Result<void> nested = send_reliable_to_side(*n, sid->load(), RouterItem::from_packet(packet(t, e, 99)), false);
                EXPECT_TRUE(nested.is_err() && nested.error().is(TelemetryError::Kind::Io, "side tx busy"));
                reentrant->store(true);
                Result<void> removed = n->remove_side(sid->load());
                EXPECT_TRUE(removed.is_err() && removed.error().is(TelemetryError::Kind::Io, "side tx busy"));
                entered->count_down();
                release->wait();
                return Err(TelemetryError::Io("side tx busy"));
            }
            return Ok();
        },
        reliable_opts());
    sid->store(side);
    node->clear_queues();
    std::shared_ptr<Router> worker = node;
    Result<void> worker_result = Ok();
    std::thread th([&, worker] {
        worker_result = send_reliable_to_side(*worker, side, RouterItem::from_packet(packet(ty, ep, 1)), false);
    });
    entered->wait();
    Result<void> second = send_reliable_to_side(*node, side, RouterItem::from_packet(packet(ty, ep, 2)), false);
    EXPECT_TRUE(second.is_err() && second.error().is(TelemetryError::Kind::Io, "side tx busy"));
    EXPECT_TRUE(process_reliable_timeouts(*node).is_ok());
    {
        auto st = node->state.lock();
        const auto& stream = stream_of(st.get(), side, ty);
        EXPECT_EQ(stream.next_seq, 2u);
        EXPECT_EQ(stream.sent.size(), 1u);
        EXPECT_TRUE(stream.sent.at(1).queued);
        EXPECT_EQ(stream.sent.at(1).retries, 0u);
    }
    release->count_down();
    th.join();
    ASSERT_TRUE(worker_result.is_ok());
    ASSERT_TRUE(reentrant->load());
    ASSERT_EQ(stream_of(node->state.lock().get(), side, ty).next_seq, 2u);
}

TEST(ReliableHopFirstOfferOwnership, PublicInlineAckBeforeCallbackReturnRetiresExactCommittedOwner) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("PENDING_INLINE_ACK");
    auto node = fixed_node("PENDING_PUBLISHER", 1000);
    auto peer = fixed_node("REAL_ACK_PEER", 1000);
    std::weak_ptr<Router> weak = node;
    auto sid = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    DataType t = ty;
    RouterSideId side = node->add_side_packed_with_options(
        "inline",
        [=](std::span<const uint8_t> wire) -> Result<void> {
            auto frame = wire_format::peek_frame_info(wire);
            if (frame.is_ok() && frame.value().envelope.ty == t) {
                auto n = weak.lock();
                RouterSideId s = sid->load();
                uint32_t seq = frame.value().reliable->seq;
                {
                    auto st = n->state.lock();
                    EXPECT_TRUE(first_hop_offer_pending(stream_of(st.get(), s, t).sent.at(seq).first_offer));
                }
                Packet ack = peer->reliable_control_packet(DataType::RELIABLE_ACK, t, seq).value();
                EXPECT_TRUE(n->rx_packed_from_side(wire_format::pack_packet(ack).span(), s).is_ok());
                // Actual concurrent/reentrant queue servicing before callback returns.
                EXPECT_TRUE(n->process_rx_queue().is_ok());
                EXPECT_EQ(stream_of(n->state.lock().get(), s, t).sent.size(), 1u)
                    << "inline public RX must defer while callback owns side";
            }
            return Ok();
        },
        reliable_opts());
    sid->store(side);
    node->clear_queues();
    ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(packet(ty, ep, 1)), false).is_ok());
    ASSERT_TRUE(node->process_rx_queue().is_ok());
    auto st = node->state.lock();
    const auto& stream = stream_of(st.get(), side, ty);
    ASSERT_TRUE(stream.sent.empty());
    ASSERT_EQ(stream.next_seq, 2u);
}

TEST(ReliableHopFirstOfferOwnership, FragmentedPartialOfferResumesSameCanonicalOwnerWithoutRepeatingPrefix) {
    test::ensure_common_test_schema();
    DataEndpoint ep = config::register_endpoint_with_description("PENDING_FRAGMENT_EP", "test", false).value();
    const DataEndpoint eps[1] = {ep};
    DataType ty = config::register_data_type_with_description(
                      "PENDING_FRAGMENT", "test", MessageElement::Static(64, MessageDataType::UInt32, MessageClass::Data),
                      eps, ReliableMode::Ordered, 80)
                      .value();
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("FRAGMENT_PUBLISHER"), manual_clock(now));
    auto busy = std::make_shared<std::atomic<bool>>(true);
    Frames accepted = new_frames();
    RouterSideOptions opts = reliable_opts();
    opts.max_frame_bytes = 96;
    RouterSideId side = node->add_side_packed_with_options(
        "fragmented",
        [busy, accepted](std::span<const uint8_t> wire) -> Result<void> {
            std::lock_guard<std::mutex> g(accepted->first);
            if (!accepted->second.empty() && busy->load()) return Err(TelemetryError::Io("side tx busy"));
            accepted->second.emplace_back(wire.begin(), wire.end());
            return Ok();
        },
        opts);
    node->clear_queues();
    Packet p = Packet::make(ty, eps, "FRAGMENT_PUBLISHER", 1001, filled(256, 4)).value();
    uint64_t original = p.packet_id();
    bool admitted = false;
    ASSERT_TRUE(send_reliable_to_side_with_progress(*node, side, RouterItem::from_packet(p), false, admitted).is_ok());
    ASSERT_TRUE(admitted) << "prefix really accepted";
    ASSERT_EQ(snapshot(accepted).size(), 1u);
    router::SharedBytes original_owner = stream_of(node->state.lock().get(), side, ty).sent.at(1).bytes;
    ASSERT_EQ(wire_format::packet_id_from_wire(original_owner.span()).value(), original);
    busy->store(false);
    now->fetch_add(201);
    ASSERT_TRUE(node->process_all_queues().is_ok());
    auto frames = snapshot(accepted);
    ASSERT_GT(frames.size(), 1u);
    for (size_t i = 1; i < frames.size(); ++i) {
        ASSERT_NE(frames[i], frames[0]) << "accepted prefix is not retransmitted on first-offer resume";
    }
    auto seen = std::make_shared<std::pair<std::mutex, std::vector<Packet>>>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [seen](const Packet& pk) -> Result<void> {
        std::lock_guard<std::mutex> g(seen->first);
        seen->second.push_back(pk);
        return Ok();
    }));
    auto receiver = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("FRAGMENT_PEER"),
                                           make_fn_clock([] { return uint64_t{1201}; }));
    RouterSideId rs = receiver->add_side_packed("source", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    receiver->clear_queues();
    for (const auto& frame : frames) ASSERT_TRUE(receiver->rx_packed_from_side(frame, rs).is_ok());
    ASSERT_TRUE(receiver->process_all_queues().is_ok());
    std::lock_guard<std::mutex> g(seen->first);
    ASSERT_EQ(seen->second.size(), 1u);
    ASSERT_EQ(seen->second[0].packet_id(), original);
}

TEST(ReliableHopFirstOfferOwnership, ReplayQueueRefusalRetainsOriginalPendingOwnerWithoutSpendingAttempt) {
    PendingNode p = pending_node("PENDING_QUEUE_REFUSAL");
    Packet pk = packet(p.ty, p.ep, 7);
    uint64_t id = pk.packet_id();
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(pk), false).is_ok());
    size_t original_budget = p.node->state.lock()->memory.max_queue_budget;
    p.node->state.lock()->memory.max_queue_budget = 0;
    for (int i = 0; i < 3; ++i) {
        p.now->fetch_add(1000);
        Result<void> result = process_reliable_timeouts(*p.node);
        ASSERT_TRUE(result.is_err() &&
                    result.error().is(TelemetryError::Kind::PacketTooLarge, "Item exceeds maximum shared queue budget"))
            << "actual zero-budget replay admission must refuse: "
            << (result.is_err() ? result.error().to_string() : std::string("Ok"));
        auto st = p.node->state.lock();
        const ReliableSent& sent = stream_of(st.get(), p.side, p.ty).sent.at(1);
        ASSERT_TRUE(first_hop_offer_pending(sent.first_offer));
        ASSERT_EQ(sent.offer_stamp, id);
        ASSERT_EQ(sent.retries, 0u);
        ASSERT_FALSE(sent.queued);
    }
    p.node->state.lock()->memory.max_queue_budget = original_budget;
}

TEST(ReliableHopFirstOfferOwnership, PermanentFailureAfterCommitFailsOrderedStreamWithoutReusingSequence) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("PENDING_PERMANENT");
    auto node = fixed_node("PENDING_PUBLISHER", 1000);
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    DataType t = ty;
    RouterSideId side = node->add_side_packed_with_options(
        "failed",
        [t, calls](std::span<const uint8_t> bytes) -> Result<void> {
            if (frame_is(bytes, t)) {
                calls->fetch_add(1);
                return Err(TelemetryError::Io("permanent driver failure"));
            }
            return Ok();
        },
        reliable_opts());
    node->clear_queues();
    Result<void> r1 = send_reliable_to_side(*node, side, RouterItem::from_packet(packet(ty, ep, 1)), false);
    ASSERT_TRUE(r1.is_err() && r1.error().is(TelemetryError::Kind::Io, "permanent driver failure"));
    size_t count = calls->load();
    ASSERT_GT(count, 0u);
    {
        auto st = node->state.lock();
        const auto& stream = stream_of(st.get(), side, ty);
        ASSERT_EQ(stream.next_seq, 0u);
        ASSERT_TRUE(stream.sent.empty());
    }
    Result<void> r2 = send_reliable_to_side(*node, side, RouterItem::from_packet(packet(ty, ep, 2)), false);
    ASSERT_TRUE(r2.is_err() && r2.error().is(TelemetryError::Kind::HandlerError, "ordered hop stream failed"));
    ASSERT_EQ(calls->load(), count);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
struct ResetArena {
    ~ResetArena() { packet_store::set_default_store(nullptr); }
};

TEST(ReliableHopFirstOfferOwnership, ActualManagedPendingOwnerAndExactComparisonSurviveCompactionWithoutPins) {
    ResetArena reset;
    auto arena = packet_store::PacketStore::make(256 * 1024, 1024, SIZE_MAX).value();
    packet_store::set_default_store(arena);
    const uint8_t zeros[128] = {};
    std::optional<packet_store::StoredBytes> hole = arena->store(zeros).value();
    PendingNode p = pending_node("PENDING_MANAGED");
    Packet pk = packet(p.ty, p.ep, 8);
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(pk), false).is_ok());
    {
        auto st = p.node->state.lock();
        ASSERT_EQ(stream_of(st.get(), p.side, p.ty).sent.at(1).bytes.kind(), router::SharedBytes::Kind::Managed);
    }
    ASSERT_EQ(arena->stats().pinned_bytes, 0u);
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(pk), false).is_ok());
    ASSERT_EQ(arena->stats().pinned_bytes, 0u);
    size_t before = arena->stats().moves;
    hole.reset();
    arena->compact();
    ASSERT_GT(arena->stats().moves, before);
    ASSERT_EQ(arena->stats().pinned_bytes, 0u);
    p.busy->store(false);
    p.now->fetch_add(201);
    ASSERT_TRUE(p.node->process_all_queues().is_ok());
    ASSERT_FALSE(snapshot(p.wire).empty());
    ASSERT_EQ(arena->stats().pinned_bytes, 0u);
    auto st = p.node->state.lock();
    const auto& stream = stream_of(st.get(), p.side, p.ty);
    ASSERT_EQ(stream.sent.size(), 1u);
    ASSERT_EQ(stream.next_seq, 2u);
    ASSERT_FALSE(first_hop_offer_pending(stream.sent.at(1).first_offer));
}
#endif

TEST(ReliableHopFirstOfferOwnership, AckBeforeAnyActiveOfferCannotRetirePendingOwner) {
    PendingNode p = pending_node("PENDING_UNOFFERED_ACK");
    ASSERT_TRUE(send_reliable_to_side(*p.node, p.side, RouterItem::from_packet(packet(p.ty, p.ep, 1)), false).is_ok());
    auto peer = fixed_node("ACK_PEER", 1000);
    Packet ack = peer->reliable_control_packet(DataType::RELIABLE_ACK, p.ty, 1).value();
    ASSERT_TRUE(p.node->rx_packed_from_side(wire_format::pack_packet(ack).span(), p.side).is_ok());
    ASSERT_TRUE(p.node->process_rx_queue().is_ok());
    auto st = p.node->state.lock();
    const ReliableSent& sent = stream_of(st.get(), p.side, p.ty).sent.at(1);
    ASSERT_EQ(sent.first_offer, FirstHopOffer::Pending);
    ASSERT_EQ(sent.retries, 0u);
}

TEST(ReliableHopFirstOfferOwnership, ActiveAckFollowedByCallbackBusyCannotRetirePendingOwner) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("PENDING_FALSE_ACK");
    auto node = fixed_node("PENDING_PUBLISHER", 1000);
    auto peer = fixed_node("ACK_PEER", 1000);
    std::weak_ptr<Router> weak = node;
    auto sid = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    DataType t = ty;
    RouterSideId side = node->add_side_packed_with_options(
        "falseACK",
        [=](std::span<const uint8_t> wire) -> Result<void> {
            auto frame = wire_format::peek_frame_info(wire);
            if (frame.is_ok() && frame.value().envelope.ty == t) {
                auto n = weak.lock();
                uint32_t seq = frame.value().reliable->seq;
                RouterSideId s = sid->load();
                Packet ack = peer->reliable_control_packet(DataType::RELIABLE_ACK, t, seq).value();
                EXPECT_TRUE(n->rx_packed_from_side(wire_format::pack_packet(ack).span(), s).is_ok());
                EXPECT_TRUE(n->process_rx_queue().is_ok());
                EXPECT_EQ(stream_of(n->state.lock().get(), s, t).sent.at(seq).first_offer, FirstHopOffer::AckedActive);
                return Err(TelemetryError::Io("side tx busy"));
            }
            return Ok();
        },
        reliable_opts());
    sid->store(side);
    node->clear_queues();
    bool admitted = false;
    ASSERT_TRUE(
        send_reliable_to_side_with_progress(*node, side, RouterItem::from_packet(packet(ty, ep, 1)), false, admitted).is_ok());
    ASSERT_FALSE(admitted);
    auto st = node->state.lock();
    const ReliableSent& sent = stream_of(st.get(), side, ty).sent.at(1);
    ASSERT_EQ(sent.first_offer, FirstHopOffer::Pending);
    ASSERT_EQ(sent.retries, 0u);
}

TEST(ReliableHopFirstOfferOwnership, ExactBoundReceiptDuringActiveOfferRetiresAfterSuccessAtSameClock) {
    test::ensure_common_test_schema();
    auto node = fixed_node("BOUND_ACTIVE_PUBLISHER", 1000);
    auto peer = fixed_node("BOUND_ACK_PEER", 1000);
    std::weak_ptr<Router> weak = node;
    auto sid = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    RouterSideId side = node->add_side_packed_with_options(
        "bound-inline",
        [=](std::span<const uint8_t> wire) -> Result<void> {
            auto frame = wire_format::peek_frame_info(wire);
            if (frame.is_ok() && frame.value().envelope.ty == DataType::DISCOVERY_SCHEMA) {
                auto n = weak.lock();
                RouterSideId s = sid->load();
                uint32_t seq = frame.value().reliable->seq;
                uint64_t id = wire_format::packet_id_from_wire(wire).value();
                RouterItem receipt =
                    peer->build_end_to_end_ack_data(id, Router::sender_hash("BOUND_ACTIVE_PUBLISHER")).value();
                sedsnet::SharedSlice<uint8_t> bytes = receipt.as_packet()
                                                 ? wire_format::pack_packet(*receipt.as_packet())
                                                 : sedsnet::SharedSlice<uint8_t>::copy_from(receipt.as_packed()->span());
                EXPECT_TRUE(n->rx_packed_from_side(bytes.span(), s).is_ok());
                EXPECT_TRUE(n->process_rx_queue().is_ok());
                EXPECT_EQ(stream_of(n->state.lock().get(), s, DataType::DISCOVERY_SCHEMA).sent.at(seq).first_offer,
                          FirstHopOffer::AckedActive);
            }
            return Ok();
        },
        reliable_opts());
    sid->store(side);
    node->clear_queues();
    Packet schema = discovery::build_discovery_schema("BOUND_ACTIVE_PUBLISHER", 1001).value();
    ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(schema), false).is_ok());
    auto st = node->state.lock();
    const auto& stream = stream_of(st.get(), side, DataType::DISCOVERY_SCHEMA);
    ASSERT_TRUE(stream.sent.empty());
    ASSERT_EQ(stream.next_seq, 2u);
}

TEST(ReliableHopFirstOfferOwnership, AckRemovingCompletedRowDuringReplayCallbackNeverResurrectsIt) {
    test::ensure_common_test_schema();
    auto [ty, ep] = application("PENDING_ACK_RETIRE");
    auto now = std::make_shared<std::atomic<uint64_t>>(1000);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("PENDING_PUBLISHER"), manual_clock(now));
    auto peer = fixed_node("ACK_PEER", 1000);
    std::weak_ptr<Router> weak = node;
    auto sid = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    DataType t = ty;
    RouterSideId side = node->add_side_packed_with_options(
        "retire-inline",
        [=](std::span<const uint8_t> wire) -> Result<void> {
            auto frame = wire_format::peek_frame_info(wire);
            if (frame.is_ok() && frame.value().envelope.ty == t && calls->fetch_add(1) > 0) {
                auto n = weak.lock();
                RouterSideId s = sid->load();
                Packet ack = peer->reliable_control_packet(DataType::RELIABLE_ACK, t, frame.value().reliable->seq).value();
                EXPECT_TRUE(n->rx_packed_from_side(wire_format::pack_packet(ack).span(), s).is_ok());
                EXPECT_TRUE(n->process_rx_queue().is_ok());
                EXPECT_TRUE(stream_of(n->state.lock().get(), s, t).sent.empty());
            }
            return Ok();
        },
        reliable_opts());
    sid->store(side);
    node->clear_queues();
    ASSERT_TRUE(send_reliable_to_side(*node, side, RouterItem::from_packet(packet(ty, ep, 1)), false).is_ok());
    now->fetch_add(201);
    ASSERT_TRUE(node->process_all_queues().is_ok());
    ASSERT_EQ(calls->load(), 2u);
    ASSERT_TRUE(stream_of(node->state.lock().get(), side, ty).sent.empty());
}

}  // namespace
