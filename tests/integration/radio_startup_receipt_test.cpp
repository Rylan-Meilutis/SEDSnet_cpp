// Port of upstream tests/radio_startup_receipt.rs.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace radio_startup_receipt {

using namespace sedsnet;
using namespace sedsnet::router;

/// Upstream `Restore`: puts the saved runtime tuning back on drop.
struct Restore {
    config::RuntimeTuningConfig saved;
    ~Restore() {
        auto r = config::set_runtime_tuning_config(saved);
        EXPECT_TRUE(r.is_ok());
    }
};

struct WireLog {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    void push(std::span<const uint8_t> wire) {
        std::lock_guard<std::mutex> g(m);
        frames.emplace_back(wire.begin(), wire.end());
    }
    std::optional<std::vector<uint8_t>> first() {
        std::lock_guard<std::mutex> g(m);
        if (frames.empty()) return std::nullopt;
        return frames.front();
    }
};

static std::unique_ptr<Clock> clock_of(const std::shared_ptr<std::atomic<uint64_t>>& now) {
    return make_fn_clock([now] { return now->load(std::memory_order_relaxed); });
}

}  // namespace radio_startup_receipt

TEST(RadioStartupReceipt, CapturedRadioStartupReceiptSurvivesBoundedRetryTuning) {
    using namespace sedsnet;
    using namespace sedsnet::router;
    using namespace radio_startup_receipt;
    const config::RuntimeTuningConfig saved = config::runtime_tuning_config();
    Restore restore{saved};
    auto ep_r = config::register_endpoint_with_description("LATE_RADIO_GS", "", false);
    ASSERT_TRUE(ep_r.is_ok());
    DataEndpoint ep = ep_r.value();
    auto ty_r = config::register_data_type_with_description(
        "LATE_RADIO_WARNING", "", MessageElement::Dynamic(MessageDataType::String, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 0);
    ASSERT_TRUE(ty_r.is_ok());
    DataType ty = ty_r.value();
    for (uint32_t retries : {8u, 24u}) {
        SCOPED_TRACE(retries);
        config::RuntimeTuningConfig tuning = saved;
        tuning.reliable_max_retries = retries;
        tuning.reliable_retransmit_ms = 200;
        ASSERT_TRUE(config::set_runtime_tuning_config(tuning).is_ok());
        ASSERT_EQ(config::runtime_tuning_config().reliable_max_end_to_end_pending,
                  saved.reliable_max_end_to_end_pending);
        ASSERT_EQ(config::runtime_tuning_config().reliable_max_pending, saved.reliable_max_pending);
        auto now = std::make_shared<std::atomic<uint64_t>>(592);
        auto source = Router::new_with_clock(RouterConfig().with_sender("FC"), clock_of(now));
        auto frames = std::make_shared<WireLog>();
        RouterSideId side = source->add_side_packed("radio", [frames, ty](std::span<const uint8_t> wire) {
            auto e = wire_format::peek_envelope(wire);
            if (e.is_ok() && e.value().ty == ty) frames->push(wire);
            return Ok();
        });
        auto count = std::make_shared<std::atomic<size_t>>(0);
        std::vector<EndpointHandler> handlers;
        handlers.push_back(EndpointHandler::new_packet_handler(ep, [count](const Packet&) {
            count->fetch_add(1, std::memory_order_relaxed);
            return Ok();
        }));
        auto sink = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("GS"), clock_of(now));
        auto receipts = std::make_shared<WireLog>();
        RouterSideId sink_side = sink->add_side_packed("radio", [receipts](std::span<const uint8_t> wire) {
            auto e = wire_format::peek_envelope(wire);
            if (e.is_ok() && e.value().ty == DataType::RELIABLE_ACK) receipts->push(wire);
            return Ok();
        });
        std::vector<discovery::TopologyBoardNode> boards = {discovery::TopologyBoardNode{"GS", {ep}, {}, {}}};
        auto topology = discovery::build_discovery_topology("GS", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(source->rx_from_side(topology.value(), side).is_ok());
        ASSERT_TRUE(source->drain_queues_with_timeout(0).is_ok());
        static constexpr std::string_view text = "SD unavailable; flight/network continue";
        auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "FC", 441,
                                SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(
                                    reinterpret_cast<const uint8_t*>(text.data()), text.size())));
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(source->tx(std::move(pkt).value()).is_ok());
        auto wire = frames->first();
        ASSERT_TRUE(wire.has_value());
        ASSERT_TRUE(sink->rx_packed_from_side(*wire, sink_side).is_ok());
        ASSERT_TRUE(sink->drain_queues_with_timeout(0).is_ok());
        auto receipt_opt = receipts->first();
        ASSERT_TRUE(receipt_opt.has_value()) << "receiver generated actual receipt";
        std::vector<uint8_t> receipt = *receipt_opt;
        std::optional<std::pair<uint64_t, TelemetryError>> exhausted;
        for (uint64_t ms = 792; ms <= 2792; ms += 200) {
            now->store(ms, std::memory_order_relaxed);
            auto r = source->drain_queues_with_timeout(0);
            if (r.is_err()) {
                exhausted.emplace(ms, std::move(r).error());
                break;
            }
        }
        if (retries == 8) {
            ASSERT_TRUE(exhausted.has_value() && exhausted->first == 2392 &&
                        exhausted->second.is(TelemetryError::Kind::HandlerError,
                                             "ordered end-to-end delivery exhausted retries"))
                << (exhausted ? std::to_string(exhausted->first) + " " + exhausted->second.to_string()
                              : std::string("None"));
        } else {
            ASSERT_FALSE(exhausted.has_value())
                << "late radio receipt must remain within bounded retry window: " << exhausted->first << " "
                << exhausted->second.to_string();
            ASSERT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_count, 1u);
        }
        now->store(2820, std::memory_order_relaxed);
        ASSERT_TRUE(source->rx_packed_from_side(receipt, side).is_ok());
        ASSERT_TRUE(source->drain_queues_with_timeout(0).is_ok());
        ASSERT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_count, 0u);
        ASSERT_EQ(count->load(std::memory_order_relaxed), 1u);
        now->store(10000, std::memory_order_relaxed);
        ASSERT_TRUE(source->drain_queues_with_timeout(0).is_ok());
    }
}

#endif  // SEDSNET_FEATURE_STD
