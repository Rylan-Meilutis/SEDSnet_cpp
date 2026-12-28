// Port of upstream src/tests/timesync_step_epoch/steps_and_ordering.rs:
// network-wide step convergence and managed-state ordering across steps.

#include "timesync_step_epoch_harness.hpp"

namespace sedsnet::test::timesync_step_epoch {
namespace {

std::vector<uint16_t> all_epochs(size_t n, uint16_t epoch) { return std::vector<uint16_t>(n, epoch); }

// ---------------------------------------------------------------------------
// Ordering across a step: the managed FLIGHT_STATE cache.
// ---------------------------------------------------------------------------

constexpr uint8_t IDLE = 1;

constexpr uint8_t LAUNCH = 3;

constexpr uint8_t ABORT = 15;

std::optional<uint8_t> cached(const Router& r, DataType ty) {
    auto p = r.cached_managed_variable(ty);
    if (!p) return std::nullopt;
    return p->payload()[0];
}

/// The station writes a state stamped with its network time, as the GS does.
Packet station_writes(const Net& net, DataType ty, DataEndpoint ep, uint8_t value) {
    uint64_t ms = net.nodes[GS]->network_time_ms_with_epoch().value().first;
    Packet pkt = unwrap(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "GS", ms, one_byte(value)));
    unwrap(net.nodes[GS]->set_network_variable(pkt), "set_network_variable");
    auto own = net.nodes[GS]->own_network_variable(ty);
    return own ? *own : pkt;
}

}  // namespace

/// The field fault both ways (+3 h 49 min, then -4 h), clean and with 30% loss
/// on the radio: every board, including those behind a relay, follows the
/// station within seconds; nobody is left seconds-to-hours apart.
TEST(TimesyncStepEpoch, hours_long_station_steps_converge_network_wide_in_seconds) {
    const std::array<std::pair<double, uint64_t>, 2> cases{{{0.0, 5'000}, {0.3, 15'000}}};
    for (auto [loss, limit_ms] : cases) {
        for (uint64_t seed : {uint64_t{1}, uint64_t{0x5eed}}) {
            const std::string label = "loss " + fmt_f64(loss) + " seed " + std::to_string(seed);
            Net net = synced_on_stale_station(loss, seed);
            ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, label));
            ASSERT_EQ(net.epochs(), all_epochs(5, 0)) << label << ": no step yet";

            // The operator sets real UTC: 3 h 49 min forward.
            net.station_sets(UTC + net.mono());
            auto station_st = net.nodes[GS]->timesync_status().value();
            auto step = station_st.last_step.value();
            ASSERT_EQ(step.reason, TimeSyncStepReason::LocalSource) << label;
            ASSERT_TRUE(abs_diff(step.delta_ns, static_cast<int64_t>(FIELD_OFFSET) * 1'000'000) < 50'000'000)
                << label << ": " << fmt_step(step);
            ASSERT_EQ(std::make_pair(step.from_epoch, step.to_epoch), std::make_pair(uint16_t{0}, uint16_t{1})) << label;
            uint64_t coarse = net.converge(BOARDS, 50, 3'000);
            uint64_t took = coarse + net.converge(BOARDS, 2, limit_ms);
            std::cout << label << ": +" << FIELD_OFFSET << " ms step: every board within 50 ms after " << coarse
                      << " ms, 2 ms after " << took << " ms\n";
            net.run(30'000);
            ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, label));
            ASSERT_EQ(net.epochs(), all_epochs(5, 1)) << label;
            for (size_t n : BOARDS) {
                auto st = net.nodes[n]->timesync_status().value();
                ASSERT_EQ(st.last_step.value().reason, TimeSyncStepReason::SourceEpoch) << label;
            }

            // And four hours back (a wrong correction undone).
            net.station_sets(UTC + net.mono() - 4 * HOUR);
            coarse = net.converge(BOARDS, 50, 3'000);
            took = coarse + net.converge(BOARDS, 2, limit_ms);
            std::cout << label << ": -4 h step: every board within 50 ms after " << coarse << " ms, 2 ms after "
                      << took << " ms\n";
            net.run(30'000);
            ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, label));
            ASSERT_EQ(net.epochs(), all_epochs(5, 2)) << label;
        }
    }
}

/// Below the step threshold a correction is slewed at the reference rate,
/// which followers track as a frequency change: they stay locked and within
/// milliseconds of the station the whole time, and no epoch starts. Above it,
/// the station steps. With steps inhibited (flight), even hours are slewed
/// and the network still stays together.
TEST(TimesyncStepEpoch, slew_below_the_step_threshold_step_above_and_inhibited_steps_slew) {
    Net net = synced_on_stale_station(0.3, 7);
    // 900 ms off: slewed at 20 ppm.
    net.station_sets(net.nodes[GS]->network_time_ms().value() + 900);
    auto st = net.nodes[GS]->timesync_status().value();
    ASSERT_EQ(st.steps, 0u) << fmt_status(st);
    uint64_t gs_before = net.nodes[GS]->network_time_ms().value();
    uint64_t worst = 0;
    for (int k = 0; k < 60; ++k) {
        net.run(1'000);
        for (size_t n : BOARDS) {
            worst = std::max(worst, unsigned_abs(net.offset_ms(n).value()));
        }
    }
    uint64_t gs_after = net.nodes[GS]->network_time_ms().value();
    // 60 s at 20 ppm moves the station 1.2 ms beyond real time, no more.
    int64_t slewed = static_cast<int64_t>(gs_after - gs_before) - 60'000;
    ASSERT_TRUE(slewed >= 1 && slewed <= 2) << "slewed " << slewed << " ms in 60 s";
    ASSERT_TRUE(worst <= 3) << "a board fell " << worst << " ms behind the slewing station";
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "while slewing"));
    ASSERT_EQ(net.epochs(), all_epochs(5, 0));

    // 1100 ms off: stepped, a new epoch.
    uint64_t gs_now = net.nodes[GS]->network_time_ms().value();
    net.station_sets(gs_now + 1'100);
    st = net.nodes[GS]->timesync_status().value();
    ASSERT_EQ(st.epoch, 1);
    ASSERT_TRUE(abs_diff(st.last_step.value().delta_ns, 1'100'000'000) < 20'000'000);
    net.converge(BOARDS, 20, 10'000);
    net.run(20'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the 1.1 s step"));

    // Flight: steps inhibited. Four hours are slewed; the network stays together.
    net.nodes[GS]->set_timesync_steps_allowed(false);
    gs_now = net.nodes[GS]->network_time_ms().value();
    net.station_sets(gs_now + 4 * HOUR);
    ASSERT_TRUE(!net.nodes[GS]->step_local_network_time_ns(static_cast<int64_t>((gs_now + 4 * HOUR) * 1'000'000)));
    worst = 0;
    for (int k = 0; k < 60; ++k) {
        net.run(1'000);
        for (size_t n : BOARDS) {
            worst = std::max(worst, unsigned_abs(net.offset_ms(n).value()));
        }
    }
    ASSERT_TRUE(worst <= 3) << "a board fell " << worst << " ms behind";
    ASSERT_EQ(net.epochs(), all_epochs(5, 1));
    st = net.nodes[GS]->timesync_status().value();
    ASSERT_TRUE(!st.steps_allowed);
    ASSERT_TRUE(st.offset_ns > 3 * static_cast<int64_t>(HOUR) * 1'000'000)
        << "the rest is still being slewed: " << fmt_status(st);
}

/// The step threshold is configurable: a station configured with 5 s slews a
/// 3 s correction and steps a 6 s one.
TEST(TimesyncStepEpoch, step_threshold_is_configurable) {
    TimeSyncConfig cfg = station();
    cfg.step_threshold_ms = 5'000;
    auto now = std::make_shared<std::atomic<uint64_t>>(1'000);
    auto gs = router("GS", cfg, now);
    unwrap(gs->try_set_local_network_time(PartialNetworkTime::from_unix_ms(UTC)));
    unwrap(gs->try_set_local_network_time(PartialNetworkTime::from_unix_ms(UTC + 3'000)));
    ASSERT_EQ(gs->network_time_epoch(), 0);
    ASSERT_EQ(gs->network_time_ms(), std::optional<uint64_t>(UTC));
    unwrap(gs->try_set_local_network_time(PartialNetworkTime::from_unix_ms(UTC + 6'000)));
    ASSERT_EQ(gs->network_time_epoch(), 1);
    ASSERT_EQ(gs->network_time_ms(), std::optional<uint64_t>(UTC + 6'000));
}

/// After a 4 h step back, a write made after the step reaches every board and
/// supersedes the pre-step state (before: refused for 4 h as "older"); a late
/// copy of the pre-step Launch never re-applies; Abort always gets through.
TEST(TimesyncStepEpoch, managed_state_orders_across_a_backward_step_and_refuses_pre_step_replays) {
    auto [ty, ep] = flight_state();
    Net net = synced_on_stale_station(0.0, 3);
    unwrap(net.nodes[GS]->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE));
    for (size_t n : BOARDS) {
        unwrap(net.nodes[n]->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY));
    }
    // The station's clock is ahead this time: corrected 4 h back.
    uint64_t ahead = net.nodes[GS]->network_time_ms().value() + 4 * HOUR;
    net.station_sets(ahead);
    net.converge(BOARDS, 20, 5'000);
    net.run(5'000);
    Packet launch = station_writes(net, ty, ep, LAUNCH);
    net.run(1'000);
    for (size_t n : {AB, FC}) {
        ASSERT_EQ(cached(*net.nodes[n], ty), std::optional<uint8_t>(LAUNCH));
    }
    uint16_t launch_epoch = launch.time_epoch();
    ASSERT_EQ(launch_epoch, 1);

    uint64_t now = net.nodes[GS]->network_time_ms().value();
    net.station_sets(now - 4 * HOUR);
    net.converge(BOARDS, 20, 5'000);
    Packet idle = station_writes(net, ty, ep, IDLE);
    ASSERT_TRUE(idle.timestamp() < launch.timestamp()) << "the later write is stamped hours earlier";
    ASSERT_EQ(idle.time_epoch(), 2);
    ASSERT_EQ(cached(*net.nodes[GS], ty), std::optional<uint8_t>(IDLE)) << "the writer's own cache took its write";
    net.run(1'000);
    for (size_t n : {GW, AB, RF, FC}) {
        ASSERT_EQ(cached(*net.nodes[n], ty), std::optional<uint8_t>(IDLE)) << net.names[n];
    }

    // A stale copy of the pre-step Launch (a late relay retransmission; a new
    // nonce so receipt dedupe cannot be what stops it) arrives everywhere.
    Packet replay = unwrap(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "GS", launch.timestamp(),
                                                  static_cast<uint16_t>(launch.nonce() ^ 0x55), one_byte(LAUNCH)))
                        .with_time_epoch(launch_epoch);
    for (size_t n : {AB, FC}) {
        auto bytes = wire_format::pack_packet(replay);
        const Link* found = nullptr;
        for (const auto& l : net.links) {
            if (l.b == n) {
                found = &l;
                break;
            }
        }
        if (!found) panic("called `Option::unwrap()` on a `None` value");
        RouterSideId side = found->side_b;
        unwrap(net.nodes[n]->rx_packed_from_side(bytes, side), "rx_packed_from_side");
        unwrap(net.nodes[n]->drain_queues_with_timeout(0), "drain_queues_with_timeout");
        ASSERT_EQ(cached(*net.nodes[n], ty), std::optional<uint8_t>(IDLE))
            << net.names[n] << ": the pre-step Launch re-applied";
    }

    // Abort, written after the step, always gets through.
    station_writes(net, ty, ep, ABORT);
    net.run(1'000);
    for (size_t n : BOARDS) {
        ASSERT_EQ(cached(*net.nodes[n], ty), std::optional<uint8_t>(ABORT)) << net.names[n];
    }
}

/// A board judges a command's freshness through `network_stamp_age_ms`: a
/// command stamped 2 s before a 4 h step back is 2 s old (not 4 h in the
/// future), a stamp from a newer epoch than the board's clock is reported as
/// such, and stamps older than the remembered steps are stale.
TEST(TimesyncStepEpoch, stamp_age_translates_across_remembered_steps) {
    Net net = synced_on_stale_station(0.3, 11);
    auto [before, epoch0] = net.nodes[GS]->network_time_ms_with_epoch().value();
    net.run(2'000);
    net.station_sets(net.nodes[GS]->network_time_ms().value() - 4 * HOUR);
    net.converge(BOARDS, 20, 10'000);
    for (size_t n : BOARDS) {
        {
            auto age = net.nodes[n]->network_stamp_age_ms(epoch0, before);
            if (age.kind == NetworkStampAge::Kind::Age) {
                ASSERT_TRUE(age.age_ms >= 2'000 && age.age_ms <= 12'500)
                    << net.names[n] << ": a 2 s old command aged " << age.age_ms << " ms";
            } else {
                panic(net.names[n] + ": " + fmt_age(age));
            }
        }
        auto [now, epoch] = net.nodes[GS]->network_time_ms_with_epoch().value();
        {
            auto age = net.nodes[n]->network_stamp_age_ms(epoch, now);
            if (age.kind == NetworkStampAge::Kind::Age) {
                ASSERT_TRUE(unsigned_abs(age.age_ms) <= 20) << net.names[n] << ": " << age.age_ms;
            } else {
                panic(fmt_age(age));
            }
        }
        ASSERT_TRUE(net.nodes[n]->network_stamp_age_ms(static_cast<uint16_t>(epoch + 1), now).kind ==
                    NetworkStampAge::Kind::NewerEpoch);
    }
    // Five more steps: the first is no longer remembered.
    for (int k = 0; k < 5; ++k) {
        net.station_sets(net.nodes[GS]->network_time_ms().value() + 2 * HOUR);
        net.converge(BOARDS, 20, 10'000);
    }
    ASSERT_EQ(net.nodes[FC]->network_stamp_age_ms(epoch0, before), NetworkStampAge::OlderEpoch());
}

/// A station restarts (epoch 0) while the boards are in epoch 1. Its own
/// clock agrees with the network: it adopts the network's epoch from the
/// first requests, the boards never step, and its writes are accepted. A
/// restart with a clock 10 s off names a newer epoch and the boards follow.
TEST(TimesyncStepEpoch, restarted_station_adopts_the_network_epoch) {
    auto [ty, ep] = flight_state();
    Net net = synced_on_stale_station(0.0, 5);
    net.station_sets(UTC + net.mono());
    net.converge(BOARDS, 20, 5'000);
    net.run(10'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 1));
    for (size_t n : BOARDS) {
        unwrap(net.nodes[n]->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY));
    }
    std::vector<uint32_t> steps;
    for (size_t n : BOARDS) steps.push_back(net.nodes[n]->timesync_status().value().steps);

    net.restart(GS);
    unwrap(net.nodes[GS]->enable_network_variable(ty, NetworkVariablePermissions::READ_WRITE));
    net.station_sets(UTC + net.mono());
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 0);
    net.run(3'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 1)) << "the station adopted the network's epoch";
    std::vector<uint32_t> after;
    for (size_t n : BOARDS) after.push_back(net.nodes[n]->timesync_status().value().steps);
    ASSERT_EQ(steps, after) << "no board stepped";
    station_writes(net, ty, ep, IDLE);
    net.run(1'000);
    for (size_t n : BOARDS) {
        ASSERT_EQ(cached(*net.nodes[n], ty), std::optional<uint8_t>(IDLE));
    }

    net.restart(GS);
    net.station_sets(UTC + net.mono() + 10'000);
    net.run(3'000);
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 2) << "a different base under a newer epoch";
    net.converge(BOARDS, 20, 10'000);
    net.run(20'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the second restart"));
    ASSERT_EQ(net.epochs(), all_epochs(5, 2));
}

/// The radio is down while both sides step on their own: the station 4 h
/// back (epoch 1), and RF, leading the vehicle meanwhile, onto its own time
/// (also epoch 1, a different base). When the radio returns RF must not step
/// back inside epoch 1 (its later stamps would sort before its earlier ones):
/// it names epoch 2, the station adopts a newer epoch from RF's requests, and
/// RF and FC step onto the station's time in that epoch.
TEST(TimesyncStepEpoch, partitioned_steps_under_one_epoch_number_reconcile) {
    TimeSyncConfig rf_cfg = board();
    rf_cfg.role = TimeSyncRole::Auto;
    rf_cfg.priority = 60;
    Net net(
        {
            {"GS", station()},
            {"RF", rf_cfg},
            {"FC", board()},
        },
        9);
    size_t radio = net.link(0, 1, LinkSpec{25, 0.2});
    net.link(1, 2, CAN);
    net.station_sets(UTC + net.mono());
    net.converge({1, 2}, 5, 30'000);
    net.run(10'000);
    net.links[radio].up = false;
    net.run(8'000);
    net.station_sets(UTC + net.mono() - 4 * HOUR);
    ASSERT_EQ(net.nodes[0]->network_time_epoch(), 1);
    // RF leads the vehicle now and gets a local fix of its own.
    unwrap(net.nodes[1]->try_set_local_network_time(PartialNetworkTime::from_unix_ms(UTC + net.mono() + 30'000)));
    net.run(5'000);
    ASSERT_EQ(net.nodes[1]->network_time_epoch(), 1);
    ASSERT_TRUE(net.offset_ms(2).value() > 3 * static_cast<int64_t>(HOUR)) << "FC follows RF's base";

    net.links[radio].up = true;
    net.converge({1, 2}, 20, 15'000);
    net.run(20'000);
    auto epochs = net.epochs();
    bool ok = true;
    for (uint16_t e : epochs) ok = ok && e == epochs[0] && e >= 3;
    ASSERT_TRUE(ok) << "epochs " << fmt_vec(epochs);
    for (size_t n : {size_t{1}, size_t{2}}) {
        auto st = net.nodes[n]->timesync_status().value();
        ASSERT_EQ(st.state, SyncState::Locked) << fmt_status(st);
        ASSERT_TRUE(unsigned_abs(net.offset_ms(n).value()) <= 5);
    }
}

/// A board that hears a packet from a newer epoch asks its source at once
/// instead of waiting for its (relaxed) request interval.
TEST(TimesyncStepEpoch, a_newer_epoch_on_any_packet_triggers_a_prompt_request) {
    auto [ty, ep] = flight_state();
    Net net = synced_on_stale_station(0.0, 13);
    net.run(30'000);
    auto st = net.nodes[GW]->timesync_status().value();
    ASSERT_EQ(st.newest_seen_epoch, 0);
    auto gw_requested = [](const Net& n) {
        std::lock_guard<std::mutex> g(n.tapped->m);
        for (const auto& [from, bytes] : n.tapped->frames) {
            if (from != GW) continue;
            auto p = wire_format::unpack_packet(std::span<const uint8_t>(bytes));
            if (p.is_ok() && p.value().data_type() == DataType::TIME_SYNC_REQUEST) return true;
        }
        return false;
    };
    auto clear_tap = [](const Net& n) {
        std::lock_guard<std::mutex> g(n.tapped->m);
        n.tapped->frames.clear();
    };
    // Start right after a quiet tick: the relaxed interval is seconds long.
    while (true) {
        clear_tap(net);
        net.tick();
        if (!gw_requested(net)) break;
    }
    clear_tap(net);
    Packet telemetry =
        unwrap(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "SOMEONE", UTC, one_byte(0))).with_time_epoch(4);
    RouterSideId side = net.links[1].side_a;
    unwrap(net.nodes[GW]->rx_packed_from_side(wire_format::pack_packet(telemetry), side), "rx_packed_from_side");
    unwrap(net.nodes[GW]->drain_queues_with_timeout(0), "drain_queues_with_timeout");
    ASSERT_EQ(net.nodes[GW]->timesync_status().value().newest_seen_epoch, 4);
    net.tick();
    ASSERT_TRUE(gw_requested(net)) << "no prompt request";
}

}  // namespace sedsnet::test::timesync_step_epoch
