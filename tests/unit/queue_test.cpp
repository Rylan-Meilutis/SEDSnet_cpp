// Port of the queue tests: src/queue/tests.rs, fair_selector_tests.rs,
// growth_ratio_tests.rs, growth_tests.rs (builds without
// compact-packet-store), startup_admission_tests.rs and, with
// compact-packet-store, arena_queue_tests.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "memory_admission.hpp"
#include "queue.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#include "small_payload.hpp"
#endif

using namespace sedsnet;
using namespace sedsnet::queue;

namespace {

// Field order follows the Rust layout (`size_of::<Item>() == 16`: Rust
// reorders `{ id: u8, cost: usize, priority: u8 }`), which the upstream
// tests' element caps depend on.
struct Item {
    size_t cost = 0;
    uint8_t id = 0;
    uint8_t priority = 0;
    size_t byte_cost() const { return cost; }
    bool operator==(const Item&) const = default;
};
static_assert(sizeof(Item) == 2 * sizeof(size_t));

auto prio = [](const Item& v) { return v.priority; };

Item it(uint8_t id, size_t cost, uint8_t priority) { return Item{cost, id, priority}; }

std::vector<Item> items(const BoundedDeque<Item>& q) {
    std::vector<Item> out;
    for (const Item& i : q.iter()) out.push_back(i);
    return out;
}

struct ProbeReset {
    ~ProbeReset() { memory_admission::set_probe(nullptr); }
};

bool refuse(size_t, size_t) { return false; }

}  // namespace

// ---- tests.rs ----

TEST(Queue, RefusedControlBandDoesNotBlockAvailableGeneralCapacity) {
    const size_t capacity = 16 * sizeof(Item);
    auto queue = BoundedDeque<Item>::make(capacity, capacity, 1.0);
    for (uint8_t p : {uint8_t{255}, uint8_t{254}}) ASSERT_TRUE(queue.push_back_prioritized(it(p, 1, p), prio));
    uint8_t burst = 8;
    std::optional<int> delivered;
    for (int turn = 0; turn < 32; ++turn) {
        auto sel = queue.select_front_fair_deferred(burst, 8, prio, [](const auto&, const Item&) { return true; });
        ASSERT_TRUE(sel);
        auto [index, owns] = *sel;
        uint8_t priority = queue.get(index)->priority;
        bool admitted = priority == 254 && turn >= 12;
        queue.finish_deferred_turn(priority, owns, admitted, !admitted, burst);
        if (admitted) {
            delivered = turn;
            break;
        }
    }
    ASSERT_TRUE(delivered.has_value());
    EXPECT_LE(*delivered, 20);
}

TEST(Queue, RefusedGeneralBandDoesNotBlockAvailableControlReserve) {
    const size_t capacity = 16 * sizeof(Item);
    auto queue = BoundedDeque<Item>::make(capacity, capacity, 1.0);
    for (uint8_t p : {uint8_t{255}, uint8_t{254}}) ASSERT_TRUE(queue.push_back_prioritized(it(p, 1, p), prio));
    uint8_t burst = 8;
    int controls = 0;
    std::optional<int> first_control, general_admitted;
    for (int turn = 0; turn < 64; ++turn) {
        auto sel = queue.select_front_fair_deferred(burst, 8, prio, [](const auto&, const Item&) { return true; });
        ASSERT_TRUE(sel);
        auto [index, owns] = *sel;
        uint8_t priority = queue.get(index)->priority;
        bool admitted = priority == 255 ? turn >= 12 : turn >= 40;
        queue.finish_deferred_turn(priority, owns, admitted, !admitted, burst);
        if (admitted && priority == 255) {
            if (!first_control) first_control = turn;
            controls += 1;
        }
        if (admitted && priority == 254) {
            general_admitted = turn;
            break;
        }
    }
    ASSERT_TRUE(first_control.has_value());
    EXPECT_LE(*first_control, 13);
    EXPECT_GT(controls, 8);
    ASSERT_TRUE(general_admitted.has_value());
    EXPECT_LE(*general_admitted, 48);
}

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
namespace {
struct Counted {
    std::shared_ptr<size_t> count;
    size_t byte_cost() const { return 8; }
    Result<void> park_for_queue() {
        *count += 1;
        return Ok();
    }
};
}  // namespace

TEST(Queue, SelectedAdmissionParksACompactPayloadOnlyOnce) {
    auto count = std::make_shared<size_t>(0);
    auto queue = BoundedDeque<Counted>::make(128, 16, 1.25);
    ASSERT_TRUE(queue.push_back_prioritized_select(
        Counted{count}, [](const Counted&) { return uint8_t{1}; },
        [](const auto&, const Counted&) { return std::optional<size_t>(); }, [](Counted&&) {}));
    EXPECT_EQ(*count, 1u);
    EXPECT_EQ(queue.len(), 1u);
    EXPECT_EQ(queue.bytes_used(), 8u);
}
#endif

TEST(Queue, EqualPriorityAppendClassifiesConstantWorkUnderBacklog) {
    auto queue = BoundedDeque<Item>::make(16384, 16384, 1.25);
    for (int id = 0; id <= 255; ++id) ASSERT_TRUE(queue.push_back(it(static_cast<uint8_t>(id), 1, 16)));
    int classifications = 0;
    ASSERT_TRUE(queue.push_back_prioritized(it(0, 1, 16), [&](const Item& item) {
        classifications += 1;
        return item.priority;
    }));
    EXPECT_LE(classifications, 3);
    EXPECT_EQ(queue.len(), 257u);
    for (int id = 0; id <= 255; ++id) EXPECT_EQ(queue.pop_front()->id, id);
    EXPECT_EQ(queue.pop_front()->id, 0);
}

TEST(Queue, MiddlePriorityInsertionAvoidsALinearBacklogScan) {
    auto queue = BoundedDeque<Item>::make(16384, 16384, 1.25);
    for (int id = 0; id <= 255; ++id) ASSERT_TRUE(queue.push_back(it(static_cast<uint8_t>(id), 1, 16)));
    ASSERT_TRUE(queue.push_back(it(0, 1, 0)));
    int classifications = 0;
    ASSERT_TRUE(queue.push_back_prioritized(it(99, 2, 16), [&](const Item& item) {
        classifications += 1;
        return item.priority;
    }));
    EXPECT_LE(classifications, 16);
    for (int id = 0; id <= 255; ++id) EXPECT_EQ(*queue.pop_front(), it(static_cast<uint8_t>(id), 1, 16));
    EXPECT_EQ(*queue.pop_front(), it(99, 2, 16));
    EXPECT_EQ(queue.pop_front()->priority, 0);
}

TEST(Queue, PriorityBandBoundariesPreserveFifoAfterRingWrap) {
    auto queue = BoundedDeque<Item>::make(4096, 32 * sizeof(Item), 1.0);
    std::vector<Item> expected;
    bool wrapped = false;
    for (size_t step = 0; step < 1024; ++step) {
        if (queue.len() >= 24) {
            ASSERT_EQ(*queue.pop_front(), expected.front());
            expected.erase(expected.begin());
        } else {
            Item item = it(static_cast<uint8_t>(step), 1, static_cast<uint8_t>(step * 37 % 7));
            ASSERT_TRUE(queue.push_back_prioritized(item, prio));
            expected.push_back(item);
            std::stable_sort(expected.begin(), expected.end(),
                             [](const Item& a, const Item& b) { return a.priority > b.priority; });
        }
        wrapped |= !queue.ring().as_slices().second.empty();
        ASSERT_EQ(items(queue), expected);
    }
    EXPECT_TRUE(wrapped) << "the regression must exercise the split backing ring";
}

TEST(Queue, PrioritizedQueuePreservesFifoWithinSamePriority) {
    auto q = BoundedDeque<Item>::make(64, 16, 2.0);
    ASSERT_TRUE(q.push_back_prioritized(it(1, 1, 10), prio));
    ASSERT_TRUE(q.push_back_prioritized(it(2, 1, 10), prio));
    ASSERT_TRUE(q.push_back_prioritized(it(3, 1, 20), prio));
    EXPECT_EQ(q.pop_front()->id, 3);
    EXPECT_EQ(q.pop_front()->id, 1);
    EXPECT_EQ(q.pop_front()->id, 2);
}

TEST(Queue, PrioritizedQueueEvictsTheLowestPriorityItem) {
    auto q = BoundedDeque<Item>::make(4096, 4096, 1.0);
    ASSERT_TRUE(q.push_back_prioritized(it(1, 1, 10), prio));
    ASSERT_TRUE(q.push_back_prioritized(it(2, 1, 200), prio));
    ASSERT_TRUE(q.push_back_prioritized(it(3, 1, 100), prio));
    EXPECT_EQ(q.pop_lowest_priority()->id, 1);
    EXPECT_EQ(q.pop_front()->id, 2);
    EXPECT_EQ(q.pop_front()->id, 3);
}

TEST(Queue, EveryLowerPriorityBandGetsATurnBeforeRotationWraps) {
    auto q = BoundedDeque<Item>::make(8192, 8192, 1.0);
    for (int p = 0; p < 255; ++p) {
        ASSERT_TRUE(q.push_back_prioritized(it(static_cast<uint8_t>(p), 1, static_cast<uint8_t>(p)), prio));
    }
    uint8_t burst = 0;
    std::vector<uint8_t> seen;
    for (int i = 0; i < 9 * 256; ++i) {
        ASSERT_TRUE(q.push_back_prioritized(it(255, 1, 255), prio));
        Item item = *q.pop_front_fair(burst, 8, prio);
        if (item.priority != 255) {
            seen.push_back(item.priority);
            ASSERT_TRUE(q.push_back_prioritized(item, prio));
        }
    }
    std::vector<uint8_t> expected;
    for (int p = 254; p >= 0; --p) expected.push_back(static_cast<uint8_t>(p));
    expected.push_back(254);
    EXPECT_EQ(seen, expected);
}

TEST(Queue, BandRotationPreservesFifoAndSkipsDeferredItems) {
    auto q = BoundedDeque<Item>::make(4096, 4096, 1.0);
    for (auto [id, p] : {std::pair<uint8_t, uint8_t>{1, 254}, {2, 254}, {3, 16}}) {
        ASSERT_TRUE(q.push_back_prioritized(it(id, 1, p), prio));
    }
    uint8_t burst = 8;
    Item first = *q.pop_front_fair_if(burst, 8, prio, [](const Item& i) { return i.id != 1 && i.id != 2; });
    EXPECT_EQ(first.id, 3);
    std::vector<uint8_t> seen;
    for (int i = 0; i < 27; ++i) {
        ASSERT_TRUE(q.push_back_prioritized(it(255, 1, 255), prio));
        Item item = *q.pop_front_fair_if(burst, 8, prio, [](const Item&) { return true; });
        if (item.id != 255) seen.push_back(item.id);
    }
    EXPECT_EQ(seen, (std::vector<uint8_t>{1, 2}));
    // The cursor occupies existing tail padding on the supported layouts;
    // the optional arbitration tag lane adds one pointer.
    EXPECT_EQ(sizeof(BoundedDeque<Item>), (SEDSNET_QUEUE_FAIR_LANES ? 11 : 10) * sizeof(size_t));
}

TEST(Queue, SustainedReceiptsAndBulkCannotStarveManagedUpdatesBetweenThem) {
    auto q = BoundedDeque<Item>::make(4096, 4096, 1.0);
    for (uint8_t p : {uint8_t{16}, uint8_t{254}}) ASSERT_TRUE(q.push_back_prioritized(it(p, 1, p), prio));
    uint8_t burst = 0;
    std::vector<uint8_t> seen;
    for (int i = 0; i < 18; ++i) {
        ASSERT_TRUE(q.push_back_prioritized(it(255, 1, 255), prio));
        Item item = *q.pop_front_fair(burst, 8, prio);
        if (item.priority != 255) {
            seen.push_back(item.priority);
            ASSERT_TRUE(q.push_back_prioritized(item, prio));
        }
    }
    EXPECT_EQ(seen, (std::vector<uint8_t>{254, 16}));
}

TEST(Queue, PrioritizedQueueEventuallyServicesWaitingLowPriorityItem) {
    auto q = BoundedDeque<Item>::make(512, 128, 2.0);
    ASSERT_TRUE(q.push_back_prioritized(it(1, 1, 1), prio));
    for (int id = 2; id <= 20; ++id) ASSERT_TRUE(q.push_back_prioritized(it(static_cast<uint8_t>(id), 1, 250), prio));
    uint8_t burst = 0;
    for (int i = 0; i < 8; ++i) EXPECT_NE(q.pop_front_fair(burst, 8, prio)->id, 1);
    EXPECT_EQ(q.pop_front_fair(burst, 8, prio)->id, 1);
    EXPECT_EQ(burst, 0);
}

TEST(Queue, OneXGrowthKeepsStartupCapacityAndEvicts) {
    const size_t item_size = sizeof(Item);
    auto q = BoundedDeque<Item>::make(item_size * 8, item_size * 2, 1.0);
    const size_t startup_capacity = q.capacity();
    for (size_t id = 0; id < startup_capacity + 4; ++id) {
        ASSERT_TRUE(q.push_back(it(static_cast<uint8_t>(id), 1, 0)));
        EXPECT_EQ(q.capacity(), startup_capacity);
    }
    EXPECT_EQ(q.len(), startup_capacity);
    EXPECT_EQ(q.pop_front()->id, 4);
}

TEST(Queue, PrioritizedQueueDropsLowerPriorityWhenSaturated) {
    auto q = BoundedDeque<Item>::make(64, 32, 2.0);
    ASSERT_TRUE(q.push_back_prioritized(it(1, 32, 20), prio));
    ASSERT_TRUE(q.push_back_prioritized(it(2, 32, 20), prio));
    auto err = q.push_back_prioritized(it(3, 32, 10), prio);
    ASSERT_TRUE(err.is_err());
    EXPECT_TRUE(err.error().is(TelemetryError::Kind::Io, "priority queue saturated"));
    EXPECT_EQ(q.pop_front()->id, 1);
    EXPECT_EQ(q.pop_front()->id, 2);
}

TEST(Queue, SaturatedControlQueueNeverReplacesAnEqualPriorityUpdate) {
    auto q = BoundedDeque<Item>::make(64, 64, 1.0);
    for (uint8_t id : {uint8_t{1}, uint8_t{2}}) ASSERT_TRUE(q.push_back_prioritized(it(id, 32, 254), prio));
    auto r = q.push_back_prioritized(it(3, 32, 254), prio);
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), TelemetryError::Io("priority queue saturated"));
    EXPECT_EQ(q.pop_front()->id, 1);
    EXPECT_EQ(q.pop_front()->id, 2);
}

TEST(Queue, BoundedQueueNeverExceedsElementCapOrCapacity) {
    auto q = BoundedDeque<Item>::make(256, 8, 2.0);
    const size_t max_elems = q.max_elems();
    const size_t max_bytes = q.max_bytes();
    for (size_t id = 0; id < max_elems * 4; ++id) {
        ASSERT_TRUE(q.push_back(it(static_cast<uint8_t>(id), 1, 0)));
        ASSERT_LE(q.len(), max_elems);
        ASSERT_LE(q.capacity(), max_elems);
        ASSERT_LE(q.bytes_used(), max_bytes);
    }
    EXPECT_EQ(q.len(), max_elems);
}

TEST(Queue, BoundedQueueNeverExceedsByteBudgetUnderEviction) {
    auto q = BoundedDeque<Item>::make(48, 8, 2.0);
    const size_t max_elems = q.max_elems();
    const size_t max_bytes = q.max_bytes();
    for (uint8_t id = 0; id < 32; ++id) {
        ASSERT_TRUE(q.push_back(it(id, 17, 0)));
        ASSERT_LE(q.len(), max_elems);
        ASSERT_LE(q.capacity(), max_elems);
        ASSERT_LE(q.bytes_used(), max_bytes);
    }
    size_t retained = 0;
    for (const Item& i : q.iter()) retained += byte_cost(i);
    EXPECT_EQ(q.bytes_used(), retained);
}

// ---- fair_selector_tests.rs ----

TEST(QueueFairSelector, CustomReclamationCannotOverridePriorityOrRemoveInvalidIndices) {
    for (std::optional<size_t> selected : {std::optional<size_t>(), std::optional<size_t>(0), std::optional<size_t>(999)}) {
        auto queue = BoundedDeque<Item>::make(200, 200, 1.0);
        ASSERT_TRUE(queue.push_back_prioritized(it(1, 100, 250), prio));
        ASSERT_TRUE(queue.push_back_prioritized(it(2, 100, 0), prio));
        EXPECT_TRUE(queue
                        .push_back_prioritized_select(
                            it(3, 100, 0), prio, [&](const auto&, const Item&) { return selected; }, [](Item&&) {})
                        .is_err());
        EXPECT_EQ(queue.len(), 2u);
        EXPECT_EQ(queue.bytes_used(), 200u);
        auto v = items(queue);
        ASSERT_EQ(v.size(), 2u);
        EXPECT_EQ(v[0].id, 1);
        EXPECT_EQ(v[1].id, 2);
    }
}

// ---- growth_ratio_tests.rs ----

TEST(QueueGrowthRatio, IntegerRatioMatchesFloatClampAndTruncation) {
    auto check = [](double value) {
        double clamped = std::isnan(value) ? value : std::min(std::max(value, 1.01), 16.0);
        // Rust `as usize` saturates and maps NaN to 0.
        size_t truncated = std::isnan(clamped) ? 0 : static_cast<size_t>(clamped * 1024.0);
        size_t previous = std::max<size_t>(truncated, 1025);
        EXPECT_EQ(float_to_ratio(value), std::make_pair(previous, size_t{1024})) << value;
    };
    for (double v : {double(NAN), double(INFINITY), -double(INFINITY), -1.0, -0.0, 0.0, 1.0, 1.01, 1.25, 2.0, 16.0, 17.0}) check(v);
    for (int index = 0; index < 10000; ++index) check(index / 500.0);
    for (double value : {1.01, 1.25, 2.0, 4.0, 8.0, 16.0}) {
        for (int64_t adj : {-1, 0, 1}) {
            uint64_t bits = std::bit_cast<uint64_t>(value) + static_cast<uint64_t>(adj);
            check(std::bit_cast<double>(bits));
        }
    }
}

// ---- growth_tests.rs (not with compact-packet-store) ----

#if !SEDSNET_FEATURE_COMPACT_PACKET_STORE
TEST(QueueGrowth, RefusedGrowthReusesStorageWithoutEvictingProtectedAcks) {
    auto q = BoundedDeque<Item>::make(1024, sizeof(Item), 1.25);
    ASSERT_EQ(q.ring().capacity(), 1u);
    ASSERT_TRUE(q.push_back_prioritized(it(1, 17, 10), prio));
    memory_admission::set_probe(refuse);
    ProbeReset reset;
    ASSERT_TRUE(q.push_back_prioritized(it(2, 19, 254), prio));
    EXPECT_EQ(q.ring().capacity(), 1u);
    EXPECT_EQ(q.bytes_used(), 19u);
    EXPECT_EQ(q.ring().front()->id, 2);
    EXPECT_TRUE(q.push_back_prioritized(it(3, 23, 254), prio).is_err());
    EXPECT_EQ(q.bytes_used(), 19u);
    EXPECT_EQ(q.ring().front()->id, 2);
    EXPECT_TRUE(q.push_back_prioritized(it(4, 23, 10), prio).is_err());
    EXPECT_EQ(q.ring().front()->id, 2);
    memory_admission::set_probe(nullptr);
    ASSERT_TRUE(q.push_back_prioritized(it(5, 23, 254), prio));
    EXPECT_GT(q.ring().capacity(), 1u);
    EXPECT_EQ(q.bytes_used(), 42u);
    EXPECT_EQ(q.pop_front()->id, 2);
    EXPECT_EQ(q.pop_front()->id, 5);
}

TEST(QueueGrowth, RefusedFifoGrowthRemainsBoundedAndRecovers) {
    auto q = BoundedDeque<Item>::make(1024, sizeof(Item), 1.25);
    ASSERT_TRUE(q.push_back(it(1, 17, 10)));
    memory_admission::set_probe(refuse);
    ProbeReset reset;
    ASSERT_TRUE(q.push_back(it(2, 23, 10)));
    EXPECT_EQ(q.ring().capacity(), 1u);
    EXPECT_EQ(q.len(), 1u);
    EXPECT_EQ(q.bytes_used(), 23u);
    EXPECT_EQ(q.ring().front()->id, 2);
    memory_admission::set_probe(nullptr);
    ASSERT_TRUE(q.push_back(it(3, 29, 10)));
    EXPECT_EQ(q.len(), 2u);
    EXPECT_EQ(q.bytes_used(), 52u);
}
#endif

// ---- startup_admission_tests.rs ----

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
namespace {
bool fragmented_startup(size_t additional, size_t largest) { return additional <= 8192 && largest <= 8192; }
}  // namespace

TEST(QueueStartupAdmission, CompactStartupRingRespectsFragmentedHeapAdmission) {
    memory_admission::set_probe(fragmented_startup);
    ProbeReset reset;
    auto queue = BoundedDeque<uint64_t>::make(12288, 1024, 1.25);
    ASSERT_GT(queue.capacity(), 0u);
    EXPECT_LE(queue.capacity() * sizeof(uint64_t) + 64, 8192u);
    const size_t capacity = queue.capacity();
    memory_admission::set_probe(refuse);
    for (size_t value = 0; value < capacity * 2; ++value) ASSERT_TRUE(queue.push_back(value));
    EXPECT_EQ(queue.capacity(), capacity);
    EXPECT_EQ(queue.len(), capacity);
    EXPECT_EQ(queue.bytes_used(), capacity * sizeof(uint64_t));
}
#endif

TEST(QueueStartupAdmission, DeniedStartupStorageRejectsFifoAndPriorityWithoutGrowth) {
    memory_admission::set_probe(refuse);
    ProbeReset reset;
    auto queue = BoundedDeque<uint64_t>::make(4096, 512, 1.25);
    EXPECT_EQ(queue.capacity(), 0u);
    EXPECT_TRUE(queue.push_back(1).is_err());
    EXPECT_TRUE(queue.push_back_prioritized(2, [](const uint64_t&) { return uint8_t{254}; }).is_err());
    EXPECT_TRUE(queue.is_empty());
    EXPECT_EQ(queue.bytes_used(), 0u);
}

// ---- arena_queue_tests.rs ----

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
namespace {
struct TestPayload {
    SmallPayload<4> payload;
    std::shared_ptr<packet_store::PacketStore> store;
    size_t byte_cost() const { return payload.len(); }
    Result<void> park_for_queue() { return payload.park_in_store(store); }
};
}  // namespace

TEST(QueueArena, ParkingReleasesSlicePinsAndFixedQueueClonesKeepCapacity) {
    auto store = packet_store::PacketStore::make(256, 8, 256).value();
    {
        auto q = BoundedDeque<TestPayload>::make(256, 64, 2.0);
        std::vector<uint8_t> fours(24, 4);
        ASSERT_TRUE(q.push_back(TestPayload{SmallPayload<4>::make(fours), store}));
        auto first = q.iter().begin()->payload.as_slice();
        EXPECT_TRUE(std::equal(first.begin(), first.end(), fours.begin(), fours.end()));
        EXPECT_EQ(store->stats().pinned_bytes, 24u);
        auto value = q.pop_front();
        ASSERT_TRUE(q.push_back(std::move(*value)));
        EXPECT_EQ(store->stats().pinned_bytes, 0u);
        const size_t capacity = q.capacity();
        {
            auto clone = q;
            std::vector<uint8_t> fives(24, 5);
            for (int i = 0; i < 100; ++i) (void)clone.push_back(TestPayload{SmallPayload<4>::make(fives), store});
            EXPECT_EQ(clone.capacity(), capacity);
        }
    }
    EXPECT_EQ(store->stats().live_bytes, 0u);
}
#endif

// ---- VecDeque helper ----

TEST(QueueVecDeque, ReserveExactAndRelayoutMatchRust) {
    VecDeque<int> d;
    EXPECT_EQ(d.capacity(), 0u);
    ASSERT_TRUE(d.try_reserve_exact(4));
    EXPECT_EQ(d.capacity(), 4u);
    for (int i = 0; i < 4; ++i) d.push_back(i);
    (void)d.pop_front();
    (void)d.pop_front();
    d.push_back(4);
    d.push_back(5);  // wrapped: head 2, physical [4,5,2,3]
    EXPECT_FALSE(d.as_slices().second.empty());
    ASSERT_TRUE(d.try_reserve_exact(3));  // capacity 7: equal runs, case C moves the head run to the end
    EXPECT_EQ(d.capacity(), 7u);
    EXPECT_EQ(d.as_slices().first.size(), 2u);
    EXPECT_EQ(d.as_slices().first[0], 2);
    std::vector<int> got(d.begin(), d.end());
    EXPECT_EQ(got, (std::vector<int>{2, 3, 4, 5}));
    d.insert(1, 9);
    d.insert(4, 8);
    got.assign(d.begin(), d.end());
    EXPECT_EQ(got, (std::vector<int>{2, 9, 3, 4, 8, 5}));
    EXPECT_EQ(d.remove(1), std::optional<int>(9));
    EXPECT_EQ(d.remove(9), std::nullopt);
    VecDeque<int> clone = d;
    EXPECT_EQ(clone.capacity(), clone.len());
}
