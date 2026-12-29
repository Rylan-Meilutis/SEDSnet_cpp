// Port of upstream tests/frozen_target_packet.rs.
//
// Public preparation/delivery contracts. All names and schema IDs are generic.
//
// Upstream's tests/fixtures/frozen_target_no_std_probe.rs is a `#![no_std]`
// compile-only probe of the same public types; no upstream test, script or
// build file references it (this file does not either), so it has no port:
// the C++ API it names is compiled by the tests below.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD

namespace frozen_target_packet {

using namespace sedsnet;
using router::EndpointHandler;
using router::MAX_PREPARED_TARGET_RECIPIENTS;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using Kind = router::PrepareTargetedPacketErrorKind;
using wire_format::pack_packet;
using wire_format::unpack_packet;

const DataEndpoint ENDPOINT = DataEndpoint(181);
const DataType TYPE = DataType(181);

static void schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        ASSERT_TRUE(config::register_endpoint_id(ENDPOINT, "FROZEN_TARGET_TEST_ENDPOINT", false).is_ok());
        ASSERT_TRUE(config::register_data_type_id(TYPE, "FROZEN_TARGET_TEST_VALUE",
                                                  MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data),
                                                  std::span<const DataEndpoint>(&ENDPOINT, 1), ReliableMode::None, 0)
                        .is_ok());
    });
}

static Packet packet() {
    schema();
    auto out = Packet::new_with_nonce(TYPE, std::span<const DataEndpoint>(&ENDPOINT, 1), "cohort-source", 123456, 77,
                                      SharedSlice<uint8_t>::copy_from({2, 4, 6, 8}));
    EXPECT_TRUE(out.is_ok());
    return std::move(out).value();
}

static void announce(const Router& router, RouterSideId side, std::string_view name) {
    auto ann = discovery::build_discovery_announce(name, 1000, std::span<const DataEndpoint>(&ENDPOINT, 1));
    ASSERT_TRUE(ann.is_ok());
    ASSERT_TRUE(router.rx_from_side(*ann, side).is_ok());
    ASSERT_TRUE(router.process_all_queues().is_ok());
}

struct Source {
    std::shared_ptr<Router> router;
    RouterSideId side;
    std::shared_ptr<std::atomic<size_t>> reads;
};

static Source source() {
    schema();
    auto reads = std::make_shared<std::atomic<size_t>>(0);
    auto capture = reads;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("cohort-source"),
                                         router::make_fn_clock([capture]() -> uint64_t {
                                             capture->fetch_add(1, std::memory_order_seq_cst);
                                             return 1000;
                                         }));
    const RouterSideId side =
        router->add_side_packed("shared-link", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    for (std::string_view name : {"cohort-alpha", "cohort-beta", "cohort-gamma"}) announce(*router, side, name);
    return Source{router, side, reads};
}

struct Peer {
    std::shared_ptr<Router> router;
    std::shared_ptr<std::atomic<size_t>> calls;
};

static Peer peer(std::string_view name) {
    auto calls = std::make_shared<std::atomic<size_t>>(0);
    auto output = calls;
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ENDPOINT, [output](const Packet& packet) -> Result<void> {
        EXPECT_EQ(packet.data_type(), TYPE);
        EXPECT_EQ(packet.timestamp(), 123456u);
        output->fetch_add(1, std::memory_order_seq_cst);
        return Ok();
    }));
    auto router = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender(name),
                                         router::make_fn_clock([]() -> uint64_t { return 1000; }));
    return Peer{router, calls};
}

template <size_t N>
static std::span<const std::string_view> names(const std::array<std::string_view, N>& a) {
    return std::span<const std::string_view>(a.data(), a.size());
}

TEST(FrozenTargetPacket, PreparationPreservesPacketIdentityAndHasNoClockOrQueueEffect) {
    auto [router, side, reads] = source();
    (void)side;
    const Packet original = packet();
    const uint64_t id = original.packet_id();
    const size_t before = reads->load(std::memory_order_seq_cst);
    const bool queued = router->has_queued_work();
    const std::array<std::string_view, 2> cohort{"cohort-beta", "cohort-alpha"};
    auto result = router->prepare_targeted_packet(original, names(cohort));
    ASSERT_TRUE(result.is_ok());
    const auto& prepared = result.value();
    EXPECT_EQ(reads->load(std::memory_order_seq_cst), before);
    EXPECT_EQ(router->has_queued_work(), queued);
    EXPECT_EQ(prepared.packet().packet_id(), id);
    EXPECT_EQ(prepared.packet().sender(), original.sender());
    EXPECT_EQ(prepared.packet().timestamp(), original.timestamp());
    EXPECT_EQ(prepared.packet().nonce(), original.nonce());
    EXPECT_TRUE(std::ranges::equal(prepared.packet().payload(), original.payload()));
    EXPECT_TRUE(std::ranges::equal(prepared.packet().endpoints(), original.endpoints()));
    std::vector<std::string_view> hostnames;
    for (const auto& r : prepared.recipients()) hostnames.push_back(r.hostname());
    EXPECT_EQ(hostnames, (std::vector<std::string_view>{"cohort-beta", "cohort-alpha"}));
    for (const auto& recipient : prepared.recipients()) {
        EXPECT_EQ(recipient.assigned_address(), std::nullopt);
        EXPECT_EQ(recipient.birth_ms(), std::nullopt);
        EXPECT_EQ(recipient.owner_hash(), std::nullopt);
    }
    EXPECT_NE(prepared.recipients()[0].wire_target_symbol(), prepared.recipients()[1].wire_target_symbol());
    auto decoded = unpack_packet(pack_packet(prepared.packet()));
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->packet_id(), id);
}

TEST(FrozenTargetPacket, RefusalsRetainExactOriginalAndNeverFallBackToMulticast) {
    auto [router, side, reads] = source();
    (void)side;
    (void)reads;
    const std::vector<std::pair<std::vector<std::string_view>, Kind>> cases = {
        {{}, Kind::InvalidRecipients},
        {{""}, Kind::InvalidRecipients},
        {{"@addr:17"}, Kind::InvalidRecipients},
        {{"cohort-missing"}, Kind::UnknownRecipient},
        {{"cohort-alpha", "cohort-alpha"}, Kind::DuplicateRecipient},
        {std::vector<std::string_view>(MAX_PREPARED_TARGET_RECIPIENTS + 1, "cohort-alpha"), Kind::TooManyRecipients},
    };
    for (const auto& [cohort, expected] : cases) {
        const Packet original = packet();
        auto result = router->prepare_targeted_packet(original, std::span<const std::string_view>(cohort));
        ASSERT_TRUE(result.is_err());
        auto failure = std::move(result).error();
        EXPECT_EQ(failure.reason(), expected);
        EXPECT_TRUE(std::move(failure).into_packet() == original);
    }
}

TEST(FrozenTargetPacket, IdenticalCohortIsWireIdempotentAndConflictingCohortsAreRefused) {
    auto [router, side, reads] = source();
    (void)side;
    (void)reads;
    const std::array<std::string_view, 2> first{"cohort-alpha", "cohort-beta"};
    auto prepared = router->prepare_targeted_packet(packet(), names(first));
    ASSERT_TRUE(prepared.is_ok());
    const Packet frozen = std::move(prepared).value().into_packet();
    const auto before = pack_packet(frozen).to_vec();
    const std::array<std::string_view, 2> reordered{"cohort-beta", "cohort-alpha"};
    auto same = router->prepare_targeted_packet(frozen, names(reordered));
    ASSERT_TRUE(same.is_ok());
    EXPECT_EQ(pack_packet(same.value().packet()).to_vec(), before);
    const std::vector<std::vector<std::string_view>> conflicting = {
        {"cohort-alpha"},
        {"cohort-alpha", "cohort-gamma"},
        {"cohort-alpha", "cohort-beta", "cohort-gamma"},
    };
    for (const auto& cohort : conflicting) {
        auto result = router->prepare_targeted_packet(frozen, std::span<const std::string_view>(cohort));
        ASSERT_TRUE(result.is_err());
        auto failure = std::move(result).error();
        EXPECT_EQ(failure.reason(), Kind::ConflictingContract);
        EXPECT_TRUE(std::move(failure).into_packet() == frozen);
    }
}

TEST(FrozenTargetPacket, SharedEndpointThreePeersRetryAndChangedDiscoveryKeepOriginalCohort) {
    auto [router, side, reads] = source();
    (void)reads;
    const std::array<std::string_view, 1> cohort{"cohort-alpha"};
    auto result = router->prepare_targeted_packet(packet(), names(cohort));
    ASSERT_TRUE(result.is_ok());
    const auto& frozen = result.value();
    const auto wire = pack_packet(frozen.packet()).to_vec();
    // A newly learned holder does not become part of the frozen packet.
    announce(*router, side, "cohort-late");
    const std::array<Peer, 4> peers{peer("cohort-alpha"), peer("cohort-beta"), peer("cohort-gamma"),
                                    peer("cohort-late")};
    for (int round = 0; round < 2; ++round) {
        for (const auto& receiver : peers) ASSERT_TRUE(receiver.router->rx_packed(wire).is_ok());
    }
    EXPECT_EQ(peers[0].calls->load(std::memory_order_seq_cst), 1u);
    for (size_t i = 1; i < peers.size(); ++i) EXPECT_EQ(peers[i].calls->load(std::memory_order_seq_cst), 0u);
    EXPECT_EQ(pack_packet(frozen.packet()).to_vec(), wire);
}

TEST(FrozenTargetPacket, AddressBookMetadataIsActualOptionalIdentityNotCompactSourceAlias) {
    auto [router, side, reads] = source();
    (void)reads;
    discovery::AddressAdvertisement advertisement;
    advertisement.hostname = "cohort-alpha";
    advertisement.address = 101;
    advertisement.requested_address = 101;
    advertisement.mode = 2;
    advertisement.state = 1;
    advertisement.birth_ms = 41;
    advertisement.owner_hash = 43;
    advertisement.reachable_endpoints = {ENDPOINT};
    advertisement.reachable_network_variables = {};
    advertisement.reachable_timesync_sources = {};
    advertisement.link_capabilities = discovery::LinkCapabilities{
        .version = 1,
        .flags = 0,
        .profile = discovery::LINK_PROFILE_CANONICAL,
        .max_frame_bytes = 0,
        .compact_header_target_bytes = 0,
        .max_side_transport_templates = 0,
    };
    auto address = discovery::build_discovery_address("cohort-alpha", 1000, advertisement);
    ASSERT_TRUE(address.is_ok());
    ASSERT_TRUE(router->rx_from_side(*address, side).is_ok());
    ASSERT_TRUE(router->process_all_queues().is_ok());
    const std::array<std::string_view, 1> cohort{"cohort-alpha"};
    auto prepared = router->prepare_targeted_packet(packet(), names(cohort));
    ASSERT_TRUE(prepared.is_ok());
    const auto& recipient = prepared.value().recipients()[0];
    EXPECT_EQ(recipient.assigned_address(), std::optional<uint32_t>(101));
    EXPECT_EQ(recipient.birth_ms(), std::optional<uint64_t>(41));
    EXPECT_EQ(recipient.owner_hash(), std::optional<uint64_t>(43));
    EXPECT_NE(recipient.wire_target_symbol(), 101u);
}

TEST(FrozenTargetPacket, ActualRelayPreservesFrozenContractBeforeThreePeerLocalHandlers) {
    using relay::Relay;
    auto [router, side, reads] = source();
    (void)side;
    (void)reads;
    const std::array<std::string_view, 2> cohort{"cohort-alpha", "cohort-beta"};
    auto prepared = router->prepare_targeted_packet(packet(), names(cohort));
    ASSERT_TRUE(prepared.is_ok());
    const auto& frozen = prepared.value();
    const uint64_t id = frozen.packet().packet_id();
    Relay relay(router::make_fn_clock([]() -> uint64_t { return 1000; }));
    const auto ingress = relay.add_side_packed("producer", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    auto wires = std::make_shared<std::mutex>();
    auto frames_store = std::make_shared<std::vector<std::vector<uint8_t>>>();
    const auto egress = relay.add_side_packed("shared-endpoint", [wires, frames_store, id](std::span<const uint8_t> bytes) -> Result<void> {
        auto candidate = wire_format::packet_id_from_wire(bytes);
        if (candidate.is_ok() && *candidate == id) {
            std::lock_guard<std::mutex> lock(*wires);
            frames_store->emplace_back(bytes.begin(), bytes.end());
        }
        return Ok();
    });
    for (std::string_view name : {"cohort-alpha", "cohort-beta", "cohort-gamma"}) {
        auto ann = discovery::build_discovery_announce(name, 1000, std::span<const DataEndpoint>(&ENDPOINT, 1));
        ASSERT_TRUE(ann.is_ok());
        ASSERT_TRUE(relay.rx_from_side(egress, std::move(ann).value()).is_ok());
        ASSERT_TRUE(relay.process_all_queues().is_ok());
    }
    const auto input = pack_packet(frozen.packet()).to_vec();
    ASSERT_TRUE(relay.rx_packed_from_side(ingress, input).is_ok());
    ASSERT_TRUE(relay.process_all_queues().is_ok());
    std::lock_guard<std::mutex> lock(*wires);
    const auto& frames = *frames_store;
    EXPECT_FALSE(frames.empty());
    const std::array<Peer, 3> peers{peer("cohort-alpha"), peer("cohort-beta"), peer("cohort-gamma")};
    for (const auto& wire : frames) {
        auto decoded = unpack_packet(wire);
        ASSERT_TRUE(decoded.is_ok());
        EXPECT_EQ(decoded->packet_id(), id);
        for (const auto& receiver : peers) ASSERT_TRUE(receiver.router->rx_packed(wire).is_ok());
    }
    EXPECT_EQ(peers[0].calls->load(std::memory_order_seq_cst), 1u);
    EXPECT_EQ(peers[1].calls->load(std::memory_order_seq_cst), 1u);
    EXPECT_EQ(peers[2].calls->load(std::memory_order_seq_cst), 0u);
}

}  // namespace frozen_target_packet

#endif  // SEDSNET_FEATURE_STD
