// Port of upstream tests/rust-system-test/timesync_system_test.rs.
//
// Upstream builds this file as the `timesync_system_test` test target with
// `required-features = ["std", "timesync"]` (and the module itself is
// `#[cfg(feature = "timesync")]`), against the public crate.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "wire_format.hpp"

namespace sedsnet::timesync_system_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using namespace sedsnet::timesync;

/// Upstream `StepClock { now_ns, step_ns }`: every read returns the current
/// nanosecond count, then advances it by `step_ns`.
class StepClock final : public router::Clock {
public:
    StepClock(uint64_t now_ns, uint64_t step_ns) : now_ns_(now_ns), step_ns_(step_ns) {}
    uint64_t now_ms() const override { return now_ns_.fetch_add(step_ns_, std::memory_order_seq_cst) / 1'000'000; }
    uint64_t now_ns() const override { return now_ns_.fetch_add(step_ns_, std::memory_order_seq_cst); }

private:
    mutable std::atomic<uint64_t> now_ns_;
    uint64_t step_ns_;
};

std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

std::unique_ptr<router::Clock> shared_clock(std::shared_ptr<std::atomic<uint64_t>> now) {
    return router::make_fn_clock([now] { return now->load(std::memory_order_seq_cst); });
}

uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

struct ScheduledLinkProfile {
    const char* name;
    uint64_t source_to_consumer_latency_ms;
    uint64_t consumer_to_source_latency_ms;
    uint64_t jitter_ms;
    std::optional<uint64_t> slot_period_ms;
    uint64_t slot_offset_ms;
    size_t frames_per_tick;
    uint64_t duration_ms;
    uint64_t tick_ms;
    uint64_t max_error_ms;
    size_t max_timesync_frames;
    uint32_t max_slew_ppm;
};

struct ScheduledPacket {
    uint64_t due_ms;
    uint64_t seq;
    Packet pkt;
};

struct LinkScheduler {
    ScheduledLinkProfile profile;
    uint64_t one_way_latency_ms;
    uint64_t seq = 0;
    std::deque<ScheduledPacket> frames;
    size_t timesync_frames = 0;

    LinkScheduler(ScheduledLinkProfile p, uint64_t latency) : profile(p), one_way_latency_ms(latency) {}

    void enqueue(uint64_t now_ms, Packet pkt) {
        const DataType ty = pkt.data_type();
        if (ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
            ty == DataType::TIME_SYNC_RESPONSE) {
            timesync_frames += 1;
        }

        const uint64_t jitter = profile.jitter_ms == 0 ? 0 : (seq * 17) % (profile.jitter_ms + 1);
        uint64_t due_ms = sat_add(sat_add(now_ms, one_way_latency_ms), jitter);
        if (profile.slot_period_ms) {
            const uint64_t period = *profile.slot_period_ms;
            const uint64_t offset = profile.slot_offset_ms % period;
            if (due_ms <= offset) {
                due_ms = offset;
            } else {
                const uint64_t elapsed = due_ms - offset;
                const uint64_t remainder = elapsed % period;
                if (remainder != 0) due_ms = sat_add(due_ms, period - remainder);
            }
        }

        frames.push_back(ScheduledPacket{due_ms, seq, std::move(pkt)});
        seq += 1;  // wrapping_add
    }

    std::vector<Packet> drain_due(uint64_t now_ms) {
        std::vector<ScheduledPacket> ready;
        std::deque<ScheduledPacket> pending;
        while (!frames.empty()) {
            ScheduledPacket frame = std::move(frames.front());
            frames.pop_front();
            if (frame.due_ms <= now_ms && ready.size() < profile.frames_per_tick) {
                ready.push_back(std::move(frame));
            } else {
                pending.push_back(std::move(frame));
            }
        }
        std::stable_sort(ready.begin(), ready.end(), [](const ScheduledPacket& a, const ScheduledPacket& b) {
            return std::pair(a.due_ms, a.seq) < std::pair(b.due_ms, b.seq);
        });
        frames = std::move(pending);
        std::vector<Packet> out;
        out.reserve(ready.size());
        for (auto& frame : ready) out.push_back(std::move(frame.pkt));
        return out;
    }
};

void ensure_compression_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!config::endpoint_definition_by_name("SD_CARD")) {
            if (config::register_endpoint_with_description(
                    "SD_CARD", "On-board storage endpoint used by system compression tests.", false)
                    .is_err())
                std::abort();  // expect("register SD_CARD")
        }
        if (!config::data_type_definition_by_name("MESSAGE_DATA")) {
            const DataEndpoint sd = DataEndpoint::named("SD_CARD");
            if (config::register_data_type_with_description(
                    "MESSAGE_DATA", "Dynamic bytes used by system compression tests.",
                    MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data),
                    std::span<const DataEndpoint>(&sd, 1), ReliableMode::None, 50)
                    .is_err())
                std::abort();  // expect("register MESSAGE_DATA")
        }
    });
}

TimeSyncConfig make_config(TimeSyncRole role, uint64_t priority, uint64_t source_timeout_ms) {
    TimeSyncConfig cfg;
    cfg.role = role;
    cfg.priority = priority;
    cfg.source_timeout_ms = source_timeout_ms;
    return cfg;
}

Packet announce(std::string_view sender, uint64_t priority, uint64_t time_ms) {
    auto pkt = build_timesync_announce_with_sender(sender, priority, time_ms);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

TEST(SystemTimesyncSystem, TimesyncOffsetDelayAndTimestampUpdate) {
    ensure_compression_test_schema();
    auto req = build_timesync_request(1, 1'000).value();
    auto resp = build_timesync_response(1, 1'000, 1'010, 1'020).value();
    const uint64_t t4_ms = 1'030;
    const TimeSyncSample sample = compute_offset_delay(1'000, 1'010, 1'020, t4_ms);

    EXPECT_EQ(sample.offset_ms, 0);
    EXPECT_EQ(sample.delay_ms, 20u);

    auto captured = std::make_shared<std::pair<std::mutex, std::optional<uint64_t>>>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(DataEndpoint::named("SD_CARD"),
                                                           [](const Packet&) -> Result<void> { return Ok(); }));
    auto router = Router::new_with_clock(RouterConfig::make(std::move(handlers)), zero_clock());
    router->add_side_packet("CAP", [captured](const Packet& pkt) -> Result<void> {
        std::lock_guard<std::mutex> lock(captured->first);
        captured->second = pkt.timestamp();
        return Ok();
    });
    const uint64_t offset_ts = static_cast<uint64_t>(static_cast<int64_t>(t4_ms) + sample.offset_ms);
    const std::vector<uint64_t> words = req.data_as_u64().value();
    ASSERT_TRUE(router->log_ts<uint64_t>(DataType::TIME_SYNC_REQUEST, offset_ts, words).is_ok());

    std::optional<uint64_t> got;
    {
        std::lock_guard<std::mutex> lock(captured->first);
        got = captured->second;
    }
    ASSERT_TRUE(got.has_value()) << "no timestamp captured";
    EXPECT_EQ(*got, offset_ts);

    (void)resp;
}

TEST(SystemTimesyncSystem, TimesyncFailoverSelectsNextSource) {
    auto tracker = TimeSyncTracker::make(make_config(TimeSyncRole::Auto, 50, 1'000));

    auto pkt_a = announce("SRC_A", 10, 5'000);
    auto pkt_b = announce("SRC_B", 20, 5'000);

    ASSERT_TRUE(tracker.handle_announce(pkt_a, 5'000).is_ok());
    ASSERT_TRUE(tracker.handle_announce(pkt_b, 5'000).is_ok());
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "SRC_A");
    EXPECT_FALSE(tracker.should_announce(5'000, true));

    tracker.refresh(6'500);
    EXPECT_EQ(tracker.current_source(), nullptr);
    EXPECT_TRUE(tracker.should_announce(6'500, true));

    auto pkt_b_late = announce("SRC_B", 20, 6'500);
    ASSERT_TRUE(tracker.handle_announce(pkt_b_late, 6'500).is_ok());
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "SRC_B");
    EXPECT_FALSE(tracker.should_announce(6'500, true));
}

TEST(SystemTimesyncSystem, VehiclePriorityPrefersRfThenGroundstationThenDefaultPromotion) {
    auto cfg = make_config(TimeSyncRole::Consumer, 100, 1'000);
    cfg.consumer_promotion_enabled = true;
    auto tracker = TimeSyncTracker::make(cfg);

    auto groundstation = announce("GS", 50, 1'000);
    auto rf = announce("RF", 1, 1'000);
    ASSERT_TRUE(tracker.handle_announce(groundstation, 1'000).is_ok());
    ASSERT_TRUE(tracker.handle_announce(rf, 1'000).is_ok());
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "RF");

    // RF expires while a refreshed GroundStation source remains live.
    auto groundstation_refresh = announce("GS", 50, 1'750);
    ASSERT_TRUE(tracker.handle_announce(groundstation_refresh, 1'750).is_ok());
    tracker.refresh(2'100);
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "GS");

    // With neither configured source present, the ordinary consumer
    // promotion path remains available as the final fallback.
    tracker.refresh(2'800);
    EXPECT_EQ(tracker.current_source(), nullptr);
    EXPECT_TRUE(tracker.should_announce(2'800, true));
}

TEST(SystemTimesyncSystem, TimesyncEqualPriorityFailoverUsesStandbyWithoutReannounce) {
    auto tracker = TimeSyncTracker::make(make_config(TimeSyncRole::Consumer, 50, 1'000));

    auto pkt_a = announce("SRC_A", 10, 5'000);
    auto pkt_b = announce("SRC_B", 10, 5'500);

    ASSERT_TRUE(tracker.handle_announce(pkt_a, 5'000).is_ok());
    ASSERT_TRUE(tracker.handle_announce(pkt_b, 5'500).is_ok());
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "SRC_A");

    EXPECT_EQ(tracker.refresh(6'050), TimeSyncUpdate::SourceChanged);
    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "SRC_B");
    EXPECT_FALSE(tracker.should_announce(6'050, true));
}

TEST(SystemTimesyncSystem, SourceRoleParticipatesInPriorityElectionAndFollowsBetterRemote) {
    auto tracker = TimeSyncTracker::make(make_config(TimeSyncRole::Source, 20, 1'000));

    EXPECT_TRUE(tracker.should_announce(0, true));

    auto pkt_better = announce("SRC_A", 10, 5'000);
    ASSERT_TRUE(tracker.handle_announce(pkt_better, 5'000).is_ok());

    ASSERT_NE(tracker.current_source(), nullptr);
    EXPECT_EQ(tracker.current_source()->sender, "SRC_A");
    EXPECT_FALSE(tracker.should_announce(5'000, true));
    EXPECT_EQ(tracker.leader(5'000, true),
              std::optional<TimeSyncLeader>(TimeSyncLeader::Remote(*tracker.current_source())));
}

TEST(SystemTimesyncSystem, SamePriorityLeaderGetsBoostedPriority) {
    auto tracker = TimeSyncTracker::make(make_config(TimeSyncRole::Source, 10, 1'000));

    const std::string_view remote = config::DEVICE_IDENTIFIER < std::string_view("ZZZ") ? "ZZZ" : "zzzz";
    auto pkt_same = announce(remote, 10, 5'000);
    ASSERT_TRUE(tracker.handle_announce(pkt_same, 5'000).is_ok());

    EXPECT_EQ(tracker.local_announce_priority(5'000, true), std::optional<uint64_t>(9));
}

TEST(SystemTimesyncSystem, ConsumerCanPromoteWhenNoRemoteProducerAndHasTime) {
    auto cfg = make_config(TimeSyncRole::Consumer, 40, 1'000);
    cfg.consumer_promotion_enabled = true;
    const auto tracker = TimeSyncTracker::make(cfg);

    EXPECT_TRUE(tracker.should_announce(1'000, true));
}

TEST(SystemTimesyncSystem, ConsumerPromotionCanBeDisabled) {
    auto cfg = make_config(TimeSyncRole::Consumer, 40, 1'000);
    cfg.consumer_promotion_enabled = false;
    const auto tracker = TimeSyncTracker::make(cfg);

    EXPECT_FALSE(tracker.should_announce(1'000, true));
}

TEST(SystemTimesyncSystem, RouterInternalTimesyncEndpointUpdatesNetworkTime) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto router = Router::new_with_clock(RouterConfig().with_timesync(TimeSyncConfig{}), shared_clock(now));

    auto gm = announce("GM", 1, 1'700'000'000'000);
    ASSERT_TRUE(router->rx(gm).is_ok());

    const auto first = router->network_time_ms();
    ASSERT_TRUE(first.has_value()) << "network time unavailable";
    now->store(1'025, std::memory_order_seq_cst);
    const auto later = router->network_time_ms();
    ASSERT_TRUE(later.has_value()) << "network time unavailable";
    EXPECT_GE(*later, *first + 25) << "network time should advance with monotonic clock";
}

TEST(SystemTimesyncSystem, RemoteClockProjectionIsIndependentOfPollAndReadCadence) {
    constexpr uint64_t EPOCH = 1'767'225'600'000;
    for (bool poll : {false, true}) {
        for (int reads_per_tick : {1, 20}) {
            auto now = std::make_shared<std::atomic<uint64_t>>(0);
            auto cfg = make_config(TimeSyncRole::Consumer, 50, 10'000);
            cfg.consumer_promotion_enabled = false;
            auto router = Router::new_with_clock(RouterConfig().with_timesync(cfg), shared_clock(now));
            for (uint64_t elapsed_ms = 0; elapsed_ms <= 20'000; elapsed_ms += 10) {
                now->store(elapsed_ms, std::memory_order_seq_cst);
                if (elapsed_ms % 5'000 == 0) {
                    ASSERT_TRUE(router->rx(announce("PROJECTED_SOURCE", 1, EPOCH + elapsed_ms)).is_ok());
                }
                if (poll) ASSERT_TRUE(router->poll_timesync().is_ok());
                for (int i = 0; i < reads_per_tick; ++i) {
                    ASSERT_EQ(router->network_time_ms(), std::optional<uint64_t>(EPOCH + elapsed_ms))
                        << "poll=" << poll << ", reads=" << reads_per_tick << ", elapsed=" << elapsed_ms;
                }
            }
        }
    }
}

TEST(SystemTimesyncSystem, RouterFailoverSlewsWithoutJumpingBackwards) {
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto cfg = make_config(TimeSyncRole::Consumer, 50, 100);
    cfg.max_slew_ppm = 50'000;
    auto router = Router::new_with_clock(RouterConfig().with_timesync(cfg), shared_clock(now));

    auto leader_a = announce("SRC_A", 10, 1'700'000'000'000);
    auto leader_b = announce("SRC_B", 20, 1'699'999'990'000);

    ASSERT_TRUE(router->rx(leader_a).is_ok());
    ASSERT_TRUE(router->rx(leader_b).is_ok());
    const auto before_failover = router->network_time_ms();
    ASSERT_TRUE(before_failover.has_value()) << "network time unavailable";

    now->store(1'200, std::memory_order_seq_cst);
    const auto after_timeout = router->network_time_ms();
    ASSERT_TRUE(after_timeout.has_value()) << "network time unavailable";

    EXPECT_GE(*after_timeout, *before_failover) << "failover must not jump backwards";
}

TEST(SystemTimesyncSystem, RouterClearsStalePendingRequestWhenSourceFailsOver) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto request_mu = std::make_shared<std::mutex>();
    auto request_seqs = std::make_shared<std::vector<std::pair<uint64_t, uint64_t>>>();
    auto cfg = make_config(TimeSyncRole::Consumer, 50, 1'000);
    cfg.request_interval_ms = 1'000;
    cfg.max_slew_ppm = 999'999;
    auto router = Router::new_with_clock(RouterConfig().with_timesync(cfg), shared_clock(now));
    router->add_side_packet("CAP", [request_mu, request_seqs](const Packet& pkt) -> Result<void> {
        if (pkt.data_type() == DataType::TIME_SYNC_REQUEST) {
            auto words = pkt.data_as_u64();
            if (words.is_err()) std::abort();
            std::lock_guard<std::mutex> lock(*request_mu);
            request_seqs->emplace_back(words.value()[0], words.value()[1]);
        }
        return Ok();
    });
    auto requests = [&] {
        std::lock_guard<std::mutex> lock(*request_mu);
        return *request_seqs;
    };

    ASSERT_TRUE(router->rx(announce("SRC_A", 1, 1'700'000'000'000)).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    now->store(1'500, std::memory_order_seq_cst);
    ASSERT_TRUE(router->rx(announce("SRC_B", 2, 1'700'000'001'500)).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());

    std::vector<uint64_t> seqs;
    for (const auto& r : requests()) seqs.push_back(r.first);
    ASSERT_EQ(seqs, (std::vector<uint64_t>{1, 2})) << "failover re-requests from the new source";

    // SRC_B is 50 ms ahead. Interleaved: the answer to request 2 carries
    // its receive stamp; the answer to request 3 carries the transmit
    // stamp of answer 2, completing the first sample.
    auto respond = [](uint64_t seq, uint64_t cookie, uint64_t t2_ms,
                      std::optional<std::pair<uint64_t, uint64_t>> prev) {
        const uint64_t w2 = encode_v2_receive_word(t2_ms * 1'000, true, 0);
        const uint64_t w3 = prev ? encode_v2_transmit_word(prev->first, prev->second * 1'000) : 0;
        auto wire = build_timesync_response(seq, cookie, w2, w3).value();
        const DataEndpoint ts_ep = DataEndpoint::TIME_SYNC;
        return Packet::make(DataType::TIME_SYNC_RESPONSE, std::span<const DataEndpoint>(&ts_ep, 1), "SRC_B",
                            wire.timestamp(), SharedSlice<uint8_t>::copy_from(wire.payload()))
            .value();
    };
    const auto [seq2, cookie2] = requests()[1];
    ASSERT_TRUE(router->rx(respond(seq2, cookie2, 1'700'000'001'550, std::nullopt)).is_ok());
    now->store(2'600, std::memory_order_seq_cst);
    // SRC_B keeps announcing (1 s source timeout); its next request goes out.
    ASSERT_TRUE(router->rx(announce("SRC_B", 2, 1'700'000'002'650)).is_ok());
    ASSERT_TRUE(router->process_tx_queue().is_ok());
    const auto [seq3, cookie3] = requests().back();
    ASSERT_NE(seq3, seq2);
    const auto before_response = router->network_time_ms();
    ASSERT_TRUE(before_response.has_value()) << "network time unavailable";
    ASSERT_TRUE(router
                    ->rx(respond(seq3, cookie3, 1'700'000'002'650,
                                 std::pair<uint64_t, uint64_t>(seq2, 1'700'000'001'550)))
                    .is_ok());
    now->store(2'700, std::memory_order_seq_cst);
    const auto after_response = router->network_time_ms();
    ASSERT_TRUE(after_response.has_value()) << "network time unavailable";
    EXPECT_GE(*after_response, *before_response + 140)
        << "failover response from replacement source should be accepted and influence the slewed clock: before="
        << *before_response << ", after=" << *after_response;
}

void run_scheduled_timesync_profile(const ScheduledLinkProfile& profile) {
    SCOPED_TRACE(profile.name);
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    const uint64_t epoch_ms = 1'700'000'000'000;

    auto source_to_consumer = std::make_shared<std::pair<std::mutex, LinkScheduler>>(
        std::piecewise_construct, std::forward_as_tuple(),
        std::forward_as_tuple(profile, profile.source_to_consumer_latency_ms));
    auto consumer_to_source = std::make_shared<std::pair<std::mutex, LinkScheduler>>(
        std::piecewise_construct, std::forward_as_tuple(),
        std::forward_as_tuple(profile, profile.consumer_to_source_latency_ms));

    TimeSyncConfig source_cfg;
    source_cfg.role = TimeSyncRole::Source;
    source_cfg.priority = 1;
    source_cfg.announce_interval_ms = 2'000;
    source_cfg.request_interval_ms = 1'500;
    source_cfg.source_timeout_ms = 120'000;
    source_cfg.max_slew_ppm = profile.max_slew_ppm;
    auto source = Router::new_with_clock(RouterConfig().with_sender("TIME_SOURCE").with_timesync(source_cfg),
                                         shared_clock(now));
    source->set_local_network_time(PartialNetworkTime::from_unix_ms(epoch_ms));

    TimeSyncConfig consumer_cfg;
    consumer_cfg.role = TimeSyncRole::Consumer;
    consumer_cfg.priority = 50;
    consumer_cfg.announce_interval_ms = 2'000;
    consumer_cfg.request_interval_ms = 1'500;
    consumer_cfg.source_timeout_ms = 120'000;
    consumer_cfg.max_slew_ppm = profile.max_slew_ppm;
    auto consumer = Router::new_with_clock(RouterConfig().with_sender(profile.name).with_timesync(consumer_cfg),
                                           shared_clock(now));

    const auto source_side =
        source->add_side_packet("scheduled-downlink", [now, source_to_consumer](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> lock(source_to_consumer->first);
            source_to_consumer->second.enqueue(now->load(std::memory_order_seq_cst), pkt);
            return Ok();
        });
    const auto consumer_side =
        consumer->add_side_packet("scheduled-uplink", [now, consumer_to_source](const Packet& pkt) -> Result<void> {
            std::lock_guard<std::mutex> lock(consumer_to_source->first);
            consumer_to_source->second.enqueue(now->load(std::memory_order_seq_cst), pkt);
            return Ok();
        });

    auto drain = [](std::pair<std::mutex, LinkScheduler>& link, uint64_t now_ms) {
        std::lock_guard<std::mutex> lock(link.first);
        return link.second.drain_due(now_ms);
    };

    const uint64_t warmup_ms = profile.duration_ms / 3;
    uint64_t best_error_after_warmup = UINT64_MAX;
    std::optional<uint64_t> final_error_after_warmup;
    size_t readings_after_warmup = 0;

    while (now->load(std::memory_order_seq_cst) <= profile.duration_ms) {
        ASSERT_TRUE(source->periodic(0).is_ok());
        ASSERT_TRUE(consumer->periodic(0).is_ok());
        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(consumer->process_all_queues_with_timeout(0).is_ok());

        uint64_t now_ms = now->load(std::memory_order_seq_cst);
        for (const Packet& pkt : drain(*source_to_consumer, now_ms))
            ASSERT_TRUE(consumer->rx_from_side(pkt, consumer_side).is_ok());
        for (const Packet& pkt : drain(*consumer_to_source, now_ms))
            ASSERT_TRUE(source->rx_from_side(pkt, source_side).is_ok());

        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(consumer->process_all_queues_with_timeout(0).is_ok());

        now_ms = now->load(std::memory_order_seq_cst);
        if (now_ms >= warmup_ms) {
            if (auto observed = consumer->network_time_ms()) {
                const uint64_t expected = sat_add(epoch_ms, now_ms);
                const uint64_t error = *observed > expected ? *observed - expected : expected - *observed;
                best_error_after_warmup = std::min(best_error_after_warmup, error);
                final_error_after_warmup = error;
                readings_after_warmup += 1;
            }
        }
        now->fetch_add(profile.tick_ms, std::memory_order_seq_cst);
    }

    for (int i = 0; i < 80; ++i) {
        const uint64_t now_ms = now->load(std::memory_order_seq_cst);
        for (const Packet& pkt : drain(*source_to_consumer, now_ms))
            ASSERT_TRUE(consumer->rx_from_side(pkt, consumer_side).is_ok());
        for (const Packet& pkt : drain(*consumer_to_source, now_ms))
            ASSERT_TRUE(source->rx_from_side(pkt, source_side).is_ok());
        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(consumer->process_all_queues_with_timeout(0).is_ok());
        now->fetch_add(profile.tick_ms, std::memory_order_seq_cst);
    }

    ASSERT_GT(readings_after_warmup, 0u) << profile.name << " board did not converge to a usable network time";
    EXPECT_LE(best_error_after_warmup, profile.max_error_ms)
        << profile.name << " board never reached accurate time-sync after warmup: best_error="
        << best_error_after_warmup << ", max=" << profile.max_error_ms;
    ASSERT_TRUE(final_error_after_warmup.has_value()) << "readings_after_warmup checked above";
    EXPECT_LE(*final_error_after_warmup, profile.max_error_ms)
        << profile.name << " board did not remain accurate at the end of active scheduling: final_error="
        << *final_error_after_warmup << ", max=" << profile.max_error_ms;

    size_t downlink_frames = 0;
    size_t uplink_frames = 0;
    {
        std::lock_guard<std::mutex> lock(source_to_consumer->first);
        downlink_frames = source_to_consumer->second.timesync_frames;
    }
    {
        std::lock_guard<std::mutex> lock(consumer_to_source->first);
        uplink_frames = consumer_to_source->second.timesync_frames;
    }
    const size_t total_timesync_frames = downlink_frames + uplink_frames;
    EXPECT_LE(total_timesync_frames, profile.max_timesync_frames)
        << profile.name << " emitted too many time-sync frames for a constrained scheduler: downlink="
        << downlink_frames << ", uplink=" << uplink_frames << ", total=" << total_timesync_frames
        << ", max=" << profile.max_timesync_frames;
    EXPECT_TRUE(downlink_frames > 0 && uplink_frames > 0)
        << profile.name << " should exercise announce, request, and response traffic";
}

TEST(SystemTimesyncSystem, TimesyncConvergesWithoutMonopolizingRealisticLinkSchedulers) {
    const ScheduledLinkProfile profiles[] = {
        ScheduledLinkProfile{
            "rfboard26_tdma", 260, 420, 60, uint64_t{512}, 128, 1, 36'000, 64, 1'100, 190, 0,
        },
        ScheduledLinkProfile{
            "high_latency_fifo_radio", 1'600, 1'600, 250, std::nullopt, 0, 2, 48'000, 100, 1'900, 220, 0,
        },
        ScheduledLinkProfile{
            "bursty_shared_serial_bus", 120, 160, 40, uint64_t{1'000}, 0, 4, 30'000, 50, 1'500, 170, 0,
        },
        ScheduledLinkProfile{
            "can_fd_priority_tick", 8, 8, 4, uint64_t{10}, 0, 8, 18'000, 10, 80, 130, 0,
        },
    };

    for (const auto& profile : profiles) {
        run_scheduled_timesync_profile(profile);
        if (HasFatalFailure()) return;
    }
}

TEST(SystemTimesyncSystem, RouterMergesPartialNetworkTimeSources) {
    auto now = std::make_shared<std::atomic<uint64_t>>(2'000);
    auto router = Router::new_with_clock(RouterConfig().with_timesync(TimeSyncConfig{}), shared_clock(now));

    PartialNetworkTime date;
    date.year = 2026;
    date.month = 3;
    date.day = 21;
    router->update_network_time_source("rtc_date", 50, date, std::nullopt);
    PartialNetworkTime tod;
    tod.hour = 12;
    tod.minute = 34;
    tod.second = 56;
    router->update_network_time_source("gps_tod", 1, tod, std::nullopt);

    const auto merged = router->network_time();
    ASSERT_TRUE(merged.has_value()) << "network time unavailable";
    EXPECT_EQ(merged->time.year, std::optional<int32_t>(2026));
    EXPECT_EQ(merged->time.month, std::optional<uint8_t>(3));
    EXPECT_EQ(merged->time.day, std::optional<uint8_t>(21));
    EXPECT_EQ(merged->time.hour, std::optional<uint8_t>(12));
    EXPECT_EQ(merged->time.minute, std::optional<uint8_t>(34));
    EXPECT_EQ(merged->time.second, std::optional<uint8_t>(56));
    EXPECT_TRUE(merged->unix_time_ms.has_value()) << "merged date/time should produce epoch ms";

    now->store(3'500, std::memory_order_seq_cst);
    const auto advanced = router->network_time();
    ASSERT_TRUE(advanced.has_value()) << "network time unavailable";
    EXPECT_EQ(advanced->time.second, std::optional<uint8_t>(57));
    EXPECT_EQ(advanced->time.nanosecond, std::optional<uint32_t>(500'000'000));
}

TEST(SystemTimesyncSystem, LocalMasterSettersMergePartialFieldsAndAnchorAtCommitTime) {
    TimeSyncConfig cfg;
    cfg.role = TimeSyncRole::Source;
    cfg.priority = 1;
    auto router =
        Router::new_with_clock(RouterConfig().with_timesync(cfg), std::make_unique<StepClock>(0, 25'000'000));

    router->set_local_network_date(2026, 3, 21);
    router->set_local_network_time_hms_millis(12, 34, 56, 0);

    const auto reading = router->network_time();
    ASSERT_TRUE(reading.has_value()) << "network time unavailable";
    EXPECT_EQ(reading->time.year, std::optional<int32_t>(2026));
    EXPECT_EQ(reading->time.month, std::optional<uint8_t>(3));
    EXPECT_EQ(reading->time.day, std::optional<uint8_t>(21));
    EXPECT_EQ(reading->time.hour, std::optional<uint8_t>(12));
    EXPECT_EQ(reading->time.minute, std::optional<uint8_t>(34));
    EXPECT_EQ(reading->time.second, std::optional<uint8_t>(56));
    EXPECT_GE(reading->time.nanosecond.value_or(0), 100'000'000u)
        << "setter should compensate for elapsed monotonic time during the call";
}

TEST(SystemTimesyncSystem, CompressionMixedWorkloadThreadedSystemStability) {
    ensure_compression_test_schema();

    const size_t worker_count = 4;
    const size_t iters_per_worker = 600;
    std::atomic<size_t> failures{0};

    std::vector<std::thread> joins;
    for (size_t tid = 0; tid < worker_count; ++tid) {
        joins.emplace_back([tid, iters_per_worker, &failures] {
            const DataEndpoint sd = DataEndpoint::named("SD_CARD");
            for (size_t i = 0; i < iters_per_worker; ++i) {
                const uint64_t ts = static_cast<uint64_t>(tid) * 10'000 + static_cast<uint64_t>(i);
                std::vector<uint8_t> payload;
                if (i % 2 == 0) {
                    payload.assign(224, static_cast<uint8_t>('Q'));
                } else {
                    payload.reserve(224);
                    for (uint16_t j = 0; j < 224; ++j) {
                        const auto mixed = static_cast<uint8_t>(static_cast<uint16_t>(i) + j + static_cast<uint16_t>(tid));
                        payload.push_back(static_cast<uint8_t>(32u + mixed % 95u));
                    }
                }

                auto pkt = Packet::make(DataType::named("MESSAGE_DATA"), std::span<const DataEndpoint>(&sd, 1),
                                        "SYS_COMP", ts, SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)));
                if (pkt.is_err()) std::abort();  // expect("packet build failed")

                auto wire = wire_format::pack_packet(pkt.value());
                auto decoded = wire_format::unpack_packet(wire);
                if (decoded.is_err()) std::abort();  // expect("unpack failed")
                const auto got = decoded.value().payload();
                if (!std::equal(got.begin(), got.end(), payload.begin(), payload.end())) failures.fetch_add(1);
            }
        });
    }

    for (auto& j : joins) j.join();
    EXPECT_EQ(failures.load(), 0u);
}

}  // namespace
}  // namespace sedsnet::timesync_system_test

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
