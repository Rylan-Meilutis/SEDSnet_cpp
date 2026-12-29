// Port of upstream src/tests/fair_victim_differential.rs.
//
// Victim selection from cached item classes (`queue::ItemTag`) and kept
// bulk summaries (`queue::BulkSummary`) must choose exactly what classifying
// every queued item on the spot chooses. Two identical routers run the same
// randomized queue operations (admissions into a full budget, receive and
// transmit pops, metadata updates, schema changes), one with the tagged
// selection and one with on-the-spot classification, and must keep identical
// queues and admission results; the tagged router's direct selection queries
// are also compared with the on-the-spot ones after every step.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string>
#include <variant>
#include <vector>

#include "admission_fairness.hpp"
#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

constexpr const char* ENDPOINT = "FAIR_DIFF_REMOTE";

/// Upstream `crate::tests::CommonSchemaOnly` / `common_test_schema_only`:
/// only the common fixture's types and endpoints (internal ones stay) while
/// alive; the saved registry is merged back on drop.
class CommonSchemaOnly {
public:
    CommonSchemaOnly() {
        sedsnet::test::ensure_common_test_schema();
        auto fixture = config::schema_snapshot_from_json_str(
            sedsnet::test::read_file(sedsnet::test::data_path("legacy-test-schema.json")));
        if (fixture.is_err()) std::abort();
        saved_ = config::export_schema();
        for (const auto& ty : saved_.types) {
            const bool keep = std::any_of(fixture.value().types.begin(), fixture.value().types.end(),
                                          [&](const auto& f) { return f.id == ty.id; });
            // Internal types refuse removal and stay, as in every run.
            if (!keep) (void)config::remove_data_type(ty.id);
        }
        for (const auto& ep : saved_.endpoints) {
            const bool keep = std::any_of(fixture.value().endpoints.begin(), fixture.value().endpoints.end(),
                                          [&](const auto& f) { return f.id == ep.id; });
            if (!keep) (void)config::remove_endpoint(ep.id);
        }
    }
    ~CommonSchemaOnly() { (void)config::merge_owned_schema_snapshot(std::move(saved_)); }
    CommonSchemaOnly(const CommonSchemaOnly&) = delete;
    CommonSchemaOnly& operator=(const CommonSchemaOnly&) = delete;

private:
    config::OwnedRuntimeSchemaSnapshot saved_;
};

DataEndpoint endpoint() {
    sedsnet::test::ensure_common_test_schema();
    if (auto ep = DataEndpoint::try_named(ENDPOINT)) return *ep;
    auto ep = config::register_endpoint_with_description(ENDPOINT, "victim endpoint", false);
    if (ep.is_err()) std::abort();
    return ep.value();
}

DataType data_type(const char* name, ReliableMode mode, uint8_t priority) {
    const DataEndpoint eps[] = {endpoint()};
    if (auto ty = DataType::try_named(name)) return *ty;
    auto ty = config::register_data_type_with_description(
        name, "victim selection type", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data), eps, mode,
        priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545'F491'4F6C'DD1DULL;
    }
    uint64_t below(uint64_t n) { return next() % n; }
};

std::shared_ptr<Router> make_router(size_t budget) {
    config::RuntimeMemoryConfig memory;
    memory.max_queue_budget = budget;
    auto cfg = RouterConfig::make({}).with_sender("FAIR_DIFF").with_memory_config(memory);
    if (cfg.is_err()) std::abort();
    return Router::new_with_clock(std::move(cfg).value(), make_fn_clock([] { return uint64_t{1000}; }));
}

struct OpRx {
    RouterRxItem item;
};
struct OpTx {
    TxQueued item;
};
struct OpPopRx {};
struct OpRemoveTx {
    size_t index;
};
struct OpFlagTx {
    size_t index;
};
struct OpSchema {};
using Op = std::variant<OpRx, OpTx, OpPopRx, OpRemoveTx, OpFlagTx, OpSchema>;

Op random_op(Rng& rng, std::span<const std::pair<DataType, uint8_t>> types, uint64_t senders, size_t step) {
    auto item = [&](Rng& rng) {
        // Mostly one stream, as a flooding sensor sends.
        std::pair<DataType, uint8_t> chosen = types[0];
        if (rng.below(4) == 0) chosen = types[rng.below(types.size())];
        // One flooding source most of the time; others now and then.
        const char* sender = "FAIR_A";
        if (rng.below(8) == 0) {
            const char* names[] = {"FAIR_A", "FAIR_B", "FAIR_C"};
            sender = names[rng.below(senders)];
        }
        const size_t len = 1 + static_cast<size_t>(rng.below(40));
        std::vector<uint8_t> payload(len);
        for (size_t i = 0; i < len; ++i) payload[i] = static_cast<uint8_t>(static_cast<uint64_t>(i) ^ rng.next());
        const DataEndpoint eps[] = {endpoint()};
        auto packet = Packet::make(chosen.first, eps, sender, 1'000 + step, SharedSlice<uint8_t>::from_vector(std::move(payload)));
        if (packet.is_err()) std::abort();
        RouterItem data = rng.below(4) == 0
                              ? RouterItem::from_packet(std::move(packet).value())
                              : RouterItem::from_packed(shared_bytes::convert<SharedBytes>(wire_format::pack_packet(packet.value())));
        return std::make_pair(std::move(data), chosen.second);
    };
    const uint64_t pick = rng.below(20);
    if (pick <= 8) {
        auto [data, priority] = item(rng);
        return OpRx{RouterRxItem{RouterSideId{0}, std::move(data), priority}};
    }
    if (pick <= 12) {
        auto [data, priority] = item(rng);
        return OpTx{TxQueued{TX_FRESH, RouterTxItem(RouterTxItem::ToSide{RouterSideId{0}, 1, std::move(data)}), true,
                             priority, QueuedDelivery::Untracked, 0, 0, 0}};
    }
    if (pick <= 15) return OpPopRx{};
    if (pick <= 17) return OpRemoveTx{static_cast<size_t>(rng.below(8))};
    if (pick == 18) return OpFlagTx{static_cast<size_t>(rng.below(8))};
    return OpSchema{};
}

/// `format!("{:?}", ...)` of a result, as far as the comparison needs.
std::string debug_result(const Result<void>& r) { return r.is_ok() ? "Ok(())" : "Err(" + r.error().to_string() + ")"; }
std::string debug_priority(const std::optional<uint8_t>& p) {
    return p ? "Some(" + std::to_string(*p) + ")" : std::string("None");
}

std::string apply(RouterInner& st, const Op& op) {
    if (const auto* rx = std::get_if<OpRx>(&op)) return debug_result(st.push_received(rx->item));
    if (const auto* tx = std::get_if<OpTx>(&op)) return debug_result(st.push_transmit(tx->item));
    if (std::holds_alternative<OpPopRx>(op)) {
        auto item = st.pop_received_fair();
        return debug_priority(item ? std::optional<uint8_t>(item->priority) : std::nullopt);
    }
    if (const auto* rm = std::get_if<OpRemoveTx>(&op)) {
        auto item = st.transmit_queue.remove_pos(rm->index);
        return debug_priority(item ? std::optional<uint8_t>(item->priority) : std::nullopt);
    }
    if (const auto* flag = std::get_if<OpFlagTx>(&op)) {
        st.transmit_queue.update_metadata(flag->index, [](TxQueued& item) { item.disposable ^= TX_E2E_CHILD; });
        return std::string();
    }
    return std::string();
}

std::pair<std::vector<RouterRxItem>, std::vector<TxQueued>> queues(const RouterInner& st) {
    return {std::vector<RouterRxItem>(st.received_queue.iter().begin(), st.received_queue.iter().end()),
            std::vector<TxQueued>(st.transmit_queue.iter().begin(), st.transmit_queue.iter().end())};
}

TEST(RxFairVictimDifferential, TaggedVictimSelectionMatchesOnTheSpotClassification) {
    // The routers' small budget is shared with schema-derived state; keep the
    // registry what it is when the case runs alone.
    CommonSchemaOnly schema;
    const std::array<std::pair<DataType, uint8_t>, 4> types = {
        std::make_pair(data_type("FAIR_DIFF_BULK", ReliableMode::None, 20), uint8_t{20}),
        std::make_pair(data_type("FAIR_DIFF_BULK_HIGH", ReliableMode::None, 60), uint8_t{60}),
        std::make_pair(data_type("FAIR_DIFF_OTHER", ReliableMode::None, 20), uint8_t{20}),
        std::make_pair(data_type("FAIR_DIFF_RELIABLE", ReliableMode::Unordered, 20), uint8_t{20}),
    };
    size_t compared = 0;
    for (uint64_t seed = 1; seed <= 6; ++seed) {
        // A small budget (protected state takes part of it) keeps the queues
        // full, so most admissions select a victim.
        auto tagged = make_router(12 * 1024);
        auto general = make_router(12 * 1024);
        Rng rng{0x9E37'79B9'7F4A'7C15ULL ^ seed};
        for (size_t step = 0; step < 1500; ++step) {
            // Every third seed: one source and one bulk stream (plus
            // reliable traffic), the case the kept summaries serve.
            const std::array<std::pair<DataType, uint8_t>, 2> flood = {types[0], types[3]};
            const Op op = seed % 3 == 0 ? random_op(rng, flood, 1, step) : random_op(rng, types, seed % 3 + 1, step);
            if (std::holds_alternative<OpSchema>(op)) {
                // Advances the schema generation: every tag is reclassified.
                // (Without growing the shared registry other tests use.)
                config::note_derived_schema_change();
            }
            const std::string tagged_result = apply(*tagged->state.lock(), op);
            fair_tag_test_switch::set_disabled(true);
            const std::string general_result = apply(*general->state.lock(), op);
            fair_tag_test_switch::set_disabled(false);
            ASSERT_EQ(tagged_result, general_result) << "seed " << seed << " step " << step << ": admission differs";
            ASSERT_TRUE(queues(*tagged->state.lock()) == queues(*general->state.lock()))
                << "seed " << seed << " step " << step << ": queues differ";

            // Direct queries on the tagged router against classification on
            // the spot over the very same queues.
            auto st = tagged->state.lock();
            // Mostly the admission threshold of the dominant traffic, so the
            // kept summaries carry over from step to step.
            uint8_t threshold = 20;
            if (rng.below(10) == 0) {
                const uint8_t choices[] = {10, 60, 199};
                threshold = choices[rng.below(3)];
            }
            for (uint8_t priority : {threshold}) {
                const std::optional<uint32_t> incomings[] = {
                    std::nullopt, std::optional<uint32_t>(wire_format::source_address_for_sender("FAIR_A"))};
                const std::optional<uint32_t> incoming = incomings[rng.below(2)];
                const admission_fairness::Loads tagged_loads = st->bulk_loads(priority);
                const admission_fairness::Loads general_loads = st->bulk_loads_untagged(priority);
                ASSERT_TRUE(tagged_loads == general_loads) << "seed " << seed << " step " << step << ": loads differ";
                ASSERT_EQ(tagged_loads.queue_victim(incoming), general_loads.queue_victim(incoming));
                admission_fairness::Loads scan_loads;
                const std::optional<QueueSummaries> summaries = st->bulk_loads_scan(priority, scan_loads);
                ASSERT_TRUE(scan_loads == general_loads)
                    << "seed " << seed << " step " << step << ": scan loads differ";
                if (auto owner = general_loads.queue_victim(incoming)) {
                    const std::optional<uint32_t> streams[] = {std::nullopt, types[0].first.as_u32(),
                                                               types[2].first.as_u32()};
                    for (const std::optional<uint32_t>& stream : streams) {
                        const auto expected = st->bulk_victim_untagged(*owner, priority, stream);
                        const auto fresh = st->bulk_victim(*owner, priority, stream);
                        ASSERT_EQ(fresh, expected) << "seed " << seed << " step " << step << ": victim differs";
                        if (summaries.has_value()) {
                            const BulkVictimScan scan = summary_victim_scan(*owner, *summaries);
                            if (auto single = RouterInner::single_owner_stream(scan, stream)) {
                                if (auto positions = scan.positions(*single)) {
                                    ASSERT_EQ(RouterInner::pick_bulk_victim((*positions)[0], (*positions)[1]), expected)
                                        << "seed " << seed << " step " << step << ": summary victim differs";
                                    compared += 1;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    EXPECT_GT(compared, 100u) << "summaries were rarely usable (" << compared << ")";
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
