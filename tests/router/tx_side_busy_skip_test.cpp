// Port of upstream src/tests/side_busy_skip.rs.
//
// One side that refuses every frame ("side tx busy") must not hold back
// another side's frames. Each TX pass has a wall-clock budget; on a slow
// CPU it reaches only a few queued items, and re-offering the busy side's
// backlog item by item used all of it, so a frame for an idle side queued
// behind that backlog waited for seconds. The model below charges model
// time for every refusal, as a slow CPU does, and counts model time.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;

constexpr uint32_t PASS_BUDGET_MS = 3;
constexpr uint64_t CLOCK_READS_PER_MS = 5'000;

DataEndpoint endpoint(std::string_view name) {
    ensure_common_test_schema();
    if (auto ep = DataEndpoint::try_named(name)) return *ep;
    auto ep = config::register_endpoint(name, false);
    if (ep.is_err()) std::abort();
    return ep.value();
}

DataType test_type(std::string_view name, std::string_view endpoint_name, ReliableMode mode, uint8_t priority) {
    const DataEndpoint ep = endpoint(endpoint_name);
    if (auto ty = DataType::try_named(name)) return *ty;
    auto ty = config::register_data_type_with_description(
        name, "side busy skip model", MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), mode, priority);
    if (ty.is_err()) std::abort();
    return ty.value();
}

using OfferList = std::vector<std::pair<uint64_t, std::optional<DataType>>>;
/// `Arc<Mutex<Vec<(u64, Option<DataType>)>>>`.
struct Offers {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<OfferList> list = std::make_shared<OfferList>();

    void push(uint64_t at, std::optional<DataType> ty) const {
        std::lock_guard<std::mutex> lock(*mu);
        list->emplace_back(at, ty);
    }
    OfferList snapshot() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *list;
    }
    void clear() const {
        std::lock_guard<std::mutex> lock(*mu);
        list->clear();
    }
    size_t len() const {
        std::lock_guard<std::mutex> lock(*mu);
        return list->size();
    }
    bool any_of(std::optional<DataType> ty) const {
        std::lock_guard<std::mutex> lock(*mu);
        return std::any_of(list->begin(), list->end(), [&](const auto& o) { return o.second == ty; });
    }
};

std::string describe(const OfferList& offers) {
    std::string out = "[";
    for (const auto& [at, ty] : offers) {
        out += "(" + std::to_string(at) + ", " + (ty ? std::to_string(ty->as_u32()) : std::string("None")) + "), ";
    }
    return out + "]";
}

const char* mode_name(ReliableMode mode) {
    switch (mode) {
        case ReliableMode::None:
            return "None";
        case ReliableMode::Ordered:
            return "Ordered";
        case ReliableMode::Unordered:
            return "Unordered";
    }
    return "?";
}

struct Model {
    std::shared_ptr<Router> router;
    ManualClock now;
    RouterSideId radio = 0;
    RouterSideId umbilical = 0;
    /// (model ms, type) of every frame offered to the busy radio.
    Offers radio_offers;
    /// (model ms, type) of every frame the umbilical took.
    Offers umbilical_frames;
    /// The radio takes its accepted type only from this model time on.
    std::shared_ptr<std::atomic<uint64_t>> accept_from_ms;
};

void announce(const Model& m, RouterSideId side, std::string_view endpoint_name) {
    auto owner = Router::make(
        RouterConfig::make({EndpointHandler::new_packet_handler(endpoint(endpoint_name),
                                                                [](const Packet&) -> Result<void> { return Ok(); })})
            .with_sender(endpoint_name));
    FrameLog out;
    owner->add_side_packed_with_options("uplink", out.handler(), RouterSideOptions{});
    if (owner->announce_discovery().is_err()) std::abort();
    if (owner->process_tx_queue().is_err()) std::abort();
    for (const auto& frame : out.take()) (void)m.router->rx_packed_from_side(frame, side);
    if (m.router->process_rx_queue_with_timeout(0).is_err()) std::abort();
}

/// As `model_accepting`, and each frame the umbilical takes also costs
/// `1 / umbilical_frames_per_ms` of model time.
Model model_with(uint64_t refusals_per_ms, ReliableMode mode, std::optional<DataType> accepted,
                 uint64_t umbilical_frames_per_ms) {
    ensure_common_test_schema();
    ManualClock now;
    now.set(1'000);
    auto reads = std::make_shared<std::atomic<uint64_t>>(0);
    // All router work costs a little model time too (one millisecond per
    // CLOCK_READS_PER_MS clock reads), so a pass always ends.
    auto clock = now.now;
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("SIDE_BUSY_HOST"),
                                         router::make_fn_clock([clock, reads] {
                                             if (reads->fetch_add(1, std::memory_order_relaxed) % CLOCK_READS_PER_MS ==
                                                 CLOCK_READS_PER_MS - 1) {
                                                 clock->fetch_add(1, std::memory_order_relaxed);
                                             }
                                             return clock->load(std::memory_order_relaxed);
                                         }));
    const bool reliable = mode != ReliableMode::None;
    const Offers radio_offers;
    auto cost = now.now;
    auto refusals = std::make_shared<std::atomic<uint64_t>>(0);
    auto accept_from_ms = std::make_shared<std::atomic<uint64_t>>(0);
    RouterSideOptions opts;
    opts.reliable_enabled = reliable;
    const RouterSideId radio = router->add_side_packed_with_options(
        "radio",
        [offers = radio_offers, cost, refusals, accept_from = accept_from_ms, accepted,
         refusals_per_ms](std::span<const uint8_t> bytes) -> Result<void> {
            const std::optional<DataType> ty = packed_frame_type(bytes);
            offers.push(cost->load(std::memory_order_relaxed), ty);
            if (accepted.has_value() && ty == accepted &&
                cost->load(std::memory_order_relaxed) >= accept_from->load(std::memory_order_relaxed)) {
                return Ok();
            }
            if (refusals->fetch_add(1, std::memory_order_relaxed) % refusals_per_ms == refusals_per_ms - 1) {
                cost->fetch_add(1, std::memory_order_relaxed);
            }
            return Err(TelemetryError::Io("side tx busy"));
        },
        opts);
    const Offers umbilical_frames;
    auto taken = std::make_shared<std::atomic<uint64_t>>(0);
    const RouterSideId umbilical = router->add_side_packed_with_options(
        "umbilical",
        [frames = umbilical_frames, at = now.now, taken,
         umbilical_frames_per_ms](std::span<const uint8_t> bytes) -> Result<void> {
            frames.push(at->load(std::memory_order_relaxed), packed_frame_type(bytes));
            if (taken->fetch_add(1, std::memory_order_relaxed) % umbilical_frames_per_ms ==
                umbilical_frames_per_ms - 1) {
                at->fetch_add(1, std::memory_order_relaxed);
            }
            return Ok();
        },
        opts);
    Model m{router, now, radio, umbilical, radio_offers, umbilical_frames, accept_from_ms};
    announce(m, m.radio, "SIDE_BUSY_FC");
    announce(m, m.umbilical, "SIDE_BUSY_AB");
    return m;
}

/// As `model`, but the radio takes frames of `accepted` (a side that refuses
/// one class of frame while it has room for another).
Model model_accepting(uint64_t refusals_per_ms, ReliableMode mode, std::optional<DataType> accepted) {
    return model_with(refusals_per_ms, mode, accepted, UINT64_MAX);
}

/// A node with a radio that refuses everything, each refusal costing
/// `1 / refusals_per_ms` of model time, and an umbilical that takes
/// everything. Each side has a peer announcing one endpoint.
Model model(uint64_t refusals_per_ms, ReliableMode mode) {
    return model_accepting(refusals_per_ms, mode, std::nullopt);
}

void queue(const Model& m, DataType ty, std::string_view endpoint_name, float value) {
    const float values[] = {value, 1.0f};
    const DataEndpoint ep = endpoint(endpoint_name);
    auto packet = Packet::from_f32_slice(ty, values, std::span<const DataEndpoint>(&ep, 1), m.now.get());
    if (packet.is_err()) std::abort();
    if (m.router->tx_queue(std::move(packet).value()).is_err()) std::abort();
}

/// One worker iteration: a budgeted TX pass, then the worker's sleep.
void pass(const Model& m, uint64_t sleep_ms) {
    (void)m.router->process_tx_queue_with_timeout(PASS_BUDGET_MS);
    m.now.advance(sleep_ms);
}

std::optional<uint64_t> arrived(const Model& m, DataType ty) {
    for (const auto& [at, t] : m.umbilical_frames.snapshot()) {
        if (t == std::optional<DataType>(ty)) return at;
    }
    return std::nullopt;
}

/// Model ms from queueing one umbilical frame behind `backlog` radio frames
/// (after the backlog has settled into refusals) until the umbilical takes
/// it, or None within `limit_ms`.
std::optional<uint64_t> umbilical_latency(uint64_t refusals_per_ms, ReliableMode mode, size_t backlog,
                                          uint64_t limit_ms) {
    const char* tag = mode == ReliableMode::None ? "PLAIN" : mode == ReliableMode::Ordered ? "ORDERED" : "UNORDERED";
    const DataType radio_ty = test_type(std::string("SIDE_BUSY_RADIO_") + tag, "SIDE_BUSY_FC", mode, 10);
    const DataType umbilical_ty = test_type(std::string("SIDE_BUSY_UMBILICAL_") + tag, "SIDE_BUSY_AB", mode, 10);
    const Model m = model(refusals_per_ms, mode);
    for (size_t index = 0; index < backlog; ++index) queue(m, radio_ty, "SIDE_BUSY_FC", static_cast<float>(index));
    for (int i = 0; i < 50; ++i) pass(m, 1);
    const uint64_t start = m.now.get();
    queue(m, umbilical_ty, "SIDE_BUSY_AB", 0.0f);
    const size_t offers_before = m.radio_offers.len();
    uint32_t passes = 0;
    while (m.now.get() - start < limit_ms) {
        pass(m, 1);
        passes += 1;
        if (auto at = arrived(m, umbilical_ty)) return *at > start ? *at - start : 0;
    }
    std::cerr << mode_name(mode) << ": no umbilical frame after " << passes << " passes, "
              << m.radio_offers.len() - offers_before << " radio offers, "
              << m.router->state.lock()->transmit_queue.len() << " queued\n";
    return std::nullopt;
}

TEST(TxSideBusySkip, ARefusingSideDoesNotStarveAnotherSideOnASlowCpu) {
    // Two refusals per model millisecond: a pass reaches about six items.
    const std::pair<ReliableMode, size_t> cases[] = {
        {ReliableMode::None, 200},
        {ReliableMode::Unordered, 24},
        {ReliableMode::Ordered, 24},
    };
    for (const auto& [mode, backlog] : cases) {
        const std::optional<uint64_t> latency = umbilical_latency(2, mode, backlog, 1'000);
        std::cerr << mode_name(mode) << " backlog " << backlog << ": umbilical frame after "
                  << (latency ? std::to_string(*latency) : std::string("None")) << " model ms\n";
        // Before: never within a second. Once the radio's refusals run
        // past a millisecond the others get a pick, but radio frames
        // queued ahead whose side is not known yet (originals never
        // offered) take those picks first and are refused once each, at
        // half a millisecond apiece in this model.
        EXPECT_TRUE(latency.has_value() && *latency <= 300)
            << mode_name(mode) << ": an umbilical frame waited behind refused radio frames: "
            << (latency ? std::to_string(*latency) : std::string("None")) << " ms";
    }
}

TEST(TxSideBusySkip, ASideRefusingOneFrameIsStillOfferedTheNextOfItsPriority) {
    // Refusal can depend on the frame (its size, its class), not only on the
    // side: a radio refusing a backlog of one type still takes another type
    // of the same priority, in the same pass, when nothing else waits.
    const DataType refused = test_type("SIDE_BUSY_SAME_REFUSED", "SIDE_BUSY_FC", ReliableMode::None, 10);
    const DataType taken = test_type("SIDE_BUSY_SAME_TAKEN", "SIDE_BUSY_FC", ReliableMode::None, 10);
    const Model m = model_accepting(1'000, ReliableMode::None, taken);
    for (int index = 0; index < 100; ++index) queue(m, refused, "SIDE_BUSY_FC", static_cast<float>(index));
    for (int i = 0; i < 10; ++i) pass(m, 1);
    m.radio_offers.clear();
    queue(m, taken, "SIDE_BUSY_FC", 0.0f);
    pass(m, 1);
    EXPECT_TRUE(m.radio_offers.any_of(taken)) << describe(m.radio_offers.snapshot());
}

TEST(TxSideBusySkip, CriticalFramesStillGoFirstPastABusySide) {
    const DataType radio_ty = test_type("SIDE_BUSY_PRIO_RADIO", "SIDE_BUSY_FC", ReliableMode::None, 10);
    const DataType critical_radio = test_type("SIDE_BUSY_PRIO_RADIO_CRITICAL", "SIDE_BUSY_FC", ReliableMode::None, 250);
    const DataType normal_umbilical = test_type("SIDE_BUSY_PRIO_UMBILICAL", "SIDE_BUSY_AB", ReliableMode::None, 10);
    const DataType critical_umbilical =
        test_type("SIDE_BUSY_PRIO_UMBILICAL_CRITICAL", "SIDE_BUSY_AB", ReliableMode::None, 250);
    const Model m = model(1'000, ReliableMode::None);
    for (int index = 0; index < 100; ++index) queue(m, radio_ty, "SIDE_BUSY_FC", static_cast<float>(index));
    for (int i = 0; i < 60; ++i) pass(m, 1);
    // The radio has refused low-priority frames in every pass so far. A
    // critical frame for it is still offered in the next pass, and the
    // umbilical's frames both go in that pass. (Their order follows the
    // queue's priority burst: after eight higher-priority picks one
    // lower-priority frame takes a turn.)
    m.radio_offers.clear();
    queue(m, normal_umbilical, "SIDE_BUSY_AB", 0.0f);
    queue(m, critical_umbilical, "SIDE_BUSY_AB", 0.0f);
    queue(m, critical_radio, "SIDE_BUSY_FC", 0.0f);
    pass(m, 1);
    OfferList offers;
    for (const auto& o : m.radio_offers.snapshot()) {
        if (o.second == std::optional<DataType>(radio_ty) || o.second == std::optional<DataType>(critical_radio)) {
            offers.push_back(o);
        }
    }
    EXPECT_TRUE(std::any_of(offers.begin(), offers.end(),
                            [&](const auto& o) { return o.second == std::optional<DataType>(critical_radio); }))
        << describe(offers);
    const OfferList frames = m.umbilical_frames.snapshot();
    auto has = [&](DataType ty) {
        return std::any_of(frames.begin(), frames.end(),
                           [&](const auto& o) { return o.second == std::optional<DataType>(ty); });
    };
    EXPECT_TRUE(has(critical_umbilical) && has(normal_umbilical)) << describe(frames);
}

TEST(TxSideBusySkip, ASideRefusingOnePriorityIsStillOfferedAnother) {
    // The radio refuses every high-priority frame but has room for a
    // low-priority one: that frame still goes out in the next pass.
    const DataType refused = test_type("SIDE_BUSY_CLASS_REFUSED", "SIDE_BUSY_FC", ReliableMode::None, 200);
    const DataType taken = test_type("SIDE_BUSY_CLASS_TAKEN", "SIDE_BUSY_FC", ReliableMode::None, 10);
    const Model m = model_accepting(2, ReliableMode::None, taken);
    for (int index = 0; index < 100; ++index) queue(m, refused, "SIDE_BUSY_FC", static_cast<float>(index));
    for (int i = 0; i < 60; ++i) pass(m, 1);
    m.radio_offers.clear();
    queue(m, taken, "SIDE_BUSY_FC", 0.0f);
    pass(m, 1);
    EXPECT_TRUE(m.radio_offers.any_of(taken)) << describe(m.radio_offers.snapshot());
}

TEST(TxSideBusySkip, ABusySideTakesALowerPriorityFrameItHasRoomForWhileAnotherSideIsBusy) {
    // A radio that keeps refusing a high-priority class (a rate-limited
    // request, an over-budget frame) and has, at first, no room for a
    // lower-priority control frame either (a relayed command waiting for its
    // reserve), so that frame becomes a queued retry for the radio. Then
    // room for it appears while the umbilical has a long backlog. Each
    // umbilical frame costs a quarter of a millisecond, so a pass reaches
    // about a dozen of them. Refusals are cheap, so the radio is offered its
    // frames within the millisecond as before and the control frame goes in
    // the first pass; it must not wait for the umbilical backlog to drain
    // (an earlier version of the pass-over kept it waiting 26 passes).
    const DataType refused = test_type("SIDE_BUSY_MIX_REFUSED", "SIDE_BUSY_FC", ReliableMode::None, 200);
    const DataType control = test_type("SIDE_BUSY_MIX_CONTROL", "SIDE_BUSY_FC", ReliableMode::None, 100);
    const DataType bulk = test_type("SIDE_BUSY_MIX_BULK", "SIDE_BUSY_AB", ReliableMode::None, 10);
    // Refusals are cheap here (a thousand per millisecond), as on a real
    // radio writer; the umbilical's frames are the slow work.
    const Model m = model_with(1'000, ReliableMode::None, control, 4);
    m.accept_from_ms->store(UINT64_MAX, std::memory_order_relaxed);
    for (int index = 0; index < 3; ++index) queue(m, refused, "SIDE_BUSY_FC", static_cast<float>(index));
    queue(m, control, "SIDE_BUSY_FC", 0.0f);
    for (int i = 0; i < 5; ++i) pass(m, 1);
    EXPECT_TRUE(m.radio_offers.any_of(control)) << "the control frame was refused once";
    for (int index = 0; index < 300; ++index) queue(m, bulk, "SIDE_BUSY_AB", static_cast<float>(index));
    m.accept_from_ms->store(m.now.get(), std::memory_order_relaxed);
    m.radio_offers.clear();
    int passes = 0;
    while (passes < 100) {
        pass(m, 1);
        passes += 1;
        if (m.radio_offers.any_of(control)) break;
    }
    size_t bulk_sent = 0;
    for (const auto& o : m.umbilical_frames.snapshot()) {
        if (o.second == std::optional<DataType>(bulk)) ++bulk_sent;
    }
    std::cerr << "control frame offered after " << passes << " passes; " << bulk_sent
              << " umbilical frames sent by then\n";
    EXPECT_LE(passes, 2) << "the radio's control frame waited " << passes << " passes behind the umbilical backlog";
}

}  // namespace
}  // namespace sedsnet::routing_test
