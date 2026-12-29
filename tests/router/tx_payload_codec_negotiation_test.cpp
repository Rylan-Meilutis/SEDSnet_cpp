// Port of upstream src/tests/payload_codec_negotiation.rs.
//
// Red regressions for transport-owned payload compression; standalone
// encoding stays explicit.
#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "crypto.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "router/ingress.hpp"
#include "router/rust_sizes.hpp"
#include "shared_bytes.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using packet::Packet;
using router::make_fn_clock;
using router::QueuedDelivery;
using router::Router;
using router::RouterConfig;
using router::RouterInner;
using router::RouterItem;
using router::RouterSideId;
using router::RouterSideOptions;
using router::RouterTxItem;
using router::TxQueued;
using Bytes = std::vector<uint8_t>;

constexpr uint32_t PROPOSED_PAYLOAD_CODEC_CAPABILITY = 0x40;

struct Output {
    std::mutex m;
    std::vector<Bytes> frames;
};
using OutputRef = std::shared_ptr<Output>;

std::unique_ptr<router::Clock> clock_100() {
    return make_fn_clock([]() -> uint64_t { return 100; });
}

uint8_t first_byte(const SharedBytes& bytes) { return bytes.span()[0]; }

Packet data_packet() {
    test::ensure_common_test_schema();
    DataEndpoint endpoint = DataEndpoint::named("RADIO");
    const DataEndpoint eps[] = {endpoint};
    DataType ty = config::register_data_type("LINK_CODEC_NEGOTIATION_DATA",
                                             MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
                                             ReliableMode::None, 10)
                      .value();
    return Packet::make(ty, eps, "HOST", 123, SharedSlice<uint8_t>::from_vector(Bytes(4096, 'A'))).value();
}

/// `(name, None)` announces without link capabilities (legacy); `(name,
/// Some(supported))` sends an address advertisement with the codec bit.
using Peer = std::pair<std::string, std::optional<bool>>;

struct Fixture {
    std::shared_ptr<Router> node;
    RouterSideId side;
    OutputRef output;
};

Fixture fixture(const std::vector<Peer>& peers) {
    test::ensure_common_test_schema();
    auto output = std::make_shared<Output>();
    auto capture = output;
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("HOST"), clock_100());
    RouterSideId side = node->add_side_packed_with_options(
        "shared",
        [capture](std::span<const uint8_t> frame) -> Result<void> {
            std::lock_guard<std::mutex> lock(capture->m);
            capture->frames.emplace_back(frame.begin(), frame.end());
            return Ok();
        },
        RouterSideOptions());
    for (const auto& [name, support] : peers) {
        Packet packet;
        if (support.has_value()) {
            auto caps = RouterSideOptions().link_capabilities();
            caps.flags &= ~PROPOSED_PAYLOAD_CODEC_CAPABILITY;
            if (*support) caps.flags |= PROPOSED_PAYLOAD_CODEC_CAPABILITY;
            discovery::AddressAdvertisement ad;
            ad.hostname = name;
            ad.address = packet::sender_address_u32(name);
            ad.requested_address = 0;
            ad.mode = discovery::ADDRESS_MODE_STATIC;
            ad.state = discovery::ADDRESS_STATE_APPROVED;
            ad.birth_ms = 1;
            ad.owner_hash = packet::sender_address_u32(name);
            ad.reachable_endpoints = {DataEndpoint::named("RADIO")};
            ad.link_capabilities = caps;
            packet = discovery::build_discovery_address(name, 100, ad).value();
        } else {
            const DataEndpoint radio[] = {DataEndpoint::named("RADIO")};
            packet = discovery::build_discovery_announce(name, 100, radio).value();
        }
        EXPECT_TRUE(node->rx_from_side(packet, side).is_ok());
    }
    {
        std::lock_guard<std::mutex> lock(output->m);
        output->frames.clear();
    }
    return Fixture{node, side, output};
}

router::RouterTxHandlerFn side_handler(const Router& node, RouterSideId side) {
    auto state = node.state.lock();
    return state->sides.get()[side]->tx_handler;
}

void emit(const Router& node, RouterSideId side, const RouterItem& item) {
    auto handler = side_handler(node, side);
    ASSERT_TRUE(node.call_side_tx_handler(side, handler, item, false).is_ok());
}

bool is_compressed(const OutputRef& output) {
    std::lock_guard<std::mutex> lock(output->m);
    EXPECT_FALSE(output->frames.empty());
    if (output->frames.empty()) return false;
    return (output->frames.back()[0] & 1) != 0;
}

discovery::LinkCapabilities caps_without_codec() {
    auto caps = RouterSideOptions().link_capabilities();
    caps.flags &= ~PROPOSED_PAYLOAD_CODEC_CAPABILITY;
    return caps;
}

TEST(TxPayloadCodecNegotiation, UnknownOrLegacyPeerRequiresDecodablePlainPayloadForPacketAndPackedInputs) {
    Packet packet = data_packet();
    auto standalone = wire_format::pack_packet(packet);
    EXPECT_NE(standalone.span()[0] & 1, 0) << "standalone auto-compression is an intentional API";
    const std::vector<std::vector<Peer>> cases = {
        {}, {{"LEGACY", std::nullopt}}, {{"MCU", false}}};
    for (const auto& peers : cases) {
        for (bool packed : {false, true}) {
            auto f = fixture(peers);
            RouterItem item = packed ? RouterItem::from_packed(shared_bytes::convert<SharedBytes>(standalone))
                                     : RouterItem::from_packet(packet);
            emit(*f.node, f.side, item);
            EXPECT_FALSE(is_compressed(f.output))
                << "transport emitted optional codec to " << peers.size() << " peers; packed=" << packed;
        }
    }
}

TEST(TxPayloadCodecNegotiation, OneCapableAnnouncerCannotEnableCompressionForAnEntireSharedBus) {
    Packet packet = data_packet();
    const std::vector<std::vector<Peer>> cases = {
        {{"A_MCU", false}, {"Z_HOST", true}},
        {{"A_HOST", true}, {"Z_MCU", false}},
        {{"A_LEGACY", std::nullopt}, {"Z_HOST", true}},
    };
    for (const auto& peers : cases) {
        auto f = fixture(peers);
        emit(*f.node, f.side, RouterItem::from_packet(packet));
        EXPECT_FALSE(is_compressed(f.output)) << "last/matching peer is not a side-wide permission: "
                                              << peers[0].first << "," << peers[1].first;
    }
}

TEST(TxPayloadCodecNegotiation, WarmPrepackedDataMustFollowAReceiverCapabilityDowngrade) {
    Packet packet = data_packet();
    RouterItem item = RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire_format::pack_packet(packet)));
    auto f = fixture({{"PEER", true}});
    emit(*f.node, f.side, item);
    EXPECT_TRUE(is_compressed(f.output));
    ASSERT_TRUE(f.node
                    ->rx_from_side(discovery::build_discovery_link_capabilities("PEER", 100, caps_without_codec()).value(),
                                   f.side)
                    .is_ok());
    emit(*f.node, f.side, item);
    EXPECT_FALSE(is_compressed(f.output)) << "queued/shared bytes cannot freeze a stale codec choice";
}

TEST(TxPayloadCodecNegotiation, ReliableReplayRetainsRawCanonicalDataAndPreservesSequenceOnDowngrade) {
    const std::pair<const char*, ReliableMode> modes[] = {{"ORDERED", ReliableMode::Ordered},
                                                          {"UNORDERED", ReliableMode::Unordered}};
    for (const auto& [suffix, mode] : modes) {
        test::ensure_common_test_schema();
        DataEndpoint endpoint = DataEndpoint::named("RADIO");
        const DataEndpoint eps[] = {endpoint};
        DataType ty =
            config::register_data_type(std::string("CODEC_REPLAY_") + suffix,
                                       MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps, mode, 10)
                .value();
        Packet packet = Packet::make(ty, eps, "HOST", 123, SharedSlice<uint8_t>::from_vector(Bytes(4096, 'A'))).value();
        auto packed = wire_format::pack_packet(packet);
        EXPECT_NE(packed.span()[0] & 1, 0);
        auto f = fixture({{"PEER", true}});
        f.node->state.lock()->sides.get_mut()[f.side]->opts.reliable_enabled = true;
        ASSERT_TRUE(
            f.node->send_reliable_to_side(f.side, RouterItem::from_packed(shared_bytes::convert<SharedBytes>(packed)), false)
                .is_ok());
        EXPECT_TRUE(is_compressed(f.output));
        SharedBytes retained = [&] {
            auto state = f.node->state.lock();
            return state->reliable_tx.at({f.side, ty.value}).sent.begin()->second.bytes;
        }();
        EXPECT_EQ(first_byte(retained) & 1, 0) << "replay cache must not retain a transient codec choice";
        auto before = wire_format::peek_routing_frame_info(retained.span()).value();
        ASSERT_TRUE(
            f.node
                ->rx_from_side(discovery::build_discovery_link_capabilities("PEER", 100, caps_without_codec()).value(),
                               f.side)
                .is_ok());
        emit(*f.node, f.side, RouterItem::from_packed(retained));
        EXPECT_FALSE(is_compressed(f.output));
        std::lock_guard<std::mutex> lock(f.output->m);
        const Bytes& last = f.output->frames.back();
        auto after = wire_format::peek_routing_frame_info(last).value();
        EXPECT_EQ(before.reliable, after.reliable);
        auto unpacked = wire_format::unpack_packet(last).value();
        EXPECT_TRUE(std::ranges::equal(unpacked.payload(), packet.payload()));
    }
}

TEST(TxPayloadCodecNegotiation, NewlySealedRouterPayloadHasRawInnerAndOpaqueDowngradeIsExplicit) {
    Packet packet = data_packet();
    auto sealed_node = Router::new_with_clock(RouterConfig()
                                                  .with_e2e_encryption(router::RouterE2eEncryptionMode::ForceAll)
                                                  .with_e2e_key_id(0xC0DEC),
                                              clock_100());
    const char key[] = "0123456789abcdef0123456789abcdef";
    ASSERT_TRUE(crypto::register_software_key(
                    0xC0DEC, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(key), 32))
                    .is_ok());
    SharedBytes sealed = sealed_node->pack_packet_for_router(packet, std::nullopt).value();
    EXPECT_NE(first_byte(sealed) & 0x10, 0);
    EXPECT_EQ(first_byte(sealed) & 1, 0);
    auto f = fixture({});
    emit(*f.node, f.side, RouterItem::from_packed(sealed));
    EXPECT_FALSE(is_compressed(f.output));
    Bytes incompatible(sealed.span().begin(), sealed.span().end());
    incompatible[0] |= 1;
    // Opaque encrypted frames cannot be transcoded by a keyless forwarder.
    size_t before;
    {
        std::lock_guard<std::mutex> lock(f.output->m);
        before = f.output->frames.size();
    }
    auto handler = side_handler(*f.node, f.side);
    EXPECT_TRUE(f.node
                    ->call_side_tx_handler(f.side, handler,
                                           RouterItem::from_packed(shared_bytes::convert<SharedBytes>(
                                               SharedSlice<uint8_t>::from_vector(incompatible))),
                                           false)
                    .is_err());
    std::lock_guard<std::mutex> lock(f.output->m);
    EXPECT_EQ(f.output->frames.size(), before);
}

TEST(TxPayloadCodecNegotiation, RequiredDowngradeReservesExpandedQueueCreditBeforeHandlerDispatch) {
    Packet packet = data_packet();
    auto bytes = wire_format::pack_packet(packet);
    auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("HOST"), clock_100());
    std::weak_ptr<Router> weak = node;
    Packet competing = packet;
    auto called = std::make_shared<std::atomic<bool>>(false);
    auto callback_called = called;
    RouterSideId side =
        node->add_side_packed("unknown", [weak, competing, callback_called](std::span<const uint8_t>) -> Result<void> {
            auto owner = weak.lock();
            EXPECT_TRUE(owner);
            auto state = owner->state.lock();
            EXPECT_GT(state->codec_reserved_bytes, 0u);
            TxQueued queued_item;
            queued_item.disposable = router::TX_DISPOSABLE;
            queued_item.item = RouterTxItem::Broadcast{RouterItem::from_packet(competing)};
            queued_item.ignore_local = true;
            queued_item.priority = 10;
            queued_item.delivery_state = QueuedDelivery::Untracked;
            queued_item.accepted_type = 0;
            queued_item.deferred_since_ms = 0;
            queued_item.retry_after_ms = 0;
            auto queued = state->push_transmit(std::move(queued_item));
            EXPECT_TRUE(queued.is_err()) << "callback spent retained owner's reserved expansion credit";
            callback_called->store(true, std::memory_order_relaxed);
            return Err(TelemetryError::Io("side tx busy"));
        });
    RouterItem item = RouterItem::from_packed(shared_bytes::convert<SharedBytes>(bytes));
    size_t needed = wire_format::decoded_frame_upper_bound(bytes.span()).value() + router::rust_size::SHARED_BYTES +
                    sizeof(bool) + sizeof(uint8_t) + sizeof(uint64_t);
    size_t baseline = node->state.lock()->shared_queue_bytes_used();
    node->state.lock()->memory.max_queue_budget = baseline + needed - 1;
    EXPECT_TRUE(node->prepare_queued_payload(side, item).is_err());
    ASSERT_TRUE(item.is_packed());
    EXPECT_NE(first_byte(*item.as_packed()) & 1, 0);
    EXPECT_EQ(node->state.lock()->codec_reserved_bytes, 0u);
    node->state.lock()->memory.max_queue_budget = baseline + needed + 64;
    auto [result, reservation] = node->send_queued_to_side(side, item, false);
    EXPECT_TRUE(result.is_err());
    EXPECT_TRUE(called->load(std::memory_order_relaxed));
    EXPECT_TRUE(reservation.has_value());
    ASSERT_TRUE(item.is_packed());
    EXPECT_EQ(first_byte(*item.as_packed()) & 1, 0);
    {
        auto state = node->state.lock();
        EXPECT_EQ(state->codec_reserved_bytes, needed);
        EXPECT_LE(state->shared_queue_bytes_used(), state->memory.max_queue_budget);
    }
    ASSERT_TRUE(node->retry_codec_owner(RouterTxItem::ToSide{std::nullopt, side, item}, true, reservation).is_ok());
    auto state = node->state.lock();
    EXPECT_EQ(state->codec_reserved_bytes, 0u);
    EXPECT_EQ(state->transmit_queue.len(), 1u);
    EXPECT_LE(state->shared_queue_bytes_used(), state->memory.max_queue_budget);
}

std::vector<Peer> capable_peers(const char* prefix) {
    std::vector<Peer> peers;
    for (int index = 0; index < 32; ++index) {
        char name[32];
        std::snprintf(name, sizeof(name), "%s_%03d", prefix, index);
        peers.emplace_back(name, true);
    }
    return peers;
}

TEST(TxPayloadCodecNegotiation, OptionalCodecLedgerIsDiscardedBeforeRequiredRouteAdmission) {
    auto f = fixture(capable_peers("CODEC_PEER"));
    auto state = f.node->state.lock();
    router::DiscoverySideState before = state->discovery_routes.get().at(f.side);
    router::DiscoverySideState updated = before;
    auto tmpl = std::make_unique<router::DiscoverySenderState>(*updated.announcers.begin()->second);
    updated.announcers.insert_or_assign("NEW_REQUIRED_PEER", std::move(tmpl));
    size_t growth = RouterInner::discovery_route_byte_cost(f.side, updated) -
                    RouterInner::discovery_route_byte_cost(f.side, before);
    size_t cached = state->side_transport.at(f.side)->payload_codec.heap_bytes();
    EXPECT_GT(cached, growth);
    size_t used = state->shared_queue_bytes_used();
    state->memory.max_queue_budget = used - cached + growth + 1;
    EXPECT_GT(used + growth, state->memory.max_queue_budget);
    ASSERT_TRUE(state->commit_discovery_route(f.side, updated).is_ok());
    EXPECT_TRUE(state->discovery_routes.get().at(f.side) == updated);
    EXPECT_EQ(state->side_transport.at(f.side)->payload_codec.heap_bytes(), 0u);
    EXPECT_FALSE(state->side_transport.at(f.side)->payload_codec.allowed(100));
    EXPECT_FALSE(state->reclaim_codec_metadata()) << "one cache eviction was sufficient";
    EXPECT_LE(state->shared_queue_bytes_used(), state->memory.max_queue_budget);
}

TEST(TxPayloadCodecNegotiation, OptionalCodecLedgerCannotBlockRequiredRuntimeSchemaGrowth) {
    auto f = fixture(capable_peers("SCHEMA_PEER"));
    config::OwnedRuntimeSchemaSnapshot snapshot;
    config::OwnedEndpointDefinition endpoint;
    endpoint.id = DataEndpoint(987'321);
    endpoint.name = "CODEC_PRIORITY_SCHEMA_GROWTH";
    for (int i = 0; i < 32; ++i) endpoint.description += "details";
    endpoint.link_local_only = false;
    snapshot.endpoints.push_back(endpoint);
    size_t growth = config::owned_schema_byte_cost(snapshot);
    Packet packet = discovery::build_discovery_schema_from_owned_snapshot("SOURCE", 100, snapshot).value();
    router::DiscoverySideState before;
    {
        auto state = f.node->state.lock();
        size_t cached = state->side_transport.at(f.side)->payload_codec.heap_bytes();
        EXPECT_GT(cached, growth);
        size_t used = state->shared_queue_bytes_used();
        state->memory.max_queue_budget = used - cached + growth + 1;
        EXPECT_GT(used + growth, state->memory.max_queue_budget);
        before = state->discovery_routes.get().at(f.side);
    }
    ASSERT_TRUE(f.node->learn_discovery_packet(packet, f.side, false).is_ok());
    auto state = f.node->state.lock();
    EXPECT_TRUE(state->discovery_routes.get().at(f.side) == before);
    EXPECT_EQ(state->side_transport.at(f.side)->payload_codec.heap_bytes(), 0u);
    EXPECT_FALSE(state->side_transport.at(f.side)->payload_codec.allowed(100));
    EXPECT_LE(state->shared_queue_bytes_used(), state->memory.max_queue_budget);
}

TEST(TxPayloadCodecNegotiation, RequiredSchemaWorkspaceRetriesOnlyAfterPositiveCodecReclaim) {
    auto f = fixture({{"KNOWN_CAPABLE", true}});
    router::DiscoverySideState before = f.node->state.lock()->discovery_routes.get().at(f.side);
    size_t cached = f.node->state.lock()->side_transport.at(f.side)->payload_codec.heap_bytes();
    EXPECT_GT(cached, 0u);
    auto malformed_decode = []() -> Result<uint32_t> { return Err(TelemetryError::Unpack("malformed catalog")); };
    Result<uint32_t> malformed = f.node->decode_required_schema<uint32_t>(malformed_decode);
    EXPECT_TRUE(malformed.is_err());
    EXPECT_EQ(f.node->state.lock()->side_transport.at(f.side)->payload_codec.heap_bytes(), cached);
    int attempts = 0;
    auto decode = [&]() -> Result<uint32_t> {
        attempts += 1;
        if (f.node->state.lock()->side_transport.at(f.side)->payload_codec.heap_bytes() != 0) {
            return Err(TelemetryError::Io("memory pressure"));
        }
        return uint32_t{17};
    };
    auto decoded = f.node->decode_required_schema<uint32_t>(decode);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), 17u);
    EXPECT_EQ(attempts, 2);
    auto state = f.node->state.lock();
    EXPECT_TRUE(state->discovery_routes.get().at(f.side) == before);
    EXPECT_FALSE(state->side_transport.at(f.side)->payload_codec.allowed(100));
    std::lock_guard<std::mutex> lock(f.output->m);
    EXPECT_TRUE(f.output->frames.empty()) << "cache reclamation broadcast discovery traffic";
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
