// Port of upstream src/tests/timesync_interleaved.rs.
//
// Interleaved time sync over the request/response frames (word counts
// unchanged): transport stamps, responder queueing, quality reporting, UTC
// reports and the scheduling bands, with real routers on both ends.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <tuple>
#include <vector>

#include "message_meta.hpp"
#include "router.hpp"
#include "timesync.hpp"
#include "timesync_discipline.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using router::Clock;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using timesync::TimeSyncConfig;
using timesync::TimeSyncRole;
using timesync_discipline::SyncState;

using wide = __int128;

constexpr wide UTC_NS = static_cast<wide>(1'793'000'000'000'000'000LL);

wide to_wide(const i128& v) { return static_cast<wide>((static_cast<unsigned __int128>(static_cast<uint64_t>(v.hi)) << 64) | v.lo); }

/// Node clock: local = true * (1 + skew_ppm), nanosecond resolution.
class Osc final : public Clock {
public:
    Osc(std::shared_ptr<std::atomic<uint64_t>> now_ns, int64_t skew_ppm) : now_ns_(std::move(now_ns)), skew_ppm_(skew_ppm) {}
    uint64_t now_ms() const override { return now_ns() / 1'000'000; }
    uint64_t now_ns() const override {
        const wide t = static_cast<wide>(now_ns_->load());
        return static_cast<uint64_t>(t + t * skew_ppm_ / 1'000'000);
    }

private:
    std::shared_ptr<std::atomic<uint64_t>> now_ns_;
    int64_t skew_ppm_;
};

TimeSyncConfig cfg(bool source) {
    TimeSyncConfig c;
    c.role = source ? TimeSyncRole::Source : TimeSyncRole::Consumer;
    c.priority = source ? 50 : 100;
    c.source_timeout_ms = 5'000;
    c.announce_interval_ms = 1'000;
    c.request_interval_ms = 1'000;
    c.consumer_promotion_enabled = true;
    c.max_slew_ppm = 50'000;
    return c;
}

struct Out {
    std::mutex mu;
    std::vector<std::vector<uint8_t>> frames;

    std::vector<std::vector<uint8_t>> take() {
        std::lock_guard<std::mutex> lock(mu);
        return std::exchange(frames, {});
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return frames;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu);
        frames.clear();
    }
};

struct Pair {
    std::shared_ptr<std::atomic<uint64_t>> now;
    int64_t rf_skew_ppm;
    std::shared_ptr<Router> gs;
    std::shared_ptr<Router> rf;
    RouterSideId gs_side = 0;
    RouterSideId rf_side = 0;
    std::shared_ptr<Out> gs_out = std::make_shared<Out>();
    std::shared_ptr<Out> rf_out = std::make_shared<Out>();
    /// Frames in flight: (arrival true ns, to_rf, bytes).
    std::vector<std::tuple<uint64_t, bool, std::vector<uint8_t>>> flight;

    explicit Pair(int64_t skew_ppm)
        : now(std::make_shared<std::atomic<uint64_t>>(5'000'000'000ULL)), rf_skew_ppm(skew_ppm) {
        gs = Router::new_with_clock(RouterConfig().with_sender("GS").with_timesync(cfg(true)),
                                    std::make_unique<Osc>(now, 0));
        rf = Router::new_with_clock(RouterConfig().with_sender("RF").with_timesync(cfg(false)),
                                    std::make_unique<Osc>(now, skew_ppm));
        auto gs_tx = gs_out;
        gs_side = gs->add_side_packed("radio", [gs_tx](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> lock(gs_tx->mu);
            gs_tx->frames.emplace_back(b.begin(), b.end());
            return Ok();
        });
        auto rf_tx = rf_out;
        rf_side = rf->add_side_packed("radio", [rf_tx](std::span<const uint8_t> b) -> Result<void> {
            std::lock_guard<std::mutex> lock(rf_tx->mu);
            rf_tx->frames.emplace_back(b.begin(), b.end());
            return Ok();
        });
        // The link's physical minimum one-way delay: the tests' 25 ms path
        // (the bound rests on it).
        rf->set_side_timesync_min_delay(rf_side, 25'000'000);
    }

    uint64_t true_ns() const { return now->load(); }

    void set_gs_utc() const {
        const wide ns = UTC_NS + static_cast<wide>(true_ns());
        i128 v;
        v.lo = static_cast<uint64_t>(ns);
        v.hi = static_cast<int64_t>(ns >> 64);
        auto t = timesync::NetworkTime::from_unix_ns(v);
        ASSERT_TRUE(t.has_value());
        gs->set_local_network_time(timesync::PartialNetworkTime::from(*t));
    }

    /// Advances 1 ms. GS->RF frames wait `gs_queue_ns` after handoff before
    /// they leave (reported to the GS router as transmit-complete).
    void step(uint64_t one_way_ns, uint64_t gs_queue_ns) {
        const uint64_t t = true_ns();
        if (t % 1'000'000'000 < 1'000'000) set_gs_utc();
        (void)gs->periodic(0);
        (void)rf->periodic(0);
        for (auto& b : gs_out->take()) flight.emplace_back(t + gs_queue_ns + one_way_ns, true, std::move(b));
        for (auto& b : rf_out->take()) {
            rf->note_frame_sent(rf_side, b, rf_local_ns());
            flight.emplace_back(t + one_way_ns, false, std::move(b));
        }
        // GS transmit-complete stamps when a queued frame leaves.
        for (const auto& [arrive, to_rf, b] : flight) {
            if (to_rf && (arrive > one_way_ns ? arrive - one_way_ns : 0) == t) gs->note_frame_sent(gs_side, b, t);
        }
        std::vector<std::tuple<uint64_t, bool, std::vector<uint8_t>>> due;
        for (const auto& f : flight) {
            if (std::get<0>(f) <= t) due.push_back(f);
        }
        flight.erase(std::remove_if(flight.begin(), flight.end(), [t](const auto& f) { return !(std::get<0>(f) > t); }),
                     flight.end());
        for (const auto& [arrive, to_rf, b] : due) {
            (void)arrive;
            if (to_rf) {
                (void)rf->rx_packed_from_side_at(b, rf_side, rf_local_ns());
                (void)rf->drain_queues_with_timeout(0);
            } else {
                (void)gs->rx_packed_from_side_at(b, gs_side, t);
                (void)gs->drain_queues_with_timeout(0);
            }
        }
        now->fetch_add(1'000'000);
    }

    uint64_t rf_local_ns() const {
        // RF oscillator as configured in the constructor (skew applied by its
        // router clock); the router exposes no clock accessor.
        const wide t = static_cast<wide>(true_ns());
        return static_cast<uint64_t>(t + t * rf_skew_ppm / 1'000'000);
    }

    wide rf_error_ns() const {
        auto ns = rf->network_time_ns();
        EXPECT_TRUE(ns.has_value());
        return to_wide(*ns) - (UTC_NS + static_cast<wide>(true_ns()));
    }
};

wide wabs(wide v) { return v < 0 ? -v : v; }
long long ll(wide v) { return static_cast<long long>(v); }

TEST(TimesyncInterleaved, interleaved_exchange_ignores_a_seven_second_responder_queue) {
    Pair p(8'000);
    // Acquire with a quiet link, then hold every GS frame 7 s in its queue.
    for (int i = 0; i < 30'000; ++i) p.step(25'000'000, 0);
    for (int i = 0; i < 90'000; ++i) p.step(25'000'000, 7'000'000'000ULL);
    const wide err = p.rf_error_ns();
    EXPECT_LT(wabs(err), 2'000'000) << "RF error " << ll(err) << " ns with a 7 s GS queue";
    auto st = p.rf->timesync_status();
    ASSERT_TRUE(st.has_value());
    EXPECT_TRUE(timesync_discipline::sync_state_is_synced(st->state));
    EXPECT_GE(static_cast<wide>(st->error_bound_ns), wabs(err)) << "bound " << st->error_bound_ns << " vs " << ll(err);
    EXPECT_TRUE(st->rate_ppb < -7'000'000 && st->rate_ppb > -9'000'000) << "rate " << st->rate_ppb;
}

TEST(TimesyncInterleaved, frames_keep_their_word_counts_and_flags) {
    Pair p(0);
    bool seen_request = false;
    bool seen_interleaved_response = false;
    for (int i = 0; i < 6'000; ++i) {
        auto frames = p.gs_out->snapshot();
        auto rf_frames = p.rf_out->snapshot();
        frames.insert(frames.end(), rf_frames.begin(), rf_frames.end());
        for (const auto& b : frames) {
            auto pkt = wire_format::unpack_packet(b);
            ASSERT_TRUE(pkt.is_ok());
            auto decoded = pkt.value().data_as_u64();
            const std::vector<uint64_t> words = decoded.is_ok() ? decoded.value() : std::vector<uint64_t>{};
            const DataType ty = pkt.value().data_type();
            if (ty == DataType::TIME_SYNC_REQUEST) {
                EXPECT_EQ(words.size(), timesync::TIMESYNC_REQUEST_WORDS);
                seen_request = true;
            } else if (ty == DataType::TIME_SYNC_RESPONSE) {
                EXPECT_EQ(words.size(), timesync::TIMESYNC_RESPONSE_WORDS);
                if (words.size() > 3) seen_interleaved_response |= words[3] != 0;
            } else if (ty == DataType::TIME_SYNC_ANNOUNCE) {
                EXPECT_EQ(words.size(), timesync::TIMESYNC_ANNOUNCE_WORDS);
            }
        }
        p.step(25'000'000, 0);
    }
    EXPECT_TRUE(seen_request && seen_interleaved_response);
}

TEST(TimesyncInterleaved, quality_moves_from_unsynced_to_locked_and_holds_over) {
    Pair p(-4'000);
    ASSERT_TRUE(p.rf->timesync_status().has_value());
    EXPECT_EQ(p.rf->timesync_status()->state, SyncState::Unsynced);
    for (int i = 0; i < 40'000; ++i) p.step(25'000'000, 0);
    auto st = p.rf->timesync_status();
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->state, SyncState::Locked);
    EXPECT_EQ(st->health_byte() & 0x80, 0x80);
    auto decoded = timesync::decode_health_byte(st->health_byte());
    ASSERT_TRUE(decoded.has_value());
    const auto [synced, bound] = *decoded;
    EXPECT_TRUE(synced && bound >= st->error_bound_ns && bound <= st->error_bound_ns * 5 / 4 + 1'000);
    EXPECT_FALSE(timesync::decode_health_byte(0).has_value());
    // GS silent for 60 s: holdover on the learned frequency.
    for (int i = 0; i < 60'000; ++i) {
        (void)p.rf->periodic(0);
        p.rf_out->clear();
        p.now->fetch_add(1'000'000);
    }
    st = p.rf->timesync_status();
    ASSERT_TRUE(st.has_value());
    const wide err = p.rf_error_ns();
    EXPECT_LT(wabs(err), 5'000'000) << "holdover error " << ll(err);
    EXPECT_GE(static_cast<wide>(st->error_bound_ns), wabs(err)) << st->error_bound_ns << " vs " << ll(err);
}

TEST(TimesyncInterleaved, urgent_types_outrank_network_control_which_outranks_data) {
    const DataType abort_ty(0x7A11'0001);
    EXPECT_FALSE(type_is_urgent(abort_ty));
    EXPECT_TRUE(set_type_scheduling_class(abort_ty, -1));
    EXPECT_EQ(transport_priority(abort_ty), 255);
    EXPECT_EQ(transport_priority(DataType::TIME_SYNC_REQUEST), NETWORK_CONTROL_PRIORITY);
    EXPECT_EQ(transport_priority(DataType::TIME_SYNC_ANNOUNCE), 254);
    EXPECT_EQ(transport_priority(DataType::DISCOVERY_ANNOUNCE), 255);
    EXPECT_EQ(transport_priority(DataType::RELIABLE_ACK), 255);
    EXPECT_TRUE(set_type_scheduling_class(abort_ty, 1));
    EXPECT_FALSE(type_is_urgent(abort_ty));
}

TEST(TimesyncInterleaved, utc_reports_ride_in_the_request_cookie_and_never_wrap) {
    Pair p(2'000);
    for (int i = 0; i < 30'000; ++i) p.step(25'000'000, 0);
    // RF's GPS says the network is 12.345 ms behind UTC, +-20 ms.
    p.rf->set_utc_reference_offset(std::make_pair(int64_t{12'345'000}, uint64_t{20'000'000}));
    (void)p.gs->take_utc_reference_reports();
    for (int i = 0; i < 12'000; ++i) p.step(25'000'000, 0);
    const auto reports = p.gs->take_utc_reference_reports();
    ASSERT_FALSE(reports.empty()) << "no report reached the GS";
    const auto& r = reports.back();
    EXPECT_EQ(r.offset_ns, 12'345'000);
    // The reference's error plus RF's own network-time bound (locked: at most
    // the lock threshold).
    EXPECT_TRUE(r.error_ns >= 20'000'000 &&
                r.error_ns < 20'000'000 + timesync_discipline::TIMESYNC_LOCK_THRESHOLD_NS)
        << r.error_ns;
    EXPECT_EQ(r.sender_tag, timesync::timesync_sender_tag("RF"));
    // Sync keeps working with report cookies.
    EXPECT_LT(wabs(p.rf_error_ns()), 3'000'000);
    // An offset that does not fit 41 bits is not sent at all.
    EXPECT_FALSE(timesync::encode_utc_report_word(int64_t{1} << 41, 1, 0).has_value());
    auto word = timesync::encode_utc_report_word(-5, 3, 9);
    ASSERT_TRUE(word.has_value());
    EXPECT_EQ(timesync::decode_utc_report_word(*word), std::make_pair(int64_t{-5}, uint8_t{3}));
}

}  // namespace
