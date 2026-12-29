// Port of upstream src/tests/actual_bootstrap_arbitration.rs:
// diagnostic-only actual Router scheduler; the physical model is declared,
// not a modem emulator.
//
// Upstream builds a serde_json result (and optionally writes it to
// `ROUTER_MODEL_TRACE_DIR`); here the result is a struct holding the fields
// the assertions read, and the trace file / stderr summary are not ported.
// The two binary fixtures are upstream's src/tests/*.bin, copied unmodified
// to tests/router/data.
#include <deque>

#include "../unit/side_transport_test_support.hpp"
#include "routing_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::PackedWriteLease;
using router::RouterItem;
using router::RouterTxItem;

std::string router_data(const char* name) {
    return std::string(SEDSNET_TEST_FIXTURES) + "/../router/data/" + name;
}

int32_t diagnostic_turn_credit(const router::RouterInner& state) {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    return state.latest_turn_credit;
#else
    (void)state;
    return 0;
#endif
}

struct PendingWrite {
    PackedWriteLease lease;
    bool control;
    uint64_t admitted;
};

/// A chunk frame's (transfer, index, total), else none (`identity`).
using ChunkIdentity = std::optional<std::tuple<uint32_t, uint16_t, uint16_t>>;

ChunkIdentity identity(std::span<const uint8_t> raw) {
    if (auto parsed = test::test_parse_chunk_frame(raw)) {
        return std::make_tuple(std::get<0>(*parsed), std::get<1>(*parsed), std::get<2>(*parsed));
    }
    return std::nullopt;
}

struct Physical {
    std::deque<PendingWrite> queued;
    std::optional<std::pair<PendingWrite, uint64_t>> active;
    size_t ordinary = 0;
    size_t control = 0;
    size_t high_ordinary = 0;
    size_t high_control = 0;
    uint64_t ready_ms = 0;
    size_t accepted = 0;
    size_t refused = 0;
    /// Identities of the drained physical writes, in drain order.
    std::vector<ChunkIdentity> drained;
};

std::pair<DataType, DataEndpoint> schema(const char* name, MessageClass cls, uint8_t priority) {
    const DataEndpoint ep = config::register_endpoint(name, false).value();
    const DataType ty = config::register_data_type(name, MessageElement::Dynamic(MessageDataType::UInt8, cls),
                                                   std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, priority)
                            .value();
    return {ty, ep};
}

struct ModelResult {
    bool source_gate = false;
    bool control_gate = false;
    bool catalogs_once = false;
    int32_t max_idle_credit = 0;
    std::array<size_t, 2> source_offers{};
    std::array<std::optional<uint64_t>, 2> source_max_age;
    std::array<std::optional<uint64_t>, 2> source_max_gap;
    std::vector<ChunkIdentity> drained;
};

ModelResult model_profile(uint64_t period, bool latest_enabled, uint64_t data_start) {
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"),
                                         router::make_fn_clock([now]() { return now->load(); }));
    auto physical = std::make_shared<std::mutex>();
    auto pipe = std::make_shared<Physical>();
    auto armed = std::make_shared<std::atomic<bool>>(false);
    const RouterSideOptions opts = RouterSideOptions{}.with_small_packet_transport(80);
    auto added = router->add_side_packed_leased_with_priority_and_options(
        "radio",
        [physical, pipe, now, armed](PackedWriteLease lease, uint8_t priority) -> Result<void> {
            if (!armed->load()) return Err(TelemetryError::Io("side tx busy"));
            const std::span<const uint8_t> raw = lease.bytes();
            const size_t length = raw.size();
            const uint64_t at = now->load();
            bool control = priority >= 200 && priority != 254 && !side_transport::side_frame_kind(raw).has_value();
            if (control) {
                auto info = wire_format::peek_frame_info(raw);
                if (info.is_ok() && discovery::is_discovery_type(info->envelope.ty)) control = false;
            }
            std::lock_guard<std::mutex> lock(*physical);
            Physical& p = *pipe;
            const bool allowed = control ? p.control + length <= 2048 : p.ordinary + length <= 256;
            if (!allowed) {
                p.refused += 1;
                return Err(TelemetryError::Io("side tx busy"));
            }
            if (control) {
                p.control += length;
                p.high_control = std::max(p.high_control, p.control);
            } else {
                p.ordinary += length;
                p.high_ordinary = std::max(p.high_ordinary, p.ordinary);
            }
            p.accepted += 1;
            p.queued.push_back(PendingWrite{std::move(lease), control, at});
            EXPECT_TRUE(p.queued.back().lease.admit().is_ok());
            return Ok();
        },
        opts, router::RetryTrackerLimits{});
    EXPECT_TRUE(added.is_ok());
    const RouterSideId side = added.value().first;
    const RouterSideId fill = router->add_side_packed("fill-source", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    // Configure shared-bus dictionary context before measurement, while the
    // callback refuses ALL output. No accepted physical bytes are cleared by
    // this setup.
    for (const char* sender : {"RF", "PB", "FC"}) {
        const DataEndpoint eps[] = {DataEndpoint::TELEMETRY_ERROR};
        auto announce = discovery::build_discovery_announce(sender, 0, eps).value();
        EXPECT_TRUE(router->learn_discovery_packet(announce, side, true).is_ok());
    }
    router->clear_tx_queue();
    {
        std::lock_guard<std::mutex> lock(*physical);
        EXPECT_EQ(pipe->accepted, 0u);
    }
    {
        auto st = router->state.lock();
        EXPECT_TRUE(router->side_has_multiple_announcers_locked(*st, side, 0));
    }
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
    if (latest_enabled) EXPECT_TRUE(router->set_latest_value_side(side).is_ok());
#else
    EXPECT_FALSE(latest_enabled);
#endif
    armed->store(true);
    const std::string gs_file = test::read_file(router_data("captured-local-gs.bin"));
    const std::string gw_file = test::read_file(router_data("gateway-catalog-original.bin"));
    const std::vector<uint8_t> gs_raw(gs_file.begin(), gs_file.end());
    const std::vector<uint8_t> gw_raw(gw_file.begin(), gw_file.end());
    const Packet gs = wire_format::unpack_packet(gs_raw).value();
    const Packet gw = wire_format::unpack_packet(gw_raw).value();
    EXPECT_EQ(gs.packet_id(), 5077784926204178393ull);
    EXPECT_EQ(gw.packet_id(), 17396325380979447247ull);
    EXPECT_EQ(to_vec(wire_format::pack_packet(gs)), gs_raw);
    EXPECT_EQ(to_vec(wire_format::pack_packet(gw)), gw_raw);
    const std::array<std::pair<uint64_t, std::vector<uint8_t>>, 2> expected{
        std::make_pair(gs.packet_id(), gs_raw), std::make_pair(gw.packet_id(), gw_raw)};
    const std::array<std::pair<DataType, DataEndpoint>, 2> flows{schema("DIAG_BOOTSTRAP_FLOW_A", MessageClass::Data, 0),
                                                                 schema("DIAG_BOOTSTRAP_FLOW_B", MessageClass::Data, 0)};
    const auto command = schema("DIAG_BOOTSTRAP_CONTROL", MessageClass::Data, 255);
    auto receiver = Router::new_with_clock(RouterConfig::make({}).with_sender("RECEIVER"),
                                           router::make_fn_clock([now]() { return now->load(); }));
    const RouterSideId input =
        receiver->add_side_packed_with_options("radio", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    std::vector<std::tuple<uint64_t, uint64_t, std::vector<uint8_t>>> received_catalogs;
    std::array<std::vector<std::pair<uint64_t, uint64_t>>, 2> reports;
    std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> controls;
    std::vector<std::pair<uint64_t, uint64_t>> control_offers;
    ModelResult result;
    auto emit = [&](std::optional<RouterSideId> src, Packet packet) {
        EXPECT_TRUE(router
                        ->emit_internal_tx(RouterTxItem::ToSide{src, side, RouterItem::from_packet(std::move(packet))},
                                           true, true)
                        .is_ok());
    };
    for (uint64_t ms = 0; ms <= 60'000; ++ms) {
        now->store(ms);
        if (ms == 0) emit(std::nullopt, gs);
        if (ms == 2287) emit(fill, gw);
        if (ms % 1000 == 0) {
            for (const char* sender : {"RF", "PB", "FC"}) {
                auto a = discovery::build_discovery_announce(sender, ms, {}).value();
                EXPECT_TRUE(router->refresh_known_discovery_liveness(a, side).is_ok());
            }
        }
        if (ms >= data_start && ms % period == 0) {
            for (size_t i = 0; i < 2; ++i) {
                result.source_offers[i] += 1;
                const auto [ty, ep] = flows[i];
                std::vector<uint8_t> payload(i == 0 ? 12 : 24, static_cast<uint8_t>(i));
                Packet packet = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "FC", ms,
                                             sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
                                    .value();
                if (latest_enabled) {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
                    EXPECT_TRUE(router->queue_latest_egress(side, fill, RouterItem::from_packet(packet)).is_ok());
#endif
                } else {
                    emit(fill, std::move(packet));
                }
            }
        }
        if (ms % 2000 == 0) {
            const uint8_t one[] = {1};
            Packet packet = Packet::make(command.first, std::span<const DataEndpoint>(&command.second, 1), "GS", ms,
                                         sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(one, 1)))
                                .value();
            control_offers.emplace_back(ms, packet.packet_id());
            emit(std::nullopt, std::move(packet));
        }
        EXPECT_TRUE(router->dispatch_tx_queue_with_timeout(0).is_ok());
        std::optional<std::vector<uint8_t>> completed;
        {
            std::lock_guard<std::mutex> lock(*physical);
            Physical& p = *pipe;
            if (p.active && ms >= p.active->second) {
                PendingWrite w = std::move(p.active->first);
                p.active.reset();
                const size_t len = w.lease.bytes().size();
                EXPECT_TRUE(w.lease.report_drained().is_ok());
                if (w.control) {
                    p.control -= len;
                } else {
                    p.ordinary -= len;
                }
                p.drained.push_back(identity(w.lease.bytes()));
                completed = to_vec(w.lease.bytes());
            }
        }
        if (completed) {
            auto decoded = receiver->decode_side_transport_frame(input, *completed);
            EXPECT_TRUE(decoded.is_ok());
            if (decoded.is_ok() && decoded.value()) {
                const std::span<const uint8_t> raw(*decoded.value());
                const Packet packet = wire_format::unpack_packet(raw).value();
                if (packet.data_type() == DataType::DISCOVERY_SCHEMA) {
                    received_catalogs.emplace_back(ms, packet.packet_id(), to_vec(raw));
                }
                for (size_t i = 0; i < 2; ++i) {
                    if (packet.data_type() == flows[i].first) reports[i].emplace_back(ms, packet.timestamp());
                }
                if (packet.data_type() == command.first) controls.emplace_back(ms, packet.timestamp(), packet.packet_id());
            }
        }
        {
            std::lock_guard<std::mutex> lock(*physical);
            Physical& p = *pipe;
            if (!p.active && ms >= p.ready_ms && !p.queued.empty()) {
                size_t index = 0;
                for (size_t i = 0; i < p.queued.size(); ++i) {
                    if (p.queued[i].control) {
                        index = i;
                        break;
                    }
                }
                PendingWrite w = std::move(p.queued[index]);
                p.queued.erase(p.queued.begin() + static_cast<std::ptrdiff_t>(index));
                EXPECT_EQ(w.lease.try_start(), router::WriteStart::Ready);
                const size_t len = w.lease.bytes().size();
                const uint64_t uart_ms = std::max<uint64_t>(((len + 12) * 10'000 + 115'200 - 1) / 115'200, 1);
                const uint64_t charged = len + 28;
                const uint64_t airtime = (charged * 1000 + 480 - 1) / 480;
                p.ready_ms = ms + std::max<uint64_t>(airtime, 55);
                p.active.emplace(std::move(w), ms + uart_ms);
            }
        }
        auto st = router->state.lock();
        if (ms < data_start) result.max_idle_credit = std::max(result.max_idle_credit, diagnostic_turn_credit(*st));
    }
    std::lock_guard<std::mutex> lock(*physical);
    const Physical& p = *pipe;
    EXPECT_TRUE(p.high_ordinary <= 256 && p.high_control <= 2048);
    for (const auto& [at, id, raw] : received_catalogs) {
        (void)at;
        const std::pair<uint64_t, std::vector<uint8_t>>* original = nullptr;
        for (const auto& e : expected) {
            if (e.first == id) original = &e;
        }
        EXPECT_NE(original, nullptr) << "no regenerated catalog";
        if (original != nullptr) EXPECT_EQ(original->second, raw);
    }
    for (size_t i = 0; i < 2; ++i) {
        for (const auto& [at, src] : reports[i]) {
            result.source_max_age[i] = std::max(result.source_max_age[i].value_or(0), at - src);
        }
        for (size_t k = 1; k < reports[i].size(); ++k) {
            result.source_max_gap[i] =
                std::max(result.source_max_gap[i].value_or(0), reports[i][k].first - reports[i][k - 1].first);
        }
    }
    std::optional<uint64_t> max_control;
    for (const auto& [at, src, id] : controls) {
        (void)id;
        max_control = std::max(max_control.value_or(0), at - src);
    }
    result.source_gate = true;
    for (const auto& r : reports) {
        bool ok = !r.empty() && r.front().first - data_start <= 1500;
        for (const auto& [at, src] : r) ok = ok && at - src <= 1500;
        for (size_t k = 1; k < r.size(); ++k) ok = ok && r[k].first - r[k - 1].first <= 1500;
        if (!r.empty()) {
            const auto [at, src] = r.back();
            ok = ok && at <= 60'000 && 60'000 - at <= 1500 && src <= 60'000 && 60'000 - src <= 1500;
        }
        result.source_gate = result.source_gate && ok;
    }
    // The last 60000 ms offer has not reached its 500 ms deadline at the
    // cutoff. Every matured offer is checked by immutable PacketID, not just a
    // count.
    std::vector<std::pair<uint64_t, uint64_t>> matured_controls;
    for (const auto& offer : control_offers) {
        if (offer.first + 500 <= 60'000) matured_controls.push_back(offer);
    }
    result.control_gate = matured_controls.size() == 30;
    for (const auto& [due, id] : matured_controls) {
        std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> matches;
        for (const auto& c : controls) {
            if (std::get<2>(c) == id) matches.push_back(c);
        }
        result.control_gate = result.control_gate && matches.size() == 1 && std::get<1>(matches[0]) == due &&
                              std::get<0>(matches[0]) - due <= 500;
    }
    result.control_gate = result.control_gate && max_control.has_value() && *max_control <= 500;
    result.catalogs_once = received_catalogs.size() == expected.size();
    for (const auto& [id, raw] : expected) {
        (void)raw;
        size_t count = 0;
        for (const auto& c : received_catalogs) count += std::get<1>(c) == id ? 1 : 0;
        result.catalogs_once = result.catalogs_once && count == 1;
    }
    result.drained = p.drained;
    return result;
}

ModelResult model(uint64_t period, bool latest_enabled) { return model_profile(period, latest_enabled, 0); }

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
TEST(RoutingBootstrapArbitration, ActualTwoCatalogRouterUnderCapacity) { (void)model(1000, true); }

TEST(RoutingBootstrapArbitration, ActualTwoCatalogRouterFiveHzPressure) { (void)model(200, true); }
#endif

TEST(RoutingBootstrapArbitration, ActualHostQueueTwoCatalogRouterUnderCapacity) { (void)model(1000, false); }

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
void assert_multicatalog_service(uint64_t period) {
    const ModelResult result = model(period, true);
    EXPECT_TRUE(result.source_gate) << "independent latest source first-age/gap violated";
    EXPECT_TRUE(result.control_gate) << "control physical service violated";
    EXPECT_TRUE(result.catalogs_once) << "original immutable catalog owner incomplete";
}

TEST(RoutingBootstrapArbitration, RequiredMulticatalogServiceOneHz) { assert_multicatalog_service(1000); }

TEST(RoutingBootstrapArbitration, RequiredMulticatalogServiceFiveHzPressure) { assert_multicatalog_service(200); }

/// Drained chunk indexes, in drain order, and the chunk count of every
/// transfer.
std::map<uint64_t, std::pair<std::vector<uint64_t>, uint64_t>> drained_transfers(const ModelResult& result) {
    std::map<uint64_t, std::pair<std::vector<uint64_t>, uint64_t>> transfers;
    for (const auto& event : result.drained) {
        if (!event) continue;
        auto& entry = transfers[std::get<0>(*event)];
        entry.first.push_back(std::get<1>(*event));
        entry.second = std::get<2>(*event);
    }
    return transfers;
}

TEST(RoutingBootstrapArbitration, RequiredMulticatalogServiceIdleCreditThenSynchronousFiveHz) {
    const ModelResult result = model_profile(200, true, 10'000);
    EXPECT_EQ(static_cast<uint64_t>(result.max_idle_credit), 80 * static_cast<uint64_t>(router::MAX_PRIORITY_BURST))
        << "exercise actual saturated idle admission credit";
    EXPECT_TRUE(result.source_gate) << "idle-earned credit source first-age/intergap failure";
    EXPECT_TRUE(result.control_gate);
    EXPECT_TRUE(result.catalogs_once) << "idle-earned credits must preserve BOTH exact receiver owners";
    const auto transfers = drained_transfers(result);
    EXPECT_EQ(transfers.size(), 2u) << "both catalogs travel as chunked transfers";
    for (const auto& [transfer, entry] : transfers) {
        (void)transfer;
        const auto& indexes = entry.first;
        for (size_t k = 1; k < indexes.size(); ++k) {
            EXPECT_LT(indexes[k - 1], indexes[k])
                << "idle-credit burst caused avoidable 2s canonical assembly expiry/reset";
        }
    }
}

TEST(RoutingBootstrapArbitration, RequiredMulticatalogIdleBulkFinishesExactlyWithoutAssemblyExpiry) {
    const ModelResult result = model_profile(1000, true, 60'001);
    EXPECT_EQ(result.source_offers, (std::array<size_t, 2>{0, 0})) << "this is explicitly a no-data bulk scene";
    EXPECT_TRUE(result.catalogs_once);
    EXPECT_TRUE(result.control_gate);
    const auto transfers = drained_transfers(result);
    EXPECT_EQ(transfers.size(), 2u) << "both catalogs travel as chunked transfers";
    for (const auto& [transfer, entry] : transfers) {
        (void)transfer;
        std::vector<uint64_t> all;
        for (uint64_t i = 0; i < entry.second; ++i) all.push_back(i);
        EXPECT_EQ(entry.first, all) << "idle live catalogs must not restart/expire or lose accepted fragments";
    }
}
#endif

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
