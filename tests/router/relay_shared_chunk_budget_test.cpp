// Port of upstream src/tests/shared_chunk_budget_relay.rs: regression for RF
// bay-1792379104896398535, incomplete RX transfers retained more than 10KiB
// of payload independently of the shared TX budget (a
// relay_legacy_contracts.rs submodule, gated on `std`).
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "packet_store.hpp"
#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using side_transport::SideChunkAssembly;

/// `StoreReset`.
struct StoreReset {
    ~StoreReset() {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        packet_store::set_default_store(nullptr);
#endif
    }
};

/// `fragment`.
std::vector<uint8_t> fragment(uint32_t id, uint16_t index, uint16_t total, std::span<const uint8_t> payload) {
    return test::test_chunk_frame(id, index, total, payload);
}
std::vector<uint8_t> fragment(uint32_t id, uint16_t index, uint16_t total, size_t len, uint8_t fill) {
    const std::vector<uint8_t> payload(len, fill);
    return fragment(id, index, total, payload);
}

/// `fixture_with_clock`.
std::tuple<std::unique_ptr<Relay>, size_t, size_t, ManualClock> fixture_with_clock() {
    (void)config::try_get_message_meta(DataType::TELEMETRY_ERROR);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    {
        auto store = packet_store::PacketStore::make(32768, 512, 512);
        if (store.is_err()) std::abort();
        packet_store::set_default_store(store.value());
    }
#endif
    ManualClock clock;
    auto node = std::make_unique<Relay>(RelayConfig{}.with_sender("RF"), clock.boxed());
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const auto a = node->add_side_packed("can", ok);
    const auto b = node->add_side_packed("radio", ok);
    node->clear_queues();
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 16384;
    }
    return {std::move(node), a, b, clock};
}

/// `fixture`.
std::tuple<std::unique_ptr<Relay>, size_t, size_t> fixture() {
    auto [node, a, b, clock] = fixture_with_clock();
    (void)clock;
    return {std::move(node), a, b};
}

/// `partials`.
size_t partials(const Relay& node) {
    auto st = node.core.state.lock();
    size_t total = 0;
    for (const auto& [side, state] : st->side_transport) {
        size_t actual = 0;
        for (const auto& [id, assembly] : state->rx_chunks) actual += assembly.byte_cost();
        EXPECT_EQ(state->rx_chunk_bytes, actual) << "per-link cache differs from retained fragments";
        total += actual;
    }
    return total;
}

/// `populate`.
void populate(const Relay& node, size_t a, size_t b) {
    for (auto [side, base] : {std::pair<size_t, uint32_t>{a, 10}, std::pair<size_t, uint32_t>{b, 20}}) {
        for (uint32_t id = base; id < base + 3; ++id) {
            for (uint16_t index = 0; index < 23; ++index) {
                ASSERT_TRUE(
                    node.core.decode_side_transport_frame(side, fragment(id, index, 28, 112, static_cast<uint8_t>(id)))
                        .is_ok());
            }
        }
    }
}

uint64_t chunk_reclaims(const Relay& node) {
    uint64_t sum = 0;
    for (const auto& s : node.export_runtime_stats().sides) sum += s.side_transport_chunk_reclaims;
    return sum;
}

std::vector<std::pair<size_t, uint32_t>> chunk_keys(const Relay& node) {
    auto st = node.core.state.lock();
    std::vector<std::pair<size_t, uint32_t>> keys;
    for (const auto& [side, s] : st->side_transport) {
        for (const auto& [id, assembly] : s->rx_chunks) keys.emplace_back(side, id);
    }
    return keys;
}

/// `packet_rows`.
std::vector<std::pair<std::string, DataType>> packet_rows(const Relay& node) {
    auto st = node.core.state.lock();
    std::vector<std::pair<std::string, DataType>> rows;
    for (const auto& q : st->received_queue.iter()) {
        if (const Packet* p = q.data.as_packet()) rows.emplace_back(std::string(p->sender()), p->data_type());
    }
    return rows;
}

size_t count_sender(const std::vector<std::pair<std::string, DataType>>& rows, std::string_view sender) {
    size_t n = 0;
    for (const auto& [s, ty] : rows) n += s == sender;
    return n;
}
size_t count_type(const std::vector<std::pair<std::string, DataType>>& rows, DataType ty) {
    size_t n = 0;
    for (const auto& [s, t] : rows) n += t == ty;
    return n;
}

/// The schema payload `(0..len).map(|i| (i % 251) as u8)`.
sedsnet::SharedSlice<uint8_t> schema_payload(size_t len) {
    std::vector<uint8_t> v(len);
    for (size_t i = 0; i < len; ++i) v[i] = static_cast<uint8_t>(i % 251);
    return sedsnet::SharedSlice<uint8_t>::from_vector(std::move(v));
}

/// `raw.chunks(112)`.
std::vector<std::span<const uint8_t>> chunks_of(std::span<const uint8_t> raw, size_t n) {
    std::vector<std::span<const uint8_t>> parts;
    for (size_t at = 0; at < raw.size(); at += n) parts.push_back(raw.subspan(at, std::min(n, raw.size() - at)));
    return parts;
}

DataEndpoint endpoint(const char* name) {
    auto reg = config::register_endpoint(name, false);
    if (reg.is_err()) std::abort();
    return reg.value();
}

DataType u8_type(const char* name, size_t len, DataEndpoint ep, uint8_t priority) {
    auto reg = config::register_data_type(name, MessageElement::Static(len, MessageDataType::UInt8, MessageClass::Data),
                                          std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, priority);
    if (reg.is_err()) std::abort();
    return reg.value();
}

Packet make_packet(DataType ty, DataEndpoint ep, std::string_view sender, uint64_t ts, size_t len, uint8_t fill) {
    auto p = Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), sender, ts, filled(len, fill));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

bool is_memory_pressure(const Result<std::optional<router::SharedBytes>>& result) {
    return result.is_err() && result.error() == TelemetryError::Io("memory pressure");
}

}  // namespace

TEST(RelaySharedChunkBudget, SharedChunkBudgetBoundsTwoLinksTogether) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    populate(*node, a, b);
    const size_t retained = partials(*node);
    EXPECT_GT(chunk_reclaims(*node), 0u);
    EXPECT_LE(retained, 16384u) << "per-side budgets multiply retained fragment storage: " << retained;
    auto st = node->core.state.lock();
    EXPECT_GE(st->shared_queue_bytes_used(), retained) << "partial transfers missing from shared queue accounting";
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetKeepsActiveSchemaProgressAndBytes) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    populate(*node, a, b);
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    auto pkt = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "GS", 1, schema_payload(3652));
    ASSERT_TRUE(pkt.is_ok());
    const auto raw = wire_format::pack_packet(pkt.value());
    const auto parts = chunks_of(raw.span(), 112);
    std::optional<router::SharedBytes> completed;
    for (size_t index = 0; index < parts.size(); ++index) {
        auto result = node->core.decode_side_transport_frame(
            b, fragment(99, static_cast<uint16_t>(index), static_cast<uint16_t>(parts.size()), parts[index]));
        ASSERT_TRUE(result.is_ok());
        if (result.value().has_value()) {
            EXPECT_FALSE(completed.has_value());
            completed = *result.value();
        }
        EXPECT_LE(partials(*node), 16384u) << "an active schema must reclaim unrelated incomplete transfers";
    }
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(to_vec(completed->span()), to_vec(raw.span()));
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetDuplicateDoesNotGrowOrReclaim) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    populate(*node, a, b);
    const size_t before = partials(*node);
    const auto keys = chunk_keys(*node);
    ASSERT_FALSE(keys.empty());
    const auto [side, id] = keys.back();
    ASSERT_TRUE(node->core.decode_side_transport_frame(side, fragment(id, 0, 28, 112, static_cast<uint8_t>(id))).is_ok());
    EXPECT_EQ(partials(*node), before);
    EXPECT_EQ(keys, chunk_keys(*node));
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetExpiryReleasesAccountingAndCountsReclaims) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture_with_clock();
    const size_t baseline = node->core.state.lock()->shared_queue_bytes_used();
    populate(*node, a, b);
    size_t count = 0;
    {
        auto st = node->core.state.lock();
        for (const auto& [side, s] : st->side_transport) count += s->rx_chunks.size();
    }
    const uint64_t before = chunk_reclaims(*node);
    EXPECT_GT(count, 0u);
    clock.set(2001);
    node->core.expire_side_chunks();
    EXPECT_EQ(partials(*node), 0u);
    EXPECT_EQ(node->core.state.lock()->shared_queue_bytes_used(), baseline);
    EXPECT_EQ(chunk_reclaims(*node), before + count);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetBadCrcCannotReclaimPartialSchema) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    populate(*node, a, b);
    const size_t before = partials(*node);
    const uint64_t reclaims = chunk_reclaims(*node);
    auto bad = fragment(99, 0, 28, 112, 7);
    bad.back() ^= 1;
    EXPECT_TRUE(node->core.decode_side_transport_frame(a, bad).is_err());
    EXPECT_EQ(partials(*node), before);
    EXPECT_EQ(chunk_reclaims(*node), reclaims);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetOversizedMetadataCannotEvictAnotherTransfer) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    (void)b;
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 65536;
    }
    for (uint32_t id = 0; id < 4; ++id) {
        for (uint16_t index = 0; index < 23; ++index) {
            ASSERT_TRUE(
                node->core.decode_side_transport_frame(a, fragment(id, index, 28, 112, static_cast<uint8_t>(id))).is_ok());
        }
    }
    const size_t before = partials(*node);
    const uint64_t count = chunk_reclaims(*node);
    EXPECT_TRUE(node->core.decode_side_transport_frame(a, fragment(99, 0, UINT16_MAX, 112, 9)).is_err());
    EXPECT_EQ(partials(*node), before) << "invalid metadata evicted a valid incomplete schema";
    EXPECT_EQ(chunk_reclaims(*node), count);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetShedsFastBulkBeforeSlowReportAndControl) {
    StoreReset reset;
    const DataEndpoint ep = endpoint("CHUNK_BACKLOG_EP_RELAY");
    const DataType bulk = u8_type("CHUNK_BACKLOG_VALUE_RELAY", 128, ep, 0);
    const DataType control = u8_type("CHUNK_BACKLOG_CONTROL_RELAY", 1, ep, 201);
    auto [node, a, b] = fixture();
    (void)b;
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 4096;
    }
    for (uint64_t t = 0; t < 12; ++t) {
        ASSERT_TRUE(node->rx_from_side(a, make_packet(bulk, ep, "DAQ", t, 128, static_cast<uint8_t>(t))).is_ok());
    }
    ASSERT_TRUE(node->rx_from_side(a, make_packet(bulk, ep, "VALVE", 99, 128, 42)).is_ok());
    ASSERT_TRUE(node->rx_from_side(a, make_packet(control, ep, "GS", 100, 1, 1)).is_ok());
    const auto before = packet_rows(*node);
    EXPECT_EQ(count_sender(before, "VALVE"), 1u);
    EXPECT_EQ(count_type(before, control), 1u);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_GT(packet_store::default_store()->stats().live_handles, 0u) << "arena must actually hold queued payloads";
#endif
    for (uint16_t index = 0; index < 16; ++index) {
        auto result = node->core.decode_side_transport_frame(a, fragment(99, index, 28, 112, 7));
        if (result.is_err()) {
            // Upstream's `debug_queue_lengths` / `debug_end_to_end_tracked_count`.
            size_t rx_len = 0, tx_len = 0, recent_len = 0, e2e = 0;
            {
                auto st = node->core.state.lock();
                rx_len = st->received_queue.len();
                tx_len = st->transmit_queue.len();
                recent_len = st->recent_rx.len();
                e2e = st->end_to_end_reliable_tx.size();
            }
            std::string rows;
            for (const auto& [sender, ty] : packet_rows(*node)) rows += "(" + sender + "," + std::to_string(ty.as_u32()) + ")";
            FAIL() << "shared chunk admission failed: fragment_index=" << index
                   << "/16 total_fragments=28 payload_bytes=112; layout=" << node->export_memory_layout_json()
                   << "; queue_lengths_rx_tx_recent=(" << rx_len << ", " << tx_len << ", " << recent_len
                   << "); remaining_e2e_owners=" << e2e << "; retained_packet_rows=[" << rows << "]";
        }
    }
    const auto after = packet_rows(*node);
    EXPECT_LT(count_sender(after, "DAQ"), count_sender(before, "DAQ"));
    EXPECT_EQ(count_sender(after, "VALVE"), 1u);
    EXPECT_EQ(count_type(after, control), 1u);
    auto st = node->core.state.lock();
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetSameTransferIdIsScopedToEachLink) {
    StoreReset reset;
    auto [node, a, b] = fixture();
    ASSERT_TRUE(node->core.decode_side_transport_frame(a, fragment(7, 0, 3, 112, 1)).is_ok());
    ASSERT_TRUE(node->core.decode_side_transport_frame(b, fragment(7, 0, 3, 112, 2)).is_ok());
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    ASSERT_TRUE(node->core.decode_side_transport_frame(b, fragment(7, 1, 3, 112, 3)).is_ok());
    auto st = node->core.state.lock();
    EXPECT_FALSE(st->side_transport.at(a)->rx_chunks.contains(7));
    EXPECT_EQ(st->side_transport.at(b)->rx_chunks.at(7).received_len(), 2u);
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetBusyIsRetryableMemoryPressure) {
    StoreReset reset;
    const DataEndpoint ep = endpoint("CHUNK_BUSY_EP_RELAY");
    const DataType ty = u8_type("CHUNK_BUSY_VALUE_RELAY", 256, ep, 201);
    auto [node, a, b] = fixture();
    (void)b;
    for (uint64_t t = 0; t < 4; ++t) {
        ASSERT_TRUE(node->rx_from_side(a, make_packet(ty, ep, "GS", t, 256, 4)).is_ok());
    }
    const auto before = packet_rows(*node);
    EXPECT_EQ(before.size(), 4u);
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const auto frame = fragment(91, 0, 3, 112, 7);
    auto result = node->core.decode_side_transport_frame(a, frame);
    EXPECT_TRUE(is_memory_pressure(result))
        << "temporary receive saturation must preserve sender fragment retry semantics";
    EXPECT_EQ(packet_rows(*node), before) << "fragment pressure evicted protected work";
    node->clear_queues();
    auto retry = node->core.decode_side_transport_frame(a, frame);
    ASSERT_TRUE(retry.is_ok());
    EXPECT_FALSE(retry.value().has_value());
    // `size_of::<Option<Arc<[u8]>>>()` is the assembly's descriptor slot.
    EXPECT_EQ(partials(*node), 160 + 3 * SideChunkAssembly::DESCRIPTOR_SLOT_BYTES);
}

TEST(RelaySharedChunkBudget, SharedChunkBudgetBusyPreservesAlreadyReceivedFragments) {
    StoreReset reset;
    const DataEndpoint ep = endpoint("CONTINUATION_EP_RELAY");
    const DataType ty = u8_type("CONTINUATION_VALUE_RELAY", 256, ep, 201);
    auto [node, a, b] = fixture();
    (void)b;
    for (uint64_t t = 0; t < 4; ++t) {
        ASSERT_TRUE(node->rx_from_side(a, make_packet(ty, ep, "GS", t, 256, 4)).is_ok());
    }
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    auto pkt = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "GS", 1, schema_payload(300));
    ASSERT_TRUE(pkt.is_ok());
    const auto raw = wire_format::pack_packet(pkt.value());
    const auto parts = chunks_of(raw.span(), 112);
    ASSERT_GT(parts.size(), 2u);
    const auto total = static_cast<uint16_t>(parts.size());
    ASSERT_TRUE(node->core.decode_side_transport_frame(a, fragment(92, 0, total, parts[0])).is_ok());
    const size_t retained = partials(*node);
    const auto before = packet_rows(*node);
    const uint64_t reclaims = chunk_reclaims(*node);
    {
        auto st = node->core.state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    auto result = node->core.decode_side_transport_frame(a, fragment(92, 1, total, parts[1]));
    EXPECT_TRUE(is_memory_pressure(result));
    EXPECT_EQ(partials(*node), retained) << "retryable refusal discarded previously accepted fragments";
    EXPECT_EQ(packet_rows(*node), before) << "protected work was evicted";
    EXPECT_EQ(chunk_reclaims(*node), reclaims);
    node->clear_queues();
    std::optional<router::SharedBytes> complete;
    for (size_t index = 1; index < parts.size(); ++index) {
        auto r = node->core.decode_side_transport_frame(a, fragment(92, static_cast<uint16_t>(index), total, parts[index]));
        ASSERT_TRUE(r.is_ok());
        complete = r.value();
    }
    ASSERT_TRUE(complete.has_value());
    EXPECT_EQ(to_vec(complete->span()), to_vec(raw.span())) << "same-fragment retry must complete the exact packet";
}

#endif  // SEDSNET_FEATURE_STD
