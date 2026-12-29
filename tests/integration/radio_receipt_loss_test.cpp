// Port of upstream tests/radio_receipt_loss.rs.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace radio_receipt_loss {

using namespace sedsnet;
using namespace sedsnet::router;

struct Frame {
    uint64_t at;
    size_t node;
    RouterSideId side;
    std::vector<uint8_t> bytes;
};

/// Restores the saved runtime tuning on scope exit (upstream `Restore`).
struct Restore {
    config::RuntimeTuningConfig saved;
    ~Restore() {
        auto r = config::set_runtime_tuning_config(saved);
        EXPECT_TRUE(r.is_ok());
    }
};

struct Scenario {
    uint32_t retry_ms;
    bool bridge_reader;
    bool drop_receipt;
    bool extra_child;
    bool extra_proxy;
};

static std::string scenario_debug(const Scenario& c) {
    return "Scenario { retry_ms: " + std::to_string(c.retry_ms) +
           ", bridge_reader: " + (c.bridge_reader ? "true" : "false") +
           ", drop_receipt: " + (c.drop_receipt ? "true" : "false") +
           ", extra_child: " + (c.extra_child ? "true" : "false") +
           ", extra_proxy: " + (c.extra_proxy ? "true" : "false") + " }";
}

static std::string pending_debug(const std::vector<diagnostics::ReliablePendingStats>& pending) {
    std::string out = "[";
    for (const auto& p : pending) {
        out += "{packet_id: " + std::to_string(p.packet_id) + ", data_type: " + std::to_string(p.data_type.value) +
               ", destinations: " + std::to_string(p.pending_destinations.size()) +
               ", retries: " + std::to_string(p.retries) + "} ";
    }
    return out + "]";
}

static std::unique_ptr<Clock> clock_of(const std::shared_ptr<std::atomic<uint64_t>>& now) {
    return make_fn_clock([now] { return now->load(std::memory_order_relaxed); });
}

static void receipt_loss_case(const config::RuntimeTuningConfig& saved, DataEndpoint ep, DataType ty,
                              Scenario c) {
    const uint32_t retry_ms = c.retry_ms;
    const bool bridge_reader = c.bridge_reader;
    const bool drop_receipt = c.drop_receipt;
    const bool extra_child = c.extra_child;
    const bool extra_proxy = c.extra_proxy;
    SCOPED_TRACE(scenario_debug(c));

    config::RuntimeTuningConfig tuning = saved;
    tuning.reliable_retransmit_ms = retry_ms;
    tuning.reliable_max_retries = 17;
    tuning.reliable_max_return_routes = 2;
    ASSERT_TRUE(config::set_runtime_tuning_config(tuning).is_ok());
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    struct FrameQueue {
        std::mutex m;
        std::vector<Frame> frames;
        void push(Frame f) {
            std::lock_guard<std::mutex> g(m);
            frames.push_back(std::move(f));
        }
        std::vector<Frame> take_due(uint64_t ms) {
            std::lock_guard<std::mutex> g(m);
            std::vector<Frame> due;
            std::vector<Frame> keep;
            for (auto& f : frames) {
                if (f.at <= ms) {
                    due.push_back(std::move(f));
                } else {
                    keep.push_back(std::move(f));
                }
            }
            frames = std::move(keep);
            return due;
        }
    };
    auto frames = std::make_shared<FrameQueue>();
    auto effects = std::make_shared<std::atomic<size_t>>(0);
    std::vector<std::string> peer_names = {"GS", "RF", "FC"};
    if (extra_child) peer_names.emplace_back("PB");
    std::optional<size_t> proxy;
    if (extra_proxy) proxy = peer_names.size();
    if (extra_proxy) {
        peer_names.emplace_back("GW");
        peer_names.emplace_back("VB");
    }
    auto noise_ep_r = config::register_endpoint_with_description("RECEIPT_ROUTE_CHURN", "", false);
    ASSERT_TRUE(noise_ep_r.is_ok());
    DataEndpoint noise_ep = noise_ep_r.value();
    auto noise_ty_r = config::register_data_type_with_description(
        "RECEIPT_ROUTE_CHURN_DATA", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&noise_ep, 1), ReliableMode::Ordered, 0);
    ASSERT_TRUE(noise_ty_r.is_ok());
    DataType noise_ty = noise_ty_r.value();
    std::vector<std::shared_ptr<Router>> nodes;
    for (size_t i = 0; i < peer_names.size(); ++i) {
        std::vector<EndpointHandler> handlers;
        if (i == 1) {
            handlers.push_back(EndpointHandler::new_packet_handler(noise_ep, [](const Packet&) { return Ok(); }));
        }
        nodes.push_back(Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(peer_names[i]),
                                               clock_of(now)));
    }
    for (size_t index = 0; index < nodes.size(); ++index) {
        if ((index == 1 && !bridge_reader) || proxy == std::optional<size_t>(index)) continue;
        ASSERT_TRUE(nodes[index]
                        ->enable_network_variable(ty, NetworkVariablePermissions{.read = true, .write = index == 0})
                        .is_ok());
    }
    auto bridge_effects = std::make_shared<std::atomic<size_t>>(0);
    if (bridge_reader) {
        auto counter = bridge_effects;
        ASSERT_TRUE(nodes[1]
                        ->on_network_variable_update(ty,
                                                     [counter](const Packet&) {
                                                         counter->fetch_add(1, std::memory_order_relaxed);
                                                         return Ok();
                                                     })
                        .is_ok());
    }
    for (size_t index = 2; index < nodes.size(); ++index) {
        if (proxy == std::optional<size_t>(index)) continue;
        auto counter = effects;
        ASSERT_TRUE(nodes[index]
                        ->on_network_variable_update(ty,
                                                     [counter](const Packet&) {
                                                         counter->fetch_add(1, std::memory_order_relaxed);
                                                         return Ok();
                                                     })
                        .is_ok());
    }
    auto lost = std::make_shared<std::atomic<bool>>(false);
    auto child_receipts = std::make_shared<std::atomic<size_t>>(0);
    std::vector<std::tuple<size_t, size_t, RouterSideId, uint64_t>> links = {
        {0, 1, 0, 50}, {1, 0, 0, 50}, {1, 2, 0, 10}, {2, 1, 1, 10}};
    if (extra_child) links.emplace_back(3, 1, 1, 10);
    if (proxy) {
        size_t p = *proxy;
        links.emplace_back(0, p, 0, 50);
        links.emplace_back(p, 0, 1, 50);
        links.emplace_back(p, p + 1, 0, 10);
        links.emplace_back(p + 1, p, 1, 10);
    }
    const std::string case_text = scenario_debug(c);
    for (const auto& [from, to, side, delay] : links) {
        auto queue = frames;
        auto tick = now;
        auto lost_flag = lost;
        auto receipts = child_receipts;
        RouterSideOptions options;
        options.header_template_enabled = false;
        options.reliable_enabled = false;
        nodes[from]->add_side_packed_with_priority_and_options(
            "wire",
            [queue, tick, lost_flag, receipts, from = from, to = to, side = side, delay = delay, ty, extra_child,
             drop_receipt, proxy, case_text](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
                auto routing_r = wire_format::peek_envelope(bytes);
                if (routing_r.is_err()) return std::move(routing_r).error();
                const auto& routing = routing_r.value();
                DataType kind = routing.ty;
                if (kind == ty && routing.target_senders.size() != 0) {
                    EXPECT_GE(priority, 254) << "frozen control lost its class at physical callback: " << from
                                             << "->" << to << ", priority=" << int(priority) << ", " << case_text;
                }
                // A downstream CAN reflection must not reapply the proxy's
                // own value or overwrite its retained upstream receipt route.
                if (from == 1 && to == 2 && kind == ty) {
                    queue->push(Frame{tick->load(std::memory_order_relaxed) + 5, 1, 1,
                                      std::vector<uint8_t>(bytes.begin(), bytes.end())});
                }
                // One RF CAN side broadcasts the same owned frame to both
                // readers. Drop only FC's copy; PB must not satisfy FC's ACK.
                if (extra_child && from == 1 && to == 2) {
                    queue->push(Frame{tick->load(std::memory_order_relaxed) + delay, 3, side,
                                      std::vector<uint8_t>(bytes.begin(), bytes.end())});
                }
                if (tick->load(std::memory_order_relaxed) >= 1000 &&
                    ((drop_receipt && from == 2 && kind == DataType::RELIABLE_ACK) ||
                     (!drop_receipt && from == 1 && to == 2 && kind == ty)) &&
                    !lost_flag->exchange(true, std::memory_order_relaxed)) {
                    return Ok();
                }
                if (from >= 2 && proxy != std::optional<size_t>(from) && kind == DataType::RELIABLE_ACK &&
                    tick->load(std::memory_order_relaxed) >= 1000) {
                    receipts->fetch_or(size_t{1} << (from - 2), std::memory_order_relaxed);
                }
                queue->push(Frame{tick->load(std::memory_order_relaxed) + delay, to, side,
                                  std::vector<uint8_t>(bytes.begin(), bytes.end())});
                return Ok();
            },
            options);
    }
    {
        std::vector<discovery::TopologyBoardNode> boards = {
            discovery::TopologyBoardNode{"RF", {}, {}, {"FC", "GS"}},
            discovery::TopologyBoardNode{"FC", {ep}, {}, {"RF"}},
        };
        auto topology = discovery::build_discovery_topology("RF", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(nodes[0]->rx_from_side(topology.value(), 0).is_ok());
    }
    {
        std::vector<discovery::TopologyBoardNode> boards = {
            discovery::TopologyBoardNode{"FC", {ep}, {}, {"RF"}},
        };
        auto topology = discovery::build_discovery_topology("FC", 0, boards);
        ASSERT_TRUE(topology.is_ok());
        ASSERT_TRUE(nodes[1]->rx_from_side(topology.value(), 1).is_ok());
    }
    for (const auto& node : nodes) ASSERT_TRUE(node->drain_queues_with_timeout(0).is_ok());
    for (const auto& node : nodes) ASSERT_TRUE(node->announce_discovery().is_ok());
    for (uint64_t ms = 0; ms < 1000; ms += 10) {
        now->store(ms, std::memory_order_relaxed);
        for (const auto& frame : frames->take_due(ms)) {
            ASSERT_TRUE(nodes[frame.node]->rx_packed_queue_from_side(frame.bytes, frame.side).is_ok());
        }
        for (size_t index = 0; index < nodes.size(); ++index) {
            ASSERT_TRUE(nodes[index]->poll_discovery().is_ok());
            auto r = nodes[index]->drain_queues_with_timeout(0);
            ASSERT_TRUE(r.is_ok()) << peer_names[index] << " at " << now->load(std::memory_order_relaxed) << ": "
                                   << r.error().to_string();
        }
    }
    now->store(1000, std::memory_order_relaxed);
    {
        auto routes = nodes[0]->export_topology().routes;
        bool found = std::any_of(routes.begin(), routes.end(), [&](const auto& side) {
            return std::find(side.reachable_network_variables.begin(), side.reachable_network_variables.end(), ty) !=
                   side.reachable_network_variables.end();
        });
        ASSERT_TRUE(found) << "the real managed-variable owner must be discovered";
    }
    {
        auto pkt = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "GS", 1000,
                                SharedSlice<uint8_t>::copy_from({uint8_t{1}}));
        ASSERT_TRUE(pkt.is_ok());
        ASSERT_TRUE(nodes[0]->set_network_variable(std::move(pkt).value()).is_ok());
    }
    if (extra_proxy) {
        ASSERT_EQ(nodes[0]->export_reliable_pending_stats()[0].pending_destinations.size(), 2u)
            << "the publisher must freeze both next-hop proxy owners";
    }
    const size_t expected_receipts = (extra_child ? 3u : 1u) | (proxy ? (size_t{1} << (*proxy - 1)) : 0u);
    const size_t expected_effects = (extra_child ? 2u : 1u) + (extra_proxy ? 1u : 0u);
    std::optional<uint64_t> completed;
    for (uint64_t ms = 0; ms <= 1500; ms += 10) {
        now->store(1000 + ms, std::memory_order_relaxed);
        // Churn a two-entry return cache with unrelated reliable reports.
        // Active child aliases must survive, and queued parent ACKs retain
        // their chosen side even after this churn evicts the original entry.
        if (ms >= 20 && ms < 350) {
            auto noise = Packet::make(noise_ty, std::span<const DataEndpoint>(&noise_ep, 1), "GS", 1000 + ms,
                                      SharedSlice<uint8_t>::copy_from({uint8_t{0}}));
            ASSERT_TRUE(noise.is_ok());
            auto packed = wire_format::pack_packet(noise.value());
            ASSERT_TRUE(nodes[1]->rx_packed_queue_from_side(packed.span(), 0).is_ok());
        }
        for (const auto& frame : frames->take_due(1000 + ms)) {
            ASSERT_TRUE(nodes[frame.node]->rx_packed_queue_from_side(frame.bytes, frame.side).is_ok());
        }
        for (size_t index = 0; index < nodes.size(); ++index) {
            ASSERT_TRUE(nodes[index]->poll_discovery().is_ok());
            auto r = nodes[index]->drain_queues_with_timeout(0);
            ASSERT_TRUE(r.is_ok()) << peer_names[index] << " at " << now->load(std::memory_order_relaxed) << ": "
                                   << r.error().to_string();
        }
        // The bridge acknowledges the publisher once it has accepted the
        // write and owns the downstream delivery itself: recovery is done
        // when no router still owes this write to anyone.
        bool all_clear = std::all_of(nodes.begin(), nodes.end(), [&](const auto& node) {
            auto pending = node->export_reliable_pending_stats();
            return std::all_of(pending.begin(), pending.end(),
                               [&](const auto& p) { return p.data_type != ty; });
        });
        if (all_clear) {
            ASSERT_TRUE(child_receipts->load(std::memory_order_relaxed) == expected_receipts)
                << "delivery retired before every downstream receipt: bridge_reader=" << bridge_reader
                << " drop_receipt=" << drop_receipt;
            ASSERT_EQ(effects->load(std::memory_order_relaxed), expected_effects);
            completed = ms;
            break;
        }
    }
    ASSERT_TRUE(lost->load(std::memory_order_relaxed))
        << "effects=" << effects->load(std::memory_order_relaxed)
        << " pending=" << pending_debug(nodes[0]->export_reliable_pending_stats());
    ASSERT_EQ(effects->load(std::memory_order_relaxed), expected_effects)
        << "receipt loss replayed the application effect";
    ASSERT_EQ(bridge_effects->load(std::memory_order_relaxed), bridge_reader ? 1u : 0u)
        << "a reflected child delivery reapplied the bridge value";
    ASSERT_TRUE(completed.has_value()) << "the routed receipt must eventually arrive";
    if (retry_ms == 500) {
        ASSERT_GT(*completed, 500u) << "baseline must reproduce the missed 500 ms deadline";
    } else {
        ASSERT_LE(*completed, 500u) << "early retry must recover within the unchanged deadline: " << *completed;
    }
    std::printf(
        "routed recovery: bridge_reader=%s, extra_proxy=%s, drop_receipt=%s, retry=%u ms, completed=%llu ms\n",
        bridge_reader ? "true" : "false", extra_proxy ? "true" : "false", drop_receipt ? "true" : "false", retry_ms,
        static_cast<unsigned long long>(*completed));
}

}  // namespace radio_receipt_loss

// A real application effect with one lost return receipt must not be invoked
// twice. Exercise GS -> RF -> FC and both return hops with finite wire delay.
TEST(RadioReceiptLoss, OneLostRadioReceiptRecoversInsideTheConfiguredRetryWindow) {
    using namespace sedsnet;
    using namespace radio_receipt_loss;
    const config::RuntimeTuningConfig saved = config::runtime_tuning_config();
    Restore restore{saved};
    const std::pair<ReliableMode, const char*> modes[] = {{ReliableMode::Ordered, "Ordered"},
                                                          {ReliableMode::None, "None"}};
    for (const auto& [mode, mode_name] : modes) {
        auto ep_r = config::register_endpoint_with_description(std::string("RECEIPT_LOSS_FC_") + mode_name, "", false);
        ASSERT_TRUE(ep_r.is_ok());
        DataEndpoint ep = ep_r.value();
        auto ty_r = config::register_data_type_with_description(
            std::string("RECEIPT_LOSS_BUZZER_") + mode_name, "",
            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
            mode, 16);
        ASSERT_TRUE(ty_r.is_ok());
        DataType ty = ty_r.value();
        for (bool bridge_reader : {false, true}) {
            for (bool drop_receipt : {false, true}) {
                for (uint32_t retry_ms : {500u, 250u}) {
                    for (bool extra_child : {false, true}) {
                        for (bool extra_proxy : {false, true}) {
                            receipt_loss_case(saved, ep, ty,
                                              Scenario{retry_ms, bridge_reader, drop_receipt, extra_child, extra_proxy});
                            if (::testing::Test::HasFatalFailure()) return;
                        }
                    }
                }
            }
        }
    }
}

#endif  // SEDSNET_FEATURE_STD
