// Port of upstream src/tests/relay_legacy_contracts/queued_schema_identity_tests.rs:
// the relay instance of queued schema identity (a std-gated
// relay_legacy_contracts.rs submodule; the router siblings are in
// routing_queued_schema_identity_test.cpp).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "../unit/side_transport_test_support.hpp"
#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;
using router::DiscoverySenderState;

/// `catalog`.
Packet catalog(uint64_t timestamp, uint8_t byte) {
    const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
    auto p = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "SCHEMA_PEER", timestamp, filled(1024, byte));
    if (p.is_err()) std::abort();
    return std::move(p).value();
}

}  // namespace

TEST(RelayQueuedSchemaIdentity, RepeatedSchemaPreservesPartialTransferButUpdatesAndOtherSidesDoNotCoalesce) {
    Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    auto ok = [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
    const auto side = relay.add_side_packed("A", ok);
    const auto other_side = relay.add_side_packed("B", ok);
    const Packet original = catalog(1, 42);
    const Packet duplicate = catalog(2, 42);
    ASSERT_NE(original.packet_id(), duplicate.packet_id());
    auto st = relay.core.state.lock();
    st->transmit_queue.clear();
    auto queued = [](size_t dst, const Packet& pkt) {
        return RelayTxItem{std::nullopt, dst, RouterItem::from_packet(pkt), 255, 123};
    };
    ASSERT_TRUE(push_tx(*st, queued(side, original)).is_ok());
    ASSERT_TRUE(push_tx(*st, queued(side, duplicate)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 1u);
    const auto& pending = st->transmit_queue.iter()[0];
    EXPECT_EQ(pending.retry_after_ms, 123u);
    const Packet* pending_pkt = queued_data(pending).as_packet();
    EXPECT_TRUE(pending_pkt && pending_pkt->packet_id() == original.packet_id());
    ASSERT_TRUE(push_tx(*st, queued(other_side, duplicate)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 2u);
    const Packet changed = catalog(3, 43);
    ASSERT_TRUE(push_tx(*st, queued(side, changed)).is_ok());
    EXPECT_EQ(st->transmit_queue.len(), 2u);
    bool found = false;
    for (const auto& q : st->transmit_queue.iter()) {
        const Packet* p = queued_data(q).as_packet();
        found = found || (queued_destination(q) == side && p && p->packet_id() == changed.packet_id());
    }
    EXPECT_TRUE(found);
}

TEST(RelayQueuedSchemaIdentity, RepeatedAnnouncementsCompleteOneFragmentPerDispatch) {
    auto allowance = std::make_shared<std::atomic<size_t>>(0);
    FrameLog accepted;
    Relay node(router::make_fn_clock([] { return uint64_t{1}; }));
    const auto side = node.add_side_packed_with_options(
        "bounded CAN",
        [allowance, accepted](std::span<const uint8_t> bytes) -> Result<void> {
            size_t left = allowance->load(std::memory_order_relaxed);
            do {
                if (left == 0) return Err(TelemetryError::Io("side tx busy"));
            } while (!allowance->compare_exchange_weak(left, left - 1, std::memory_order_relaxed));
            std::lock_guard<std::mutex> g(*accepted.mu);
            accepted.frames->emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        RelaySideOptions{}.with_small_packet_transport(128));
    const router::RouterTxHandlerFn handler = node.core.state.lock()->sides.get()[side]->tx_handler;
    bool complete = false;
    for (uint64_t timestamp = 1; timestamp < 100; ++timestamp) {
        // Incompressible bytes ensure this really uses several chunks.
        uint32_t state = 0x517cc1b7u;
        std::vector<uint8_t> payload(3600);
        for (auto& b : payload) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            b = static_cast<uint8_t>(state);
        }
        const DataEndpoint eps[] = {DataEndpoint::DISCOVERY};
        auto packet = Packet::make(DataType::DISCOVERY_SCHEMA, eps, "SCHEMA_PEER", timestamp,
                                   sedsnet::SharedSlice<uint8_t>::from_vector(std::move(payload)));
        ASSERT_TRUE(packet.is_ok());
        {
            auto st = node.core.state.lock();
            ASSERT_TRUE(
                push_tx(*st, RelayTxItem{std::nullopt, side, RouterItem::from_packet(std::move(packet).value()), 255, 0})
                    .is_ok());
        }
        RouterItem data = [&] {
            auto st = node.core.state.lock();
            return queued_data(st->transmit_queue.iter()[0]);
        }();
        allowance->store(1, std::memory_order_relaxed);
        auto result = node.core.call_side_tx_handler(side, handler, data, true);
        if (result.is_ok()) {
            complete = true;
            break;
        }
        ASSERT_EQ(result.error().kind(), TelemetryError::Kind::Io) << "unexpected result";
    }
    EXPECT_TRUE(complete) << "new announcement timestamps must not replay the prefix forever";
    const auto received = accepted.snapshot();
    // One transfer ID and consecutive fragment indices prove prefix reuse did
    // not create incomplete transfers or duplicate accepted fragments.
    ASSERT_GT(received.size(), 1u) << "fixture must exercise fragmentation, not a compressed single frame";
    auto first = test::test_parse_chunk_frame(received[0]);
    ASSERT_TRUE(first.has_value());
    const auto [transfer_id, first_index, total, first_payload] = *first;
    (void)first_index;
    (void)first_payload;
    EXPECT_EQ(size_t{total}, received.size());
    for (size_t index = 0; index < received.size(); ++index) {
        auto parsed = test::test_parse_chunk_frame(received[index]);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(std::get<0>(*parsed), transfer_id);
        EXPECT_EQ(size_t{std::get<1>(*parsed)}, index);
    }
}

TEST(RelayQueuedSchemaIdentity, SchemaReceiptResolvesAssignedNumericAddressWithoutAddingPeers) {
    Relay relay(router::make_fn_clock([] { return uint64_t{0}; }));
    const auto side = relay.add_side_packed("A", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const uint32_t assigned = 0x1234;
    ASSERT_NE(sender_address_u32("SCHEMA_PEER"), assigned);
    {
        auto st = relay.core.state.lock();
        auto sender = std::make_unique<DiscoverySenderState>();
        sender->advertised_address = assigned;
        st->discovery_routes.get_mut()[side].announcers.insert_or_assign("SCHEMA_PEER", std::move(sender));
    }
    relay.core.note_schema_received(side, "@addr:4660");
    relay.core.note_schema_received(side, "@addr:4661");
    auto st = relay.core.state.lock();
    const auto& peers = st->discovery_routes.get().at(side).announcers;
    EXPECT_EQ(peers.size(), 1u);
    EXPECT_TRUE(peers.at("SCHEMA_PEER")->has_schema);
}

#endif  // SEDSNET_FEATURE_STD
