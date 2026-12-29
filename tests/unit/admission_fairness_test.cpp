// Port of the inline tests of src/admission_fairness.rs, plus a check that
// the tagged victim selection agrees with the classifying one.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION

#include "admission_fairness.hpp"
#include "config.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"

using namespace sedsnet;
using namespace sedsnet::admission_fairness;

TEST(AdmissionFairness, BoundedQueuesReplaceDominantProducerBeforeAnotherPeersOnlyReport) {
    Loads loads;
    loads.record(1, 50);
    loads.record(2, 100);
    loads.record(2, 100);
    EXPECT_EQ(loads.queue_victim(2u), std::optional<uint32_t>(2));
    EXPECT_EQ(loads.queue_victim(3u), std::optional<uint32_t>(2));
    EXPECT_EQ(loads.queue_victim(std::nullopt), std::optional<uint32_t>(2));
    Loads singles;
    singles.record(1, 50);
    EXPECT_EQ(singles.queue_victim(2u), std::nullopt);
    EXPECT_EQ(singles.queue_victim(1u), std::optional<uint32_t>(1));
    EXPECT_EQ(singles.queue_victim(std::nullopt), std::nullopt);
}

TEST(AdmissionFairness, ProtectedAndFrozenPacketsNeverBecomeBulkVictims) {
    auto ep = config::register_endpoint("FAIR_KEEP_ENDPOINT", false).value();
    auto reg = [&](const char* name, ReliableMode mode) {
        const DataEndpoint eps[1] = {ep};
        return config::register_data_type_with_description(
                   name, "", MessageElement::Static(4, MessageDataType::UInt8, MessageClass::Data), eps, mode, 0)
            .value();
    };
    DataType plain = reg("FAIR_PLAIN_REPORT", ReliableMode::None);
    DataType reliable = reg("FAIR_KEEP_RELIABLE", ReliableMode::Ordered);
    const uint8_t ones[4] = {1, 1, 1, 1};
    auto make = [&](DataType ty) {
        const DataEndpoint eps[1] = {ep};
        return Packet::make(ty, eps, "SOURCE", 1, SharedSlice<uint8_t>::copy_from(ones)).value();
    };
    auto template_of = [](const Packet& p) {
        auto frame = wire_format::pack_packet(p);
        return side_transport::extract_side_header_template(frame.span());
    };
    Packet packet = make(plain);
    EXPECT_TRUE(packet_owner(packet, 0).has_value());
    EXPECT_TRUE(packed_owner(wire_format::pack_packet(packet).span(), 0).has_value());
    EXPECT_FALSE(packed_owner(wire_format::pack_packet(packet).span(), 200).has_value());
    auto tmpl = template_of(packet);
    ASSERT_TRUE(tmpl.is_ok());
    EXPECT_EQ(compact_incoming(tmpl.value().template_),
              std::make_optional(std::make_pair(wire_format::source_address_for_sender("SOURCE"), uint8_t{0})));
    // A time epoch freezes no destination.
    Packet stepped = make(plain).with_time_epoch(3);
    EXPECT_TRUE(packet_owner(stepped, 0).has_value());
    EXPECT_TRUE(packed_owner(wire_format::pack_packet(stepped).span(), 0).has_value());
    auto stepped_tmpl = template_of(stepped);
    ASSERT_TRUE(stepped_tmpl.is_ok());
    EXPECT_TRUE(compact_incoming(stepped_tmpl.value().template_).has_value());
    Packet rel = make(reliable);
    EXPECT_FALSE(packet_owner(rel, 0).has_value());
    EXPECT_FALSE(packed_owner(wire_format::pack_packet(rel).span(), 0).has_value());
    // A reliable frame carries a reliable header: it never has a template.
    EXPECT_TRUE(template_of(rel).is_err());
    const DataEndpoint eps[1] = {ep};
    const uint64_t targets[1] = {42};
    Packet frozen = Packet::new_with_wire_contract(plain, eps, "SOURCE", 1, 1, SharedSlice<uint8_t>::copy_from(ones),
                                                   std::nullopt, SharedSlice<uint64_t>::copy_from(targets))
                        .value();
    EXPECT_FALSE(packet_owner(frozen, 0).has_value());
    EXPECT_FALSE(packed_owner(wire_format::pack_packet(frozen).span(), 0).has_value());
    auto frozen_tmpl = template_of(frozen);
    ASSERT_TRUE(frozen_tmpl.is_ok());
    EXPECT_FALSE(compact_incoming(frozen_tmpl.value().template_).has_value());
}

TEST(AdmissionFairness, UnknownLargeMembershipDoesNotGuessAnEvictionVictim) {
    Loads loads;
    for (uint32_t source = 1; source <= 33; ++source) {
        loads.record(source, 100);
        loads.record(source, 100);
    }
    EXPECT_EQ(loads.dominant_other(100), std::nullopt);
    EXPECT_EQ(loads.queue_victim(100u), std::nullopt);
}

TEST(AdmissionFairness, LargestBacklogYieldsWithoutSacrificingAnotherPeersOnlyReport) {
    Loads loads;
    loads.record(1, 500);
    loads.record(1, 500);
    loads.record(2, 50);
    loads.record(3, 50);
    EXPECT_EQ(loads.dominant_other(2), std::optional<uint32_t>(1));
    EXPECT_EQ(loads.dominant_other(1), std::nullopt);
    Loads singles;
    singles.record(1, 500);
    EXPECT_EQ(singles.dominant_other(2), std::nullopt);
}

TEST(AdmissionFairness, EqualMaximaPickTheLastLikeMaxByKey) {
    Loads loads;
    for (uint32_t s : {7u, 9u}) {
        loads.record(s, 100);
        loads.record(s, 100);
    }
    EXPECT_EQ(loads.queue_victim(std::nullopt), std::optional<uint32_t>(9));
    EXPECT_EQ(loads.dominant_other(1), std::optional<uint32_t>(9));
}

namespace {
struct Bulk {
    std::optional<uint32_t> owner;
    std::optional<uint32_t> stream;
    uint8_t priority;
    size_t cost;
    size_t byte_cost() const { return cost; }
};
}  // namespace

TEST(AdmissionFairness, TaggedVictimMatchesClassifyingVictim) {
    uint64_t s = 0x1234'5678'9ABC'DEF0ULL;
    auto next = [&]() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    };
    for (int run = 0; run < 2000; ++run) {
        auto q = queue::BoundedDeque<Bulk>::make(1 << 20, 1 << 16, 1.0);
        size_t n = next() % 40;
        for (size_t i = 0; i < n; ++i) {
            Bulk b;
            if (next() % 5 != 0) b.owner = static_cast<uint32_t>(next() % 5);
            if (next() % 3 != 0) b.stream = static_cast<uint32_t>(next() % 4);
            b.priority = static_cast<uint8_t>(next() % 4 * 60);
            b.cost = next() % 300 + 1;
            ASSERT_TRUE(q.push_back_prioritized(b, [](const Bulk& x) { return x.priority; }));
        }
        Bulk incoming;
        if (next() % 4 != 0) incoming.owner = static_cast<uint32_t>(next() % 5);
        if (next() % 2 != 0) incoming.stream = static_cast<uint32_t>(next() % 4);
        incoming.priority = static_cast<uint8_t>(next() % 4 * 60);
        incoming.cost = 10;
        auto owner = [](const Bulk& x) { return x.owner; };
        auto priority = [](const Bulk& x) { return x.priority; };
        auto stream = [](const Bulk& x) { return x.owner ? x.stream : std::nullopt; };
        std::optional<uint32_t> sel_a, sel_b;
        auto direct = queue_victim(q, incoming, owner, priority, stream, sel_a);
        ASSERT_TRUE(q.tag_items(1, true, [&](const Bulk& x) {
            return queue::ItemTag::make(owner(x), stream(x), priority(x), x.cost);
        }));
        auto tagged = queue_victim_tagged(q.tags(),
                                          queue::ItemTag::make(owner(incoming), stream(incoming), incoming.priority, 10),
                                          sel_b);
        ASSERT_EQ(direct, tagged) << run;
        ASSERT_EQ(sel_a, sel_b) << run;
    }
}

#endif
