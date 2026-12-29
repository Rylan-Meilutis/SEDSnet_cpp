// Port of upstream src/tests/relay_reliable_tests.rs: hop-reliable
// sequencing, retransmission and reordering through relays.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;

/// `advertise_side`.
void advertise_side(const Relay& relay, size_t side) {
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = discovery::build_discovery_announce("DST_SIDE", 0, eps);
    ASSERT_TRUE(pkt.is_ok());
    ASSERT_TRUE(relay.rx_from_side(side, std::move(pkt).value()).is_ok());
}

RelaySideOptions reliable_no_link_local() {
    RelaySideOptions opts{};
    opts.reliable_enabled = true;
    opts.link_local_enabled = false;
    return opts;
}

relay::PackedHandlerFn ok_tx() {
    return [](std::span<const uint8_t>) -> Result<void> { return Ok(); };
}

Packet gps(float a, float b, float c, uint64_t ts) {
    const float values[] = {a, b, c};
    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD")};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), values, eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// Shared mutable state captured by a side handler (`Arc<Mutex<T>>`).
template <class T>
struct Shared {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<T> value = std::make_shared<T>();
    T get() const {
        std::lock_guard<std::mutex> g(*mu);
        return *value;
    }
    template <class F>
    auto with(F&& f) const {
        std::lock_guard<std::mutex> g(*mu);
        return f(*value);
    }
};

}  // namespace

TEST(RelayReliable, RelayReliableSeqAdvancesWithAck) {
    ensure_common_test_schema();
    auto relay = std::make_shared<Relay>(zero_clock());

    relay->add_side_packed_with_options("SRC", ok_tx(), reliable_no_link_local());

    FrameLog sent;
    std::weak_ptr<Relay> relay_c = relay;
    const auto dst = relay->add_side_packed_with_options(
        "DST",
        [sent, relay_c](std::span<const uint8_t> bytes) -> Result<void> {
            {
                std::lock_guard<std::mutex> g(*sent.mu);
                sent.frames->emplace_back(bytes.begin(), bytes.end());
            }
            SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info(bytes));
            if (frame.reliable) {
                const auto ack_bytes = wire_format::pack_reliable_ack("DST", frame.envelope.ty, 0, frame.reliable->seq);
                SEDS_TRY(relay_c.lock()->rx_packed_from_side(1, ack_bytes.span()));
            }
            return Ok();
        },
        reliable_no_link_local());
    advertise_side(*relay, dst);
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    ASSERT_TRUE(relay->rx_from_side(0, gps(1.0f, 2.0f, 3.0f, 0)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(0, gps(4.0f, 5.0f, 6.0f, 0)).is_ok());
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    std::vector<std::vector<uint8_t>> gps_sent;
    for (const auto& bytes : sent.snapshot()) {
        if (packed_frame_type(bytes) == DataType::named("GPS_DATA")) gps_sent.push_back(bytes);
    }
    ASSERT_GE(gps_sent.size(), 2u) << "expected at least 2 forwarded GPS frames";

    auto f1 = wire_format::peek_frame_info(gps_sent[0]);
    auto f2 = wire_format::peek_frame_info(gps_sent[1]);
    ASSERT_TRUE(f1.is_ok());
    ASSERT_TRUE(f2.is_ok());
    ASSERT_TRUE(f1.value().reliable.has_value()) << "frame 1 missing reliable header";
    ASSERT_TRUE(f2.value().reliable.has_value()) << "frame 2 missing reliable header";
    const auto h1 = *f1.value().reliable;
    const auto h2 = *f2.value().reliable;
    EXPECT_EQ(h1.seq, 1u);
    EXPECT_EQ(h2.seq, 2u);
    EXPECT_EQ(h1.flags & wire_format::RELIABLE_FLAG_UNSEQUENCED, 0);
    EXPECT_EQ(h2.flags & wire_format::RELIABLE_FLAG_UNSEQUENCED, 0);
}

TEST(RelayReliable, RelayReliableRetransmitAcrossChainPreservesOrder) {
    ensure_common_test_schema();
    const DataType reliable_ty = [] {
        const DataEndpoint radio = DataEndpoint::named("RADIO");
        const DataEndpoint sd_card = DataEndpoint::named("SD_CARD");
        if (auto existing = DataType::try_named("RELAY_CHAIN_RELIABLE_DATA")) return *existing;
        const DataEndpoint eps[] = {radio, sd_card};
        auto reg = config::register_data_type_with_description(
            "RELAY_CHAIN_RELIABLE_DATA", "ordered reliable relay-chain regression test type",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::Ordered, 1);
        if (reg.is_err()) std::abort();  // expect("register RELAY_CHAIN_RELIABLE_DATA")
        return reg.value();
    }();
    // A clock read is observation, not elapsed time. Advance only after both
    // routers have had their global-round turn, preserving the 201ms step.
    ManualClock now;
    auto relay1 = std::make_shared<Relay>(now.boxed());
    auto relay2 = std::make_shared<Relay>(now.boxed());

    relay1->add_side_packed_with_options("SRC", ok_tx(), reliable_no_link_local());

    // Link: relay1 -> relay2 (drop first seq=1 data frame to force retransmit)
    Shared<bool> drop_first;
    *drop_first.value = true;
    std::weak_ptr<Relay> relay2_rx = relay2;
    Shared<std::vector<uint32_t>> link_sent;
    const auto relay1_mid = relay1->add_side_packed_with_options(
        "MID",
        [drop_first, relay2_rx, link_sent, reliable_ty](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info(bytes));
            if (frame.reliable && (frame.reliable->flags & wire_format::RELIABLE_FLAG_ACK_ONLY) == 0 &&
                frame.envelope.ty == reliable_ty) {
                const uint32_t seq = frame.reliable->seq;
                link_sent.with([&](auto& v) { v.push_back(seq); });
                if (seq == 1 && drop_first.get()) {
                    drop_first.with([](bool& b) { b = false; });
                    return Ok();
                }
            }
            return relay2_rx.lock()->rx_packed_from_side(0, bytes);
        },
        reliable_no_link_local());

    // Link: relay2 -> relay1 (ACKs and reverse traffic)
    std::weak_ptr<Relay> relay1_rx = relay1;
    relay2->add_side_packed_with_options(
        "MID",
        [relay1_rx](std::span<const uint8_t> bytes) -> Result<void> {
            return relay1_rx.lock()->rx_packed_from_side(1, bytes);
        },
        reliable_no_link_local());

    // Destination capture on relay2
    using Original = std::pair<uint64_t, std::vector<uint8_t>>;
    Shared<std::vector<uint32_t>> delivered;
    Shared<std::vector<Original>> originals;
    Shared<std::vector<uint32_t>> acknowledged;
    Shared<std::optional<size_t>> relay2_dst_id;
    std::weak_ptr<Relay> relay2_for_ack = relay2;
    std::weak_ptr<Relay> relay1_for_ack = relay1;
    const auto relay2_dst = relay2->add_side_packed_with_options(
        "DST",
        [=](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info(bytes));
            if (frame.reliable &&
                (frame.reliable->flags &
                 (wire_format::RELIABLE_FLAG_ACK_ONLY | wire_format::RELIABLE_FLAG_UNSEQUENCED)) == 0 &&
                frame.envelope.ty == reliable_ty) {
                SEDS_TRY_ASSIGN(uint64_t id, wire_format::packet_id_from_wire(bytes));
                SEDS_TRY_ASSIGN(auto unpacked, wire_format::unpack_packet(bytes));
                originals.with([&](auto& v) { v.emplace_back(id, to_vec(unpacked.payload())); });
                const uint32_t seq = frame.reliable->seq;
                delivered.with([&](auto& v) { v.push_back(seq); });
                const auto ack_bytes = wire_format::pack_reliable_ack("DST", frame.envelope.ty, 0, seq);
                if (auto dst_id = relay2_dst_id.get()) {
                    SEDS_TRY(relay2_for_ack.lock()->rx_packed_from_side(*dst_id, ack_bytes.span()));
                }
                SEDS_TRY(relay1_for_ack.lock()->rx_packed_from_side(relay1_mid, ack_bytes.span()));
                acknowledged.with([&](auto& v) { v.push_back(seq); });
            }
            return Ok();
        },
        reliable_no_link_local());
    relay2_dst_id.with([&](auto& v) { v = relay2_dst; });

    const DataEndpoint eps[] = {DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    const float v1[] = {1.0f, 2.0f, 3.0f};
    const float v2[] = {4.0f, 5.0f, 6.0f};
    auto pkt1 = Packet::from_f32_slice(reliable_ty, v1, eps, 0);
    auto pkt2 = Packet::from_f32_slice(reliable_ty, v2, eps, 0);
    ASSERT_TRUE(pkt1.is_ok());
    ASSERT_TRUE(pkt2.is_ok());

    const std::vector<Original> expected = {
        {pkt1.value().packet_id(), to_vec(pkt1.value().payload())},
        {pkt2.value().packet_id(), to_vec(pkt2.value().payload())},
    };
    ASSERT_TRUE(relay1->rx_from_side(0, std::move(pkt1).value()).is_ok());
    ASSERT_TRUE(relay1->rx_from_side(0, std::move(pkt2).value()).is_ok());

    const uint64_t step = config::RELIABLE_RETRANSMIT_MS + 1;
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(relay1->process_all_queues_with_timeout(0).is_ok());
        ASSERT_TRUE(relay2->process_all_queues_with_timeout(0).is_ok());
        const bool retired = test_hop_history_retired(relay1->core, relay1_mid, reliable_ty) &&
                             test_hop_history_retired(relay2->core, relay2_dst, reliable_ty);
        if (delivered.get().size() >= 2 && retired) {
            break;
        }
        now.advance(step);
    }
    EXPECT_LT(now.get(), 10 * step)
        << "both deliveries and real ACK retirement must finish before the original round cap";
    EXPECT_TRUE(test_hop_history_retired(relay1->core, relay1_mid, reliable_ty));
    EXPECT_TRUE(test_hop_history_retired(relay2->core, relay2_dst, reliable_ty));
    std::vector<Original> unique;
    for (const auto& row : originals.get()) {
        if (std::find(unique.begin(), unique.end(), row) == unique.end()) unique.push_back(row);
    }
    EXPECT_EQ(unique, expected) << "original packet IDs and values must survive relay/retry unchanged";
    const auto acked = acknowledged.get();
    EXPECT_TRUE(std::find(acked.begin(), acked.end(), 1u) != acked.end() &&
                std::find(acked.begin(), acked.end(), 2u) != acked.end())
        << "both actual app sequences need destination ACKs";

    std::vector<uint32_t> first_seen;
    for (uint32_t seq : delivered.get()) {
        if (std::find(first_seen.begin(), first_seen.end(), seq) == first_seen.end()) first_seen.push_back(seq);
    }
    std::string seen;
    for (uint32_t s : first_seen) seen += std::to_string(s) + ",";
    EXPECT_TRUE(first_seen.size() >= 2 && first_seen[0] == 1 && first_seen[1] == 2)
        << "destination must observe the ordered sequence before any later retransmits: [" << seen << "]";

    const auto sent_seqs = link_sent.get();
    EXPECT_GE(std::count(sent_seqs.begin(), sent_seqs.end(), 1u), 2)
        << "expected seq1 to be retransmitted across the relay chain";
}

TEST(RelayReliable, RelayReliableReordersOutOfOrderFrames) {
    ensure_common_test_schema();
    auto relay = std::make_shared<Relay>(zero_clock());

    relay->add_side_packed_with_options("SRC", ok_tx(), reliable_no_link_local());

    Shared<std::vector<uint32_t>> delivered;
    std::weak_ptr<Relay> relay_for_ack = relay;
    const auto dst = relay->add_side_packed_with_options(
        "DST",
        [delivered, relay_for_ack](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info(bytes));
            if (frame.envelope.ty == DataType::named("GPS_DATA") && frame.reliable &&
                (frame.reliable->flags & wire_format::RELIABLE_FLAG_ACK_ONLY) == 0) {
                const uint32_t seq = frame.reliable->seq;
                delivered.with([&](auto& v) { v.push_back(seq); });
                const auto ack_bytes = wire_format::pack_reliable_ack("DST", frame.envelope.ty, 0, seq);
                SEDS_TRY(relay_for_ack.lock()->rx_packed_from_side(1, ack_bytes.span()));
            }
            return Ok();
        },
        reliable_no_link_local());
    advertise_side(*relay, dst);
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    const Packet pkt1 = gps(1.0f, 2.0f, 3.0f, 0);
    const Packet pkt2 = gps(4.0f, 5.0f, 6.0f, 0);

    const auto seq1 = wire_format::pack_packet_with_reliable(pkt1, wire_format::ReliableHeader{0, 1, 0});
    const auto seq2 = wire_format::pack_packet_with_reliable(pkt2, wire_format::ReliableHeader{0, 2, 0});

    // Out-of-order: seq2 arrives first, then seq1, then seq2 retransmit.
    ASSERT_TRUE(relay->rx_packed_from_side(0, seq2.span()).is_ok());
    ASSERT_TRUE(relay->rx_packed_from_side(0, seq1.span()).is_ok());
    ASSERT_TRUE(relay->rx_packed_from_side(0, seq2.span()).is_ok());

    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    EXPECT_EQ(delivered.get(), (std::vector<uint32_t>{1, 2})) << "out-of-order frames must be reordered";
}

TEST(RelayReliable, RelayReliableSenderDoesNotBlockWhileWaitingForAck) {
    ensure_common_test_schema();
    auto relay = std::make_shared<Relay>(zero_clock());

    relay->add_side_packed_with_options("SRC", ok_tx(), reliable_no_link_local());

    Shared<std::vector<uint32_t>> sent;
    relay->add_side_packed_with_options(
        "DST",
        [sent](std::span<const uint8_t> bytes) -> Result<void> {
            SEDS_TRY_ASSIGN(auto frame, wire_format::peek_frame_info(bytes));
            if (frame.envelope.ty == DataType::named("GPS_DATA") && frame.reliable) {
                const uint32_t seq = frame.reliable->seq;
                sent.with([&](auto& v) { v.push_back(seq); });
            }
            return Ok();
        },
        reliable_no_link_local());

    ASSERT_TRUE(relay->rx_from_side(0, gps(1.0f, 2.0f, 3.0f, 0)).is_ok());
    ASSERT_TRUE(relay->rx_from_side(0, gps(4.0f, 5.0f, 6.0f, 1)).is_ok());
    ASSERT_TRUE(relay->process_all_queues_with_timeout(0).is_ok());

    EXPECT_EQ(sent.get(), (std::vector<uint32_t>{1, 2}));
}
