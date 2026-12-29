// Port of upstream tests/fair_admission.rs.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "alloc_support.hpp"
#include "config.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream's allocator tracks the live bytes of every allocation in the
// process (a global atomic, all threads).
namespace {
std::atomic<size_t> LIVE{0};
std::atomic<size_t> BUDGET{SIZE_MAX};
std::atomic<size_t> REFUSED{0};
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t size, std::size_t) {
    LIVE.fetch_add(size, std::memory_order_relaxed);
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t size, std::size_t) { LIVE.fetch_sub(size, std::memory_order_relaxed); }

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideOptions;

size_t sat_add(size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; }

bool probe(size_t additional, size_t, uint32_t) {
    bool allowed = sat_add(sat_add(LIVE.load(std::memory_order_relaxed), additional), 4096) <=
                   BUDGET.load(std::memory_order_relaxed);
    if (!allowed) REFUSED.fetch_add(1, std::memory_order_relaxed);
    return allowed;
}

struct Reset {
    bool armed = true;
    Reset() = default;
    Reset(Reset&& o) noexcept : armed(o.armed) { o.armed = false; }
    ~Reset() {
        if (armed) memory_admission::set_probe_v2(nullptr);
    }
};

Reset pressure(std::span<const uint8_t> wire) {
    // Require real reclamation while preserving the entire work estimate and
    // 4 KiB reserve. The system allocator remains unlimited for observation.
    BUDGET.store(LIVE.load(std::memory_order_relaxed) + wire.size() * 3 + 2048 + 4096 - 1, std::memory_order_relaxed);
    memory_admission::set_probe_v2(&probe);
    return Reset{};
}

SharedSlice<uint8_t> f32_bytes(float value) {
    uint8_t b[4];
    std::memcpy(b, &value, 4);  // to_le_bytes (little-endian hosts)
    return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(b, 4));
}

using Values = std::shared_ptr<std::vector<float>>;
using ValuesLock = std::shared_ptr<std::mutex>;

ArcFn<Result<void>(const Packet&)> record_values(Values values, ValuesLock mu) {
    return ArcFn<Result<void>(const Packet&)>([values, mu](const Packet& p) -> Result<void> {
        SEDS_TRY_ASSIGN(auto v, p.data_as_f32());
        std::lock_guard<std::mutex> lock(*mu);
        values->push_back(v[0]);
        return Ok();
    });
}

ArcFn<Result<void>(const Packet&)> record_type_values(Values values, ValuesLock mu, DataType ty) {
    return ArcFn<Result<void>(const Packet&)>([values, mu, ty](const Packet& p) -> Result<void> {
        if (p.data_type() == ty) {
            SEDS_TRY_ASSIGN(auto v, p.data_as_f32());
            std::lock_guard<std::mutex> lock(*mu);
            values->push_back(v[0]);
        }
        return Ok();
    });
}

ArcFn<Result<void>(std::span<const uint8_t>)> ok_side() {
    return ArcFn<Result<void>(std::span<const uint8_t>)>([](std::span<const uint8_t>) -> Result<void> { return Ok(); });
}

size_t count_of(const std::vector<float>& v, float x) { return static_cast<size_t>(std::count(v.begin(), v.end(), x)); }
bool has(const std::vector<float>& v, float x) { return std::find(v.begin(), v.end(), x) != v.end(); }

void compact_report_pressure(DataEndpoint ep, DataType ty) {
    const DataEndpoint eps[] = {ep};
    auto packet = [&](const char* sender, uint64_t timestamp, float value) {
        auto p = Packet::make(ty, eps, sender, timestamp, f32_bytes(value));
        if (p.is_err()) std::abort();
        return std::move(p).value();
    };
    auto frames = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto frames_mu = std::make_shared<std::mutex>();
    auto sender = Router::new_with_clock(RouterConfig(), router::make_fn_clock([] { return uint64_t{0}; }));
    sender->add_side_packed_with_options(
        "wire",
        ArcFn<Result<void>(std::span<const uint8_t>)>([frames, frames_mu](std::span<const uint8_t> bytes) -> Result<void> {
            std::lock_guard<std::mutex> lock(*frames_mu);
            frames->emplace_back(bytes.begin(), bytes.end());
            return Ok();
        }),
        RouterSideOptions().with_small_packet_transport(128).with_point_to_point());
    ASSERT_TRUE(sender->tx(packet("VALVE_COMPACT", 0, 0.0f)).is_ok());
    ASSERT_TRUE(sender->tx(packet("VALVE_COMPACT", 12, 3.0f)).is_ok());
    std::vector<uint8_t> compact;
    std::vector<uint8_t> full;
    {
        std::lock_guard<std::mutex> lock(*frames_mu);
        ASSERT_EQ(frames->size(), 2u);
        compact = frames->back();
        full = frames->front();
    }
    EXPECT_EQ(full[0], 0x60) << "FULL template frame";
    EXPECT_EQ(compact[0] & 0xFC, 0x70) << "COMPACT frame";
    auto incoming = wire_format::pack_packet(packet("VALVE_COMPACT", 12, 3.0f));
    std::vector<SharedSlice<uint8_t>> wires;
    for (uint64_t i = 0; i < 10; ++i) wires.push_back(wire_format::pack_packet(packet("DAQ_COMPACT", i + 1, 1.0f)));
    auto rare = wire_format::pack_packet(packet("VALVE_COMPACT", 11, 2.0f));
    auto seen = std::make_shared<std::vector<float>>();
    auto seen_mu = std::make_shared<std::mutex>();
    auto router = Router::make(RouterConfig::make({EndpointHandler::new_packet_handler(ep, record_values(seen, seen_mu))}));
    auto side = router->add_side_packed_with_options(
        "can", ok_side(), RouterSideOptions().with_small_packet_transport(128).with_point_to_point());
    ASSERT_TRUE(router->rx_packed_from_side(full, side).is_ok());
    {
        std::lock_guard<std::mutex> lock(*seen_mu);
        seen->clear();
    }
    for (const auto& wire : wires) ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side).is_ok());
    ASSERT_TRUE(router->rx_packed_queue_from_side(rare, side).is_ok());
    size_t before = router->export_runtime_stats().queues.rx_len;
    std::vector<uint8_t> corrupt = compact;
    {
        auto reset = pressure(incoming);
        corrupt.back() ^= 1;
        EXPECT_TRUE(router->rx_packed_queue_from_side(corrupt, side).is_err());
        EXPECT_EQ(router->export_runtime_stats().queues.rx_len, before) << "bad wrapper CRC cannot reclaim backlog";
        auto accepted = router->rx_packed_queue_from_side(compact, side);
        EXPECT_TRUE(accepted.is_ok())
            << "compact reconstruction must reclaim dominant bulk before refusing low-rate telemetry";
    }
    ASSERT_TRUE(router->process_all_queues().is_ok());
    {
        std::lock_guard<std::mutex> lock(*seen_mu);
        EXPECT_TRUE(has(*seen, 2.0f) && has(*seen, 3.0f));
        EXPECT_LT(count_of(*seen, 1.0f), 10u);
    }

    auto relay_seen = std::make_shared<std::vector<float>>();
    auto relay_mu = std::make_shared<std::mutex>();
    relay::Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    auto input = relay.add_side_packed_with_options(
        "can", ok_side(), relay::RelaySideOptions().with_small_packet_transport(128).with_point_to_point());
    auto output_side = relay.add_side_packet("pico", record_type_values(relay_seen, relay_mu, ty));
    ASSERT_TRUE(relay.set_route(input, output_side, true).is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(input, full).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    {
        std::lock_guard<std::mutex> lock(*relay_mu);
        relay_seen->clear();
    }
    for (const auto& wire : wires) ASSERT_TRUE(relay.rx_packed_from_side(input, wire).is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(input, rare).is_ok());
    size_t relay_before = relay.export_runtime_stats().queues.rx_len;
    {
        auto reset = pressure(incoming);
        EXPECT_TRUE(relay.rx_packed_from_side(input, corrupt).is_err());
        EXPECT_EQ(relay.export_runtime_stats().queues.rx_len, relay_before);
        EXPECT_TRUE(relay.rx_packed_from_side(input, compact).is_ok())
            << "standalone Relay must retain fair admission before compact expansion";
    }
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    std::lock_guard<std::mutex> lock(*relay_mu);
    EXPECT_TRUE(has(*relay_seen, 2.0f) && has(*relay_seen, 3.0f));
    EXPECT_LT(count_of(*relay_seen, 1.0f), 10u);
}

TEST(FairAdmission, GatewayAndStandaloneRelayReclaimDominantSenderBeforeRefusingValveReport) {
    auto ep_r = config::register_endpoint("FAIR_BULK_DEST", false);
    ASSERT_TRUE(ep_r.is_ok());
    const DataEndpoint ep = ep_r.value();
    const DataEndpoint eps[] = {ep};
    auto ty_r = config::register_data_type_with_description(
        "FAIR_FLOAT_REPORT", "", MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
        ReliableMode::None, 0);
    ASSERT_TRUE(ty_r.is_ok());
    const DataType ty = ty_r.value();
    auto make = [&](const char* sender, uint64_t tick, float value) {
        auto p = Packet::make(ty, eps, sender, tick, f32_bytes(value));
        if (p.is_err()) std::abort();
        return wire_format::pack_packet(p.value());
    };
    compact_report_pressure(ep, ty);
    std::vector<SharedSlice<uint8_t>> wires;
    for (uint64_t i = 0; i < 10; ++i) wires.push_back(make("DAQ", i + 1, 1.0f));
    auto rare = make("VALVE", 11, 2.0f);
    auto incoming = make("VALVE", 12, 3.0f);
    auto seen = std::make_shared<std::vector<float>>();
    auto seen_mu = std::make_shared<std::mutex>();
    auto router = Router::make(RouterConfig::make({EndpointHandler::new_packet_handler(ep, record_values(seen, seen_mu))}));
    auto side = router->add_side_packed("can", ok_side());
    for (const auto& wire : wires) ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side).is_ok());
    ASSERT_TRUE(router->rx_packed_queue_from_side(rare, side).is_ok());
    size_t before = router->export_runtime_stats().queues.rx_len;
    auto heavy_incoming = make("DAQ", 13, 1.0f);
    Result<void> refused = Ok();
    {
        auto reset = pressure(heavy_incoming);
        refused = router->rx_packed_queue_from_side(heavy_incoming, side);
    }
    EXPECT_TRUE(refused.is_err()) << "the dominant sender must not evict a smaller peer";
    EXPECT_EQ(router->export_runtime_stats().queues.rx_len, before);
    {
        auto reset = pressure(incoming);
        EXPECT_TRUE(router->rx_packed_queue_from_side(incoming, side).is_ok())
            << "low-rate valve report must reclaim queued DAQ bulk";
    }
    EXPECT_EQ(router->export_runtime_stats().queues.rx_len, before)
        << "one old bulk item is replaced, not retained indefinitely";
    ASSERT_TRUE(router->process_all_queues().is_ok());
    {
        std::lock_guard<std::mutex> lock(*seen_mu);
        EXPECT_EQ(count_of(*seen, 1.0f), 9u);
        EXPECT_TRUE(has(*seen, 2.0f) && has(*seen, 3.0f)) << "both existing and fresh valve reports survive";
    }

    auto relay_seen = std::make_shared<std::vector<float>>();
    auto relay_mu = std::make_shared<std::mutex>();
    relay::Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    auto input = relay.add_side_packed("can", ok_side());
    auto output_side = relay.add_side_packet("pico", record_type_values(relay_seen, relay_mu, ty));
    ASSERT_TRUE(relay.set_route(input, output_side, true).is_ok());
    for (const auto& wire : wires) ASSERT_TRUE(relay.rx_packed_from_side(input, wire).is_ok());
    ASSERT_TRUE(relay.rx_packed_from_side(input, rare).is_ok());
    size_t relay_before = relay.export_runtime_stats().queues.rx_len;
    {
        auto reset = pressure(incoming);
        EXPECT_TRUE(relay.rx_packed_from_side(input, incoming).is_ok())
            << "standalone relay must apply the same fair reclamation";
    }
    EXPECT_EQ(relay.export_runtime_stats().queues.rx_len, relay_before);
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    std::lock_guard<std::mutex> lock(*relay_mu);
    EXPECT_EQ(count_of(*relay_seen, 1.0f), 9u);
    EXPECT_TRUE(has(*relay_seen, 2.0f) && has(*relay_seen, 3.0f));
    EXPECT_GE(REFUSED.load(std::memory_order_relaxed), 2u)
        << "both paths must actually hit memory refusal before recovering";
}

}  // namespace
#endif
