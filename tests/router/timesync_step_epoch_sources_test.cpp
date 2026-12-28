// Port of upstream src/tests/timesync_step_epoch/sources_and_restarts.rs:
// source jumps, authority handover, restarts and epoch persistence.

#include <compare>
#include <set>

#include "timesync_step_epoch_harness.hpp"

namespace sedsnet::test::timesync_step_epoch {
namespace {

// ---------------------------------------------------------------------------
// Scenario matrix (SEDSnet 6): sources, restarts, relays, authority,
// sequences, repeated steps and the step policy.
// ---------------------------------------------------------------------------

/// Every node's own packets (time sync included) must order by
/// `(epoch, timestamp)` in the order it sent them: no node ever steps back
/// inside an epoch. Checks every frame tapped since the net was built.
/// Use as `ASSERT_NO_FATAL_FAILURE(assert_senders_ordered(net, label))`.
void assert_senders_ordered(const Net& net, const std::string& label) {
    std::lock_guard<std::mutex> guard(net.tapped->m);
    const auto& tapped = net.tapped->frames;
    for (size_t node = 0; node < net.names.size(); ++node) {
        const std::string& name = net.names[node];
        std::optional<std::pair<uint16_t, uint64_t>> last;
        for (const auto& [from, bytes] : tapped) {
            if (from != node) continue;
            auto unpacked = wire_format::unpack_packet(std::span<const uint8_t>(bytes));
            if (unpacked.is_err()) continue;
            const Packet& pkt = unpacked.value();
            if (pkt.sender() != name) continue;
            std::pair<uint16_t, uint64_t> stamp{pkt.time_epoch(), pkt.timestamp()};
            if (last) {
                auto prev = *last;
                ASSERT_TRUE(stamp >= prev || pkt.timestamp() < timesync::TIMESYNC_UTC_FLOOR_MS)
                    << label << ": " << name << " sent (" << stamp.first << ", " << stamp.second << ") after ("
                    << prev.first << ", " << prev.second << ") (" << pkt.data_type().debug_string() << ")";
            }
            if (pkt.timestamp() >= timesync::TIMESYNC_UTC_FLOOR_MS) last = stamp;
        }
    }
}

std::vector<uint16_t> all_epochs(size_t n, uint16_t epoch) { return std::vector<uint16_t>(n, epoch); }

}  // namespace

/// Seconds to hours, forward and back, from each kind of local source the
/// leading station has: an operator/client set (`try_set_local_network_time`)
/// and a host/NTP correction fed as a named source (`update_network_time_source`).
/// Every follower, including those one relay away, converges within one or
/// two exchanges (under 2 s on clean links), and each step starts exactly one
/// new epoch.
TEST(TimesyncStepEpoch, jumps_of_seconds_to_hours_from_operator_and_host_sources_converge) {
    Net net = synced_on_stale_station(0.0, 21);
    uint16_t epoch = 0;
    const std::array<int64_t, 8> jumps{
        2'000,
        -2'000,
        90'000,
        -90'000,
        6 * static_cast<int64_t>(HOUR),
        -6 * static_cast<int64_t>(HOUR),
        1'500,
        -(13'700'000),
    };
    for (size_t i = 0; i < jumps.size(); ++i) {
        int64_t jump = jumps[i];
        auto target = static_cast<uint64_t>(static_cast<int64_t>(net.nodes[GS]->network_time_ms().value()) + jump);
        if (i % 2 == 0) {
            net.station_sets(target);
        } else {
            net.nodes[GS]->update_network_time_source("host-ntp", 10, PartialNetworkTime::from_unix_ms(target),
                                                      std::nullopt);
        }
        epoch += 1;
        ASSERT_EQ(net.nodes[GS]->network_time_epoch(), epoch) << "jump " << jump;
        uint64_t took = net.converge(BOARDS, 50, 2'000);
        std::cout << "jump " << jump << " ms: every board within 50 ms after " << took << " ms\n";
        net.run(3'000);
        ASSERT_EQ(net.epochs(), all_epochs(5, epoch)) << "jump " << jump;
    }
    net.run(20'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the jump series"));
    ASSERT_NO_FATAL_FAILURE(assert_senders_ordered(net, "jump series"));
}

/// RF leads the AV bay from its GPS (station out of reach). A GPS fix that
/// jumps (a wrong cold-start fix corrected, either way) steps RF and FC
/// follows within two exchanges. When the station is heard again, its better
/// priority (50 vs RF's 70) wins deterministically, and RF and FC re-anchor
/// onto the station's time base whatever the two clocks' epochs were.
TEST(TimesyncStepEpoch, gps_source_jumps_and_station_authority_on_merge) {
    TimeSyncConfig rf_cfg = board();
    rf_cfg.role = TimeSyncRole::Source;
    rf_cfg.priority = 70;
    Net net({{"GS", station()}, {"RF", rf_cfg}, {"FC", board()}}, 31);
    size_t radio = net.link(0, 1, LinkSpec{45, 0.2});
    net.link(1, 2, CAN);
    net.links[radio].up = false;
    net.station_sets(UTC + net.mono());
    auto gps = [](const Net& n, int64_t off) {
        unwrap(n.nodes[1]->try_set_local_network_time(PartialNetworkTime::from_unix_ms(
                   static_cast<uint64_t>(static_cast<int64_t>(UTC) + static_cast<int64_t>(n.mono()) + off))),
               "gps");
    };
    gps(net, 0);
    auto fc_off = [](const Net& n) {
        return static_cast<int64_t>(n.nodes[2]->network_time_ms().value()) -
               static_cast<int64_t>(n.nodes[1]->network_time_ms().value());
    };
    net.run(15'000);
    ASSERT_TRUE(unsigned_abs(fc_off(net)) <= 5) << "FC follows RF's GPS: " << fc_off(net);
    for (int64_t off : {2 * static_cast<int64_t>(HOUR), -(3 * static_cast<int64_t>(HOUR)), int64_t{4'000}, int64_t{0}}) {
        gps(net, off);
        uint64_t start = net.mono();
        while (unsigned_abs(fc_off(net)) > 50) {
            ASSERT_TRUE(net.mono() - start < 2'000)
                << "FC did not follow a GPS jump of " << off << " ms: " << fc_off(net);
            net.tick();
        }
        net.run(2'000);
    }
    uint16_t rf_epoch = net.nodes[1]->network_time_epoch();
    ASSERT_TRUE(rf_epoch >= 3) << "each GPS jump stepped RF: epoch " << rf_epoch;
    // The station returns: it outranks RF, which (and FC) follow it.
    net.links[radio].up = true;
    net.converge({1, 2}, 20, 20'000);
    net.run(20'000);
    for (size_t n : {size_t{1}, size_t{2}}) {
        auto st = net.nodes[n]->timesync_status().value();
        ASSERT_EQ(st.state, SyncState::Locked) << fmt_status(st);
        ASSERT_TRUE(!st.is_reference) << net.names[n] << " must follow the station";
        ASSERT_TRUE(unsigned_abs(net.offset_ms(n).value()) <= 5);
    }
    ASSERT_TRUE(net.nodes[0]->timesync_status().value().is_reference);
    auto epochs = net.epochs();
    bool same = true;
    for (uint16_t e : epochs) same = same && e == epochs[0];
    ASSERT_TRUE(same) << "epochs " << fmt_vec(epochs);
    ASSERT_NO_FATAL_FAILURE(assert_senders_ordered(net, "gps and merge"));
}

/// Two would-be sources: the GS (priority 50) and an RRLS (60), each with its
/// own host clock 400 ms apart, both reaching RF. The GS leads; the RRLS
/// follows it. When the GS goes silent the RRLS takes over without any
/// follower stepping; when the GS returns it leads again, again without steps.
TEST(TimesyncStepEpoch, two_sources_have_a_deterministic_authority_and_hand_over_without_steps) {
    TimeSyncConfig rrls_cfg = board();
    rrls_cfg.role = TimeSyncRole::Source;
    rrls_cfg.priority = 60;
    Net net(
        {
            {"GS", station()},
            {"RRLS", rrls_cfg},
            {"RF", board()},
            {"FC", board()},
        },
        41);
    size_t gs_radio = net.link(0, 2, LinkSpec{45, 0.1});
    net.link(1, 2, LinkSpec{45, 0.1});
    net.link(2, 3, CAN);
    net.station_sets(UTC + net.mono());
    unwrap(net.nodes[1]->try_set_local_network_time(PartialNetworkTime::from_unix_ms(UTC + net.mono() + 400)));
    net.converge({1, 2, 3}, 10, 30'000);
    net.run(20'000);
    auto rf = net.nodes[2]->timesync_status().value();
    ASSERT_TRUE(!rf.is_reference);
    ASSERT_TRUE(net.nodes[0]->timesync_status().value().is_reference) << "the GS leads";
    ASSERT_TRUE(!net.nodes[1]->timesync_status().value().is_reference) << "the RRLS follows the GS";
    ASSERT_TRUE(unsigned_abs(net.offset_ms(1).value()) <= 10) << "RRLS follows: " << fmt_opt(net.offset_ms(1));
    auto steps = [](const Net& n) {
        return std::array<uint32_t, 2>{n.nodes[2]->timesync_status().value().steps,
                                       n.nodes[3]->timesync_status().value().steps};
    };
    auto before = steps(net);
    auto epochs_before = net.epochs();
    // GS silent: the RRLS takes over after the source timeout.
    net.links[gs_radio].up = false;
    net.run(20'000);
    ASSERT_TRUE(net.nodes[1]->timesync_status().value().is_reference) << "the RRLS leads during the outage";
    ASSERT_EQ(steps(net), before) << "no follower stepped at the hand-over";
    for (size_t n : {size_t{2}, size_t{3}}) {
        ASSERT_EQ(net.nodes[n]->timesync_status().value().state, SyncState::Locked);
    }
    // GS back: it leads again.
    net.links[gs_radio].up = true;
    net.run(20'000);
    ASSERT_TRUE(net.nodes[0]->timesync_status().value().is_reference);
    ASSERT_TRUE(!net.nodes[1]->timesync_status().value().is_reference);
    ASSERT_EQ(steps(net), before) << "no follower stepped when the GS returned";
    ASSERT_EQ(net.epochs(), epochs_before);
    for (size_t n : {size_t{1}, size_t{2}, size_t{3}}) {
        ASSERT_TRUE(unsigned_abs(net.offset_ms(n).value()) <= 10)
            << net.names[n] << ": " << fmt_opt(net.offset_ms(n));
    }
}

/// A board restarts (no time, epoch 0) after the network stepped twice, and a
/// node joins late: both adopt the network's epoch and time within seconds.
TEST(TimesyncStepEpoch, board_restart_and_late_joiner_adopt_the_network_epoch) {
    Net net = synced_on_stale_station(0.3, 51);
    net.station_sets(UTC + net.mono());
    net.converge(BOARDS, 20, 5'000);
    net.station_sets(net.nodes[GS]->network_time_ms().value() - 4 * HOUR);
    net.converge(BOARDS, 20, 5'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 2));
    net.restart(AB);
    ASSERT_EQ(net.nodes[AB]->network_time_epoch(), 0);
    net.converge({AB}, 20, 5'000);
    net.restart(FC);
    net.converge({FC}, 20, 10'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 2));
    // A late joiner behind the gateway.
    size_t late = net.nodes.size();
    net.names.push_back("LATE");
    net.cfgs.push_back(board());
    auto r = router("LATE", board(), net.now);
    net.nodes.push_back(r);
    net.link(GW, late, CAN);
    net.converge({late}, 20, 5'000);
    net.run(10'000);
    ASSERT_EQ(net.nodes[late]->network_time_epoch(), 2);
    ASSERT_EQ(net.nodes[late]->timesync_status().value().state, SyncState::Locked);
}

/// A step through the RF relay hop over a radio with ~45 ms air packets and
/// 0%, 25% and 50% loss: RF and FC (behind RF) follow within seconds, and stay
/// locked afterwards.
TEST(TimesyncStepEpoch, relay_hop_over_a_lossy_radio_follows_steps) {
    const std::array<std::pair<double, uint64_t>, 3> cases{{{0.0, 2'000}, {0.25, 6'000}, {0.5, 20'000}}};
    for (auto [loss, limit_ms] : cases) {
        const std::string loss_s = fmt_f64(loss);
        Net net({{"GS", station()}, {"RF", board()}, {"FC", board()}}, 61);
        net.link(0, 1, LinkSpec{45, loss});
        net.link(1, 2, CAN);
        net.station_sets(UTC + net.mono() - FIELD_OFFSET);
        net.converge({1, 2}, 5, 60'000);
        net.run(20'000);
        for (int64_t jump : {static_cast<int64_t>(FIELD_OFFSET), -(4 * static_cast<int64_t>(HOUR))}) {
            auto target = static_cast<uint64_t>(static_cast<int64_t>(net.nodes[0]->network_time_ms().value()) + jump);
            net.station_sets(target);
            uint64_t took = net.converge({1, 2}, 50, limit_ms);
            std::cout << "loss " << loss_s << ": " << jump << " ms step followed through the relay within 50 ms after "
                      << took << " ms\n";
            // Afterwards every reading stays within 50 ms and inside the
            // node's own reported error bound; below 50% loss both lock.
            for (int k = 0; k < 20; ++k) {
                net.run(1'000);
                for (size_t n : {size_t{1}, size_t{2}}) {
                    auto st = net.nodes[n]->timesync_status().value();
                    uint64_t off = unsigned_abs(net.offset_ms(n).value());
                    ASSERT_TRUE(off <= 50) << "loss " << loss_s << ": " << net.names[n] << " off by " << off << " ms";
                    ASSERT_TRUE(off * 1'000'000 <= saturating_add(st.error_bound_ns, 1'000'000))
                        << "loss " << loss_s << ": bound dishonest " << fmt_status(st) << " off " << off;
                    ASSERT_EQ(st.epoch, net.nodes[0]->network_time_epoch());
                }
            }
            if (loss < 0.5) {
                for (size_t n : {size_t{1}, size_t{2}}) {
                    auto st = net.nodes[n]->timesync_status().value();
                    ASSERT_EQ(st.state, SyncState::Locked) << "loss " << loss_s << ": " << fmt_status(st);
                    ASSERT_TRUE(unsigned_abs(net.offset_ms(n).value()) <= 5) << "loss " << loss_s;
                }
            }
        }
        ASSERT_NO_FATAL_FAILURE(assert_senders_ordered(net, "relay loss " + loss_s));
    }
}

/// Repeated steps in quick succession (2 s apart, alternating directions,
/// 1.5 s to 3 h): the network ends in one epoch, locked together, and no node
/// ever sent a stamp that orders before an earlier one of its own.
TEST(TimesyncStepEpoch, repeated_steps_settle_in_one_epoch_with_ordered_stamps) {
    Net net = synced_on_stale_station(0.2, 71);
    const auto h = static_cast<int64_t>(HOUR);
    for (int64_t jump : {int64_t{1'500}, -3 * h, 2 * h, int64_t{-5'000}, 3 * h, int64_t{-1'200}}) {
        auto target = static_cast<uint64_t>(static_cast<int64_t>(net.nodes[GS]->network_time_ms().value()) + jump);
        net.station_sets(target);
        net.run(2'000);
    }
    net.converge(BOARDS, 20, 10'000);
    net.run(30'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after repeated steps"));
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 6);
    ASSERT_NO_FATAL_FAILURE(assert_senders_ordered(net, "repeated steps"));
}

/// A command sequence in progress (one GS command every 100 ms, each judged by
/// the receiving boards with a 5 s / 1 s validity window as AB judges an AUX
/// QD) while the station steps 4 h back and then 3 h 49 min forward: no
/// command is refused, before, during or after either step; a copy of a
/// pre-step command delivered 6 s later is refused.
TEST(TimesyncStepEpoch, command_windows_hold_through_steps_during_an_active_sequence) {
    Net net = synced_on_stale_station(0.0, 81);
    std::vector<std::string> refused;
    std::vector<std::tuple<uint64_t, uint16_t, uint64_t>> late_copies;
    for (uint64_t i = 0; i < 200; ++i) {
        if (i == 50) {
            net.station_sets(net.nodes[GS]->network_time_ms().value() - 4 * HOUR);
        }
        if (i == 120) {
            net.station_sets(net.nodes[GS]->network_time_ms().value() + FIELD_OFFSET);
        }
        auto [ts, epoch] = net.nodes[GS]->network_time_ms_with_epoch().value();
        if (i == 45 || i == 115) {
            late_copies.emplace_back(i, epoch, ts);
        }
        net.run(30);  // transit through the gateway
        for (size_t n : {GW, AB, RF, FC}) {
            if (!net.nodes[n]->network_stamp_is_fresh(epoch, ts, 5'000, 1'000)) {
                refused.push_back("(" + std::to_string(i) + ", \"" + net.names[n] + "\", " +
                                  fmt_age(net.nodes[n]->network_stamp_age_ms(epoch, ts)) + ")");
            }
        }
        net.run(70);
    }
    std::string refused_s = "[";
    for (size_t k = 0; k < refused.size(); ++k) refused_s += (k ? ", " : "") + refused[k];
    refused_s += "]";
    ASSERT_TRUE(refused.empty()) << "refused commands: " << refused_s;
    net.run(6'000);
    for (auto [i, epoch, ts] : late_copies) {
        for (size_t n : {AB, FC}) {
            ASSERT_TRUE(!net.nodes[n]->network_stamp_is_fresh(epoch, ts, 5'000, 1'000))
                << net.names[n] << ": a copy of command " << i << " delivered seconds after a step passed: "
                << fmt_age(net.nodes[n]->network_stamp_age_ms(epoch, ts));
        }
    }
}

/// The step policy. Inhibited (flight), a 4 h correction is slewed; when
/// steps are allowed again the next local-source update steps. A station
/// restarted while steps are inhibited, with a host clock 10 s off the
/// network's, joins the network's time base: no follower steps; once steps
/// are allowed its host time steps the network as usual.
TEST(TimesyncStepEpoch, step_policy_inhibited_then_allowed_and_a_restarted_station_joins_in_flight) {
    Net net = synced_on_stale_station(0.1, 91);
    net.station_sets(UTC + net.mono());
    net.converge(BOARDS, 20, 5'000);
    net.run(10'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 1));
    net.nodes[GS]->set_timesync_steps_allowed(false);
    net.station_sets(net.nodes[GS]->network_time_ms().value() + 4 * HOUR);
    net.run(5'000);
    ASSERT_EQ(net.epochs(), all_epochs(5, 1)) << "inhibited: no step";
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "slewing in flight"));
    net.nodes[GS]->set_timesync_steps_allowed(true);
    // The host refresh feeds the same (still 4 h away) time: now it steps.
    net.station_sets(net.nodes[GS]->network_time_ms().value() + 4 * HOUR);
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 2);
    net.converge(BOARDS, 20, 5'000);
    net.run(10'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "stepped once allowed"));

    auto steps = [](const Net& n) {
        std::array<uint32_t, 4> out{};
        for (size_t k = 0; k < BOARDS.size(); ++k) out[k] = n.nodes[BOARDS[k]]->timesync_status().value().steps;
        return out;
    };
    auto before = steps(net);
    uint64_t network_now = net.nodes[GW]->network_time_ms().value();
    net.restart(GS);
    net.nodes[GS]->set_timesync_steps_allowed(false);
    net.station_sets(network_now + 10'000);
    net.run(5'000);
    auto st = net.nodes[GS]->timesync_status().value();
    ASSERT_EQ(st.epoch, 2) << "joined the network's epoch: " << fmt_status(st);
    ASSERT_EQ(st.last_step.value().reason, TimeSyncStepReason::Joined);
    ASSERT_EQ(steps(net), before) << "no follower stepped for the restarted station";
    net.converge(BOARDS, 20, 5'000);
    net.run(10'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the station joined"));
    net.nodes[GS]->set_timesync_steps_allowed(true);
    uint64_t host = net.nodes[GS]->network_time_ms().value() + 10'000;
    net.station_sets(host);
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 3);
    net.converge(BOARDS, 20, 5'000);
    net.run(10'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the station's host time stepped the network"));
}

/// Every node restarts at once (a whole-stack power cycle). The actuator
/// persisted a replay floor stamped in epoch 3 and raises its epoch to it at
/// boot: the network settles in an epoch at or above 3, so the station's next
/// command orders after the floor, while the floor still refuses anything
/// stamped before it.
TEST(TimesyncStepEpoch, a_persisted_epoch_raises_the_network_after_a_whole_stack_restart) {
    Net net = synced_on_stale_station(0.0, 101);
    for (int k = 0; k < 3; ++k) {
        net.station_sets(net.nodes[GS]->network_time_ms().value() + 2 * HOUR);
        net.converge(BOARDS, 20, 5'000);
    }
    auto with_epoch = net.nodes[GS]->network_time_ms_with_epoch().value();
    std::pair<uint16_t, uint64_t> floor{with_epoch.second, with_epoch.first};
    ASSERT_EQ(floor.first, 3);
    for (size_t n = 0; n < net.nodes.size(); ++n) {
        net.restart(n);
    }
    ASSERT_EQ(net.nodes[AB]->raise_network_time_epoch(floor.first), 3);
    // The station's host clock is earlier than the floor's stamp.
    net.station_sets(floor.second - HOUR);
    net.converge(BOARDS, 20, 10'000);
    net.run(20'000);
    ASSERT_NO_FATAL_FAILURE(assert_locked_together(net, "after the whole-stack restart"));
    auto [ms, epoch] = net.nodes[GS]->network_time_ms_with_epoch().value();
    ASSERT_TRUE(epoch >= 3) << "network epoch " << epoch;
    ASSERT_TRUE(timesync::compare_network_stamps({epoch, ms}, floor) == std::strong_ordering::greater);
    ASSERT_TRUE(timesync::compare_network_stamps({floor.first, floor.second - 1}, floor) == std::strong_ordering::less);
}

/// Freshness verdicts and packet identity across epochs.
TEST(TimesyncStepEpoch, stamp_freshness_verdicts_and_identity_across_epochs) {
    ASSERT_TRUE(NetworkStampAge::Age(0).is_fresh(5'000, 1'000));
    ASSERT_TRUE(NetworkStampAge::Age(5'000).is_fresh(5'000, 1'000));
    ASSERT_TRUE(!NetworkStampAge::Age(5'001).is_fresh(5'000, 1'000));
    ASSERT_TRUE(NetworkStampAge::Age(-1'000).is_fresh(5'000, 1'000));
    ASSERT_TRUE(!NetworkStampAge::Age(-1'001).is_fresh(5'000, 1'000));
    ASSERT_TRUE(NetworkStampAge::NewerEpoch(0).is_fresh(5'000, 0));
    ASSERT_TRUE(!NetworkStampAge::NewerEpoch(5'001).is_fresh(5'000, 0));
    ASSERT_TRUE(!NetworkStampAge::OlderEpoch().is_fresh(UINT64_MAX, UINT64_MAX));
    ASSERT_TRUE(!NetworkStampAge::NoTime().is_fresh(UINT64_MAX, UINT64_MAX));
    // The same stamp and nonce in another epoch is another packet: receipt
    // dedupe never mistakes a post-step packet for a pre-step one.
    auto [ty, ep] = flight_state();
    Packet a = unwrap(Packet::new_with_nonce(ty, std::span<const DataEndpoint>(&ep, 1), "GS", UTC, 7, one_byte(1)));
    Packet b = a.with_time_epoch(1);
    ASSERT_NE(a.packet_id(), b.packet_id());
    ASSERT_EQ(a.packet_id(), a.with_time_epoch(0).packet_id());
}

/// A board that cannot sync at all (its only source is gone before it ever
/// got time) still judges station commands from the stamps it hears: a fresh
/// command passes, a stale one and one from before a step it never followed
/// do not, and a newer epoch re-anchors the estimate (a step back included).
TEST(TimesyncStepEpoch, a_board_that_cannot_sync_judges_commands_from_heard_stamps) {
    auto [ty, ep] = flight_state();
    auto now = std::make_shared<std::atomic<uint64_t>>(10'000);
    auto board_router = router("LONELY", TimeSyncConfig{}, now);
    RouterSideId side = board_router->add_side_packed("gs", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_EQ(board_router->network_stamp_age_ms(0, UTC), NetworkStampAge::NoTime());
    DataType ty_ = ty;
    DataEndpoint ep_ = ep;
    auto hear = [&](uint16_t epoch, uint64_t ms) {
        Packet pkt = unwrap(Packet::make(ty_, std::span<const DataEndpoint>(&ep_, 1), "GS", ms, one_byte(1)))
                         .with_time_epoch(epoch);
        unwrap(board_router->rx_packed_from_side(wire_format::pack_packet(pkt), side), "rx_packed_from_side");
        (void)board_router->drain_queues_with_timeout(0);
    };
    hear(2, UTC);
    {
        auto ms = board_router->network_time_ms();
        ASSERT_TRUE(!ms || *ms < timesync::TIMESYNC_UTC_FLOOR_MS);
    }
    now->fetch_add(3'000, std::memory_order_seq_cst);
    ASSERT_EQ(board_router->network_stamp_age_ms(2, UTC + 2'500), NetworkStampAge::Age(500));
    ASSERT_TRUE(board_router->network_stamp_is_fresh(2, UTC + 2'500, 15'000, 1'000));
    ASSERT_TRUE(!board_router->network_stamp_is_fresh(2, UTC - 20'000, 15'000, 1'000));
    ASSERT_EQ(board_router->network_stamp_age_ms(1, UTC), NetworkStampAge::OlderEpoch());
    // A step back four hours in epoch 3 re-anchors the estimate.
    hear(3, UTC - 4 * HOUR);
    ASSERT_TRUE(board_router->network_stamp_is_fresh(3, UTC - 4 * HOUR, 15'000, 1'000));
    ASSERT_TRUE(!board_router->network_stamp_is_fresh(2, UTC + 3'000, 15'000, 1'000));
    // An older-epoch packet never moves it back.
    hear(2, UTC + 10'000);
    ASSERT_TRUE(board_router->network_stamp_is_fresh(3, UTC - 4 * HOUR, 15'000, 1'000));
}

/// Epoch 0 can be stated explicitly: a packet built with a stamp saved before
/// the network's first step keeps epoch 0 when sent after it, while a packet
/// whose epoch was never stated is stamped with the router's current epoch.
TEST(TimesyncStepEpoch, a_stated_epoch_zero_is_kept_and_an_unstated_one_is_filled_in) {
    auto [ty, ep] = flight_state();
    Net net = [] {
        Net n = synced_on_stale_station(0.0, 111);
        n.station_sets(UTC + n.mono());
        n.converge(BOARDS, 20, 5'000);
        return n;
    }();
    ASSERT_EQ(net.nodes[GS]->network_time_epoch(), 1);
    auto sent = [&](Packet pkt) -> std::optional<uint16_t> {
        net.nodes[GS]->stamp_origin_epoch(pkt);
        auto back = wire_format::unpack_packet(wire_format::pack_packet(pkt));
        if (back.is_err()) return std::nullopt;
        return back.value().time_epoch();
    };
    Packet base = unwrap(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "GS", UTC, one_byte(1)));
    ASSERT_TRUE(!base.time_epoch_stated());
    ASSERT_EQ(sent(base), std::optional<uint16_t>(1)) << "unstated: the router's epoch";
    Packet stated = base.with_time_epoch(0);
    ASSERT_TRUE(stated.time_epoch_stated());
    ASSERT_TRUE(stated == base) << "stating the epoch is not part of equality";
    ASSERT_EQ(sent(stated), std::optional<uint16_t>(0)) << "stated 0 is kept";
}

/// A board's time sync response is its largest time sync frame (four 64-bit
/// words). Board CAN fragments carry 55 bytes, so the canonical frame must
/// stay within 55 bytes once the network has stepped (the epoch rides in the
/// frame): an epoch-only contract costs two bytes below epoch 128 and time
/// sync nonces at most two. Receipt IDs stay distinct.
TEST(TimesyncStepEpoch, a_time_sync_response_fits_one_board_can_fragment_after_steps) {
    sedsnet::test::ensure_common_test_schema();
    auto now = std::make_shared<std::atomic<uint64_t>>(60'000);
    auto gw = router("GATEWAY", board(), now);
    const std::array<uint64_t, 4> words{UINT64_MAX >> 1, UINT64_MAX >> 2, UINT64_MAX >> 3, UINT64_MAX >> 4};
    std::set<uint64_t> ids;
    for (uint16_t epoch : {uint16_t{0}, uint16_t{1}, uint16_t{2}, uint16_t{63}, uint16_t{127}}) {
        for (uint64_t seq = 0; seq < 64; ++seq) {
            auto w = words;
            w[0] ^= seq;
            Packet pkt = unwrap(gw->timesync_packet(DataType::TIME_SYNC_RESPONSE, w, UTC + 3 * HOUR, epoch));
            ASSERT_TRUE(pkt.nonce() >= 128 && pkt.nonce() <= 16'383);
            auto frame = wire_format::pack_packet(pkt);
            ASSERT_TRUE(frame.size() <= 55) << "epoch " << epoch << ": " << frame.size() << " bytes";
            Packet back = unwrap(wire_format::unpack_packet(frame));
            ASSERT_EQ(back.time_epoch(), epoch);
            ASSERT_TRUE(ids.insert(back.packet_id()).second) << "receipt IDs stay distinct";
        }
    }
    // One byte more from epoch 128 on.
    Packet pkt = unwrap(gw->timesync_packet(DataType::TIME_SYNC_RESPONSE, words, UTC + 3 * HOUR, 128));
    ASSERT_TRUE(wire_format::pack_packet(pkt).size() <= 56);
}

}  // namespace sedsnet::test::timesync_step_epoch
