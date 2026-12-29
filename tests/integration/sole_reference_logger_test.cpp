// Port of upstream tests/sole_reference_logger.rs and its submodule
// tests/sole_reference_logger/queued_observations.rs: an in-memory
// reference and data logger. Only the test knows the correct UTC.
#include <gtest/gtest.h>

#include "config.hpp"

// Cargo.toml: [[test]] sole_reference_logger, required-features = ["std", "timesync"].
#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "router.hpp"
#include "timesync.hpp"
#include "timesync_discipline.hpp"

namespace sole_reference_logger {

using namespace sedsnet;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using timesync::PartialNetworkTime;
using timesync::TimeSyncConfig;
using timesync::TimeSyncRole;
using timesync::TimeSyncStatus;
using timesync_discipline::SyncState;

constexpr uint64_t START_UTC_MS = 1'700'000'000'000;
constexpr uint64_t HOST_STEP_MS = 35'820'000;
constexpr uint64_t TICK_MS = 10;

struct Frames {
    std::mutex lock;
    std::vector<std::vector<uint8_t>> frames;
};

static uint64_t abs_diff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

static std::pair<RouterSideId, std::shared_ptr<Frames>> outgoing(const Router& router) {
    auto frames = std::make_shared<Frames>();
    auto side = router.add_side_packed("desk", [frames](std::span<const uint8_t> bytes) -> Result<void> {
        std::lock_guard<std::mutex> g(frames->lock);
        frames->frames.emplace_back(bytes.begin(), bytes.end());
        return Ok();
    });
    return {side, frames};
}

struct LoggerPair {
    std::shared_ptr<Router> host;
    std::shared_ptr<Router> logger;
    std::shared_ptr<std::atomic<uint64_t>> elapsed;
    RouterSideId host_side{};
    RouterSideId logger_side{};
    std::shared_ptr<Frames> to_logger;
    std::shared_ptr<Frames> to_host;

    LoggerPair() : elapsed(std::make_shared<std::atomic<uint64_t>>(0)) {
        auto make_router = [&](const char* name, TimeSyncRole role) {
            auto clock = elapsed;
            TimeSyncConfig ts{};
            ts.role = role;
            return Router::new_with_clock(RouterConfig{}.with_sender(name).with_timesync(ts),
                                          router::make_fn_clock([clock] { return clock->load(std::memory_order_relaxed); }));
        };
        host = make_router("DESK", TimeSyncRole::Source);
        logger = make_router("LOGGER", TimeSyncRole::Consumer);
        std::tie(host_side, to_logger) = outgoing(*host);
        std::tie(logger_side, to_host) = outgoing(*logger);
    }

    uint64_t true_utc() const { return START_UTC_MS + elapsed->load(std::memory_order_relaxed); }

    void advance(uint64_t duration_ms) const {
        ASSERT_EQ(duration_ms % TICK_MS, 0u);
        for (uint64_t i = 0; i < duration_ms / TICK_MS; ++i) {
            ASSERT_TRUE(host->periodic(0).is_ok());
            ASSERT_TRUE(logger->periodic(0).is_ok());
            ASSERT_TRUE(host->drain_queues_with_timeout(0).is_ok());
            ASSERT_TRUE(logger->drain_queues_with_timeout(0).is_ok());
            const std::tuple<Frames*, const Router*, RouterSideId> lanes[] = {
                {to_logger.get(), logger.get(), logger_side},
                {to_host.get(), host.get(), host_side},
            };
            for (auto [queue, receiver, side] : lanes) {
                std::vector<std::vector<uint8_t>> taken;
                {
                    std::lock_guard<std::mutex> g(queue->lock);
                    taken.swap(queue->frames);
                }
                for (const auto& frame : taken) ASSERT_TRUE(receiver->rx_packed_from_side(frame, side).is_ok());
            }
            elapsed->fetch_add(TICK_MS, std::memory_order_relaxed);
        }
    }

    std::pair<uint64_t, TimeSyncStatus> sample() const {
        auto host_status = host->timesync_status();
        EXPECT_TRUE(host_status.has_value() && host_status->is_reference);
        auto observed = logger->network_time_ms();
        EXPECT_TRUE(observed.has_value()) << "logger has reference time";
        auto status = logger->timesync_status();
        EXPECT_TRUE(status.has_value()) << "logger reports status";
        if (!observed || !status) return {0, TimeSyncStatus{}};
        EXPECT_FALSE(status->is_reference) << "only the host supplies time";
        return {*observed, *status};
    }
};

static const char* state_name(SyncState s) {
    switch (s) {
        case SyncState::Unsynced:
            return "Unsynced";
        case SyncState::Acquiring:
            return "Acquiring";
        case SyncState::Locked:
            return "Locked";
        case SyncState::Holdover:
            return "Holdover";
    }
    return "?";
}

TEST(SoleReferenceLogger, LoggerLockTracksItsOnlyReferenceBeforeAndAfterUtcIsCorrected) {
    LoggerPair pair;
    ASSERT_TRUE(
        pair.host->try_set_local_network_time(PartialNetworkTime::from_unix_ms(pair.true_utc() - HOST_STEP_MS)).is_ok());
    ASSERT_NO_FATAL_FAILURE(pair.advance(60'000));
    for (int i = 0; i < 1800; ++i) {
        ASSERT_NO_FATAL_FAILURE(pair.advance(1000));
        auto [observed, status] = pair.sample();
        ASSERT_EQ(status.state, SyncState::Locked);
        ASSERT_LT(abs_diff(pair.true_utc() - HOST_STEP_MS, observed), 1000u);
    }
    auto [before, old_status] = pair.sample();
    std::printf("Before correction: logger UTC %llu, fixture UTC %llu, state %s, epoch %u\n",
                static_cast<unsigned long long>(before), static_cast<unsigned long long>(pair.true_utc()),
                state_name(old_status.state), static_cast<unsigned>(old_status.epoch));

    // Model an external clock service correcting the sole host. Neither
    // router is reconstructed. The logger never sees the fixture's oracle.
    ASSERT_TRUE(pair.host->try_set_local_network_time(PartialNetworkTime::from_unix_ms(pair.true_utc())).is_ok());
    ASSERT_NO_FATAL_FAILURE(pair.advance(60'000));
    auto [after, new_status] = pair.sample();
    std::printf("At the next one-minute observation: logger UTC %llu, fixture UTC %llu, state %s, epoch %u\n",
                static_cast<unsigned long long>(after), static_cast<unsigned long long>(pair.true_utc()),
                state_name(new_status.state), static_cast<unsigned>(new_status.epoch));
    EXPECT_EQ(new_status.state, SyncState::Locked);
    EXPECT_LT(abs_diff(pair.true_utc(), after), 1000u) << "logger still reports the old wall date";
}

// ---- sole_reference_logger/queued_observations.rs ----
// Compare the same passive clock observations with immediate and queued delivery.
namespace queued_observations {

constexpr uint64_t SAMPLE_MS = 100;
constexpr uint32_t SEEDS[2] = {17, 541};

struct Record {
    size_t sequence;
    uint64_t logger_ms;
    uint64_t capture_ms;
    uint16_t epoch;
    bool operator==(const Record&) const = default;
};

static int64_t observed_age(uint64_t received_ms, uint64_t record_ms) {
    const __int128 diff = static_cast<__int128>(received_ms) - static_cast<__int128>(record_ms);
    EXPECT_TRUE(diff >= INT64_MIN && diff <= INT64_MAX);  // i64::try_from(..).unwrap()
    return static_cast<int64_t>(diff);
}

static std::pair<int64_t, int64_t> range(const std::vector<int64_t>& values) {
    EXPECT_FALSE(values.empty());
    if (values.empty()) return {0, 0};
    return {*std::min_element(values.begin(), values.end()), *std::max_element(values.begin(), values.end())};
}

static void trial(int64_t correction, uint32_t seed) {
    LoggerPair pair;
    // checked_add_signed(-correction).unwrap()
    const uint64_t old_time = pair.true_utc() - static_cast<uint64_t>(correction);
    ASSERT_TRUE(pair.host->try_set_local_network_time(PartialNetworkTime::from_unix_ms(old_time)).is_ok());
    ASSERT_NO_FATAL_FAILURE(pair.advance(60'000));
    auto [initial, status0] = pair.sample();
    ASSERT_EQ(status0.state, SyncState::Locked);
    ASSERT_LT(abs_diff(old_time + 60'000, initial), 1000u);

    uint32_t rng = seed;
    std::deque<std::pair<uint64_t, Record>> pending;
    std::vector<Record> immediate;
    std::vector<Record> delivered;
    std::vector<int64_t> quiet;
    std::vector<int64_t> queued;
    std::vector<int64_t> drained;
    bool crossed_correction = false;
    std::optional<size_t> last_outside_tolerance;
    // Observe the same records with both readers. Only the archive reader's
    // FIFO acquires a delay; it cannot affect the SDK reference or logger.
    for (size_t index = 0; index < 900; ++index) {
        if (index == 100) {
            ASSERT_TRUE(
                pair.host->try_set_local_network_time(PartialNetworkTime::from_unix_ms(pair.true_utc())).is_ok());
        }
        ASSERT_NO_FATAL_FAILURE(pair.advance(SAMPLE_MS));
        const uint64_t now = pair.true_utc();
        auto [logger_ms, status] = pair.sample();
        const Record record{index, logger_ms, now, status.epoch};
        immediate.push_back(record);
        if (index >= 100 && (status.state != SyncState::Locked || std::llabs(observed_age(now, logger_ms)) > 50)) {
            last_outside_tolerance = index;
        }
        uint64_t delay = 0;
        if (index < 700) {
            rng = rng * 1'664'525u + 1'013'904'223u;
            delay = 200 + static_cast<uint64_t>(rng % 201);
        }
        pending.emplace_back(now + delay, record);
        while (!pending.empty() && pending.front().first <= now) {
            const Record archived = pending.front().second;
            pending.pop_front();
            delivered.push_back(archived);
            crossed_correction |= archived.sequence < 100 && index >= 100;
            if (index >= 500 && index < 700) {
                quiet.push_back(observed_age(archived.capture_ms, archived.logger_ms));
                queued.push_back(observed_age(now, archived.logger_ms));
            }
            if (index >= 800) {
                drained.push_back(observed_age(now, archived.logger_ms));
                ASSERT_EQ(now, archived.capture_ms);
            }
        }
    }
    EXPECT_TRUE(immediate == delivered) << "the delayed reader must preserve each original record";
    EXPECT_TRUE(crossed_correction) << "old observations must cross the correction boundary";
    auto [quiet_min, quiet_max] = range(quiet);
    auto [queued_min, queued_max] = range(queued);
    auto [drained_min, drained_max] = range(drained);
    EXPECT_TRUE(queued_min >= quiet_min + 200 && queued_max <= quiet_max + 400);
    EXPECT_TRUE(quiet_min >= -50 && quiet_max <= 50)
        << "observed late clock disagreement " << quiet_min << ".." << quiet_max;
    EXPECT_TRUE(drained_min >= -50 && drained_max <= 50);
    const uint64_t settled_ms =
        last_outside_tolerance ? (static_cast<uint64_t>(*last_outside_tolerance) + 2 - 100) * SAMPLE_MS : SAMPLE_MS;
    EXPECT_LE(settled_ms, 40'000u) << "logger did not settle before the late comparison window";
    std::printf(
        "correction_ms=%lld seed=%u sample_period_ms=%llu records=%zu quiet_late_age_ms=%lld..%lld "
        "queued_late_age_ms=%lld..%lld drained_age_ms=%lld..%lld sustained_agreement_from_ms=%llu\n",
        static_cast<long long>(correction), seed, static_cast<unsigned long long>(SAMPLE_MS), delivered.size(),
        static_cast<long long>(quiet_min), static_cast<long long>(quiet_max), static_cast<long long>(queued_min),
        static_cast<long long>(queued_max), static_cast<long long>(drained_min), static_cast<long long>(drained_max),
        static_cast<unsigned long long>(settled_ms));
}

TEST(SoleReferenceLoggerQueuedObservations, ArchivedObservationsSurviveForwardCalendarCorrection) {
    for (uint32_t seed : SEEDS) ASSERT_NO_FATAL_FAILURE(trial(static_cast<int64_t>(HOST_STEP_MS), seed));
}

TEST(SoleReferenceLoggerQueuedObservations, ArchivedObservationsSurviveBackwardCalendarCorrection) {
    for (uint32_t seed : SEEDS) ASSERT_NO_FATAL_FAILURE(trial(-static_cast<int64_t>(HOST_STEP_MS), seed));
}

}  // namespace queued_observations

}  // namespace sole_reference_logger

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
