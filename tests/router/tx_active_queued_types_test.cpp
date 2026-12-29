// Port of upstream src/tests/active_queued_types.rs.
#include "tx_support.hpp"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "discovery.hpp"
#include "shared_bytes.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::ActiveQueuedTypeKey;
using router::QueuedDelivery;
using router::QueuedTxActivityGuard;
using router::RouterInner;
using router::RouterItem;
using router::RouterTxItem;
using router::TxQueued;
using router::TxWork;

using Claim = std::pair<TxWork, QueuedTxActivityGuard>;

std::pair<DataEndpoint, std::vector<DataType>> kinds() {
    const DataEndpoint ep = config::register_endpoint("ACTIVE_TYPES_EP", false).value();
    std::vector<DataType> types;
    for (int n = 0; n < 20; ++n) {
        types.push_back(config::register_data_type_with_description(
                            "ACTIVE_TYPES_DATA_" + std::to_string(n), "",
                            MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                            std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 0)
                            .value());
    }
    return {ep, types};
}

TxWork work(DataType ty, DataEndpoint ep, bool unknown) {
    const Packet packet =
        Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "active-test", 1, 11, bytes_of({7})).value();
    RouterItem item = unknown ? RouterItem::from_packed(
                                    shared_bytes::convert<router::SharedBytes>(wire_format::pack_packet(packet)))
                              : RouterItem::from_packet(packet);
    TxWork w;
    w.queued.disposable = 0;
    w.queued.item = RouterTxItem::Broadcast{std::move(item)};
    w.queued.ignore_local = false;
    w.queued.priority = 0;
    w.queued.delivery_state = QueuedDelivery::Untracked;
    w.queued.accepted_type = unknown ? 0 : ty.as_u32();
    w.queued.deferred_since_ms = 0;
    w.queued.retry_after_ms = 0;
    w.claim = std::nullopt;
    w.owed_turn = false;
    return w;
}

std::optional<Claim> claim(const Router& router, DataType ty, DataEndpoint ep, bool unknown) {
    TxWork w = work(ty, ep, unknown);
    std::optional<Claim> tracked = [&] {
        auto state = router.state.lock();
        return router.track_queued_tx(*state, std::optional<TxWork>(std::move(w)));
    }();
    if (!tracked) std::abort();  // upstream `tracked.unwrap()`
    return tracked;
}

void empty(const Router& router) {
    EXPECT_EQ(router.active_queued_tx.load(std::memory_order_acquire), 0u);
    auto state = router.state.lock();
    for (const auto& slot : state->active_queued_types) EXPECT_EQ(slot, (std::pair<uint32_t, uint32_t>{0, 0}));
}

TEST(TxActiveQueuedTypes, ActiveTypesSameDifferentLastHolderAndSlotReuse) {
    const auto [ep, t] = kinds();
    auto r = Router::make(RouterConfig::make({}));
    auto a = claim(*r, t[0], ep, false);
    auto a2 = claim(*r, t[0], ep, false);
    auto b = claim(*r, t[1], ep, false);
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[0]) && r->has_pending_reliable_tx_type(t[1]));
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[2]));
    a.reset();
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[0]));
    a2.reset();
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[0]));
    auto c = claim(*r, t[2], ep, false);
    b.reset();
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[1]));
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[2]));
    c.reset();
    empty(*r);
}

TEST(TxActiveQueuedTypes, ActiveTypesSixteenKnownThenExhaustionIsConservativeUntilRelease) {
    const auto [ep, t] = kinds();
    auto r = Router::make(RouterConfig::make({}));
    std::vector<std::optional<Claim>> held;
    for (size_t i = 0; i < 16; ++i) held.push_back(claim(*r, t[i], ep, false));
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[19]));
    auto overflow = claim(*r, t[16], ep, false);
    EXPECT_FALSE(overflow->second.key.has_value());
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[19]));
    overflow.reset();
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[19]));
    for (size_t i = 0; i < 16; ++i) EXPECT_TRUE(r->has_pending_reliable_tx_type(t[i]));
    held.clear();
    empty(*r);
}

TEST(TxActiveQueuedTypes, ActiveTypesUnknownAndPerSlotOverflowNeverGuessAbsence) {
    const auto [ep, t] = kinds();
    auto r = Router::make(RouterConfig::make({}));
    // Explicit private unknown work bypasses producer parking/cache on purpose.
    // It is not a claim that a valid ToSide prefix remains uncached in production.
    auto unknown = claim(*r, t[0], ep, true);
    EXPECT_FALSE(unknown->second.key.has_value());
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[19]));
    unknown.reset();
    empty(*r);
    auto held = claim(*r, t[0], ep, false);
    ASSERT_TRUE(held->second.key.has_value());
    const ActiveQueuedTypeKey key = *held->second.key;
    {
        auto state = r->state.lock();
        state->active_queued_types[static_cast<size_t>(key.slot - 1)].second = UINT32_MAX;
        r->active_queued_tx.store(static_cast<size_t>(UINT32_MAX), std::memory_order_release);
    }
    // On a 32-bit host the total preflight stops further claims first.
    if constexpr (sizeof(size_t) == 8) {
        auto overflow = claim(*r, t[0], ep, false);
        EXPECT_FALSE(overflow->second.key.has_value());
        EXPECT_TRUE(r->has_pending_reliable_tx_type(t[19]));
        overflow.reset();
    }
    {
        auto state = r->state.lock();
        state->active_queued_types[static_cast<size_t>(key.slot - 1)].second = 1;
        r->active_queued_tx.store(0, std::memory_order_release);
    }
    EXPECT_TRUE(r->has_pending_reliable_tx_type(t[19])) << "inconsistent total<known must be conservative";
    r->active_queued_tx.store(1, std::memory_order_release);
    held.reset();
    empty(*r);
}

TEST(TxActiveQueuedTypes, ActiveTypesConcurrentClaimsAndUnwindReleaseWithoutStateLockOverWork) {
    const auto [ep, t] = kinds();
    auto r = Router::make(RouterConfig::make({}));
    {
        std::mutex ready_mutex;
        std::condition_variable ready_cv;
        size_t ready = 0;
        struct Gate {
            std::mutex lock;
            std::condition_variable cv;
            bool open = false;
        };
        Gate gates[2];
        std::vector<std::thread> threads;
        for (size_t i = 0; i < 2; ++i) {
            const DataType ty = t[i];
            Gate* gate = &gates[i];
            const DataEndpoint e = ep;
            threads.emplace_back([&, ty, gate, e] {
                auto held = claim(*r, ty, e, false);
                {
                    std::lock_guard<std::mutex> lk(ready_mutex);
                    ++ready;
                }
                ready_cv.notify_all();
                {
                    std::unique_lock<std::mutex> open(gate->lock);
                    gate->cv.wait(open, [&] { return gate->open; });
                }
                held.reset();
            });
        }
        {
            std::unique_lock<std::mutex> lk(ready_mutex);
            ready_cv.wait(lk, [&] { return ready == 2; });
        }
        EXPECT_TRUE(r->has_pending_reliable_tx_type(t[0]));
        EXPECT_TRUE(r->has_pending_reliable_tx_type(t[1]));
        EXPECT_FALSE(r->has_pending_reliable_tx_type(t[19]));
        for (Gate& gate : gates) {
            {
                std::lock_guard<std::mutex> lk(gate.lock);
                gate.open = true;
            }
            gate.cv.notify_all();
        }
        for (auto& th : threads) th.join();
    }
    empty(*r);
#if defined(__cpp_exceptions)
    // `catch_unwind` around a panic while the claim is held: a C++ exception
    // unwinds the same way and runs the guard's destructor.
    bool unwound = false;
    try {
        auto held = claim(*r, t[0], ep, false);
        throw std::runtime_error("test callback unwind");
    } catch (const std::runtime_error&) {
        unwound = true;
    }
    EXPECT_TRUE(unwound);
#endif
    empty(*r);
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[19]));
}

TEST(TxActiveQueuedTypes, ActiveTypesActualDispatchErrorReleasesAndTotalOverflowLeavesQueueOwned) {
    const auto [ep, t] = kinds();
    const DataType ty = t[0];
    const DataType missing = t[19];
    auto r = Router::make(RouterConfig::make({}).with_sender("active-host"));
    std::weak_ptr<Router> weak = r;
    const router::RouterSideId side =
        r->add_side_packed("refused", [weak, ty, missing](std::span<const uint8_t> wire) -> Result<void> {
            auto frame = wire_format::peek_frame_info(wire);
            if (frame.is_ok() && frame.value().envelope.ty == ty) {
                auto router = weak.lock();
                if (!router) std::abort();
                EXPECT_TRUE(router->has_pending_reliable_tx_type(ty));
                EXPECT_FALSE(router->has_pending_reliable_tx_type(missing));
                return Err(TelemetryError::Io("active error control"));
            }
            return Ok();
        });
    ASSERT_TRUE(r->rx_from_side(discovery::build_discovery_announce("active-leaf", 1, std::span<const DataEndpoint>(&ep, 1)).value(),
                                side)
                    .is_ok());
    ASSERT_TRUE(r->process_all_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(r->tx_queue(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "active-host", 1, 99,
                                                   bytes_of({7}))
                                .value())
                    .is_ok());
    r->active_queued_tx.store(SIZE_MAX, std::memory_order_release);
    EXPECT_TRUE(r->process_tx_queue_with_timeout(0).is_ok());
    EXPECT_EQ(r->queue_counters()[2], 1u);
    EXPECT_TRUE(r->has_pending_reliable_tx_type(missing));
    r->active_queued_tx.store(0, std::memory_order_release);
    (void)r->process_all_queues_with_timeout(0);
    empty(*r);
}

TEST(TxActiveQueuedTypes, ActiveTypesLayoutReportsHostCost) {
    // Upstream also prints size_of of Router, RouterInner and the guard (a
    // report with no assertion on them).
    EXPECT_EQ(sizeof(std::declval<RouterInner&>().active_queued_types), 128u);
    // Not ported: `size_of::<Option<ActiveQueuedTypeKey>>() <= 8` asserts the
    // Rust niche layout of `Option<{NonZeroU8, u32}>`; std::optional has no
    // niche, so the C++ size of the key has no meaning for this check.
}

TEST(TxActiveQueuedTypes, ActiveTypesActualCallbackUnwindDropsGuardWithoutPoisoningState) {
#if defined(__cpp_exceptions)
    const auto [ep, t] = kinds();
    const DataType ty = t[0];
    auto r = Router::make(RouterConfig::make({}).with_sender("active-unwind-host"));
    const router::RouterSideId side = r->add_side_packed("panic", [ty](std::span<const uint8_t> wire) -> Result<void> {
        auto frame = wire_format::peek_frame_info(wire);
        if (frame.is_ok() && frame.value().envelope.ty == ty) {
            throw std::runtime_error("actual callback unwind control");
        }
        return Ok();
    });
    ASSERT_TRUE(r->rx_from_side(discovery::build_discovery_announce("active-unwind-leaf", 1,
                                                                    std::span<const DataEndpoint>(&ep, 1))
                                    .value(),
                                side)
                    .is_ok());
    ASSERT_TRUE(r->process_all_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(r->tx_queue(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "active-unwind-host", 1,
                                                   102, bytes_of({7}))
                                .value())
                    .is_ok());
    bool unwound = false;
    try {
        (void)r->process_all_queues_with_timeout(0);
    } catch (const std::runtime_error&) {
        unwound = true;
    }
    EXPECT_TRUE(unwound);
    empty(*r);
    EXPECT_FALSE(r->has_pending_reliable_tx_type(t[19]));
#else
    GTEST_SKIP() << "built without exceptions: a callback cannot unwind";
#endif
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
