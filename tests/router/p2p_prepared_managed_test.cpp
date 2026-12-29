// Port of upstream src/router/prepared_managed/tests.rs (std only): prepared
// managed-variable batches.
#include <gtest/gtest.h>

#include "router.hpp"

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include "relay.hpp"

namespace sedsnet::router {
namespace {

using Counter = std::shared_ptr<std::atomic<uint64_t>>;
using Flag = std::shared_ptr<std::atomic<bool>>;
using RouterPtr = std::shared_ptr<Router>;
using Counts = std::tuple<size_t, size_t, size_t, uint64_t, uint64_t>;

Counter counter(uint64_t v) { return std::make_shared<std::atomic<uint64_t>>(v); }
Flag flag(bool v) { return std::make_shared<std::atomic<bool>>(v); }

struct Schema {
    DataEndpoint ep;
    DataType blocked;
    std::vector<DataType> types;
};

Schema schema() {
    Schema s;
    s.ep = config::register_endpoint("MANAGED_BATCH_GENERIC_EP", false).value();
    const DataEndpoint eps[] = {s.ep};
    for (int i = 0; i < 5; ++i) {
        s.types.push_back(config::register_data_type("MANAGED_BATCH_GENERIC_" + std::to_string(i),
                                                     MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                                                     eps, ReliableMode::Ordered, 40)
                              .value());
    }
    s.blocked = config::register_data_type("MANAGED_BATCH_GENERIC_BLOCK",
                                           MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps,
                                           ReliableMode::Unordered, 240)
                    .value();
    return s;
}

struct Node {
    RouterPtr r;
    Counter time;
    Counter calls;
};

Node node() {
    Counter time = counter(9000);
    Counter calls = counter(0);
    auto memory = config::RuntimeMemoryConfig::default_const();
    memory.starting_queue_size = 16384;
    memory.max_queue_budget = std::max<size_t>(memory.max_queue_budget, 2 * 1024 * 1024);
    auto r = Router::new_with_clock(
        RouterConfig::make({}).with_sender("MANAGED_GENERIC_SOURCE").with_memory_config(memory).value(),
        make_fn_clock([t = time, c = calls]() {
            c->fetch_add(1, std::memory_order_relaxed);
            return t->load(std::memory_order_relaxed);
        }));
    r->clear_queues();
    return Node{r, time, calls};
}

Packet packet(DataType ty, DataEndpoint ep, uint64_t time, uint8_t value) {
    const DataEndpoint eps[] = {ep};
    return Packet::new_with_nonce(ty, eps, "MANAGED_GENERIC_SOURCE", time, static_cast<uint16_t>(value),
                                  sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(48, value)))
        .value();
}

ManagedBatchPreparationLimits limits() {
    ManagedBatchPreparationLimits l;
    l.max_batch_packets = 8;
    l.max_snapshot_types = 64;
    l.max_snapshot_entries = 64;
    l.max_original_payload_bytes = 8192;
    l.max_snapshot_logical_bytes = 65536;
    return l;
}

std::vector<Packet> originals(DataEndpoint ep, std::span<const DataType> types) {
    std::vector<Packet> out;
    for (size_t i = 0; i < types.size(); ++i) out.push_back(packet(types[i], ep, 1000, static_cast<uint8_t>(i)));
    return out;
}

Counts counts(const Router& r) {
    auto st = r.state.lock();
    const auto& l = *st->local_services;
    return {l.managed_variable_latest.size(), l.managed_variable_types.len(), st->transmit_queue.len(),
            l.managed_registration_epoch, l.managed_cache_epoch};
}

PreparedManagedBatch prepared(const Router& r, std::vector<Packet> p) {
    auto out = r.prepare_network_variable_batch(std::move(p), limits());
    if (out.is_err()) {
        ADD_FAILURE() << "prepare " << static_cast<int>(out.error().error);
        std::abort();
    }
    return std::move(out).value();
}

ManagedVariableCacheEntry latest_entry(const Router& r, DataType ty) {
    auto st = r.state.lock();
    return *st->local_services->managed_variable_latest.at(ty.as_u32());
}

using CommitResult = Expected<ManagedBatchAccepted, TryManagedBatchError>;

void expect_ok(const CommitResult& got, size_t queued) {
    ASSERT_TRUE(got.is_ok()) << "error " << static_cast<int>(got.error());
    EXPECT_EQ(got.value(), ManagedBatchAccepted{queued});
}
void expect_err(const CommitResult& got, TryManagedBatchError want) {
    ASSERT_TRUE(got.is_err());
    EXPECT_EQ(got.error(), want);
}
void expect_err(const Expected<void, TryManagedBatchError>& got, TryManagedBatchError want) {
    ASSERT_TRUE(got.is_err());
    EXPECT_EQ(got.error(), want);
}
void expect_prepare_err(const Expected<PreparedManagedBatch, PrepareManagedBatchFailure>& got,
                        TryManagedBatchError want) {
    ASSERT_TRUE(got.is_err());
    EXPECT_EQ(got.error().error, want);
}

RouterSideOptions link_local_options() {
    RouterSideOptions o;
    o.link_local_enabled = true;
    return o;
}

// `packet.data_type() == DiscoveryAddress && decode_discovery_address(packet)?
//  .reachable_network_variables.contains(&ty)`.
Result<bool> carries_type(const Packet& pkt, DataType ty) {
    if (pkt.data_type() != DataType::DISCOVERY_ADDRESS) return false;
    SEDS_TRY_ASSIGN(auto adv, discovery::decode_discovery_address(pkt));
    for (DataType t : adv.reachable_network_variables) {
        if (t == ty) return true;
    }
    return false;
}

}  // namespace

TEST(P2pPreparedManaged, FirstValueAllFiveAtomicOriginalOwnersNoClockOrCallback) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    Counter effects = counter(0);
    r.add_side_packet("inert", [e = effects](const Packet&) -> Result<void> {
        e->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    r.clear_queues();
    auto input = originals(s.ep, s.types);
    std::vector<uint64_t> ids;
    for (const auto& p : input) ids.push_back(p.packet_id());
    auto p = prepared(r, std::move(input));
    EXPECT_EQ(std::get<0>(counts(r)), 0u);
    const uint64_t before = n.calls->load();
    expect_ok(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked), 5);
    EXPECT_EQ(n.calls->load(), before);
    EXPECT_EQ(effects->load(), 0u);
    EXPECT_EQ(std::get<0>(counts(r)), 5u);
    EXPECT_EQ(std::get<2>(counts(r)), 5u);
    {
        auto st = r.state.lock();
        const auto& l = *st->local_services;
        for (size_t i = 0; i < s.types.size(); ++i) {
            EXPECT_EQ(l.managed_variable_latest.at(s.types[i].as_u32())->packet.packet_id(), ids[i]);
            EXPECT_EQ(l.managed_variable_latest.at(s.types[i].as_u32())->packet.timestamp(), 1000u);
        }
    }
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::AlreadyAdmitted);
    { auto drop = std::move(p); }
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    EXPECT_GE(effects->load(), 5u);
}

TEST(P2pPreparedManaged, CoreSchemaBusyAndLastItemCapacityLeaveEverythingUnowned) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    auto input = originals(s.ep, s.types);
    auto p = prepared(r, input);
    const Counts before = counts(r);
    {
        auto core = r.state.lock();
        expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
                   TryManagedBatchError::CoreBusy);
    }
    {
        auto schema_guard = config::try_prepared_schema_guard();
        ASSERT_TRUE(schema_guard.has_value());
        expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
                   TryManagedBatchError::SchemaBusy);
    }
    {
        auto st = r.state.lock();
        auto schema_guard = config::try_prepared_schema_guard();
        ASSERT_TRUE(schema_guard.has_value());
        const size_t used = st->queued_packet_budget_used(*schema_guard);
        st->memory.max_queue_budget = used + p.total_cost - 1;
    }
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked), TryManagedBatchError::Capacity);
    EXPECT_EQ(counts(r), before);
    EXPECT_EQ(std::move(p).into_packets(), std::optional<std::vector<Packet>>(input));
}

TEST(P2pPreparedManaged, RealPendingPacketAndUnknownPackedFenceWholeBatch) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    auto p = prepared(r, originals(s.ep, s.types));
    ASSERT_TRUE(r.tx_queue(packet(s.blocked, s.ep, 1001, 3)).is_ok());
    Counts before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::BlockedPendingReliableType);
    EXPECT_EQ(counts(r), before);
    r.clear_queues();
    TxQueued unknown;
    const uint8_t raw[] = {'u', 'n', 'k', 'n', 'o', 'w', 'n'};
    unknown.item = RouterTxItem(RouterTxItem::Broadcast{RouterItem::from_packed(
        shared_bytes::convert<SharedBytes>(sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(raw))))});
    unknown.disposable = 0;
    unknown.ignore_local = false;
    unknown.priority = 0;
    unknown.delivery_state = QueuedDelivery::Untracked;
    unknown.accepted_type = 0;
    unknown.deferred_since_ms = 0;
    unknown.retry_after_ms = 0;
    ASSERT_TRUE(r.state.lock()->transmit_queue.push_back(std::move(unknown)).is_ok());
    before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::BlockedPendingReliableType);
    EXPECT_EQ(counts(r), before);
}

TEST(P2pPreparedManaged, CacheRebasePreservesIdsTimeAndInitialAgeAnchor) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    auto input = originals(s.ep, std::span<const DataType>(s.types).first(2));
    auto p = prepared(r, input);
    const uint64_t anchor = p.age_anchor_ms;
    ASSERT_TRUE(r.seed_managed_variable(packet(s.types[3], s.ep, 2000, 7)).is_ok());
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::RegistrationChanged);
    // Existing unrelated registered variable changes cache only.
    auto p2 = prepared(r, input);
    ASSERT_TRUE(r.seed_managed_variable(packet(s.types[3], s.ep, 2001, 8)).is_ok());
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p2, s.blocked),
               TryManagedBatchError::CacheSnapshotChanged);
    n.time->store(999999);
    ASSERT_TRUE(r.refresh_network_variable_batch_cache_snapshot(p2).is_ok());
    EXPECT_EQ(p2.age_anchor_ms, anchor);
    expect_ok(r.try_commit_network_variable_batch_unless_pending_type(p2, s.blocked), 2);
    auto st = r.state.lock();
    const auto& l = *st->local_services;
    for (const auto& original : input) {
        const auto& e = *l.managed_variable_latest.at(original.data_type().as_u32());
        EXPECT_EQ(e.packet, original);
        EXPECT_EQ(e.cached_at_ms, anchor);
    }
}

TEST(P2pPreparedManaged, RegistrationPermissionAbaTerminalEvenAfterRestore) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const auto one = std::span<const DataType>(s.types).first(1);
    ASSERT_TRUE(r.enable_network_variable(s.types[0], NetworkVariablePermissions::READ_WRITE).is_ok());
    auto p = prepared(r, originals(s.ep, one));
    ASSERT_TRUE(r.enable_network_variable(s.types[0], NetworkVariablePermissions::NONE).is_ok());
    ASSERT_TRUE(r.enable_network_variable(s.types[0], NetworkVariablePermissions::READ_WRITE).is_ok());
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::RegistrationChanged);
    expect_err(r.refresh_network_variable_batch_cache_snapshot(p), TryManagedBatchError::RegistrationChanged);
    EXPECT_EQ(std::get<0>(counts(r)), 0u);
    auto p2 = prepared(r, originals(s.ep, one));
    r.disable_managed_variable(s.types[0]);
    ASSERT_TRUE(r.enable_managed_variable(s.types[0]).is_ok());
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p2, s.blocked),
               TryManagedBatchError::RegistrationChanged);
}

TEST(P2pPreparedManaged, SameSourceOlderRefusesWholeEqualTimeAllowedAndDuplicateTypeRefused) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    ASSERT_TRUE(r.seed_managed_variable(packet(s.types[0], s.ep, 2000, 1)).is_ok());
    const Packet old = packet(s.types[0], s.ep, 1000, 2);
    expect_prepare_err(r.prepare_network_variable_batch({old, packet(s.types[1], s.ep, 1000, 3)}, limits()),
                       TryManagedBatchError::OriginalValueObsolete);
    EXPECT_EQ(std::get<2>(counts(r)), 0u);
    const Packet equal = packet(s.types[0], s.ep, 2000, 2);
    auto p = prepared(r, {equal});
    ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    auto cached = r.get_cached_network_variable(s.types[0]);
    ASSERT_TRUE(cached.is_ok());
    EXPECT_EQ(cached.value(), std::optional<Packet>(equal));
    expect_prepare_err(r.prepare_network_variable_batch({old, old}, limits()), TryManagedBatchError::DuplicateType);
}

TEST(P2pPreparedManaged, EpochExhaustionChangesNothingAndLegacyServicesContinue) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const auto one = std::span<const DataType>(s.types).first(1);
    auto p = prepared(r, originals(s.ep, one));
    {
        auto st = r.state.lock();
        st->local_services->managed_cache_epoch = UINT64_MAX - 1;
        p.cache_epoch = UINT64_MAX - 1;
    }
    const Counts before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::EpochExhausted);
    EXPECT_EQ(counts(r), before);
    { auto drop = std::move(p); }
    ASSERT_TRUE(r.seed_managed_variable(packet(s.types[0], s.ep, 1001, 9)).is_ok());
    EXPECT_TRUE(r.cached_managed_variable(s.types[0]).has_value());
    expect_prepare_err(r.prepare_network_variable_batch(originals(s.ep, one), limits()),
                       TryManagedBatchError::EpochExhausted);
}

TEST(P2pPreparedManaged, OldPayloadRetiredOnlyAfterPreparedOwnerOutsideGuard) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    auto payload = sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(4096, 41));
    const DataEndpoint eps[] = {s.ep};
    Packet old = Packet::new_with_nonce(s.types[0], eps, "MANAGED_GENERIC_SOURCE", 1000, 21, payload).value();
    ASSERT_TRUE(r.seed_managed_variable(std::move(old)).is_ok());
    // NOT PORTED: upstream holds an `Arc::downgrade` of the payload and checks
    // the old map owner stays alive while the application guard is held and
    // is freed once the preparation drops. `sedsnet::SharedSlice<uint8_t>` exposes no
    // weak handle; the ownership hand-off (old map swapped into the
    // preparation) is checked below instead.
    payload = sedsnet::SharedSlice<uint8_t>();
    auto p = prepared(r, {packet(s.types[0], s.ep, 1001, 9)});
    std::mutex app_guard;
    {
        std::lock_guard<std::mutex> held(app_guard);
        ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
        // The old live map now belongs to the preparation.
        ASSERT_EQ(p.replacement_latest.count(s.types[0].as_u32()), 1u);
        EXPECT_EQ(p.replacement_latest.at(s.types[0].as_u32())->packet.payload().size(), 4096u);
    }
    { auto drop = std::move(p); }
}

TEST(P2pPreparedManaged, WrongRouterAndRelayCannotOriginate) {
    auto s = schema();
    auto n = node();
    auto other = node();
    const auto one = std::span<const DataType>(s.types).first(1);
    auto p = prepared(*n.r, originals(s.ep, one));
    expect_err(other.r->try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::WrongRouter);
    relay::Relay relay(make_fn_clock([] { return uint64_t{9000}; }));
    expect_prepare_err(relay.core.prepare_network_variable_batch(originals(s.ep, one), limits()),
                       TryManagedBatchError::OriginNotAllowed);
}

TEST(P2pPreparedManaged, ActualSchemaChangeRefusesAllAndDiscoveryDirtyDeferred) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const DataEndpoint eps[] = {s.ep};
    const DataType ty = config::register_data_type("MANAGED_BATCH_SCHEMA_NEGATIVE",
                                                   MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
                                                   eps, ReliableMode::Ordered, 40)
                            .value();
    auto p = prepared(r, {packet(ty, s.ep, 1000, 3)});
    ASSERT_TRUE(config::set_data_type_e2e_encryption_policy(ty, E2eEncryptionPolicy::RequireOn).is_ok());
    const Counts before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::SchemaChanged);
    EXPECT_EQ(counts(r), before);
    ASSERT_TRUE(config::set_data_type_e2e_encryption_policy(ty, E2eEncryptionPolicy::PreferOff).is_ok());
    const uint64_t before_clock = n.calls->load();
    ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    EXPECT_EQ(n.calls->load(), before_clock);
    EXPECT_TRUE(r.state.lock()->local_services->managed_registration_dirty);
    ASSERT_TRUE(r.poll_discovery().is_ok());
    EXPECT_FALSE(r.state.lock()->local_services->managed_registration_dirty);
}

TEST(P2pPreparedManaged, P2pAndRegistrationExhaustionPreflightNoPartialCache) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    auto p = prepared(r, originals(s.ep, std::span<const DataType>(s.types).first(1)));
    {
        r.state.lock()->p2p_revision = UINT64_MAX - 1;
        const Counts before = counts(r);
        expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
                   TryManagedBatchError::EpochExhausted);
        EXPECT_EQ(counts(r), before);
        r.state.lock()->p2p_revision = 0;
    }
    {
        auto st = r.state.lock();
        st->local_services->managed_registration_epoch = UINT64_MAX - 1;
        p.registration_epoch = UINT64_MAX - 1;
    }
    const Counts before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::EpochExhausted);
    EXPECT_EQ(counts(r), before);
}

TEST(P2pPreparedManaged, ActiveUnknownOwnerAndAgedOriginalRefuseWithoutNewIdentity) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    ASSERT_TRUE(r.enable_managed_variable(s.types[0]).is_ok());
    auto p = prepared(r, originals(s.ep, std::span<const DataType>(s.types).first(1)));
    r.active_queued_tx.store(1, std::memory_order_release);
    r.state.lock()->active_queued_types.fill({0, 0});
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::BlockedPendingReliableType);
    r.active_queued_tx.store(0, std::memory_order_release);
    ASSERT_TRUE(r.seed_managed_variable(packet(s.types[0], s.ep, 2000, 9)).is_ok());
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::CacheSnapshotChanged);
    const Packet original = *p.items[0].packet;
    expect_err(r.refresh_network_variable_batch_cache_snapshot(p), TryManagedBatchError::OriginalValueObsolete);
    EXPECT_EQ(std::move(p).into_packets(), std::optional<std::vector<Packet>>(std::vector<Packet>{original}));
}

TEST(P2pPreparedManaged, ExactDuplicatePreservesUpstreamAndLocalCallbackSuppression) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    Counter effects = counter(0);
    ASSERT_TRUE(r.on_network_variable_update(s.types[0], [e = effects](const Packet&) -> Result<void> {
                     e->fetch_add(1, std::memory_order_relaxed);
                     return Ok();
                 }).is_ok());
    const RouterSideId side = r.add_side_packet("actual-inbound", [](const Packet&) -> Result<void> { return Ok(); });
    const Packet original = packet(s.types[0], s.ep, 1000, 8);
    ASSERT_TRUE(r.rx_from_side(original, side).is_ok());
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    const uint64_t initial_effects = effects->load();
    EXPECT_EQ(initial_effects, 1u);
    const auto upstream = latest_entry(r, s.types[0]).upstream;
    auto p = prepared(r, {original});
    const uint64_t before = n.calls->load();
    ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    EXPECT_EQ(n.calls->load(), before);
    EXPECT_EQ(effects->load(), initial_effects);
    EXPECT_EQ(latest_entry(r, s.types[0]).upstream, upstream);
    { auto drop = std::move(p); }
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    EXPECT_EQ(effects->load(), initial_effects);
    auto cached = r.get_cached_network_variable(s.types[0]);
    ASSERT_TRUE(cached.is_ok());
    EXPECT_EQ(cached.value(), std::optional<Packet>(original));
}

TEST(P2pPreparedManaged, ActualGetRefreshReturnsOriginalCommittedPacket) {
    auto s = schema();
    auto n = node();
    RouterPtr source = n.r;
    const Packet original = packet(s.types[0], s.ep, 1234, 19);
    {
        auto p = prepared(*source, {original});
        ASSERT_TRUE(source->try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    }
    RouterPtr client = Router::new_with_clock(
        RouterConfig::make({EndpointHandler::new_packet_handler(s.ep, [](const Packet&) -> Result<void> { return Ok(); })})
            .with_sender("MANAGED_BATCH_GET_CLIENT"),
        make_fn_clock([] { return uint64_t{9000}; }));
    ASSERT_TRUE(client->enable_managed_variable(s.types[0]).is_ok());
    source->add_side_packet("source-client", [c = client](const Packet& p) { return c->rx_from_side(p, 0); });
    client->add_side_packet("client-source", [src = source](const Packet& p) { return src->rx_from_side(p, 0); });
    auto first = client->get_network_variable(s.types[0], std::nullopt);
    ASSERT_TRUE(first.is_ok());
    EXPECT_FALSE(first.value().has_value());
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(source->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(client->process_all_queues_with_timeout(0).is_ok());
    }
    auto cached = client->get_cached_network_variable(s.types[0]);
    ASSERT_TRUE(cached.is_ok());
    ASSERT_TRUE(cached.value().has_value());
    EXPECT_EQ(cached.value()->packet_id(), original.packet_id());
    EXPECT_EQ(cached.value()->timestamp(), 1234u);
    EXPECT_TRUE(std::ranges::equal(cached.value()->payload(), original.payload()));
}

TEST(P2pPreparedManaged, PreparationBudgetAndTypeSizeReceipt) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const Packet original = packet(s.types[0], s.ep, 1000, 5);
    auto small = limits();
    small.max_batch_packets = 0;
    auto failure = r.prepare_network_variable_batch({original}, small);
    ASSERT_TRUE(failure.is_err());
    EXPECT_EQ(failure.error().error, TryManagedBatchError::PreparationLimit);
    EXPECT_EQ(failure.error().originals, std::vector<Packet>{original});
    // Upstream prints the Rust layouts; the port charges these Rust sizes.
    std::fprintf(stderr,
                 "MANAGED_BATCH_LAYOUT LocalServicesState=%zu PreparedManagedBatch=%zu ManagedItem=%zu "
                 "CacheEntry=%zu default_or_compact=%d\n",
                 rust_size::LOCAL_SERVICES_STATE, rust_size::PREPARED_MANAGED_BATCH, rust_size::MANAGED_ITEM,
                 rust_size::MANAGED_VARIABLE_CACHE_ENTRY, static_cast<int>(rust_size::CPS));
}

namespace {

// managed_batch_discovery_outage_matches_existing_bounded_cadence's scenario.
std::tuple<uint64_t, bool, uint64_t> discovery_outage_scenario(bool batch) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const DataType ty = s.types[0];
    Flag fail = flag(true);
    Counter failed_address = counter(0);
    Flag observed = flag(false);
    r.add_side_packet_with_options(
        "same-modern-link",
        [f = fail, a = failed_address, seen = observed, ty](const Packet& pkt) -> Result<void> {
            SEDS_TRY_ASSIGN(const bool carries, carries_type(pkt, ty));
            if (f->load(std::memory_order_relaxed)) {
                if (carries) a->fetch_add(1, std::memory_order_relaxed);
                return Err(TelemetryError::HandlerError("paired existing bounded discovery refusal"));
            }
            if (carries) seen->store(true, std::memory_order_relaxed);
            return Ok();
        },
        link_local_options());
    r.clear_queues();
    const Packet original = packet(ty, s.ep, 1234, 17);
    if (batch) {
        auto p = prepared(r, {original});
        EXPECT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    } else {
        EXPECT_TRUE(r.enable_managed_variable(ty).is_ok());
        EXPECT_TRUE(r.seed_managed_variable(original).is_ok());
    }
    for (uint64_t step = 0; step < 10; ++step) {
        n.time->store(9000 + step * 100);
        (void)r.process_all_queues_with_timeout(0);
    }
    fail->store(false);
    for (uint64_t step = 10; step < 210; ++step) {
        n.time->store(9000 + step * 100);
        (void)r.process_all_queues_with_timeout(0);
    }
    const bool early = observed->load();
    uint64_t late = 0;
    for (uint64_t step = 210; step < 1310; ++step) {
        n.time->store(9000 + step * 100);
        (void)r.process_all_queues_with_timeout(0);
        if (observed->load()) {
            late = step * 100;
            break;
        }
    }
    EXPECT_TRUE(r.cached_managed_variable(ty).has_value());
    return {failed_address->load(), early, late};
}

}  // namespace

TEST(P2pPreparedManaged, DiscoveryOutageMatchesExistingBoundedCadence) {
    const auto legacy = discovery_outage_scenario(false);
    const auto batch = discovery_outage_scenario(true);
    std::fprintf(stderr, "PAIRED_DISCOVERY_OUTAGE legacy=(%llu, %d, %llu) prepared=(%llu, %d, %llu)\n",
                 static_cast<unsigned long long>(std::get<0>(legacy)), static_cast<int>(std::get<1>(legacy)),
                 static_cast<unsigned long long>(std::get<2>(legacy)),
                 static_cast<unsigned long long>(std::get<0>(batch)), static_cast<int>(std::get<1>(batch)),
                 static_cast<unsigned long long>(std::get<2>(batch)));
    EXPECT_TRUE(std::get<0>(legacy) > 0 && std::get<0>(batch) > 0);
    // Prototype must preserve existing bounded advertisement cadence, not
    // invent unlimited retry/air delivery.
    EXPECT_EQ(batch, legacy);
}

TEST(P2pPreparedManaged, SingleDiscoveryRefusalRetainsExistingRetryWork) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const DataType ty = s.types[0];
    Flag refuse_once = flag(true);
    Counter attempts = counter(0);
    Flag seen = flag(false);
    r.add_side_packet_with_options(
        "actual-modern-retry",
        [fail = refuse_once, a = attempts, observed = seen, ty](const Packet& pkt) -> Result<void> {
            SEDS_TRY_ASSIGN(const bool carries, carries_type(pkt, ty));
            if (carries) {
                a->fetch_add(1, std::memory_order_relaxed);
                if (fail->exchange(false, std::memory_order_relaxed)) {
                    return Err(TelemetryError::HandlerError("single actual advertisement refusal"));
                }
                observed->store(true, std::memory_order_relaxed);
            }
            return Ok();
        },
        link_local_options());
    r.clear_queues();
    {
        auto p = prepared(r, {packet(ty, s.ep, 1234, 18)});
        const uint64_t clock_before = n.calls->load();
        ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
        EXPECT_EQ(n.calls->load(), clock_before);
        EXPECT_EQ(attempts->load(), 0u);
    }
    for (uint64_t step = 0; step < 40; ++step) {
        n.time->store(9000 + step * 100);
        (void)r.process_all_queues_with_timeout(0);
        if (seen->load()) break;
    }
    // Existing actual retry must retain first-value registration after one
    // transport refusal.
    EXPECT_TRUE(seen->load() && attempts->load() >= 2);
}

TEST(P2pPreparedManaged, AgeDelayedOrdinaryDrainRefreshesObservationNotOriginalOrOwner) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const uint64_t source_utc = 1'793'612'345'678ull;
    const Packet original = packet(s.types[0], s.ep, source_utc, 51);
    const uint64_t id = original.packet_id();
    auto p = prepared(r, {original});
    const uint64_t anchor = p.age_anchor_ms;
    n.time->store(10000);
    ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    EXPECT_EQ(latest_entry(r, s.types[0]).cached_at_ms, anchor);
    n.time->store(25000);
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    const auto after = latest_entry(r, s.types[0]);
    std::fprintf(stderr,
                 "AGE_DELAYED_DRAIN initial_anchor=%llu ordinary_cached_at=%llu original_id=%llu "
                 "source_timestamp=%llu\n",
                 static_cast<unsigned long long>(anchor), static_cast<unsigned long long>(after.cached_at_ms),
                 static_cast<unsigned long long>(id), static_cast<unsigned long long>(after.packet.timestamp()));
    // Ordinary dispatch retains legacy local-observation age refresh.
    EXPECT_EQ(after.cached_at_ms, 25000u);
    EXPECT_EQ(after.packet.packet_id(), id);
    EXPECT_EQ(after.packet.timestamp(), source_utc);
    EXPECT_TRUE(std::ranges::equal(after.packet.payload(), original.payload()));
    // Caller-owned preparation anchor itself was not renewed.
    EXPECT_EQ(p.age_anchor_ms, anchor);
    const Counts before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::AlreadyAdmitted);
    expect_err(r.refresh_network_variable_batch_cache_snapshot(p), TryManagedBatchError::AlreadyAdmitted);
    EXPECT_EQ(counts(r), before);
}

TEST(P2pPreparedManaged, AgeSameIdBroadcastAndIngressDuplicatesKeepSourceTime) {
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const uint64_t source_utc = 1'793'612'345'678ull;
    const Packet original = packet(s.types[0], s.ep, source_utc, 52);
    {
        auto p = prepared(r, {original});
        ASSERT_TRUE(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked).is_ok());
    }
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    n.time->store(30000);
    ASSERT_TRUE(r.tx_queue(original).is_ok());
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    const auto broadcast = latest_entry(r, s.types[0]);
    EXPECT_EQ(broadcast.cached_at_ms, 30000u);
    EXPECT_EQ(broadcast.packet.packet_id(), original.packet_id());
    EXPECT_EQ(broadcast.packet.timestamp(), source_utc);
    const RouterSideId side =
        r.add_side_packet("actual-duplicate-ingress", [](const Packet&) -> Result<void> { return Ok(); });
    n.time->store(40000);
    ASSERT_TRUE(r.rx_from_side(original, side).is_ok());
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    const auto ingress = latest_entry(r, s.types[0]);
    std::fprintf(stderr, "AGE_DUPLICATE broadcast_cached_at=%llu ingress_cached_at=%llu unchanged_source_timestamp=%llu\n",
                 static_cast<unsigned long long>(broadcast.cached_at_ms),
                 static_cast<unsigned long long>(ingress.cached_at_ms),
                 static_cast<unsigned long long>(ingress.packet.timestamp()));
    // Same-ID actual ingress keeps legacy local observation refresh.
    EXPECT_EQ(ingress.cached_at_ms, 40000u);
    EXPECT_EQ(ingress.packet.packet_id(), original.packet_id());
    EXPECT_EQ(ingress.packet.timestamp(), source_utc);
    EXPECT_TRUE(std::ranges::equal(ingress.packet.payload(), original.payload()));
}

namespace {

enum class CallerErrorKind { Expired, Sdk };
struct CallerError {
    CallerErrorKind kind;
    TryManagedBatchError sdk = TryManagedBatchError::CoreBusy;
};
using Instant = std::chrono::steady_clock::time_point;

// RAM-only CALLER policy fixture, not an SDK deadline API.
Expected<ManagedBatchAccepted, CallerError> caller_admit(const Router& r, PreparedManagedBatch& p, DataType blocked,
                                                         Instant deadline, Instant now) {
    using Out = Expected<ManagedBatchAccepted, CallerError>;
    if (now >= deadline) return Out::err(CallerError{CallerErrorKind::Expired});
    auto got = r.try_commit_network_variable_batch_unless_pending_type(p, blocked);
    if (got.is_err()) return Out::err(CallerError{CallerErrorKind::Sdk, got.error()});
    return Out::ok(got.value());
}

}  // namespace

TEST(P2pPreparedManaged, AgeFreshObservationDoesNotRenewCallerDeadlineOrBypassPendingStop) {
    using std::chrono::milliseconds;
    auto s = schema();
    auto n = node();
    const Router& r = *n.r;
    const uint64_t source_utc = 1'793'612'345'678ull;
    const Packet existing = packet(s.types[0], s.ep, source_utc, 20);
    ASSERT_TRUE(r.seed_managed_variable(existing).is_ok());
    const Packet original = packet(s.types[0], s.ep, source_utc + 1, 21);
    auto p = prepared(r, {original});
    const uint64_t anchor = p.age_anchor_ms;
    const Instant deadline = std::chrono::steady_clock::now() + milliseconds(10);
    // Paired positive caller-policy control uses a separate real SDK owner.
    auto control = node();
    {
        auto control_prepared = prepared(*control.r, {original});
        auto admitted = caller_admit(*control.r, control_prepared, s.blocked, deadline, deadline - milliseconds(1));
        ASSERT_TRUE(admitted.is_ok());
        EXPECT_EQ(admitted.value(), ManagedBatchAccepted{1});
        auto cached = control.r->get_cached_network_variable(s.types[0]);
        ASSERT_TRUE(cached.is_ok());
        EXPECT_EQ(cached.value(), std::optional<Packet>(original));
    }
    n.time->store(800000);
    ASSERT_TRUE(r.tx_queue(existing).is_ok());
    ASSERT_TRUE(r.process_all_queues_with_timeout(0).is_ok());
    const auto cache = latest_entry(r, s.types[0]);
    // SDK observation is locally fresh even though source timestamp is old.
    EXPECT_EQ(cache.cached_at_ms, 800000u);
    EXPECT_EQ(cache.packet.timestamp(), source_utc);
    ASSERT_TRUE(r.refresh_network_variable_batch_cache_snapshot(p).is_ok());
    EXPECT_EQ(p.age_anchor_ms, anchor);
    EXPECT_EQ(p.items[0].packet, std::optional<Packet>(original));
    Counts before = counts(r);
    auto expired = caller_admit(r, p, s.blocked, deadline, deadline + milliseconds(1));
    ASSERT_TRUE(expired.is_err());
    EXPECT_EQ(expired.error().kind, CallerErrorKind::Expired);
    // Expired CALLER plan never invokes SDK admission despite fresh cache.
    EXPECT_EQ(counts(r), before);
    // Independent SDK authority fence: a real pending reliable-type owner wins
    // even after a valid cache snapshot rebase. It does not consult age.
    ASSERT_TRUE(r.tx_queue(packet(s.blocked, s.ep, source_utc + 2, 22)).is_ok());
    before = counts(r);
    expect_err(r.try_commit_network_variable_batch_unless_pending_type(p, s.blocked),
               TryManagedBatchError::BlockedPendingReliableType);
    EXPECT_EQ(counts(r), before);
    EXPECT_EQ(std::move(p).into_packets(), std::optional<std::vector<Packet>>(std::vector<Packet>{original}));
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
