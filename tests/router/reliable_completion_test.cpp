// Port of the inline tests of upstream src/router/completion.rs (std only).
#include <gtest/gtest.h>

#include "reliable_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using sedsnet::test::ensure_common_test_schema;

std::span<const uint8_t> text(const char* s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s), std::char_traits<char>::length(s));
}

uint8_t flags_of(const PackedWriteLease& lease) { return lease.write()->flags.load(std::memory_order_relaxed); }

RetryTracker tracker(RetryTrackerLimits limits) {
    auto inner = std::make_shared<TrackerInner>();
    inner->router = 1;
    inner->clock = nullptr;
    inner->side.store(0);
    inner->limits = limits;
    inner->ledger.lock()->fence = 1;
    return RetryTracker(std::move(inner));
}

TEST(ReliableCompletion, CheckedSerialNeverWrapsOrReusesOnExhaustion) {
    std::atomic<uint64_t> counter{UINT64_MAX - 1};
    EXPECT_EQ(next_serial(counter), UINT64_MAX - 1);
    EXPECT_EQ(next_serial(counter), 0u);
    EXPECT_EQ(next_serial(counter), 0u);
    EXPECT_EQ(counter.load(std::memory_order_relaxed), UINT64_MAX);
}

TEST(ReliableCompletion, OpaqueWritesHaveNoPruningOrDrainHistory) {
    RetryTracker t = tracker(RetryTrackerLimits{});
    PackedWriteLease lease = t.offer(text("not a canonical packet"));
    EXPECT_EQ(lease.try_start(), WriteStart::PendingAdmission);
    EXPECT_TRUE(lease.report_drained().is_err());
    ASSERT_TRUE(lease.admit().is_ok());
    EXPECT_EQ(lease.try_start(), WriteStart::Ready);
    ASSERT_TRUE(lease.report_drained().is_ok());
    ASSERT_TRUE(lease.report_drained().is_ok());
    EXPECT_TRUE(t.inner()->ledger.lock()->history.empty());
    EXPECT_TRUE(t.inner()->ledger.lock()->pending.empty());
    EXPECT_FALSE(lease.discard_if_retired());
}

TEST(ReliableCompletion, AtomicGroupNeverStartsPrefixBeforeRetiredOrUnadmittedFollower) {
    RetryTracker t = tracker(RetryTrackerLimits{});
    PackedWriteLease first = t.offer(text("a"));
    PackedWriteLease last = t.offer(text("b"));
    ASSERT_TRUE(first.admit().is_ok());
    const PackedWriteLease* group[] = {&first, &last};
    auto start = PackedWriteLease::try_start_batch(group);
    ASSERT_TRUE(start.is_ok());
    EXPECT_EQ(start.value(), WriteStart::PendingAdmission);
    EXPECT_EQ(flags_of(first) & STARTED, 0);
    ASSERT_TRUE(last.admit().is_ok());
    last.write()->flags.fetch_or(RETIRED, std::memory_order_relaxed);
    start = PackedWriteLease::try_start_batch(group);
    ASSERT_TRUE(start.is_ok());
    EXPECT_EQ(start.value(), WriteStart::Retired);
    EXPECT_EQ(flags_of(first) & STARTED, 0);
    ASSERT_TRUE(t.invalidate_generation().is_ok());
    start = PackedWriteLease::try_start_batch(group);
    ASSERT_TRUE(start.is_ok());
    EXPECT_EQ(start.value(), WriteStart::Ready);
    EXPECT_NE(flags_of(first) & STARTED, 0);
}

TEST(ReliableCompletion, GroupRejectsDuplicatesAndOtherTransportInstances) {
    RetryTracker a = tracker(RetryTrackerLimits{});
    RetryTracker b = tracker(RetryTrackerLimits{});
    PackedWriteLease x = a.offer(text("a"));
    PackedWriteLease y = b.offer(text("b"));
    PackedWriteLease x_clone = x;
    const PackedWriteLease* dup[] = {&x, &x_clone};
    EXPECT_TRUE(PackedWriteLease::try_start_batch(dup).is_err());
    const PackedWriteLease* other[] = {&x, &y};
    EXPECT_TRUE(PackedWriteLease::try_start_batch(other).is_err());
    auto empty = PackedWriteLease::try_start_batch(std::span<const PackedWriteLease* const>());
    ASSERT_TRUE(empty.is_ok());
    EXPECT_EQ(empty.value(), WriteStart::Ready);
}

struct Parent {
    std::shared_ptr<Router> router;
    std::optional<RetryTracker> tracker;
    RouterItem item;
    uint64_t id = 0;
};

Parent parent(RetryTrackerLimits limits) {
    ensure_common_test_schema();
    Parent out;
    out.router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), test::reliable::zero_clock());
    auto added = out.router->add_side_packed_leased_with_priority_and_options(
        "radio", [](PackedWriteLease, uint8_t) -> Result<void> { return Ok(); }, RouterSideOptions{}, limits);
    if (added.is_err()) std::abort();
    out.tracker.emplace(added.value().second);
    DataType ty = DataType::named("GPS_DATA");
    const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
    std::vector<uint8_t> payload(12, 0);
    auto packet = Packet::new_with_wire_contract(ty, eps, "GS", 1, 1, sedsnet::SharedSlice<uint8_t>::from_vector(payload),
                                                 config::get_message_meta(ty).element,
                                                 SharedSlice<uint64_t>::copy_from({Router::sender_hash("FC")}));
    if (packet.is_err()) std::abort();
    out.id = packet.value().packet_id();
    out.item = RouterItem::from_packet(std::move(packet).value());
    std::map<uint64_t, RouterSideId> destinations{{Router::sender_hash("FC"), 0}};
    if (out.router->register_end_to_end_reliable_tx(out.item, destinations).is_err()) std::abort();
    return out;
}

PackedWriteLease offered(const Router& router, const RetryTracker& t, const RouterItem& item, uint64_t id, bool retry) {
    IntentGuard intent = router.retry_intent(id, retry);
    const Packet* packet = item.as_packet();
    if (packet == nullptr) std::abort();  // panic!("packet fixture")
    sedsnet::SharedSlice<uint8_t> wire = wire_format::pack_packet(*packet);
    return t.offer(wire.span());
}

TEST(ReliableCompletion, AdmissionAfterFinalReceiptCutoffBeforeScanIsRetained) {
    Parent p = parent(RetryTrackerLimits{});
    PackedWriteLease first = offered(*p.router, *p.tracker, p.item, p.id, false);
    ASSERT_TRUE(first.admit().is_ok());
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    PackedWriteLease early = offered(*p.router, *p.tracker, p.item, p.id, true);
    ASSERT_TRUE(early.admit().is_ok());
    PackedWriteLease late = offered(*p.router, *p.tracker, p.item, p.id, true);
    uint64_t cutoff = serial();
    std::unique_ptr<EndToEndReliableSent> completed;
    {
        auto st = p.router->state.lock();
        auto it = st->end_to_end_reliable_tx.find(p.id);
        ASSERT_NE(it, st->end_to_end_reliable_tx.end());
        completed = std::move(it->second);
        st->end_to_end_reliable_tx.erase(it);
    }
    ASSERT_TRUE(late.admit().is_ok());
    p.router->retire_completed_writes(p.id, *completed, cutoff);
    EXPECT_TRUE(early.discard_if_retired());
    EXPECT_FALSE(late.discard_if_retired());
    EXPECT_EQ(late.try_start(), WriteStart::Ready);
}

TEST(ReliableCompletion, BoundedPendingDropReleasesOnceAndDrainHistoryIsIdempotent) {
    RetryTrackerLimits limits;
    limits.max_pending = 1;
    Parent p = parent(limits);
    std::optional<PackedWriteLease> first = offered(*p.router, *p.tracker, p.item, p.id, false);
    std::optional<PackedWriteLease> clone = *first;
    ASSERT_TRUE(first->admit().is_ok());
    EXPECT_EQ(first->try_start(), WriteStart::Ready);
    ASSERT_TRUE(first->report_drained().is_ok());
    ASSERT_TRUE(first->report_drained().is_ok());
    EXPECT_EQ(p.tracker->inner()->ledger.lock()->history.size(), 1u);
    {
        PackedWriteLease blocked = offered(*p.router, *p.tracker, p.item, p.id, true);
        EXPECT_EQ(blocked.write()->birth, 0u);
    }
    first.reset();
    {
        PackedWriteLease still_blocked = offered(*p.router, *p.tracker, p.item, p.id, true);
        EXPECT_EQ(still_blocked.write()->birth, 0u);
    }
    clone.reset();
    PackedWriteLease retry = offered(*p.router, *p.tracker, p.item, p.id, true);
    EXPECT_NE(retry.write()->birth, 0u);
    EXPECT_TRUE(retry.write()->eligible);
    EXPECT_EQ(p.tracker->inner()->ledger.lock()->pending.size(), 1u);
}

TEST(ReliableCompletion, SameBytesNewLogicalSendAndOldGenerationDrainAreNotRetryEvidence) {
    Parent p = parent(RetryTrackerLimits{});
    PackedWriteLease first = offered(*p.router, *p.tracker, p.item, p.id, false);
    ASSERT_TRUE(first.admit().is_ok());
    EXPECT_EQ(first.try_start(), WriteStart::Ready);
    ASSERT_TRUE(first.report_drained().is_ok());
    PackedWriteLease another_first = offered(*p.router, *p.tracker, p.item, p.id, false);
    EXPECT_FALSE(another_first.write()->eligible);
    PackedWriteLease retry = offered(*p.router, *p.tracker, p.item, p.id, true);
    EXPECT_TRUE(retry.write()->eligible);
    ASSERT_TRUE(p.tracker->invalidate_generation().is_ok());
    PackedWriteLease late = offered(*p.router, *p.tracker, p.item, p.id, true);
    EXPECT_EQ(late.write()->birth, 0u);
    EXPECT_EQ(retry.try_start(), WriteStart::PendingAdmission);
    ASSERT_TRUE(retry.admit().is_ok());
    EXPECT_EQ(retry.try_start(), WriteStart::Ready);
    ASSERT_TRUE(retry.report_drained().is_ok());
    EXPECT_TRUE(p.tracker->inner()->ledger.lock()->history.empty());
}

TEST(ReliableCompletion, ChangedContractOrEncodedBytesNeverMatchCompletion) {
    Parent p = parent(RetryTrackerLimits{});
    const Packet* pk = p.item.as_packet();
    ASSERT_NE(pk, nullptr);
    auto changed = Packet::new_with_wire_contract(pk->data_type(), pk->endpoints(), pk->sender(), pk->timestamp(),
                                                  pk->nonce(), sedsnet::SharedSlice<uint8_t>::copy_from(pk->payload()),
                                                  pk->wire_shape(),
                                                  SharedSlice<uint64_t>::copy_from({Router::sender_hash("OTHER")}));
    ASSERT_TRUE(changed.is_ok());
    EXPECT_EQ(changed.value().packet_id(), p.id);
    EXPECT_FALSE(same_contract(p.id, p.item, wire_format::pack_packet(changed.value()).span()));
    sedsnet::SharedSlice<uint8_t> packed = wire_format::pack_packet(*pk);
    std::vector<uint8_t> wire(packed.span().begin(), packed.span().end());
    EXPECT_TRUE(canonical(wire));
    wire[0] |= 0x11;
    EXPECT_FALSE(canonical(wire));
    EXPECT_FALSE(same_contract(p.id, p.item, wire));
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
