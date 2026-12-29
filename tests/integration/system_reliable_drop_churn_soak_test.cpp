// Port of upstream tests/rust-system-test/reliable_drop_tests/churn_soak.rs:
// the multi-minute deterministic multinode churn soak (ignored by default
// upstream, so DISABLED_ here: run it explicitly with
// --gtest_also_run_disabled_tests --gtest_filter='*ComprehensiveMultinodeChurnSoak*').
#include "system_reliable_drop_soak_harness.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "crypto.hpp"
#include "timesync.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

namespace sedsnet::system_reliable_drop {
namespace {

using router::NetworkVariablePermissions;
using router::P2pMessage;
using router::P2pStreamEvent;
using router::P2pStreamEventKind;
using router::P2pStreamId;

/// `std::env::var(name).ok().and_then(|v| v.parse().ok())`.
template <class T>
std::optional<T> env_parse(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return std::nullopt;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    if (end == nullptr || *end != '\0' || value[0] == '-' || value[0] == '+') return std::nullopt;
    return static_cast<T>(parsed);
}

/// `core::str::from_utf8(payload).unwrap_or("<binary>")`.
std::string utf8_or_binary(std::span<const uint8_t> bytes) {
    size_t i = 0;
    while (i < bytes.size()) {
        const uint8_t b = bytes[i];
        size_t extra = 0;
        uint32_t cp = 0;
        if (b < 0x80) {
            i += 1;
            continue;
        } else if ((b & 0xE0) == 0xC0) {
            extra = 1;
            cp = b & 0x1F;
        } else if ((b & 0xF0) == 0xE0) {
            extra = 2;
            cp = b & 0x0F;
        } else if ((b & 0xF8) == 0xF0) {
            extra = 3;
            cp = b & 0x07;
        } else {
            return "<binary>";
        }
        if (i + extra >= bytes.size()) return "<binary>";
        for (size_t k = 1; k <= extra; ++k) {
            if ((bytes[i + k] & 0xC0) != 0x80) return "<binary>";
            cp = (cp << 6) | (bytes[i + k] & 0x3F);
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return "<binary>";
        }
        i += extra + 1;
    }
    return std::string(bytes.begin(), bytes.end());
}

/// `{:?}` of `P2pStreamEventKind`.
const char* kind_name(P2pStreamEventKind kind) {
    switch (kind) {
        case P2pStreamEventKind::Accepted:
            return "Accepted";
        case P2pStreamEventKind::Connected:
            return "Connected";
        case P2pStreamEventKind::Data:
            return "Data";
        case P2pStreamEventKind::Closed:
            return "Closed";
        case P2pStreamEventKind::Reset:
            return "Reset";
    }
    return "?";
}

/// `Arc<Mutex<Vec<String>>>`.
struct StringLog {
    std::shared_ptr<std::mutex> lock = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<std::string>> values = std::make_shared<std::vector<std::string>>();
    void push(std::string s) const {
        std::lock_guard<std::mutex> guard(*lock);
        values->push_back(std::move(s));
    }
    std::vector<std::string> snapshot() const {
        std::lock_guard<std::mutex> guard(*lock);
        return *values;
    }
};

std::string join(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) out += (i ? ", \"" : "\"") + items[i] + "\"";
    return out + "]";
}

/// Upstream prints these with `{:?}`; the port has no Debug formatting, so
/// the failure messages carry the router lists and queue lengths instead.
std::string topology_summary(const discovery::TopologySnapshot& topology) {
    std::vector<std::string> senders;
    for (const auto& board : topology.routers) senders.push_back(board.sender_id);
    return join(senders);
}

std::string queues_summary(const diagnostics::RuntimeStatsSnapshot& stats) {
    return "QueueRuntimeStats { tx_len: " + std::to_string(stats.queues.tx_len) +
           ", replay_len: " + std::to_string(stats.queues.replay_len) + ", .. }";
}

template <size_t N>
std::array<uint64_t, N> load_all(const std::array<std::atomic<uint64_t>, N>& values) {
    std::array<uint64_t, N> out{};
    for (size_t i = 0; i < N; ++i) out[i] = values[i].load(std::memory_order_relaxed);
    return out;
}

template <size_t N>
std::string array_debug(const std::array<uint64_t, N>& values) {
    std::string out = "[";
    for (size_t i = 0; i < N; ++i) out += (i ? ", " : "") + std::to_string(values[i]);
    return out + "]";
}

std::span<const uint8_t> as_bytes(const std::string& s) {
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

TEST(SystemReliableDropChurnSoak, DISABLED_ComprehensiveMultinodeChurnSoakExercisesStackFeatures) {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    const auto arena = unwrap(packet_store::PacketStore::make(512 * 1024, 4096, 512));
    packet_store::set_default_store(arena);
#endif
    ensure_common_test_schema();
    // Explicit finite downstream admission model. Original unbounded
    // callback/FIFO failure is retained as a separate negative witness.
    const auto topology_box = RocketTopology::with_callback_backpressure(true);
    const RocketTopology& topology = *topology_box;
    const size_t tick_count = env_parse<size_t>("SEDSNET_SOAK_TICKS").value_or(1'440);
    const uint64_t tick_ms = env_parse<uint64_t>("SEDSNET_SOAK_TICK_MS").value_or(250);

    const DataType var_ty(3'860);
    const DataType bytes_ty(3'861);
    (void)config::remove_data_type(var_ty);
    (void)config::remove_data_type(bytes_ty);
    {
        const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
        unwrap(config::register_data_type_id_with_description(
            var_ty, "SOAK_NETWORK_VARIABLE", "Network-variable value exercised by the long churn soak.",
            MessageElement::Static(1, MessageDataType::UInt32, MessageClass::Data), eps, ReliableMode::None, 40));
        unwrap(config::register_data_type_id_with_description(
            bytes_ty, "SOAK_DYNAMIC_BYTES",
            "Large dynamic byte payload used to exercise compression and chunking paths.",
            MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::None, 30));
    }

    unwrap(topology.gs->enable_network_variable(var_ty, NetworkVariablePermissions::READ_WRITE));
    unwrap(topology.valve->enable_network_variable(var_ty, NetworkVariablePermissions::READ_WRITE));
    unwrap(topology.actuator->enable_network_variable(var_ty, NetworkVariablePermissions::READ_ONLY));
    unwrap(topology.gs->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted));
    unwrap(topology.gs->set_route_weight(std::nullopt, topology.gs_gw_side, 4));
    unwrap(topology.gs->set_route_weight(std::nullopt, topology.gs_rf_side, 1));
    unwrap(topology.gs->set_typed_route(std::nullopt, DataType::named("GPS_DATA"), topology.gs_gw_side, true));
    unwrap(topology.gs->set_typed_route(std::nullopt, var_ty, topology.gs_gw_side, true));
    unwrap(topology.gs->set_typed_route(std::nullopt, bytes_ty, topology.gs_gw_side, true));
    unwrap(topology.gw->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover));
    unwrap(topology.rf->set_source_route_mode(std::nullopt, RouteSelectionMode::Weighted));
    unwrap(topology.gw->set_typed_route(std::nullopt, DataType::named("GPS_DATA"), topology.gw_ab_side, true));
    unwrap(topology.gw->set_route_priority(std::nullopt, topology.gw_ab_side, 1));

    RouterSideOptions temp_router_opts = RouterSideOptions().with_ipv6_like_compact_header_target();
    temp_router_opts.max_frame_bytes = 40;
    const RouterSideId temp_router_side = topology.daq->add_side_packed_with_options(
        "planned_temp_diag", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, temp_router_opts);
    unwrap(topology.daq->remove_side(temp_router_side));
    RelaySideOptions temp_relay_opts;
    temp_relay_opts.ingress_enabled = false;
    temp_relay_opts.egress_enabled = false;
    const RelaySideId temp_relay_side = topology.gw->add_side_packet_with_options(
        "planned_temp_ingress", [](const Packet&) -> Result<void> { return Ok(); }, temp_relay_opts);
    unwrap(topology.gw->set_side_ingress_enabled(temp_relay_side, true));
    unwrap(topology.gw->set_side_egress_enabled(temp_relay_side, true));
    unwrap(topology.gw->remove_side(temp_relay_side));

    {
        timesync::TimeSyncConfig cfg;
        cfg.role = timesync::TimeSyncRole::Source;
        cfg.priority = 1;
        topology.gs->set_timesync_config(cfg);
    }
    {
        timesync::PartialNetworkTime time;
        time.year = 2026;
        time.month = 6;
        time.day = 25;
        time.hour = 12;
        time.minute = 0;
        time.second = 0;
        time.nanosecond = 0;
        topology.gs->set_local_network_time(time);
    }
    topology.actuator->set_timesync_config(timesync::TimeSyncConfig{});

    const StringLog p2p_hits;
    const StringLog p2p_stream_hits;
    unwrap(topology.actuator->bind_p2p_port(80, [hits = p2p_hits](P2pMessage msg) -> Result<void> {
        const std::string payload = utf8_or_binary(msg.payload);
        hits.push("AB:" + std::string(msg.source_hostname) + ":" + std::to_string(msg.source_port) + ":" + payload);
        return Ok();
    }));
    unwrap(topology.valve->bind_p2p_port(8080, [hits = p2p_hits](P2pMessage msg) -> Result<void> {
        const std::string payload = utf8_or_binary(msg.payload);
        hits.push("VB:" + std::string(msg.source_hostname) + ":" + std::to_string(msg.source_port) + ":" + payload);
        return Ok();
    }));
    unwrap(topology.daq->bind_p2p_port(7000, [hits = p2p_hits](P2pMessage msg) -> Result<void> {
        const std::string payload = utf8_or_binary(msg.payload);
        hits.push("DAQ:" + std::string(msg.source_hostname) + ":" + std::to_string(msg.source_port) + ":" + payload);
        return Ok();
    }));
    unwrap(topology.actuator->bind_p2p_stream_port(8081, [hits = p2p_stream_hits](P2pStreamEvent event) -> Result<void> {
        const std::string payload = utf8_or_binary(event.payload);
        hits.push(std::string(kind_name(event.kind)) + ":" + std::string(event.peer_hostname) + ":" +
                  std::to_string(event.peer_port) + ":" + std::to_string(event.sequence) + ":" + payload);
        return Ok();
    }));

    SoakLinkPolicy policy;
    uint32_t issued_reliable = 0;
    uint32_t issued_variables = 0;
    uint32_t issued_large_payloads = 0;
    uint32_t issued_p2p_hostname = 0;
    uint32_t issued_p2p_address = 0;
    uint32_t issued_p2p_streams = 0;
    std::optional<P2pStreamId> active_stream;
    size_t active_stream_opened_tick = 0;
    bool active_stream_sent = false;

    auto announce_all = [&] {
        unwrap(topology.gs->announce_discovery());
        unwrap(topology.gw->announce_discovery());
        unwrap(topology.rf->announce_discovery());
        unwrap(topology.actuator->announce_discovery());
        unwrap(topology.valve->announce_discovery());
        unwrap(topology.daq->announce_discovery());
        unwrap(topology.power->announce_discovery());
        unwrap(topology.flight->announce_discovery());
    };
    auto periodic_all = [&] {
        tolerate_soak_backpressure(topology.gs->periodic(0));
        tolerate_soak_backpressure(topology.actuator->periodic(0));
        tolerate_soak_backpressure(topology.valve->periodic(0));
        tolerate_soak_backpressure(topology.daq->periodic(0));
        tolerate_soak_backpressure(topology.power->periodic(0));
        tolerate_soak_backpressure(topology.flight->periodic(0));
        tolerate_soak_backpressure(topology.gw->periodic(0));
        tolerate_soak_backpressure(topology.rf->periodic(0));
    };
    auto now_ms = [&] { return topology.now->load(std::memory_order_seq_cst); };

    announce_all();

    for (size_t tick = 0; tick < tick_count; ++tick) {
        policy.maybe_churn(tick);

        if (tick == 120) {
            unwrap(topology.gs->set_side_egress_enabled(topology.gs_rf_side, false));
            policy.planned_disconnects += 1;
        }
        if (tick == SOAK_REPLY_OUTAGE_TICK) {
            // Ask for the peers' Schema while the Gateway cannot answer.
            unwrap(topology.gs->request_schema());
        }
        if (tick == 155) unwrap(topology.gs->set_side_egress_enabled(topology.gs_rf_side, true));
        if (tick == 260) {
            unwrap(topology.gw->set_side_ingress_enabled(topology.gw_daq_side, false));
            policy.planned_disconnects += 1;
        }
        if (tick == 300) unwrap(topology.gw->set_side_ingress_enabled(topology.gw_daq_side, true));
        if (tick == tick_count / 2) {
            unwrap(topology.gw->clear_typed_route(std::nullopt, DataType::named("GPS_DATA"), topology.gw_ab_side));
            unwrap(topology.gs->set_source_route_mode(std::nullopt, RouteSelectionMode::Failover));
        }

        if (tick % 48 == 0) {
            Packet pkt = gps_packet({static_cast<float>(issued_reliable), 0.25f, 0.5f}, {DataEndpoint::named("RADIO")},
                                    now_ms())
                             .with_nonce(static_cast<uint16_t>(issued_reliable & 0xFFFF));
            unwrap(topology.gs->tx(std::move(pkt)));
            issued_reliable += 1;
        }

        if (tick % 96 == 0) {
            const uint32_t vals[] = {issued_variables};
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
            Packet pkt = unwrap(Packet::from_u32_slice(var_ty, vals, eps, now_ms()));
            unwrap(topology.gs->set_network_variable(std::move(pkt)));
            issued_variables += 1;
        }

        if (tick % 144 == 0) {
            std::vector<uint8_t> payload(320, static_cast<uint8_t>(tick & 0xFF));
            const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
            Packet pkt = unwrap(
                Packet::make(bytes_ty, eps, "SOAK_GS", now_ms(), SharedSlice<uint8_t>::from_vector(std::move(payload))));
            unwrap(topology.gs->tx(std::move(pkt)));
            issued_large_payloads += 1;
        }

        if (tick % 72 == 0) {
            const std::string payload = "GET /status/" + std::to_string(issued_p2p_hostname) + " HTTP/1.1\r\n\r\n";
            if (topology.gs->send_p2p_to_hostname("AB", 80, 49'152, as_bytes(payload)).is_ok()) {
                issued_p2p_hostname += 1;
            }
        }

        if (tick % 108 == 0) {
            const std::string payload = "POST /valve/" + std::to_string(issued_p2p_hostname) + " HTTP/1.1\r\n\r\n";
            if (topology.gs->send_p2p_to_hostname("VB", 8080, 49'153, as_bytes(payload)).is_ok()) {
                issued_p2p_hostname += 1;
            }
        }

        if (tick % 120 == 0) {
            if (const auto entry = topology.gs->resolve_hostname("DAQ")) {
                const std::string payload =
                    "GET /samples/" + std::to_string(issued_p2p_address) + " HTTP/1.1\r\n\r\n";
                if (topology.gs->send_p2p_to_address(entry->address, 7000, 49'154, as_bytes(payload)).is_ok()) {
                    issued_p2p_address += 1;
                }
            }
        }

        if (tick >= 80 && tick % 20 == 0 && !active_stream) {
            const auto stream = topology.gs->open_p2p_stream_to_hostname("AB", 8081, 49'155);
            if (stream.is_ok()) {
                active_stream = stream.value();
                active_stream_opened_tick = tick;
                active_stream_sent = false;
            }
        }

        if (tick >= 80 && !active_stream_sent &&
            (tick > active_stream_opened_tick ? tick - active_stream_opened_tick : 0) > 80 && active_stream) {
            const P2pStreamId stream = *active_stream;
            active_stream.reset();
            (void)topology.gs->reset_p2p_stream(stream);
            active_stream_sent = false;
        }

        if (tick >= 80 && tick % 16 == 0 && active_stream) {
            const std::string payload = "GET /stream/" + std::to_string(issued_p2p_streams) + " HTTP/1.1\r\n\r\n";
            if (topology.gs->send_p2p_stream(*active_stream, as_bytes(payload)).is_ok()) {
                issued_p2p_streams += 1;
                active_stream_sent = true;
            }
        }

        if (tick >= 160 && active_stream_sent && tick % 160 == 120 && active_stream) {
            const P2pStreamId stream = *active_stream;
            active_stream.reset();
            (void)topology.gs->close_p2p_stream(stream);
            active_stream_sent = false;
        }

        if (tick % 50 == 0) {
            announce_all();
            unwrap(topology.gs->request_topology());
            unwrap(topology.gs->request_schema());
        }

        if (tick % 64 == 0) {
            (void)topology.valve->get_network_variable(var_ty, uint64_t{10});
            (void)topology.actuator->get_network_variable(var_ty, uint64_t{10});
        }

        periodic_all();
        pump_soak_topology(topology, tick, policy);
        topology.advance(tick_ms);
    }

    policy.down_until_tick.fill(0);
    for (size_t settle_tick = 0; settle_tick < 800; ++settle_tick) {
        periodic_all();
        pump_soak_topology(topology, tick_count + settle_tick, policy);
        topology.advance(RELIABLE_RETRANSMIT_MS);
    }

    // After the lossy/disconnected run, prove a fresh command still reaches
    // its destination. Merely observing any traffic earlier is insufficient.
    policy.inject_loss = false;
    policy.down_until_tick.fill(0);
    const uint32_t recovery_marker = 65'000;
    unwrap(topology.gs->tx(
        gps_packet({static_cast<float>(recovery_marker), 0.25f, 0.5f}, {DataEndpoint::named("RADIO")}, now_ms())
            .with_nonce(65'000)));
    for (size_t recovery_tick = 0; recovery_tick < 400; ++recovery_tick) {
        pump_soak_topology(topology, tick_count + 800 + recovery_tick, policy);
        topology.advance(RELIABLE_RETRANSMIT_MS);
        if (topology.actuator_hits.contains(recovery_marker)) break;
    }
    ASSERT_TRUE(topology.actuator_hits.contains(recovery_marker))
        << "fresh command must arrive after restoring links; GS topology=" << topology_summary(topology.gs->export_topology())
        << "; Gateway topology=" << topology_summary(topology.gw->export_topology())
        << "; Actuator topology=" << topology_summary(topology.actuator->export_topology())
        << "; GS runtime=" << queues_summary(topology.gs->export_runtime_stats())
        << "; Gateway runtime=" << queues_summary(topology.gw->export_runtime_stats());
    std::fprintf(stderr, "fault-injection ordered delivery failures: %llu; post-recovery delivery: PASS\n",
                 static_cast<unsigned long long>(SOAK_ORDERED_FAILURES.load(std::memory_order_seq_cst)));

    // Hop streams that gave up during an outage resumed. The planned
    // reply outage makes at least one give up; once links are clean,
    // fresh Schema rounds cross every hop, nothing gives up again, and
    // every queue drains (a stream still stuck would hold its frames).
    auto hop_exhausted = [](const RocketTopology& t) -> uint64_t {
        const diagnostics::RuntimeStatsSnapshot all[] = {
            t.gs->export_runtime_stats(),       t.gw->export_runtime_stats(),
            t.rf->export_runtime_stats(),       t.actuator->export_runtime_stats(),
            t.valve->export_runtime_stats(),    t.daq->export_runtime_stats(),
            t.power->export_runtime_stats(),    t.flight->export_runtime_stats(),
        };
        uint64_t sum = 0;
        for (const auto& stats : all) sum += stats.reliable.exhausted.hop_ordered;
        return sum;
    };
    const uint64_t exhausted_in_faults = hop_exhausted(topology);
    ASSERT_TRUE(exhausted_in_faults >= 1 && SOAK_HOP_EXHAUSTED.load(std::memory_order_seq_cst) >= 1)
        << "an outage longer than the hop retry window must have exercised hop resynchronisation";
    for (size_t round = 0; round < 3; ++round) {
        unwrap(topology.gs->request_schema());
        for (size_t resume_tick = 0; resume_tick < 40; ++resume_tick) {
            pump_soak_topology(topology, tick_count + 1'400 + round * 40 + resume_tick, policy);
            topology.advance(RELIABLE_RETRANSMIT_MS);
        }
    }
    ASSERT_EQ(hop_exhausted(topology), exhausted_in_faults)
        << "a hop stream gave up again on clean links: it did not resume";
    const std::pair<const char*, diagnostics::RuntimeStatsSnapshot> named_stats[] = {
        {"GS", topology.gs->export_runtime_stats()},        {"GW", topology.gw->export_runtime_stats()},
        {"RF", topology.rf->export_runtime_stats()},        {"AB", topology.actuator->export_runtime_stats()},
        {"VB", topology.valve->export_runtime_stats()},     {"DAQ", topology.daq->export_runtime_stats()},
        {"PB", topology.power->export_runtime_stats()},     {"FC", topology.flight->export_runtime_stats()},
    };
    for (const auto& [name, stats] : named_stats) {
        ASSERT_EQ(std::make_pair(stats.queues.tx_len, stats.queues.replay_len), std::make_pair(size_t{0}, size_t{0}))
            << name << " still holds frames after recovery on clean links: " << queues_summary(stats);
    }
    std::fprintf(stderr, "hop resynchronisations during faults: %llu; post-recovery resumption: PASS\n",
                 static_cast<unsigned long long>(exhausted_in_faults));
    const std::vector<uint32_t> actuator_hits = topology.actuator_hits.snapshot();
    ASSERT_FALSE(actuator_hits.empty())
        << "actuator should receive reliable packets during churn: got 0, issued " << issued_reliable;
    ASSERT_GT(policy.delivered, 100u) << "soak did not deliver enough frames: " << policy.debug();
    ASSERT_GT(policy.dropped, 0u) << "soak did not drop any frames: " << policy.debug();
    ASSERT_TRUE(policy.random_disconnects > 0 && policy.planned_disconnects >= 2)
        << "disconnect/reconnect paths were not exercised: " << policy.debug();
    ASSERT_GE(topology.gs->export_topology().routers.size(), 2u);
    ASSERT_GE(topology.gw->export_topology().routers.size(), 2u);
    const auto gs_stats = topology.gs->export_runtime_stats();
    uint64_t gs_tx_packets = 0;
    uint64_t gs_rx_packets = 0;
    for (const auto& side : gs_stats.sides) {
        gs_tx_packets += side.tx_packets;
        gs_rx_packets += side.rx_packets;
    }
    ASSERT_GT(gs_tx_packets, 0u);
    ASSERT_GT(gs_rx_packets, 0u);
    ASSERT_TRUE(gs_stats.discovery.route_count > 0 || gs_stats.discovery.announcer_count > 0);
    const auto gw_stats = topology.gw->export_runtime_stats();
    const auto accepted = load_all(topology.callback_admission->accepted);
    const auto refused = load_all(topology.callback_admission->refused);
    const auto max_queued = load_all(topology.callback_admission->max_queued);
    ASSERT_TRUE(std::any_of(refused.begin(), refused.end(), [](uint64_t n) { return n != 0; }))
        << "finite callback backpressure must actually be exercised";
    for (size_t link = 0; link < max_queued.size(); ++link) {
        ASSERT_LE(max_queued[link], static_cast<uint64_t>(original_link_quantum(link)))
            << "hidden accepted backlog exceeded declared model capacity";
    }
    std::printf("SOAK_CALLBACK_ADMISSION accepted=%s refused=%s max_queued=%s\n", array_debug(accepted).c_str(),
                array_debug(refused).c_str(), array_debug(max_queued).c_str());

    uint64_t gw_tx_packets = 0;
    uint64_t gw_rx_packets = 0;
    for (const auto& side : gw_stats.sides) {
        gw_tx_packets += side.tx_packets;
        gw_rx_packets += side.rx_packets;
    }
    ASSERT_GT(gw_tx_packets, 0u);
    ASSERT_GT(gw_rx_packets, 0u);
    ASSERT_NE(topology.gs->export_memory_layout_json().find("network_variable_cache_bytes"), std::string::npos);
    ASSERT_TRUE(unwrap(topology.valve->get_cached_network_variable(var_ty)).has_value());
    ASSERT_TRUE(topology.gs->network_time_ms().has_value());
    ASSERT_GT(issued_large_payloads, 0u);
    ASSERT_EQ(topology.gs->current_address(), 0x1001u);
    ASSERT_EQ(topology.actuator->current_address(), 0x2001u);
    ASSERT_EQ(topology.power->current_address(), 0x3001u);
    ASSERT_NE(topology.valve->current_address(), 0x2001u)
        << "requested valve address should shift when it conflicts with AB's static address";
    ASSERT_NE(topology.daq->current_address(), 0u);
    const auto gs_ab = topology.gs->resolve_hostname("AB");
    const auto gs_vb = topology.gs->resolve_hostname("VB");
    const auto gs_daq = topology.gs->resolve_hostname("DAQ");
    ASSERT_TRUE(gs_ab && gs_vb && gs_daq);
    ASSERT_EQ(gs_ab->address, 0x2001u);
    ASSERT_EQ(gs_ab->mode, router::AddressAssignmentMode::Static(0x2001));
    ASSERT_NE(gs_vb->address, 0x2001u);
    ASSERT_EQ(gs_daq->address, topology.daq->current_address());
    ASSERT_GT(issued_p2p_hostname, 0u);
    ASSERT_GT(issued_p2p_address, 0u);
    const std::vector<std::string> stream_hits = p2p_stream_hits.snapshot();
    ASSERT_GT(issued_p2p_streams, 0u) << "P2P stream data was never issued; stream hits: " << join(stream_hits);
    const std::vector<std::string> hits = p2p_hits.snapshot();
    const std::string gs_topology_senders = topology_summary(topology.gs->export_topology());
    auto any_starts_with = [](const std::vector<std::string>& items, std::string_view prefix) {
        return std::any_of(items.begin(), items.end(), [&](const std::string& s) { return s.starts_with(prefix); });
    };
    ASSERT_TRUE(any_starts_with(hits, "AB:GS:49152:GET /status/"))
        << "static-address P2P hostname service was not exercised: hits=" << join(hits)
        << ", topology=" << gs_topology_senders;
    ASSERT_TRUE(any_starts_with(hits, "VB:GS:49153:POST /valve/"))
        << "requested-address P2P hostname service was not exercised: " << join(hits);
    ASSERT_TRUE(any_starts_with(hits, "DAQ:GS:49154:GET /samples/"))
        << "dynamic-address P2P address service was not exercised: " << join(hits);
    ASSERT_TRUE(any_starts_with(stream_hits, "Accepted:GS:49155:0:"))
        << "P2P stream accept was not exercised: " << join(stream_hits);
    ASSERT_TRUE(std::any_of(stream_hits.begin(), stream_hits.end(),
                            [](const std::string& s) { return s.find("GET /stream/") != std::string::npos; }))
        << "P2P stream data was not exercised: " << join(stream_hits);

    exercise_compact_side_transport_in_soak(topology.now);
    if (HasFatalFailure()) return;

    {
        const std::string key = "0123456789abcdef0123456789abcdef";
        unwrap(crypto::register_software_key(0xC0DE, as_bytes(key)));
        const DataType encrypted_ty(3'862);
        (void)config::remove_data_type(encrypted_ty);
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO")};
        unwrap(config::register_data_type_id_with_description_and_e2e_encryption(
            encrypted_ty, "SOAK_E2E_BYTES", "Encrypted byte payload used by the long churn soak.",
            MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::None, 50,
            E2eEncryptionPolicy::PreferOn));
        auto captured_lock = std::make_shared<std::mutex>();
        auto captured = std::make_shared<std::vector<uint8_t>>();
        auto crypto_router = Router::new_with_clock(RouterConfig()
                                                        .with_sender("SOAK_CRYPTO")
                                                        .with_e2e_encryption(router::RouterE2eEncryptionMode::Preferred)
                                                        .with_e2e_key_id(0xC0DE),
                                                    shared_clock(topology.now));
        crypto_router->add_side_packed("encrypted-link",
                                       [captured_lock, captured](std::span<const uint8_t> bytes) -> Result<void> {
                                           std::lock_guard<std::mutex> guard(*captured_lock);
                                           captured->assign(bytes.begin(), bytes.end());
                                           return Ok();
                                       });
        const std::vector<uint8_t> payload = {9, 8, 7, 6, 5, 4, 3, 2};
        unwrap(crypto_router->tx(unwrap(Packet::make(encrypted_ty, eps, "SOAK_CRYPTO", now_ms(),
                                                     SharedSlice<uint8_t>::copy_from(payload)))));
        std::vector<uint8_t> wire;
        {
            std::lock_guard<std::mutex> guard(*captured_lock);
            wire = *captured;
        }
        ASSERT_EQ(std::search(wire.begin(), wire.end(), payload.begin(), payload.end()), wire.end());
        const Packet decoded = unwrap(wire_format::unpack_packet(wire));
        ASSERT_EQ(decoded.data_type(), encrypted_ty);
        ASSERT_TRUE(std::equal(decoded.payload().begin(), decoded.payload().end(), payload.begin(), payload.end()));
    }

    (void)config::remove_data_type(var_ty);
    (void)config::remove_data_type(bytes_ty);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    std::fprintf(stderr, "churn arena stats: %s\n", arena->debug_string().c_str());
    packet_store::set_default_store(nullptr);
#endif
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
