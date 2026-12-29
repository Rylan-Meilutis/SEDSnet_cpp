// Port of upstream src/tests/relay_tests.rs: packed relay fan-out behaviour
// and timeout semantics, through the Relay facade (src/relay.hpp).
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

namespace {

using namespace sedsnet;
using relay::Relay;
using relay::RelaySideOptions;
using router::Clock;


/// Thread-safe list of captured frames.
struct FrameLog {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> g(m);
        frames.emplace_back(b.begin(), b.end());
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        frames.clear();
    }
    std::vector<std::vector<uint8_t>> snapshot() {
        std::lock_guard<std::mutex> g(m);
        return frames;
    }
};

/// Simple zero clock for tests that don't care about timeouts.
std::unique_ptr<Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

/// `timeout_tests::StepClock`: returns the current time, then advances it by
/// `step` (wrapping).
class StepClock final : public Clock {
public:
    StepClock(uint64_t start, uint64_t step) : t_(start), step_(step) {}
    uint64_t now_ms() const override { return t_.fetch_add(step_, std::memory_order_relaxed); }
    static std::unique_ptr<Clock> new_box(uint64_t start, uint64_t step) {
        return std::make_unique<StepClock>(start, step);
    }

private:
    mutable std::atomic<uint64_t> t_;
    uint64_t step_;
};

/// `tests::packed_frame_type`.
std::optional<DataType> packed_frame_type(std::span<const uint8_t> bytes) {
    auto env = wire_format::peek_envelope(bytes);
    if (env.is_err()) return std::nullopt;
    return env.value().ty;
}

/// `tests::count_packed_frames_of_type`.
size_t count_packed_frames_of_type(const std::vector<std::vector<uint8_t>>& frames, DataType ty) {
    size_t n = 0;
    for (const auto& bytes : frames) {
        if (packed_frame_type(bytes) == ty) ++n;
    }
    return n;
}

sedsnet::SharedSlice<uint8_t> bytes_of(std::initializer_list<uint8_t> b) { return sedsnet::SharedSlice<uint8_t>::copy_from(b); }

RelaySideOptions unreliable_options() {
    RelaySideOptions opts{};
    opts.reliable_enabled = false;
    return opts;
}

std::vector<uint8_t> pack_targeted(const Packet& packet, std::span<const uint64_t> targets) {
    auto packed = wire_format::pack_packet_with_wire_contract(
        packet, wire_format::ReliableHeader{wire_format::RELIABLE_FLAG_UNSEQUENCED, 0, 0},
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), targets);
    EXPECT_TRUE(packed.is_ok());
    auto span = packed.value().span();
    return std::vector<uint8_t>(span.begin(), span.end());
}

void advertise_side(const Relay& relay, size_t side, std::string_view sender, DataEndpoint endpoint) {
    const DataEndpoint eps[] = {endpoint};
    auto pkt = discovery::build_discovery_announce(sender, 0, eps);
    ASSERT_TRUE(pkt.is_ok());
    ASSERT_TRUE(relay.rx_from_side(side, std::move(pkt).value()).is_ok());
}

std::vector<uint8_t> wire_for_value(uint64_t v) {
    test::ensure_common_test_schema();
    const float values[] = {static_cast<float>(v), 0.0f, 0.0f};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, eps, v);
    EXPECT_TRUE(pkt.is_ok());
    auto packed = wire_format::pack_packet(pkt.value());
    return std::vector<uint8_t>(packed.span().begin(), packed.span().end());
}

/// `SideBus`: records frames seen by one relay side.
struct SideBus {
    std::shared_ptr<FrameLog> frames = std::make_shared<FrameLog>();
    relay::PackedHandlerFn tx() const {
        auto log = frames;
        return [log](std::span<const uint8_t> bytes) -> Result<void> {
            log->push(bytes);
            return Ok();
        };
    }
};

TEST(P2pRelay, RoutesTargetedStatusToADirectDiscoveryAddressAnnouncer) {
    std::optional<DataEndpoint> found_ep = DataEndpoint::try_named("RELAY_TEST_GROUND_STATION");
    if (!found_ep) {
        auto reg = config::register_endpoint_with_description("RELAY_TEST_GROUND_STATION",
                                                              "target behind the relay uplink", false);
        ASSERT_TRUE(reg.is_ok());
        found_ep = reg.value();
    }
    const DataEndpoint ground_station = *found_ep;
    std::optional<DataType> found_ty = DataType::try_named("RELAY_TEST_STATUS");
    if (!found_ty) {
        const DataEndpoint eps[] = {ground_station};
        auto reg = config::register_data_type_with_description(
            "RELAY_TEST_STATUS", "reliable status returned through a two-sided relay",
            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::Ordered, 200);
        ASSERT_TRUE(reg.is_ok());
        found_ty = reg.value();
    }
    const DataType status = *found_ty;

    auto uplink_frames = std::make_shared<FrameLog>();
    Relay relay(zero_clock());
    const auto uplink = relay.add_side_packed_with_options(
        "pico-uart",
        [uplink_frames](std::span<const uint8_t> bytes) -> Result<void> {
            uplink_frames->push(bytes);
            return Ok();
        },
        unreliable_options());
    const auto can = relay.add_side_packed_with_options(
        "can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, unreliable_options());

    discovery::AddressAdvertisement address;
    address.hostname = "GS";
    address.address = 42;
    address.requested_address = 0;
    address.mode = discovery::ADDRESS_MODE_DYNAMIC;
    address.state = discovery::ADDRESS_STATE_APPROVED;
    address.birth_ms = 0;
    address.owner_hash = 42;
    address.reachable_endpoints = {ground_station};
    address.link_capabilities = discovery::LinkCapabilities{1, 0, discovery::LINK_PROFILE_CANONICAL, 0, 0, 0};
    {
        auto pkt = discovery::build_discovery_address("GS", 0, address);
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(relay.rx_from_side(uplink, std::move(pkt).value()).is_ok());
    }
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());
    uplink_frames->clear();

    const DataEndpoint gs_eps[] = {ground_station};
    auto send = [&](uint64_t ts, uint8_t value, std::span<const uint64_t> targets) {
        auto packet = Packet::make(status, gs_eps, "VB", ts, bytes_of({value}));
        ASSERT_TRUE(packet.is_ok());
        auto packed = pack_targeted(packet.value(), targets);
        ASSERT_TRUE(relay.rx_packed_from_side(can, packed).is_ok());
        ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());
    };

    // Compact links may preserve only the assigned source address. The frozen
    // destination identity must still resolve through the direct
    // DiscoveryAddress advertisement instead of requiring a hostname.
    const uint64_t gs_hash = 42;
    send(1, 1, std::span<const uint64_t>(&gs_hash, 1));
    EXPECT_EQ(count_packed_frames_of_type(uplink_frames->snapshot(), status), 1u)
        << "a target learned from a direct DiscoveryAddress must route across the relay";

    uplink_frames->clear();
    const uint64_t t99 = 99;
    send(2, 2, std::span<const uint64_t>(&t99, 1));
    EXPECT_EQ(count_packed_frames_of_type(uplink_frames->snapshot(), status), 1u)
        << "an unresolved compact target may use one unambiguous endpoint route";

    uplink_frames->clear();
    discovery::AddressAdvertisement bridge_only_address = address;
    bridge_only_address.reachable_endpoints.clear();
    {
        auto pkt = discovery::build_discovery_address("GS", 0, bridge_only_address);
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(relay.rx_from_side(uplink, std::move(pkt).value()).is_ok());
    }
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());
    uplink_frames->clear();
    const uint64_t t98 = 98;
    send(3, 3, std::span<const uint64_t>(&t98, 1));
    EXPECT_EQ(count_packed_frames_of_type(uplink_frames->snapshot(), status), 1u)
        << "a two-sided bridge must use its sole non-ingress path without echoing";

    uplink_frames->clear();
    send(4, 4, std::span<const uint64_t>());
    EXPECT_EQ(count_packed_frames_of_type(uplink_frames->snapshot(), status), 1u)
        << "an untargeted nonlocal packet must cross a two-sided bridge once";

    uplink_frames->clear();
    {
        auto pkt = discovery::build_discovery_address("GS", 0, address);
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(relay.rx_from_side(uplink, std::move(pkt).value()).is_ok());
    }
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());
    uplink_frames->clear();
    auto alternate_frames = std::make_shared<FrameLog>();
    const auto alternate = relay.add_side_packed_with_options(
        "alternate-uplink",
        [alternate_frames](std::span<const uint8_t> bytes) -> Result<void> {
            alternate_frames->push(bytes);
            return Ok();
        },
        unreliable_options());
    discovery::AddressAdvertisement alternate_address = address;
    alternate_address.hostname = "OTHER";
    alternate_address.address = 43;
    {
        auto pkt = discovery::build_discovery_address("OTHER", 0, alternate_address);
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(relay.rx_from_side(alternate, std::move(pkt).value()).is_ok());
    }
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());
    uplink_frames->clear();
    alternate_frames->clear();

    const uint64_t t100 = 100;
    send(5, 5, std::span<const uint64_t>(&t100, 1));
    EXPECT_EQ(count_packed_frames_of_type(uplink_frames->snapshot(), status) +
                  count_packed_frames_of_type(alternate_frames->snapshot(), status),
              0u)
        << "an unresolved target must not fan out across ambiguous endpoint routes";
}

TEST(P2pRelay, PackedSideChunkingReassemblesForFixedSizeLinks) {
    test::ensure_common_test_schema();
    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    std::vector<router::EndpointHandler> handlers;
    handlers.push_back(router::EndpointHandler::new_packet_handler(
        DataEndpoint::named("SD_CARD"), [delivered](const Packet&) -> Result<void> {
            delivered->fetch_add(1);
            return Ok();
        }));
    std::shared_ptr<router::Router> receiver =
        router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)), zero_clock());
    auto receiver_side_id = std::make_shared<std::mutex>();
    auto receiver_side = std::make_shared<std::optional<size_t>>();
    auto chunk_count = std::make_shared<std::atomic<size_t>>(0);
    auto max_seen = std::make_shared<std::atomic<size_t>>(0);
    Relay relay(zero_clock());
    const size_t max_frame_bytes = 48;

    const auto input_side = relay.add_side_packet("input", [](const Packet&) -> Result<void> { return Ok(); });
    relay.add_side_packed_small_packets(
        "fixed-link",
        [=](std::span<const uint8_t> bytes) -> Result<void> {
            chunk_count->fetch_add(1);
            size_t current = max_seen->load();
            while (bytes.size() > current && !max_seen->compare_exchange_weak(current, bytes.size())) {
            }
            std::optional<size_t> side;
            {
                std::lock_guard<std::mutex> g(*receiver_side_id);
                side = *receiver_side;
            }
            if (!side) std::abort();  // expect("receiver side id")
            return receiver->rx_packed_from_side(bytes, *side);
        },
        max_frame_bytes);
    router::RouterSideOptions rx_opts{};
    rx_opts.header_template_enabled = true;
    rx_opts.max_frame_bytes = max_frame_bytes;
    const auto rx_side = receiver->add_side_packed_with_options(
        "fixed-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, rx_opts);
    {
        std::lock_guard<std::mutex> g(*receiver_side_id);
        *receiver_side = rx_side;
    }

    std::vector<uint8_t> payload(180, 'R');
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = Packet::make(DataType::TELEMETRY_ERROR, eps, "RELAY_CHUNK_SRC", 55,
                            sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
    ASSERT_TRUE(pkt.is_ok());

    ASSERT_TRUE(relay.rx_from_side(input_side, pkt.value().with_nonce(31)).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());

    EXPECT_EQ(delivered->load(), 1u);
    EXPECT_GT(chunk_count->load(), 1u);
    EXPECT_LE(max_seen->load(), max_frame_bytes);
}

TEST(P2pRelay, PackedSideTemplatesPreserveAbsoluteUnchangedTimestamps) {
    test::ensure_common_test_schema();
    // Reliable packets intentionally carry self-describing headers. Exercise
    // timestamp compression with an explicitly best-effort schema instead.
    const DataEndpoint sd_eps[] = {DataEndpoint::named("SD_CARD")};
    std::optional<DataType> found = DataType::try_named("RELAY_BEST_EFFORT_TIMESTAMPS");
    if (!found) {
        auto reg = config::register_data_type_with_description(
            "RELAY_BEST_EFFORT_TIMESTAMPS", "compact timestamp regression fixture",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), sd_eps, ReliableMode::None, 1);
        ASSERT_TRUE(reg.is_ok());
        found = reg.value();
    }
    const DataType data_type = *found;

    auto delivered = std::make_shared<std::atomic<size_t>>(0);
    std::vector<router::EndpointHandler> handlers;
    handlers.push_back(router::EndpointHandler::new_packet_handler(
        DataEndpoint::named("SD_CARD"), [delivered](const Packet&) -> Result<void> {
            delivered->fetch_add(1);
            return Ok();
        }));
    std::shared_ptr<router::Router> receiver =
        router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)), zero_clock());
    auto side_lock = std::make_shared<std::mutex>();
    auto receiver_side = std::make_shared<std::optional<size_t>>();
    auto frames = std::make_shared<std::pair<std::mutex, std::vector<size_t>>>();
    Relay relay(zero_clock());

    const auto input_side = relay.add_side_packet("input", [](const Packet&) -> Result<void> { return Ok(); });
    RelaySideOptions out_opts = RelaySideOptions{}.with_omitted_unchanged_compact_timestamps_for_type(data_type);
    out_opts.header_template_enabled = true;
    out_opts.compact_header_target_bytes = 20;
    const auto output_side = relay.add_side_packed_with_options(
        "compact-link",
        [=](std::span<const uint8_t> bytes) -> Result<void> {
            {
                std::lock_guard<std::mutex> g(frames->first);
                frames->second.push_back(bytes.size());
            }
            std::optional<size_t> side;
            {
                std::lock_guard<std::mutex> g(*side_lock);
                side = *receiver_side;
            }
            if (!side) std::abort();  // expect("receiver side id")
            return receiver->rx_packed_from_side(bytes, *side);
        },
        out_opts);
    router::RouterSideOptions rx_opts =
        router::RouterSideOptions{}.with_omitted_unchanged_compact_timestamps_for_type(data_type);
    rx_opts.header_template_enabled = true;
    rx_opts.compact_header_target_bytes = 20;
    const auto rx_side = receiver->add_side_packed_with_options(
        "compact-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, rx_opts);
    {
        std::lock_guard<std::mutex> g(*side_lock);
        *receiver_side = rx_side;
    }
    advertise_side(relay, output_side, "DST_SIDE", DataEndpoint::named("SD_CARD"));
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    {
        std::lock_guard<std::mutex> g(frames->first);
        frames->second.clear();
    }
    const size_t delivered_before = delivered->load();
    auto find_side = [](const diagnostics::RuntimeStatsSnapshot& stats) -> std::optional<diagnostics::RuntimeSideStats> {
        for (const auto& side : stats.sides) {
            if (side.side_name == "compact-link") return side;
        }
        return std::nullopt;
    };
    const auto side_before_opt = find_side(relay.export_runtime_stats());
    ASSERT_TRUE(side_before_opt.has_value()) << "compact-link side stats before data";
    const auto side_before = *side_before_opt;

    const float a[] = {1.0f, 2.0f, 3.0f};
    const float b[] = {4.0f, 5.0f, 6.0f};
    auto pkt_a = Packet::from_f32_slice(data_type, a, sd_eps, 10000);
    auto pkt_b = Packet::from_f32_slice(data_type, b, sd_eps, 10000);
    ASSERT_TRUE(pkt_a.is_ok());
    ASSERT_TRUE(pkt_b.is_ok());

    ASSERT_TRUE(relay.rx_from_side(input_side, pkt_a.value().with_nonce(41)).is_ok());
    ASSERT_TRUE(relay.rx_from_side(input_side, pkt_b.value().with_nonce(42)).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());

    const size_t now = delivered->load();
    EXPECT_EQ(now > delivered_before ? now - delivered_before : 0, 2u);
    {
        std::lock_guard<std::mutex> g(frames->first);
        EXPECT_GE(frames->second.size(), 2u);
    }

    const auto side_opt = find_side(relay.export_runtime_stats());
    ASSERT_TRUE(side_opt.has_value()) << "compact-link side stats";
    const auto& side = *side_opt;
    EXPECT_GT(side.side_transport_full_frames, side_before.side_transport_full_frames);
    EXPECT_GT(side.side_transport_compact_frames, side_before.side_transport_compact_frames);
    EXPECT_EQ(side.side_transport_compact_omitted_timestamp_frames -
                  side_before.side_transport_compact_omitted_timestamp_frames,
              0u);
}

/// Basic fan-out: one source side should be relayed to all *other* sides,
/// and never loop back to the source.
TEST(P2pRelay, BasicFanOut) {
    test::ensure_common_test_schema();
    auto relay = std::make_shared<Relay>(zero_clock());

    // Three sides: A, B, C
    SideBus bus_a, bus_b, bus_c;
    const auto id_a = relay->add_side_packed("A", bus_a.tx());
    const auto id_b = relay->add_side_packed("B", bus_b.tx());
    const auto id_c = relay->add_side_packed("C", bus_c.tx());

    advertise_side(*relay, id_b, "SIDE_B", DataEndpoint::named("SD_CARD"));
    advertise_side(*relay, id_c, "SIDE_C", DataEndpoint::named("SD_CARD"));
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    bus_a.frames->clear();
    bus_b.frames->clear();
    bus_c.frames->clear();

    const auto frame = wire_for_value(1);

    // Inject from A
    ASSERT_TRUE(relay->rx_packed_from_side(id_a, frame).is_ok()) << "rx_packed_from_side failed";

    // Drain all queues -> should deliver once to B and once to C.
    ASSERT_TRUE(relay->process_all_queues().is_ok()) << "process_all_queues failed";

    const auto frames_a = bus_a.frames->snapshot();
    const auto frames_b = bus_b.frames->snapshot();
    const auto frames_c = bus_c.frames->snapshot();
    const DataType gps = DataType::named("GPS_DATA");
    EXPECT_EQ(count_packed_frames_of_type(frames_a, gps), 0u) << "source side must not receive its own GPS frame";
    EXPECT_EQ(count_packed_frames_of_type(frames_b, gps), 1u) << "side B should see one GPS frame";
    EXPECT_EQ(count_packed_frames_of_type(frames_c, gps), 1u) << "side C should see one GPS frame";

    auto contains = [&](const std::vector<std::vector<uint8_t>>& frames) {
        for (const auto& bytes : frames) {
            if (bytes == frame) return true;
        }
        return false;
    };
    EXPECT_TRUE(contains(frames_b));
    EXPECT_TRUE(contains(frames_c));
}

/// Ensure invalid side IDs are rejected with a TelemetryError::HandlerError.
TEST(P2pRelay, InvalidSideIdReturnsError) {
    Relay relay(zero_clock());

    // No sides registered; any index is invalid.
    const uint8_t bytes[] = {0x01, 0x02};
    auto res = relay.rx_packed_from_side(0, bytes);
    ASSERT_TRUE(res.is_err()) << "expected HandlerError for invalid side id";
    ASSERT_EQ(res.error().kind(), TelemetryError::Kind::HandlerError)
        << "expected HandlerError for invalid side id, got " << res.error().to_string();
    EXPECT_NE(res.error().message().find("relay: invalid side id"), std::string_view::npos)
        << "unexpected error message: " << res.error().message();
}

/// After clear_queues, no pending TX/RX items should be processed.
TEST(P2pRelay, ClearQueuesDropsPendingWork) {
    Relay relay(zero_clock());

    auto tx_count_b = std::make_shared<std::atomic<size_t>>(0);
    auto tx_count_c = std::make_shared<std::atomic<size_t>>(0);

    const auto id_a = relay.add_side_packed("A", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    relay.add_side_packed("B", [tx_count_b](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        tx_count_b->fetch_add(1);
        return Ok();
    });
    relay.add_side_packed("C", [tx_count_c](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        tx_count_c->fetch_add(1);
        return Ok();
    });

    // Queue some RX work from A.
    const auto frame_a = wire_for_value(1);
    const auto frame_b = wire_for_value(2);
    ASSERT_TRUE(relay.rx_packed_from_side(id_a, frame_a).is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(id_a, frame_b).is_ok());

    // Expand RX -> TX, but do not deliver yet.
    ASSERT_TRUE(relay.process_rx_queue().is_ok());

    // Drop all queued items.
    relay.clear_queues();

    // Nothing should be delivered now.
    ASSERT_TRUE(relay.process_all_queues().is_ok());

    EXPECT_EQ(tx_count_b->load(), 0u) << "no frames should be sent to side B after clear_queues";
    EXPECT_EQ(tx_count_c->load(), 0u) << "no frames should be sent to side C after clear_queues";
}

/// Non-zero timeout budget should be able to stop processing early, leaving
/// additional work for a later drain.
TEST(P2pRelay, TimeoutLimitsWorkPerCall) {
    test::ensure_common_test_schema();
    // Step clock: each now_ms() call advances by 10ms.
    Relay relay(StepClock::new_box(0, 10));

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    const auto id_src = relay.add_side_packed("SRC", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const auto id_dst = relay.add_side_packed("DST", [tx_count](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        if (packed_frame_type(bytes) == DataType::named("GPS_DATA")) tx_count->fetch_add(1);
        return Ok();
    });
    advertise_side(relay, id_dst, "DST_SIDE", DataEndpoint::named("SD_CARD"));
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok());

    // Queue multiple RX items from SRC, each with a unique frame to avoid dedup.
    for (uint8_t i = 0; i < 5; ++i) {
        const auto frame = wire_for_value(i);
        ASSERT_TRUE(relay.rx_packed_from_side(id_src, frame).is_ok());
    }

    // A short cooperative budget permits at most one atomic RX/TX pair.
    // Discovery adds clock reads and control traffic, so an exact zero-data
    // count would test those incidental reads rather than the drain contract.
    ASSERT_TRUE(relay.process_all_queues_with_timeout(5).is_ok()) << "process_all_queues_with_timeout failed";

    EXPECT_LE(tx_count->load(), 1u) << "a short timeout must stop after at most one atomic RX/TX pair";

    // Now drain fully; all fan-out TX items should be delivered.
    ASSERT_TRUE(relay.process_all_queues_with_timeout(0).is_ok()) << "final drain failed";

    // Each of the 5 RX frames fans out from SRC -> DST (1 destination).
    EXPECT_EQ(tx_count->load(), 5u);
}

/// Basic sanity: concurrent RX producers should not crash and should deliver
/// all frames after a full drain.
TEST(P2pRelay, ConcurrentRxIsThreadSafe) {
    test::ensure_common_test_schema();
    constexpr size_t THREADS = 4;
    constexpr size_t ITERS_PER_THREAD = 25;
    const size_t total_frames = THREADS * ITERS_PER_THREAD;

    auto relay = std::make_shared<Relay>(zero_clock());

    auto tx_count = std::make_shared<std::atomic<size_t>>(0);
    relay->add_side_packed("SRC", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const auto dst = relay->add_side_packed("DST", [tx_count](std::span<const uint8_t> bytes) -> Result<void> {
        EXPECT_FALSE(bytes.empty());
        if (packed_frame_type(bytes) == DataType::named("GPS_DATA")) tx_count->fetch_add(1);
        return Ok();
    });
    advertise_side(*relay, dst, "DST_SIDE", DataEndpoint::named("SD_CARD"));
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    std::vector<std::thread> threads;
    for (size_t tid = 0; tid < THREADS; ++tid) {
        threads.emplace_back([relay, tid] {
            for (size_t i = 0; i < ITERS_PER_THREAD; ++i) {
                const auto idx = static_cast<uint8_t>(tid * ITERS_PER_THREAD + i);
                // Unique value per (thread, iteration) to avoid dedup.
                const auto frame = wire_for_value(idx);
                EXPECT_TRUE(relay->rx_packed_from_side(0, frame).is_ok());
            }
        });
    }
    for (auto& t : threads) t.join();

    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok()) << "drain failed";

    EXPECT_EQ(tx_count->load(), total_frames);
}

TEST(P2pRelay, SideTxReentryDefersRecursiveQueueDrains) {
    auto relay = std::make_shared<Relay>(zero_clock());
    auto remaining = std::make_shared<std::atomic<size_t>>(6);
    const auto ingress = relay->add_side_packed("INGRESS", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });

    auto loop_hits = std::make_shared<std::atomic<size_t>>(0);
    auto in_tx = std::make_shared<std::atomic<bool>>(false);
    auto reentered = std::make_shared<std::atomic<bool>>(false);
    // The handler holds a weak reference: upstream's `Arc` cycle is leaked
    // by the test process; a weak_ptr avoids the C++ cycle without changing
    // behaviour while the relay is alive.
    std::weak_ptr<Relay> weak = relay;
    relay->add_side_packed("LOOP", [=](std::span<const uint8_t> bytes) -> Result<void> {
        loop_hits->fetch_add(1);
        if (in_tx->exchange(true)) reentered->store(true);
        // `try_update(.., |n| n.checked_sub(1)).is_ok()`
        size_t n = remaining->load();
        bool took = false;
        while (n > 0) {
            if (remaining->compare_exchange_weak(n, n - 1)) {
                took = true;
                break;
            }
        }
        if (took) {
            auto r = weak.lock();
            if (r) {
                SEDS_TRY(r->rx_packed_from_side(ingress, bytes));
                SEDS_TRY(r->process_all_queues());
            }
        }
        in_tx->store(false);
        return Ok();
    });

    ASSERT_TRUE(relay->rx_packed_from_side(ingress, wire_for_value(1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues().is_ok());
    for (int i = 0; i < 8; ++i) ASSERT_TRUE(relay->process_all_queues().is_ok());

    EXPECT_FALSE(reentered->load());
    EXPECT_LT(remaining->load(), 6u);
    EXPECT_GT(loop_hits->load(), 0u);
}

TEST(P2pRelay, StandaloneRelayAdvancesWeightedRoutesOncePerPublication) {
    std::optional<DataEndpoint> found_ep = DataEndpoint::try_named("RELAY_SINGLE_PLAN_SINK");
    if (!found_ep) {
        auto reg = config::register_endpoint_with_description("RELAY_SINGLE_PLAN_SINK", "", false);
        ASSERT_TRUE(reg.is_ok());
        found_ep = reg.value();
    }
    const DataEndpoint endpoint = *found_ep;
    const DataEndpoint eps[] = {endpoint};
    std::optional<DataType> found_ty = DataType::try_named("RELAY_SINGLE_PLAN");
    if (!found_ty) {
        auto reg = config::register_data_type_with_description(
            "RELAY_SINGLE_PLAN", "", MessageElement::Static(16, MessageDataType::UInt8, MessageClass::Data), eps,
            ReliableMode::None, 16);
        ASSERT_TRUE(reg.is_ok());
        found_ty = reg.value();
    }
    const DataType ty = *found_ty;
    Relay relay(zero_clock());
    auto counts = std::make_shared<std::pair<std::mutex, std::array<size_t, 4>>>();
    counts->second = {0, 0, 0, 0};
    const auto ingress = relay.add_side_packet("IN", [](const Packet&) -> Result<void> { return Ok(); });
    for (size_t index = 0; index < 4; ++index) {
        const auto side = relay.add_side_packet("PATH" + std::to_string(index),
                                                [counts, index, ty](const Packet& packet) -> Result<void> {
                                                    if (packet.data_type() == ty) {
                                                        std::lock_guard<std::mutex> g(counts->first);
                                                        counts->second[index] += 1;
                                                    }
                                                    return Ok();
                                                });
        auto announce = discovery::build_discovery_announce("SINK" + std::to_string(index), 0, eps);
        ASSERT_TRUE(announce.is_ok());
        ASSERT_TRUE(relay.rx_from_side(side, std::move(announce).value()).is_ok());
        ASSERT_TRUE(relay.set_route_weight(ingress, side, 1).is_ok());
    }
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(relay.set_source_route_mode(ingress, RouteSelectionMode::Weighted).is_ok());
    for (uint64_t timestamp = 1; timestamp <= 4; ++timestamp) {
        auto pkt = Packet::make(ty, eps, "SOURCE", timestamp,
                                sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(16, 0)));
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(relay.rx_from_side(ingress, std::move(pkt).value()).is_ok());
    }
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    std::lock_guard<std::mutex> g(counts->first);
    EXPECT_EQ(counts->second, (std::array<size_t, 4>{1, 1, 1, 1}));
}

#if SEDSNET_FEATURE_TIMESYNC
TEST(P2pRelay, StandaloneRelayClockAllowanceIsCommittedOnlyAfterHandoff) {
    for (bool fail_first : {false, true}) {
        auto now = std::make_shared<std::atomic<uint64_t>>(5000);
        auto busy = std::make_shared<std::atomic<bool>>(fail_first);
        auto received = std::make_shared<std::atomic<size_t>>(0);
        Relay bridge(router::make_fn_clock([now] { return now->load(); }));
        const auto incoming = bridge.add_side_packet("ETHERNET", [](const Packet&) -> Result<void> { return Ok(); });
        const auto outgoing =
            bridge.add_side_packet("RADIO", [busy, received](const Packet& packet) -> Result<void> {
                if (packet.data_type() == DataType::TIME_SYNC_ANNOUNCE) {
                    if (busy->load()) return Err(TelemetryError::Io("side tx busy"));
                    received->fetch_add(1);
                }
                return Ok();
            });
        ASSERT_TRUE(bridge.note_side_link_probe_sample(outgoing, 250, 5000).is_ok());
        // `encode_slice_le(&[1u64, 1792640000000 + stamp])`.
        auto packet = [](uint64_t stamp) {
            std::vector<uint8_t> payload;
            for (uint64_t v : {uint64_t{1}, uint64_t{1792640000000} + stamp}) {
                for (int i = 0; i < 8; ++i) payload.push_back(static_cast<uint8_t>(v >> (8 * i)));
            }
            const DataEndpoint eps[] = {DataEndpoint::TIME_SYNC};
            auto pkt = Packet::make(DataType::TIME_SYNC_ANNOUNCE, eps, "GS", stamp,
                                    sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
            if (pkt.is_err()) std::abort();
            return std::move(pkt).value();
        };
        ASSERT_TRUE(bridge.rx_from_side(incoming, packet(5000)).is_ok());
        ASSERT_TRUE(bridge.drain_queues_with_timeout(0).is_ok());
        if (fail_first) {
            EXPECT_EQ(received->load(), 0u);
            busy->store(false);
            now->store(5010);
            ASSERT_TRUE(bridge.drain_queues_with_timeout(0).is_ok());
        }
        EXPECT_EQ(received->load(), 1u);
        now->store(6000);
        ASSERT_TRUE(bridge.rx_from_side(incoming, packet(6000)).is_ok());
        ASSERT_TRUE(bridge.drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(received->load(), 1u);
        now->store(35010);
        ASSERT_TRUE(bridge.note_side_link_probe_sample(outgoing, 250, 5000).is_ok());
        ASSERT_TRUE(bridge.rx_from_side(incoming, packet(35010)).is_ok());
        ASSERT_TRUE(bridge.drain_queues_with_timeout(0).is_ok());
        EXPECT_EQ(received->load(), 2u);
    }
}
#endif  // SEDSNET_FEATURE_TIMESYNC

}  // namespace
