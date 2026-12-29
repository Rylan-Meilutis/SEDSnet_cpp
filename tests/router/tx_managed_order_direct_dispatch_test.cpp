// Port of upstream src/tests/managed_order_side_gate_causal/direct_dispatch.rs.
//
// Compressed staging, direct multi-side dispatch and group accounting.
#include <gtest/gtest.h>

#include "tx_managed_order_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::managed_order;

TEST(TxManagedOrderDirectDispatch, CompressedDirectLocalStagesPlaintextOutsideCore) {
    auto f = Fixture::make();
    DataType ty = unwrap(config::register_data_type_with_description(
        "ORDER_AUDIT_COMPRESSED_VALUE", "Actual codec retained local original",
        MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), std::span<const DataEndpoint>(&f->ep, 1),
        ReliableMode::Ordered, 16));
    f->ty = ty;
    unwrap(f->writer->enable_managed_variable(ty));
    Packet packet = unwrap(Packet::make(ty, std::span<const DataEndpoint>(&f->ep, 1), f->writer->sender_arc().view(),
                                        f->clock->load(std::memory_order_relaxed),
                                        sedsnet::SharedSlice<uint8_t>::from_vector(std::vector<uint8_t>(1024, 'Q'))))
                        .with_nonce(999);
    const uint64_t id = packet.packet_id();
    // Actual public standalone packing already applies beneficial compression.
    // Retain its real bytes, no header/flag fabrication or second compression.
    const sedsnet::SharedSlice<uint8_t> compressed = wire_format::pack_packet(packet);
    ASSERT_EQ(compressed.span()[0] & 0x11, 1);
    ASSERT_EQ(unwrap(wire_format::packet_id_from_wire(compressed.span())), id);
    {
        std::lock_guard<std::mutex> g(CODEC_PROBE_ROUTER_M);
        CODEC_PROBE_ROUTER = f->writer;
    }
    CODEC_PROBE_CALLS.store(0, std::memory_order_seq_cst);
    CODEC_PROBE_HELD.store(0, std::memory_order_seq_cst);
    CodecProbeReset reset;
    memory_admission::set_probe(&codec_owner_probe);
    CODEC_PROBE_REFUSE.store(true, std::memory_order_seq_cst);
    EXPECT_TRUE(f->writer->tx_packed(compressed).is_err()) << "required plaintext staging refuses before packet admission";
    {
        const auto rows = queue_rows(*f->writer);
        EXPECT_FALSE(std::any_of(rows.begin(), rows.end(),
                                 [&](const QueueRow& row) { return row.accepted_type == ty.as_u32(); }));
    }
    {
        const auto rows = f->wire->snapshot();
        EXPECT_TRUE(std::all_of(rows.begin(), rows.end(), [&](const WireRow& row) { return row.id != id; }));
    }
    CODEC_PROBE_REFUSE.store(false, std::memory_order_seq_cst);
    CODEC_PROBE_CALLS.store(0, std::memory_order_seq_cst);
    unwrap(f->writer->tx_packed(compressed));
    f->drain();
    EXPECT_GT(CODEC_PROBE_CALLS.load(std::memory_order_seq_cst), 0u) << "actual large codec work observed";
    EXPECT_EQ(CODEC_PROBE_HELD.load(std::memory_order_seq_cst), 0u)
        << "observed codec scratch admission must not run under writer Core";
    EXPECT_EQ(f->finish("compressed_local", {id}), std::vector<uint64_t>{id});
}

TEST(TxManagedOrderDirectDispatch, InactiveTraceNeverConstructsMetadataValue) {
    auto f = Fixture::make();
    std::shared_ptr<Router> other = Router::make(RouterConfig::make({}).with_sender("inactive-observer"));
    std::atomic<bool> evaluated{false};
    observe(*other, "must_not_construct", [&] {
        evaluated.store(true, std::memory_order_seq_cst);
        return 0;
    });
    EXPECT_FALSE(evaluated.load(std::memory_order_seq_cst));
}

TEST(TxManagedOrderDirectDispatch, DirectTwoSelectedSidesAreAttemptedBeforeReturn) {
    auto f = Fixture::make();
    SecondPeer second = attach_second_actual_peer(*f);
    Packet p = multi_packet(*f, second.ep, 3);
    assert_two_selected_no_managed_cohort(*f, p);
    const uint64_t id = p.packet_id();
    unwrap(f->writer->tx(std::move(p)));
    // Only receiver service; no sender queue pump may complete the API contract.
    unwrap(f->peer->process_all_queues());
    unwrap(second.router->process_all_queues());
    EXPECT_EQ(second.got->get(), std::vector<uint64_t>{id});
    EXPECT_EQ(f->seen->get(), (std::vector<std::pair<uint64_t, uint8_t>>{{id, 3}}));
    auto st = f->writer->state.lock();
    for (const TxQueued& q : st->transmit_queue.iter()) EXPECT_NE(q.accepted_type, f->ty.as_u32());
}

TEST(TxManagedOrderDirectDispatch, DirectBusyFirstStillAttemptsSecondBeforeReturn) {
    auto f = Fixture::make();
    SecondPeer second = attach_second_actual_peer(*f);
    Packet p = multi_packet(*f, second.ep, 3);
    assert_two_selected_no_managed_cohort(*f, p);
    const uint64_t id = p.packet_id();
    auto reached = std::make_shared<Signal>();
    auto resume = std::make_shared<Signal>();
    {
        std::lock_guard<std::mutex> g(f->audit->pause_m);
        f->audit->pause = Pause{id, reached, resume};
    }
    std::shared_ptr<Router> r = f->writer;
    Worker producer = spawn([r, p]() mutable { return r->tx(std::move(p)); });
    ASSERT_TRUE(reached->recv_timeout(3s)) << "original direct owner admitted before Discovery";
    f->armed->store(true, std::memory_order_release);
    Worker discovery = spawn([r]() -> Result<void> {
        SEDS_TRY(r->announce_discovery());
        return r->process_tx_queue_with_timeout(1);
    });
    ASSERT_TRUE(f->entered->recv_timeout(3s));
    resume->send();
    unwrap(producer.get());
    unwrap(second.router->process_all_queues());
    EXPECT_EQ(second.got->get(), std::vector<uint64_t>{id});
    EXPECT_TRUE(f->seen->get().empty());
    {
        auto st = f->writer->state.lock();
        size_t n = 0;
        for (const TxQueued& q : st->transmit_queue.iter()) {
            if (q.accepted_type == f->ty.as_u32() && RouterInner::local_ordered_side(q)) ++n;
        }
        EXPECT_EQ(n, 1u);
    }
    f->clock->fetch_add(1, std::memory_order_relaxed);
    f->release->send();
    unwrap(discovery.get());
    for (int i = 0; i < 8; ++i) {
        unwrap(f->writer->process_all_queues());
        unwrap(f->peer->process_all_queues());
        unwrap(second.router->process_all_queues());
        f->clock->fetch_add(1, std::memory_order_relaxed);
    }
    EXPECT_EQ(second.got->get(), std::vector<uint64_t>{id});
    EXPECT_EQ(f->seen->get(), (std::vector<std::pair<uint64_t, uint8_t>>{{id, 3}}));
}

TEST(TxManagedOrderDirectDispatch, SiblingTokenExhaustionPreservesOriginalBeforeConversion) {
    auto f = Fixture::make();
    const RouterSideId side =
        f->writer->add_side_packet("token-second", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterItem data = RouterItem::from_packet(f->packet(3));
    const TxClaim claim{UINT32_MAX, true, false};
    {
        auto st = f->writer->state.lock();
        st->ordered_claim_seq = UINT32_MAX;
        TxQueued row;
        row.disposable = 0;
        row.item = RouterTxItem::Broadcast{data};
        row.ignore_local = true;
        row.priority = 16;
        row.delivery_state = QueuedDelivery::ClaimedOrdered;
        row.accepted_type = f->ty.as_u32();
        row.deferred_since_ms = static_cast<uint64_t>(claim.token);
        row.retry_after_ms = 0;
        unwrap(st->push_transmit(std::move(row)));
    }
    const auto before = queue_rows(*f->writer);
    const RouterSideId sides[2] = {0, side};
    auto result = f->writer->admit_local_ordered_group(data, std::span(sides), claim, std::nullopt);
    EXPECT_TRUE(result.is_err() &&
                result.error().is(TelemetryError::Kind::HandlerError, "local ordered claim tokens exhausted"));
    EXPECT_EQ(queue_rows(*f->writer), before);
    EXPECT_EQ(f->writer->state.lock()->ordered_claim_seq, UINT32_MAX);
    EXPECT_TRUE(f->wire->is_empty());
}

TEST(TxManagedOrderDirectDispatch, OrdinaryGroupSchemaContentionPreservesSynchronousAdmission) {
    auto f = Fixture::make();
    const RouterSideId side =
        f->writer->add_side_packet("schema-witness-second", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterItem data = RouterItem::from_packet(f->packet(3));
    TxClaim claim;
    {
        auto st = f->writer->state.lock();
        const uint32_t token = st->ordered_claim_seq + 1;
        ASSERT_NE(token, 0u);  // checked_add(1).unwrap()
        st->ordered_claim_seq = token;
        TxQueued row;
        row.disposable = 0;
        row.item = RouterTxItem::Broadcast{data};
        row.ignore_local = true;
        row.priority = 16;
        row.delivery_state = QueuedDelivery::ClaimedOrdered;
        row.accepted_type = f->ty.as_u32();
        row.deferred_since_ms = static_cast<uint64_t>(token);
        row.retry_after_ms = 0;
        unwrap(st->push_transmit(std::move(row)));
        claim = TxClaim{token, true, false};
    }
    const auto before = queue_rows(*f->writer);
    auto reached = std::make_shared<Signal>();
    auto resume = std::make_shared<Signal>();
    using GroupResult = Result<std::optional<std::vector<std::pair<RouterTxItem, TxClaim>>>>;
    auto results = std::make_shared<std::promise<GroupResult>>();
    std::future<GroupResult> result_rx = results->get_future();
    GROUP_ACCOUNTING_PAUSE.set(
        ExpiryPause{reinterpret_cast<uintptr_t>(f->writer.get()), claim.token, reached, resume});
    std::shared_ptr<Router> r = f->writer;
    Worker worker = spawn([r, data, side, claim, results]() -> Result<void> {
        const RouterSideId group[2] = {0, side};
        results->set_value(r->admit_local_ordered_group(data, std::span(group), claim, std::nullopt));
        return Ok();
    });
    ASSERT_TRUE(reached->recv_timeout(3s)) << "actual staged original reached accounting boundary";
    std::optional<config::PreparedSchemaGuard> schema = config::try_prepared_schema_guard();
    ASSERT_TRUE(schema.has_value()) << "staging released schema";
    resume->send();
    // Timeout distinguishes legitimate waiting from immediate SchemaBusy refusal;
    // it is not a delivery timeout and does not enlarge any SDK deadline.
    const bool immediate = result_rx.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready;
    schema.reset();
    if (!immediate) ASSERT_EQ(result_rx.wait_for(3s), std::future_status::ready);
    GroupResult result = result_rx.get();
    unwrap(worker.get());
    const auto after = queue_rows(*f->writer);
    write_case_artifact("ordinary-schema-held");
    if (result.is_err()) {
        EXPECT_EQ(after, before) << "schema contention must not partially convert or lose original";
    }
    ASSERT_TRUE(result.is_ok()) << "ordinary synchronous admission was spuriously refused by held schema: "
                                << result.error().to_string();
    EXPECT_FALSE(immediate) << "actual held schema must be rechecked only after release";
    ASSERT_TRUE(result.value().has_value());
    EXPECT_EQ(result.value()->size(), 2u);
}

/// `CapacityCallbackLease`: clears the probe on drop.
struct CapacityCallbackLease {
    ~CapacityCallbackLease() {
        std::lock_guard<std::mutex> g(CAPACITY_CALLBACK_PROBE_M);
        CAPACITY_CALLBACK_PROBE.reset();
    }
};

TEST(TxManagedOrderDirectDispatch, ActualSideCapacityPressureRetainsOriginalUntilAvailable) {
    // Existing public RFD shared-bus profile: real three-router Discovery,
    // reliable_enabled=false, natural unsequenced frames. No forced wire flags.
    auto f = Fixture::with_bus_profile(false, true, false);
    Packet p = f->packet(3);
    const std::pair<uint64_t, uint64_t> identity{p.packet_id(), p.timestamp()};
    auto attempts_m = std::make_shared<std::mutex>();
    auto attempts = std::make_shared<std::vector<std::pair<uint64_t, uint64_t>>>();
    auto refusing = std::make_shared<std::atomic<bool>>(true);
    {
        std::lock_guard<std::mutex> g(CAPACITY_CALLBACK_PROBE_M);
        CAPACITY_CALLBACK_PROBE =
            CapacityCallbackProbe{reinterpret_cast<uintptr_t>(f->writer.get()), f->ty, refusing, attempts_m, attempts};
    }
    CapacityCallbackLease lease;
    auto attempts_now = [&] {
        std::lock_guard<std::mutex> g(*attempts_m);
        return *attempts;
    };
    Result<void> result = f->writer->tx(std::move(p));
    const auto after_first = queue_rows(*f->writer);
    write_case_artifact("capacity-callback-first");
    EXPECT_EQ(attempts_now(), (std::vector<std::pair<uint64_t, uint64_t>>{identity}))
        << "one actual public side callback refused";
    EXPECT_TRUE(f->wire->is_empty()) << "callback refusal retained no wire frame or diagnostic packet";
    EXPECT_TRUE(result.is_ok()) << "accepted original must survive transient capacity refusal: " << err_text(result);
    ASSERT_EQ(after_first.size(), 1u);
    EXPECT_EQ(after_first[0].delivery, QueuedDelivery::DeferredLocalOrderedSide);
    ASSERT_TRUE(after_first[0].item.data.has_value());
    EXPECT_EQ(after_first[0].item.data->id, identity.first);
    EXPECT_EQ(after_first[0].item.data->utc, std::optional<uint64_t>(identity.second));
    const uint64_t anchor = after_first[0].since;
    EXPECT_EQ(anchor, f->clock->load(std::memory_order_relaxed));
    EXPECT_EQ(after_first[0].retry_after, anchor + 1);
    refusing->store(false, std::memory_order_release);
    f->clock->fetch_add(1, std::memory_order_relaxed);
    f->drain();
    std::vector<WireRow> app;
    for (const WireRow& row : f->wire->snapshot()) {
        if (row.type == f->ty.as_u32()) app.push_back(row);
    }
    ASSERT_EQ(app.size(), 1u);
    EXPECT_EQ(app[0].id, identity.first);
    EXPECT_EQ(app[0].utc, identity.second);
    EXPECT_EQ(attempts_now(), (std::vector<std::pair<uint64_t, uint64_t>>{identity, identity}))
        << "retry retains immutable ID and original UTC";
    EXPECT_EQ(f->seen->get(), (std::vector<std::pair<uint64_t, uint8_t>>{{identity.first, 3}}));
    EXPECT_EQ(f->third_seen->get(), (std::vector<std::pair<uint64_t, uint8_t>>{{identity.first, 3}}));
    EXPECT_FALSE(wire_has_type(f->wire->snapshot(), DataType::TELEMETRY_ERROR.as_u32()));
    {
        auto st = f->writer->state.lock();
        for (const TxQueued& row : st->transmit_queue.iter()) EXPECT_NE(row.accepted_type, f->ty.as_u32());
    }
    write_case_artifact("capacity-callback-complete");
}

}  // namespace
