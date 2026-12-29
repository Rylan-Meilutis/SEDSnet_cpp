// Port of upstream tests/shared_budget_egress.rs.
//! Incomplete foreign catalogs must share admission with queued work.
//! All definitions are caller-owned; no application identifiers enter the SDK.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "crc32.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// `#![cfg(feature = "std")]` upstream.
#if SEDSNET_FEATURE_STD

// Mirrors upstream tests/support/side_chunk.rs (only what this file uses):
// side-transport chunk frames (kind 0x61),
// `0x61 | transfer u16 LE | ULEB128 position | bytes | CRC32 LE`, where
// position = total * (total - 1) / 2 + index.
namespace shared_budget_egress_side_chunk {

/// A chunk frame; `transfer` is truncated to its 16-bit wire form.
static std::vector<uint8_t> chunk_frame(uint32_t transfer, uint16_t index, uint16_t total,
                                        std::span<const uint8_t> payload) {
    std::vector<uint8_t> out{0x61};
    const auto t = static_cast<uint16_t>(transfer);
    out.push_back(static_cast<uint8_t>(t & 0xff));
    out.push_back(static_cast<uint8_t>(t >> 8));
    uint64_t position = uint64_t{total} * (uint64_t{total} - 1) / 2 + uint64_t{index};
    for (;;) {
        const auto byte = static_cast<uint8_t>(position & 0x7f);
        position >>= 7;
        if (position == 0) {
            out.push_back(byte);
            break;
        }
        out.push_back(byte | 0x80);
    }
    out.insert(out.end(), payload.begin(), payload.end());
    const uint32_t crc = sedsnet::crc32::crc32_software(out);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(crc >> (8 * i)));
    return out;
}

}  // namespace shared_budget_egress_side_chunk

namespace sedsnet::shared_budget_egress_test {
namespace {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using relay::Relay;
using relay::RelayConfig;
using relay::RelaySideId;

constexpr size_t BUDGET = 32 * 1024;

template <class T>
T must(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

void must_ok(Result<void> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
}

/// Upstream `isolated`: re-runs the named test alone in a child process
/// (here a threadsafe gtest death test, which re-executes this binary with a
/// filter for the current test) and requires it to exit successfully.
template <class F>
void isolated(F run) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            run();
            std::fflush(nullptr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

config::RuntimeMemoryConfig memory() { return must(config::RuntimeMemoryConfig::make(BUDGET, 16, 2048, 1.0)); }

std::pair<DataEndpoint, DataType> definition(const std::string& prefix, ReliableMode reliable) {
    const DataEndpoint ep = must(config::register_endpoint_with_description(prefix + "_ENDPOINT", "", false));
    const DataEndpoint eps[] = {ep};
    const DataType ty = must(config::register_data_type_with_description(
        prefix + "_REPORT", "", MessageElement::Static(44, MessageDataType::UInt8, MessageClass::Data), eps,
        reliable, 0));
    return {ep, ty};
}

std::pair<std::vector<uint8_t>, DataType> catalog(const std::string& prefix) {
    std::vector<config::OwnedDataTypeDefinition> types;
    for (size_t index = 0; index < 64; ++index) {
        char suffix[8];
        std::snprintf(suffix, sizeof suffix, "%03zu", index);
        std::string name = prefix + "_CALLER_DEFINED_REPORT_" + suffix;
        config::OwnedDataTypeDefinition def;
        def.id = DataType::identity(name);
        def.name = name;
        def.description = std::string();
        def.element = MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data);
        def.endpoints = {};
        def.reliable = ReliableMode::None;
        def.priority = 0;
        def.e2e_encryption = E2eEncryptionPolicy::PreferOff;
        types.push_back(std::move(def));
    }
    const DataType marker = types[0].id;
    EXPECT_FALSE(config::data_type_exists(marker));
    const Packet packet = must(discovery::build_discovery_schema_from_owned_snapshot(
        prefix, 1, config::OwnedRuntimeSchemaSnapshot{{}, std::move(types)}));
    return {wire_format::pack_packet(packet).to_vec(), marker};
}

/// `raw.chunks(112)`.
std::vector<std::span<const uint8_t>> chunks(const std::vector<uint8_t>& raw, size_t size) {
    std::vector<std::span<const uint8_t>> out;
    for (size_t off = 0; off < raw.size(); off += size) {
        out.emplace_back(raw.data() + off, std::min(size, raw.size() - off));
    }
    return out;
}

std::vector<uint8_t> fragment(uint32_t id, size_t index, const std::vector<std::span<const uint8_t>>& parts) {
    return shared_budget_egress_side_chunk::chunk_frame(id, static_cast<uint16_t>(index),
                                                        static_cast<uint16_t>(parts.size()), parts[index]);
}

std::array<uint8_t, 44> report_value(uint64_t stamp) {
    std::array<uint8_t, 44> value{};
    for (int i = 0; i < 8; ++i) value[i] = static_cast<uint8_t>(stamp >> (8 * i));
    return value;
}

std::string debug_array(const std::array<uint32_t, 16>& a) {
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < a.size(); ++i) out << (i ? ", " : "") << a[i];
    out << ']';
    return out.str();
}

Result<void> ignore_bytes(std::span<const uint8_t>) { return Ok(); }

std::unique_ptr<router::Clock> clock_from(const std::shared_ptr<std::atomic<uint64_t>>& clock) {
    auto now = clock;
    return router::make_fn_clock([now] { return now->load(std::memory_order_relaxed); });
}

void incomplete_catalogs_leave_ordinary_admission_credit() {
    const auto [ep, ty] = definition("CREDIT_ADMISSION", ReliableMode::None);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto seen = hits;
    auto node = Router::new_with_clock(
        must(RouterConfig::make({EndpointHandler::new_packet_handler(ep,
                                                                     [seen](const Packet&) -> Result<void> {
                                                                         seen->fetch_add(1, std::memory_order_relaxed);
                                                                         return Ok();
                                                                     })})
                 .with_sender("CALLER")
                 .with_memory_config(memory())),
        clock_from(clock));
    const std::array<RouterSideId, 2> sides{node->add_side_packed("first", ignore_bytes),
                                            node->add_side_packed("second", ignore_bytes)};
    node->clear_queues();
    const auto raw = catalog("INCOMPLETE_FOREIGN_CATALOG").first;
    const auto parts = chunks(raw, 112);
    size_t admitted = 0;
    uint32_t peak = 0;
    for (uint32_t round = 0; round < 8; ++round) {
        for (size_t link = 0; link < sides.size(); ++link) {
            const RouterSideId side = sides[link];
            for (size_t index = 0; index + 1 < parts.size(); ++index) {
                clock->fetch_add(1, std::memory_order_relaxed);
                must_ok(node->rx_packed_queue_from_side(
                    fragment(10 + round * 2 + static_cast<uint32_t>(link), index, parts), side));
                const auto before = node->memory_counters();
                peak = std::max(peak, before[2]);
                const auto value = report_value(clock->load(std::memory_order_relaxed));
                auto result = node->log_queue<uint8_t>(ty, std::span<const uint8_t>(value));
                ASSERT_TRUE(result.is_ok()) << "incomplete ingress blocked ordinary admission: "
                                            << result.error().to_string()
                                            << "; queue=" << debug_array(node->queue_counters())
                                            << "; memory=" << debug_array(before);
                admitted += 1;
                must_ok(node->process_tx_queue());
                ASSERT_LE(node->memory_counters()[2], static_cast<uint32_t>(BUDGET));
            }
        }
    }
    EXPECT_EQ(hits->load(std::memory_order_relaxed), admitted);
    EXPECT_GT(peak, static_cast<uint32_t>(BUDGET / 2)) << "fixture did not create shared pressure";
}

TEST(SharedBudgetEgress, IncompleteCatalogsLeaveOrdinaryAdmissionCredit) {
    isolated(incomplete_catalogs_leave_ordinary_admission_credit);
}

struct Wire {
    std::mutex mu;
    std::deque<std::vector<uint8_t>> frames;
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> g(mu);
        frames.emplace_back(b.begin(), b.end());
    }
    bool pop(std::vector<uint8_t>& out) {
        std::lock_guard<std::mutex> g(mu);
        if (frames.empty()) return false;
        out = std::move(frames.front());
        frames.pop_front();
        return true;
    }
};

void reliable_owners_and_interleaved_catalogs_both_progress() {
    const auto [ep, ty] = definition("CREDIT_RELIABLE", ReliableMode::Unordered);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto outgoing = std::make_shared<Wire>();
    auto returning = std::make_shared<Wire>();
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto seen = hits;
    auto receipts = std::make_shared<std::atomic<size_t>>(0);
    auto ack_seen = receipts;
    auto source = Router::new_with_clock(
        must(RouterConfig::make({}).with_sender("PUBLISHER").with_memory_config(memory())), clock_from(clock));
    auto tx = outgoing;
    const RouterSideId first = source->add_side_packed("first", [tx](std::span<const uint8_t> b) -> Result<void> {
        tx->push(b);
        return Ok();
    });
    const RouterSideId second = source->add_side_packed("second", ignore_bytes);
    auto sink = Router::new_with_clock(
        must(RouterConfig::make({EndpointHandler::new_packet_handler(ep,
                                                                     [seen](const Packet& p) -> Result<void> {
                                                                         EXPECT_EQ(p.payload().size(), 44u);
                                                                         seen->fetch_add(1, std::memory_order_relaxed);
                                                                         return Ok();
                                                                     })})
                 .with_sender("SUBSCRIBER")
                 .with_memory_config(memory())),
        clock_from(clock));
    auto back = returning;
    const RouterSideId sink_side =
        sink->add_side_packed("first", [back, ack_seen](std::span<const uint8_t> b) -> Result<void> {
            auto env = wire_format::peek_envelope(b);
            if (env.is_ok() && env.value().ty == DataType::RELIABLE_ACK) {
                ack_seen->fetch_add(1, std::memory_order_relaxed);
            }
            back->push(b);
            return Ok();
        });
    source->clear_queues();
    sink->clear_queues();
    const DataEndpoint announced[] = {ep};
    must_ok(source->rx_from_side(must(discovery::build_discovery_announce("SUBSCRIBER", 1, announced)), first));
    source->clear_queues();
    const std::array<std::pair<std::vector<uint8_t>, DataType>, 2> catalogs{catalog("FOREIGN_ALPHA"),
                                                                           catalog("FOREIGN_BETA")};
    const std::array<std::vector<std::span<const uint8_t>>, 2> parts{chunks(catalogs[0].first, 112),
                                                                     chunks(catalogs[1].first, 112)};
    std::array<size_t, 2> cursors{0, 0};
    std::array<bool, 2> complete{false, false};
    size_t pending_peak = 0;
    const std::array<RouterSideId, 2> stream_sides{first, second};
    for (uint64_t tick = 0; tick < 400; ++tick) {
        clock->store(tick * 16, std::memory_order_relaxed);
        if (tick % 2 == 0) {
            for (size_t stream = 0; stream < 2; ++stream) {
                if (complete[stream]) continue;
                const size_t i = cursors[stream];
                must_ok(source->rx_packed_queue_from_side(
                    fragment(100 + static_cast<uint32_t>(stream), i, parts[stream]), stream_sides[stream]));
                cursors[stream] = (i + 1) % parts[stream].size();
            }
        }
        const auto value = report_value(tick * 16);
        must_ok(source->log_queue<uint8_t>(ty, std::span<const uint8_t>(value)));
        for (int pass = 0; pass < 4; ++pass) {
            must_ok(source->process_tx_queue());
            pending_peak =
                std::max(pending_peak, source->export_runtime_stats().reliable.end_to_end_pending_count);
            std::vector<uint8_t> bytes;
            while (outgoing->pop(bytes)) must_ok(sink->rx_packed_queue_from_side(bytes, sink_side));
            must_ok(sink->process_all_queues());
            while (returning->pop(bytes)) must_ok(source->rx_packed_queue_from_side(bytes, first));
            must_ok(source->process_rx_queue());
        }
        for (size_t s = 0; s < 2; ++s) complete[s] = config::data_type_exists(catalogs[s].second);
        ASSERT_LE(source->memory_counters()[2], static_cast<uint32_t>(BUDGET));
    }
    EXPECT_TRUE(complete[0] && complete[1]) << "catalogs never completed under continuous reports";
    EXPECT_EQ(hits->load(std::memory_order_relaxed), 400u) << "accepted reliable owners repeated or vanished";
    EXPECT_GE(receipts->load(std::memory_order_relaxed), 400u);
    EXPECT_GT(pending_peak, 0u);
    EXPECT_EQ(source->export_runtime_stats().reliable.end_to_end_pending_count, 0u);
}

TEST(SharedBudgetEgress, ReliableOwnersAndInterleavedCatalogsBothProgress) {
    isolated(reliable_owners_and_interleaved_catalogs_both_progress);
}

void forwarding_only_role_preserves_transit_admission() {
    const auto [ep, ty] = definition("CREDIT_TRANSIT", ReliableMode::None);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    auto seen = hits;
    Relay relay(must(RelayConfig{}.with_sender("FORWARDER").with_memory_config(memory())), clock_from(clock));
    const RelaySideId first = relay.add_side_packed("first", ignore_bytes);
    const DataType wanted = ty;
    const RelaySideId second = relay.add_side_packed("second", [seen, wanted](std::span<const uint8_t> bytes) -> Result<void> {
        auto env = wire_format::peek_envelope(bytes);
        if (env.is_ok() && env.value().ty == wanted) seen->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    relay.clear_queues();
    const DataEndpoint announced[] = {ep};
    must_ok(relay.rx_from_side(second, must(discovery::build_discovery_announce("TRANSIT_SUBSCRIBER", 1, announced))));
    must_ok(relay.process_all_queues());
    const auto raw = catalog("TRANSIT_FOREIGN_CATALOG").first;
    const auto parts = chunks(raw, 112);
    size_t sent = 0;
    const DataEndpoint eps[] = {ep};
    for (uint32_t round = 0; round < 4; ++round) {
        for (RelaySideId side : {first, second}) {
            for (size_t index = 0; index + 1 < parts.size(); ++index) {
                clock->fetch_add(1, std::memory_order_relaxed);
                must_ok(relay.rx_packed_from_side(
                    side, fragment(200 + round * 2 + static_cast<uint32_t>(side), index, parts)));
                const uint64_t now = clock->load(std::memory_order_relaxed);
                const auto value = report_value(now);
                must_ok(relay.rx_from_side(
                    first, must(Packet::make(ty, eps, "ORIGINAL_PUBLISHER", now,
                                             SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(value))))));
                must_ok(relay.process_all_queues());
                sent += 1;
                ASSERT_LE(relay.export_runtime_stats().queues.shared_queue_bytes_used, BUDGET);
            }
        }
    }
    EXPECT_EQ(hits->load(std::memory_order_relaxed), sent) << "forwarding-only role lost admitted transit";
}

TEST(SharedBudgetEgress, ForwardingOnlyRolePreservesTransitAdmission) {
    isolated(forwarding_only_role_preserves_transit_admission);
}

}  // namespace
}  // namespace sedsnet::shared_budget_egress_test
#endif
