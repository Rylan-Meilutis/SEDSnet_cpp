// Port of upstream src/tests/cold_control_codegen_equivalence.rs: pure
// code-generation equivalence; synthetic row placement is NOT a
// wire-delivery proof.
#include "tx_support.hpp"

#include <map>
#include <optional>
#include <vector>

#include "discovery.hpp"
#include "router/reliable_state.hpp"
#include "router/rust_sizes.hpp"
#include "shared_bytes.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::test::tx;
using router::FirstHopOffer;
using router::ReliableSent;
using router::ReliableTxState;

/// Rust `size_of::<ReliableSent>() + 3 * size_of::<usize>()`.
constexpr size_t ROW_CHARGE = router::rust_size::RELIABLE_SENT + 3 * router::rust_size::USIZE;

/// Rust `usize::saturating_add`.
size_t sat_add(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }

router::SharedBytes shared(std::vector<uint8_t> bytes) {
    return shared_bytes::convert<router::SharedBytes>(std::move(bytes));
}

ReliableSent owner(FirstHopOffer phase, std::vector<uint8_t> payload) {
    ReliableSent s;
    s.bytes = shared(std::move(payload));
    s.offer_stamp = 1000;
    s.first_offer = phase;
    s.retries = 0;
    s.queued = false;
    s.partial_acked = false;
    return s;
}

std::shared_ptr<Router> node() {
    test::ensure_common_test_schema();
    return Router::new_with_clock(RouterConfig::make({}).with_sender("CODEGEN_RECEIVER"),
                                  fn_clock([] { return uint64_t{1000}; }));
}

TEST(ReliableColdControlCodegenEquivalence, ByteFoldMatchesOriginalEmptyMixedKeysAndPhases) {
    auto n = node();
    auto state = n->state.lock();
    EXPECT_EQ(state->first_offer_bytes_used(), 0u);
    for (router::RouterSideId side : {router::RouterSideId{9}, router::RouterSideId{2}}) {
        std::map<uint32_t, ReliableSent> sent;
        struct Row {
            uint32_t seq;
            FirstHopOffer phase;
            size_t len;
        };
        for (const Row& row : {Row{UINT32_MAX, FirstHopOffer::AckedActive, 31}, Row{1, FirstHopOffer::Complete, 5},
                               Row{17, FirstHopOffer::Pending, 0}, Row{8, FirstHopOffer::Active, 11}}) {
            sent.insert_or_assign(row.seq, owner(row.phase, std::vector<uint8_t>(row.len, 7)));
        }
        ReliableTxState stream;
        stream.next_seq = 0;
        stream.sent = std::move(sent);
        stream.resync = std::nullopt;
        state->reliable_tx.insert_or_assign(Router::reliable_key(side, DataType::DISCOVERY_SCHEMA), std::move(stream));
    }
    size_t old = 0;
    for (const auto& [key, stream] : state->reliable_tx) {
        for (const auto& [seq, sent] : stream.sent) {
            if (!router::first_hop_offer_pending(sent.first_offer)) continue;
            old = sat_add(sat_add(old, sent.bytes.len()), ROW_CHARGE);
        }
    }
    EXPECT_EQ(state->first_offer_bytes_used(), old);
    EXPECT_EQ(old, 2 * (31 + 11 + 3 * ROW_CHARGE));
}

TEST(ReliableColdControlCodegenEquivalence, SaturationOperationOrderExtremesMatchOriginalFold) {
    // No impossible MAX-sized allocation/owner is fabricated. This is the
    // exact pure arithmetic comparison for lengths unreachable in this fixture.
    const std::vector<std::vector<size_t>> cases = {
        {}, {SIZE_MAX}, {SIZE_MAX - 1, 2}, {0, 1, SIZE_MAX, 0}};
    for (const auto& lengths : cases) {
        const size_t charge = ROW_CHARGE;
        size_t old = 0;
        for (size_t len : lengths) old = sat_add(sat_add(old, len), charge);
        size_t fresh = 0;
        for (auto it = lengths.begin(); it != lengths.end(); ++it) fresh = sat_add(sat_add(fresh, *it), charge);
        EXPECT_EQ(fresh, old);
    }
}

TEST(ReliableColdControlCodegenEquivalence, ActualReceiptScanMatchesOrderedCursorMaxAndExactPhaseOwner) {
    auto n = node();
    const router::RouterSideId side = 7;
    const DataType ty = DataType::DISCOVERY_SCHEMA;
    const auto key = Router::reliable_key(side, ty);
    const Packet packet = discovery::build_discovery_schema("CODEGEN_PUBLISHER", 1001).value();
    const uint64_t pid = packet.packet_id();
    const uint64_t publisher = Router::sender_hash("CODEGEN_PUBLISHER");
    const auto wire = wire_format::pack_packet_with_reliable(packet, wire_format::ReliableHeader{0, 1, 0});
    const Packet other = discovery::build_discovery_schema("CODEGEN_OTHER", 1001).value();
    const auto otherwire = wire_format::pack_packet_with_reliable(other, wire_format::ReliableHeader{0, 2, 0});
    const router::SharedBytes retained = shared(std::vector<uint8_t>(wire.span().begin(), wire.span().end()));
    std::map<uint32_t, ReliableSent> sent;
    struct Row {
        uint32_t seq;
        FirstHopOffer phase;
        router::SharedBytes bytes;
    };
    for (Row& row : std::vector<Row>{
             Row{UINT32_MAX, FirstHopOffer::Complete, retained},
             Row{8, FirstHopOffer::Complete, shared(std::vector<uint8_t>(otherwire.span().begin(), otherwire.span().end()))},
             Row{1, FirstHopOffer::Pending, retained}}) {
        ReliableSent r = owner(row.phase, {});
        r.bytes = row.bytes;
        sent.insert_or_assign(row.seq, std::move(r));
    }
    // The old filter/min-by-key oracle visits 8, then MAX; Pending 1 is excluded.
    std::optional<uint32_t> cursor;
    for (std::optional<uint32_t> expected : {std::optional<uint32_t>(8), std::optional<uint32_t>(UINT32_MAX),
                                             std::optional<uint32_t>()}) {
        std::optional<uint32_t> next;
        for (const auto& [seq, row] : sent) {
            if ((!cursor || seq > *cursor) &&
                (!router::first_hop_offer_pending(row.first_offer) || router::first_hop_offer_active(row.first_offer))) {
                if (!next || seq < *next) next = seq;
            }
        }
        EXPECT_EQ(next, expected);
        if (next) cursor = next;
    }
    {
        ReliableTxState stream;
        stream.next_seq = 0;
        for (uint32_t s : {uint32_t{1}, uint32_t{8}, UINT32_MAX}) stream.sent_order.push_back(s);
        stream.sent = std::move(sent);
        stream.resync = std::nullopt;
        n->state.lock()->reliable_tx.insert_or_assign(key, std::move(stream));
    }
    {
        auto r = n->retire_bound_control_hop_type(side, ty, publisher, other.packet_id());
        ASSERT_TRUE(r.is_ok());
        EXPECT_FALSE(r.value());
    }
    {
        auto r = n->retire_bound_control_hop_type(side, ty, publisher, pid);
        ASSERT_TRUE(r.is_ok());
        EXPECT_TRUE(r.value());
    }
    {
        auto state = n->state.lock();
        auto& stream = state->reliable_tx.at(key);
        std::vector<uint32_t> keys;
        for (const auto& [seq, _] : stream.sent) keys.push_back(seq);
        EXPECT_EQ(keys, (std::vector<uint32_t>{1, 8}));
        std::vector<uint32_t> order;
        for (uint32_t s : stream.sent_order) order.push_back(s);
        EXPECT_EQ(order, (std::vector<uint32_t>{1, 8}));
        EXPECT_TRUE(shared_bytes::same_owner(stream.sent.at(1).bytes, retained));
        stream.sent.at(1).first_offer = FirstHopOffer::Active;
    }
    {
        auto r = n->retire_bound_control_hop_type(side, ty, publisher, pid);
        ASSERT_TRUE(r.is_ok());
        EXPECT_TRUE(r.value());
    }
    auto state = n->state.lock();
    const auto& stream = state->reliable_tx.at(key);
    EXPECT_EQ(stream.sent.at(1).first_offer, FirstHopOffer::AckedActive);
    EXPECT_EQ(stream.sent.size(), 2u) << "active owner only records tentative ACK";
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
