// Port of upstream src/tests/shared_chunk_budget_router.rs: regression for
// RF bay-1792379104896398535, incomplete RX transfers retained more than
// 10 KiB of payload independently of the shared TX budget.
#include "routing_support.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "packet_store.hpp"

#if SEDSNET_FEATURE_STD

namespace sedsnet::routing_test {
namespace {

using router::RouterItem;
using side_transport::SideChunkAssembly;

struct StoreReset {
    ~StoreReset() {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        packet_store::set_default_store(nullptr);
#endif
    }
};

std::vector<uint8_t> fragment(uint32_t id, uint16_t index, uint16_t total, std::span<const uint8_t> payload) {
    return test::test_chunk_frame(id, index, total, payload);
}
std::vector<uint8_t> fragment(uint32_t id, uint16_t index, uint16_t total, size_t len, uint8_t fill) {
    const std::vector<uint8_t> payload(len, fill);
    return fragment(id, index, total, std::span<const uint8_t>(payload));
}

struct Fixture {
    std::shared_ptr<Router> node;
    RouterSideId a;
    RouterSideId b;
    std::shared_ptr<std::atomic<uint64_t>> clock;
};

Result<void> ok_frame(std::span<const uint8_t>) { return Ok(); }

Fixture fixture_with_clock() {
    (void)config::try_get_message_meta(DataType::TELEMETRY_ERROR);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    packet_store::set_default_store(packet_store::PacketStore::make(32768, 512, 512).value());
#endif
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    auto read = clock;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("RF"),
                                       router::make_fn_clock([read] { return read->load(std::memory_order_relaxed); }));
    const RouterSideId a = node->add_side_packed("can", ok_frame);
    const RouterSideId b = node->add_side_packed("radio", ok_frame);
    node->clear_queues();
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 16384;
    }
    return {node, a, b, clock};
}
Fixture fixture() { return fixture_with_clock(); }

size_t partials(const Router& node) {
    auto st = node.state.lock();
    size_t total = 0;
    for (const auto& [side, state] : st->side_transport) {
        size_t actual = 0;
        for (const auto& [id, assembly] : state->rx_chunks) actual += assembly.byte_cost();
        EXPECT_EQ(state->rx_chunk_bytes, actual) << "per-link cache differs from retained fragments";
        total += actual;
    }
    return total;
}

uint64_t reclaims(const Router& node) {
    uint64_t n = 0;
    for (const auto& s : node.export_runtime_stats().sides) n += s.side_transport_chunk_reclaims;
    return n;
}

void populate(const Router& node, RouterSideId a, RouterSideId b) {
    for (auto [side, base] : {std::pair<RouterSideId, uint32_t>{a, 10}, std::pair<RouterSideId, uint32_t>{b, 20}}) {
        for (uint32_t id = base; id < base + 3; ++id) {
            for (uint16_t index = 0; index < 23; ++index) {
                ASSERT_TRUE(node.decode_side_transport_frame(side, fragment(id, index, 28, 112, static_cast<uint8_t>(id))).is_ok());
            }
        }
    }
}

std::vector<std::pair<RouterSideId, uint32_t>> chunk_keys(const Router& node) {
    auto st = node.state.lock();
    std::vector<std::pair<RouterSideId, uint32_t>> keys;
    for (const auto& [side, s] : st->side_transport)
        for (const auto& [id, _] : s->rx_chunks) keys.emplace_back(side, id);
    return keys;
}

std::vector<uint8_t> to_vec(std::span<const uint8_t> s) { return {s.begin(), s.end()}; }

Packet schema_packet(size_t len) {
    std::vector<uint8_t> payload(len);
    for (size_t i = 0; i < len; ++i) payload[i] = static_cast<uint8_t>(i % 251);
    const DataEndpoint ep = DataEndpoint::DISCOVERY;
    return Packet::make(DataType::DISCOVERY_SCHEMA, std::span<const DataEndpoint>(&ep, 1), "GS", 1,
                        sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload)))
        .value();
}

std::vector<std::span<const uint8_t>> chunks(std::span<const uint8_t> raw, size_t n) {
    std::vector<std::span<const uint8_t>> parts;
    for (size_t off = 0; off < raw.size(); off += n) parts.push_back(raw.subspan(off, std::min(n, raw.size() - off)));
    return parts;
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetBoundsTwoLinksTogether) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    populate(*node, a, b);
    const size_t retained = partials(*node);
    EXPECT_GT(reclaims(*node), 0u);
    EXPECT_LE(retained, 16384u) << "per-side budgets multiply retained fragment storage: " << retained;
    auto st = node->state.lock();
    EXPECT_GE(st->shared_queue_bytes_used(), retained) << "partial transfers missing from shared queue accounting";
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetKeepsActiveSchemaProgressAndBytes) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    populate(*node, a, b);
    const auto raw = wire_format::pack_packet(schema_packet(3652));
    const auto parts = chunks(raw.span(), 112);
    std::optional<std::vector<uint8_t>> completed;
    for (size_t index = 0; index < parts.size(); ++index) {
        auto result = node->decode_side_transport_frame(
            b, fragment(99, static_cast<uint16_t>(index), static_cast<uint16_t>(parts.size()), parts[index]));
        ASSERT_TRUE(result.is_ok());
        if (result.value()) {
            EXPECT_FALSE(completed.has_value());
            completed = to_vec(result.value()->span());
        }
        EXPECT_LE(partials(*node), 16384u) << "an active schema must reclaim unrelated incomplete transfers";
    }
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(*completed, to_vec(raw.span()));
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetDuplicateDoesNotGrowOrReclaim) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    populate(*node, a, b);
    const size_t before = partials(*node);
    const auto keys = chunk_keys(*node);
    ASSERT_FALSE(keys.empty());
    const auto [side, id] = keys.back();
    ASSERT_TRUE(node->decode_side_transport_frame(side, fragment(id, 0, 28, 112, static_cast<uint8_t>(id))).is_ok());
    EXPECT_EQ(partials(*node), before);
    EXPECT_EQ(keys, chunk_keys(*node));
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetExpiryReleasesAccountingAndCountsReclaims) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture_with_clock();
    const size_t baseline = node->state.lock()->shared_queue_bytes_used();
    populate(*node, a, b);
    size_t count = 0;
    {
        auto st = node->state.lock();
        for (const auto& [side, s] : st->side_transport) count += s->rx_chunks.size();
    }
    const uint64_t before = reclaims(*node);
    EXPECT_GT(count, 0u);
    clock->store(2001, std::memory_order_relaxed);
    node->expire_side_chunks();
    EXPECT_EQ(partials(*node), 0u);
    EXPECT_EQ(node->state.lock()->shared_queue_bytes_used(), baseline);
    EXPECT_EQ(reclaims(*node), before + count);
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetBadCrcCannotReclaimPartialSchema) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    populate(*node, a, b);
    const size_t before = partials(*node);
    const uint64_t count = reclaims(*node);
    auto bad = fragment(99, 0, 28, 112, 7);
    bad.back() ^= 1;
    EXPECT_TRUE(node->decode_side_transport_frame(a, bad).is_err());
    EXPECT_EQ(partials(*node), before);
    EXPECT_EQ(reclaims(*node), count);
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetOversizedMetadataCannotEvictAnotherTransfer) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 65536;
    }
    for (uint32_t id = 0; id < 4; ++id) {
        for (uint16_t index = 0; index < 23; ++index) {
            ASSERT_TRUE(node->decode_side_transport_frame(a, fragment(id, index, 28, 112, static_cast<uint8_t>(id))).is_ok());
        }
    }
    const size_t before = partials(*node);
    const uint64_t count = reclaims(*node);
    EXPECT_TRUE(node->decode_side_transport_frame(a, fragment(99, 0, UINT16_MAX, 112, 9)).is_err());
    EXPECT_EQ(partials(*node), before) << "invalid metadata evicted a valid incomplete schema";
    EXPECT_EQ(reclaims(*node), count);
}

std::vector<std::pair<std::string, DataType>> packet_rows(const Router& node) {
    auto st = node.state.lock();
    std::vector<std::pair<std::string, DataType>> rows;
    for (const auto& q : st->transmit_queue.iter()) {
        if (const auto* b = q.item.as_broadcast()) {
            if (const Packet* p = b->data.as_packet()) rows.emplace_back(std::string(p->sender()), p->data_type());
        }
    }
    return rows;
}

size_t count_sender(const std::vector<std::pair<std::string, DataType>>& rows, std::string_view sender) {
    return static_cast<size_t>(std::count_if(rows.begin(), rows.end(), [&](const auto& r) { return r.first == sender; }));
}
size_t count_type(const std::vector<std::pair<std::string, DataType>>& rows, DataType ty) {
    return static_cast<size_t>(std::count_if(rows.begin(), rows.end(), [&](const auto& r) { return r.second == ty; }));
}

sedsnet::SharedSlice<uint8_t> filled(size_t len, uint8_t fill) {
    const std::vector<uint8_t> v(len, fill);
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(v));
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetShedsFastBulkBeforeSlowReportAndControl) {
    StoreReset reset;
    const DataEndpoint ep = config::register_endpoint("CHUNK_BACKLOG_EP_ROUTER", false).value();
    const std::span<const DataEndpoint> eps(&ep, 1);
    const DataType bulk = config::register_data_type("CHUNK_BACKLOG_VALUE_ROUTER",
                                                     MessageElement::Static(128, MessageDataType::UInt8, MessageClass::Data),
                                                     eps, ReliableMode::None, 0)
                              .value();
    const DataType control = config::register_data_type("CHUNK_BACKLOG_CONTROL_ROUTER",
                                                        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                                        eps, ReliableMode::None, 201)
                                 .value();
    auto [node, a, b, clock] = fixture();
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used() + 4096;
    }
    for (uint64_t t = 0; t < 12; ++t) {
        ASSERT_TRUE(node->tx_queue(Packet::make(bulk, eps, "DAQ", t, filled(128, static_cast<uint8_t>(t))).value()).is_ok());
    }
    ASSERT_TRUE(node->tx_queue(Packet::make(bulk, eps, "VALVE", 99, filled(128, 42)).value()).is_ok());
    ASSERT_TRUE(node->tx_queue(Packet::make(control, eps, "GS", 100, filled(1, 1)).value()).is_ok());
    const auto before = packet_rows(*node);
    EXPECT_EQ(count_sender(before, "VALVE"), 1u);
    EXPECT_EQ(count_type(before, control), 1u);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    EXPECT_GT(packet_store::default_store()->stats().live_handles, 0u) << "arena must actually hold queued payloads";
#endif
    for (uint16_t index = 0; index < 16; ++index) {
        auto r = node->decode_side_transport_frame(a, fragment(99, index, 28, 112, 7));
        if (r.is_err()) {
            size_t rx = 0, tx = 0, recent = 0, owners = 0;
            {
                auto st = node->state.lock();
                rx = st->received_queue.len();
                tx = st->transmit_queue.len();
                recent = st->recent_rx.len();
                owners = st->end_to_end_reliable_tx.size();
            }
            FAIL() << "shared chunk admission failed: fragment_index=" << index
                   << "/16 total_fragments=28 payload_bytes=112 error=" << r.error().to_string()
                   << "; layout=" << node->export_memory_layout_json() << "; queue_lengths_rx_tx_recent=(" << rx << ", "
                   << tx << ", " << recent << "); remaining_e2e_owners=" << owners;
        }
    }
    const auto after = packet_rows(*node);
    EXPECT_LT(count_sender(after, "DAQ"), count_sender(before, "DAQ"));
    EXPECT_EQ(count_sender(after, "VALVE"), 1u);
    EXPECT_EQ(count_type(after, control), 1u);
    auto st = node->state.lock();
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetSameTransferIdIsScopedToEachLink) {
    StoreReset reset;
    auto [node, a, b, clock] = fixture();
    ASSERT_TRUE(node->decode_side_transport_frame(a, fragment(7, 0, 3, 112, 1)).is_ok());
    ASSERT_TRUE(node->decode_side_transport_frame(b, fragment(7, 0, 3, 112, 2)).is_ok());
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    ASSERT_TRUE(node->decode_side_transport_frame(b, fragment(7, 1, 3, 112, 3)).is_ok());
    auto st = node->state.lock();
    EXPECT_FALSE(st->side_transport.at(a)->rx_chunks.contains(7));
    EXPECT_EQ(st->side_transport.at(b)->rx_chunks.at(7).received_len(), 2u);
    EXPECT_LE(st->shared_queue_bytes_used(), st->memory.max_queue_budget);
}

bool is_memory_pressure(const Result<std::optional<router::SharedBytes>>& r) {
    return r.is_err() && r.error() == TelemetryError::Io("memory pressure");
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetBusyIsRetryableMemoryPressure) {
    StoreReset reset;
    const DataEndpoint ep = config::register_endpoint("CHUNK_BUSY_EP_ROUTER", false).value();
    const std::span<const DataEndpoint> eps(&ep, 1);
    const DataType ty = config::register_data_type("CHUNK_BUSY_VALUE_ROUTER",
                                                   MessageElement::Static(256, MessageDataType::UInt8, MessageClass::Data),
                                                   eps, ReliableMode::None, 201)
                            .value();
    auto [node, a, b, clock] = fixture();
    for (uint64_t t = 0; t < 4; ++t) {
        ASSERT_TRUE(node->tx_queue(Packet::make(ty, eps, "GS", t, filled(256, 4)).value()).is_ok());
    }
    const auto before = packet_rows(*node);
    EXPECT_EQ(before.size(), 4u);
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const auto frame = fragment(91, 0, 3, 112, 7);
    const auto result = node->decode_side_transport_frame(a, frame);
    EXPECT_TRUE(is_memory_pressure(result))
        << "temporary receive saturation must preserve sender fragment retry semantics: "
        << (result.is_err() ? result.error().to_string() : std::string("Ok"));
    EXPECT_EQ(packet_rows(*node), before) << "fragment pressure evicted protected work";
    node->clear_queues();
    {
        auto r = node->decode_side_transport_frame(a, frame);
        ASSERT_TRUE(r.is_ok());
        EXPECT_FALSE(r.value().has_value());
    }
    // `size_of::<Option<Arc<[u8]>>>()` is one descriptor slot (two words).
    EXPECT_EQ(partials(*node), 160 + 3 * SideChunkAssembly::DESCRIPTOR_SLOT_BYTES);
}

TEST(RxSharedChunkBudgetRouter, SharedChunkBudgetBusyPreservesAlreadyReceivedFragments) {
    StoreReset reset;
    const DataEndpoint ep = config::register_endpoint("CONTINUATION_EP_ROUTER", false).value();
    const std::span<const DataEndpoint> eps(&ep, 1);
    const DataType ty = config::register_data_type("CONTINUATION_VALUE_ROUTER",
                                                   MessageElement::Static(256, MessageDataType::UInt8, MessageClass::Data),
                                                   eps, ReliableMode::None, 201)
                            .value();
    auto [node, a, b, clock] = fixture();
    for (uint64_t t = 0; t < 4; ++t) {
        ASSERT_TRUE(node->tx_queue(Packet::make(ty, eps, "GS", t, filled(256, 4)).value()).is_ok());
    }
    const auto raw = wire_format::pack_packet(schema_packet(300));
    const auto parts = chunks(raw.span(), 112);
    ASSERT_GT(parts.size(), 2u);
    const auto total = static_cast<uint16_t>(parts.size());
    ASSERT_TRUE(node->decode_side_transport_frame(a, fragment(92, 0, total, parts[0])).is_ok());
    const size_t retained = partials(*node);
    const auto before = packet_rows(*node);
    const uint64_t count = reclaims(*node);
    {
        auto st = node->state.lock();
        st->memory.max_queue_budget = st->shared_queue_bytes_used();
    }
    const auto result = node->decode_side_transport_frame(a, fragment(92, 1, total, parts[1]));
    EXPECT_TRUE(is_memory_pressure(result)) << (result.is_err() ? result.error().to_string() : std::string("Ok"));
    EXPECT_EQ(partials(*node), retained) << "retryable refusal discarded previously accepted fragments";
    EXPECT_EQ(packet_rows(*node), before) << "protected work was evicted";
    EXPECT_EQ(reclaims(*node), count);
    node->clear_queues();
    std::optional<router::SharedBytes> complete;
    for (size_t index = 1; index < parts.size(); ++index) {
        auto r = node->decode_side_transport_frame(a, fragment(92, static_cast<uint16_t>(index), total, parts[index]));
        ASSERT_TRUE(r.is_ok());
        complete = r.value();
    }
    ASSERT_TRUE(complete.has_value());
    EXPECT_EQ(to_vec(complete->span()), to_vec(raw.span())) << "same-fragment retry must complete the exact packet";
}

Packet admitted_probe(const std::string& name, uint8_t priority) {
    const DataEndpoint endpoint =
        config::register_endpoint_with_description(name + "_ENDPOINT", "caller-owned endpoint", false).value();
    const DataType ty = config::register_data_type_with_description(
                            name, "caller-owned data", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                            std::span<const DataEndpoint>(&endpoint, 1), ReliableMode::None, priority)
                            .value();
    return Packet::make(ty, std::span<const DataEndpoint>(&endpoint, 1), "APP", 0, filled(1, 1)).value();
}

TEST(RxSharedChunkBudgetRouter, MetadataPrefersUnknownPartialAndPreservesKnownPeerCatalog) {
    StoreReset store_reset;
    auto [node, unknown, known, clock] = fixture();
    const Packet announced = discovery::build_discovery_announce("KNOWN_SCHEMA_PEER", 0, {}).value();
    ASSERT_TRUE(node->rx_from_side(announced, known).is_ok());
    const Packet probe = admitted_probe("LOW_PRIORITY_TRANSIT_PROTECTION", 0);
    ASSERT_TRUE(node->rx_queue_from_side(probe, unknown).is_ok());
    const Packet catalog = discovery::build_discovery_schema("KNOWN_SCHEMA_PEER", 0).value();
    const auto raw = wire_format::pack_packet(catalog);
    ASSERT_GT(raw.size(), 32u);
    for (auto [side, id] : {std::pair<RouterSideId, uint32_t>{unknown, 50}, std::pair<RouterSideId, uint32_t>{known, 60}}) {
        ASSERT_TRUE(node->decode_side_transport_frame(side, fragment(id, 0, 3, raw.span().subspan(0, 32))).is_ok());
    }
    auto state = node->state.lock();
    const size_t reliable_before = state->reliable_tx.size();
    const size_t schema_before = state->discovery_side_throttle.size();
    state->memory.max_queue_budget = state->shared_queue_bytes_used();
    const RouterItem incoming = RouterItem::from_packet(catalog);
    ASSERT_TRUE(state->make_shared_queue_room(1, 241, &incoming).is_ok());
    EXPECT_FALSE(state->side_transport.at(unknown)->rx_chunks.contains(50));
    EXPECT_TRUE(state->side_transport.at(known)->rx_chunks.contains(60));
    EXPECT_EQ(state->received_queue.len(), 1u) << "admitted transit must survive network metadata growth";
    EXPECT_FALSE(state->reclaim_unannounced_incomplete_chunk()) << "known peer catalog must remain protected";
    EXPECT_EQ(state->reliable_tx.size(), reliable_before);
    EXPECT_EQ(state->discovery_side_throttle.size(), schema_before);
}

TEST(RxSharedChunkBudgetRouter, OrdinaryAdmissionDoesNotGainControlPartialReclamation) {
    StoreReset store_reset;
    auto [node, unknown, known, clock] = fixture();
    ASSERT_TRUE(node->decode_side_transport_frame(unknown, fragment(70, 0, 3, 32, 7)).is_ok());
    auto state = node->state.lock();
    state->memory.max_queue_budget = state->shared_queue_bytes_used();
    EXPECT_TRUE(state->make_shared_queue_room(1, 0, nullptr).is_err());
    EXPECT_TRUE(state->side_transport.at(unknown)->rx_chunks.contains(70));
}

TEST(RxSharedChunkBudgetRouter, HighPriorityApplicationDataKeepsExistingQueueVictimPolicy) {
    StoreReset store_reset;
    auto [node, unknown, known, clock] = fixture();
    const Packet probe = admitted_probe("LOW_PRIORITY_TRANSIT_APP_CONTROL", 0);
    const Packet incoming = admitted_probe("HIGH_PRIORITY_APP_RECLAIM_CONTROL", 250);
    ASSERT_TRUE(node->rx_queue_from_side(probe, unknown).is_ok());
    ASSERT_TRUE(node->decode_side_transport_frame(unknown, fragment(80, 0, 3, 32, 7)).is_ok());
    auto state = node->state.lock();
    state->memory.max_queue_budget = state->shared_queue_bytes_used();
    const RouterItem item = RouterItem::from_packet(incoming);
    ASSERT_TRUE(state->make_shared_queue_room(1, 250, &item).is_ok());
    EXPECT_TRUE(state->side_transport.at(unknown)->rx_chunks.contains(80));
    EXPECT_EQ(state->received_queue.len(), 0u) << "application traffic must retain existing queue-victim fallback";
}

}  // namespace
}  // namespace sedsnet::routing_test

#endif  // SEDSNET_FEATURE_STD
