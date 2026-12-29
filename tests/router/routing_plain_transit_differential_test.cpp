// Port of upstream src/tests/plain_transit_differential.rs.
//
// Plain transit (`Router::try_plain_transit`, `Router::send_plain_to_side`)
// must be invisible: two identical relays receive the same randomized frame
// sequence and the same routing and policy changes, one with the plain
// transit paths and one sending everything down the general paths. Every
// frame each relay hands to each side, and its runtime statistics, must be
// identical. Uses the `plain_transit_test_switch` test hook (src/router.hpp).
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

namespace switch_ = router::plain_transit_test_switch;
using router::EndpointHandler;

constexpr const char* REMOTE = "PLAIN_DIFF_REMOTE";
constexpr const char* OTHER = "PLAIN_DIFF_OTHER";
constexpr const char* LOCAL = "PLAIN_DIFF_LOCAL";

DataEndpoint endpoint(std::string_view name) {
    ensure_common_test_schema();
    if (auto ep = DataEndpoint::try_named(name)) return *ep;
    auto ep = config::register_endpoint_with_description(name, "differential endpoint", false);
    if (ep.is_err()) std::abort();
    return ep.value();
}

DataType data_type(std::string_view name, std::initializer_list<const char*> endpoint_names, ReliableMode mode) {
    std::vector<DataEndpoint> endpoints;
    for (const char* n : endpoint_names) endpoints.push_back(endpoint(n));
    if (auto ty = DataType::try_named(name)) return *ty;
    auto ty = config::register_data_type_with_description(
        name, "differential type", MessageElement::Static(2, MessageDataType::Float32, MessageClass::Data), endpoints,
        mode, 20);
    if (ty.is_err()) std::abort();
    return ty.value();
}

/// `Arc<Mutex<Vec<(usize, Vec<u8>)>>>`.
struct Wire {
    std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<std::pair<size_t, std::vector<uint8_t>>>> items =
        std::make_shared<std::vector<std::pair<size_t, std::vector<uint8_t>>>>();

    std::vector<std::pair<size_t, std::vector<uint8_t>>> snapshot() const {
        std::lock_guard<std::mutex> lock(*mu);
        return *items;
    }
    std::vector<std::pair<size_t, std::vector<uint8_t>>> take() const {
        std::lock_guard<std::mutex> lock(*mu);
        std::vector<std::pair<size_t, std::vector<uint8_t>>> out;
        out.swap(*items);
        return out;
    }
    size_t len() const {
        std::lock_guard<std::mutex> lock(*mu);
        return items->size();
    }
};

RouterSideOptions diff_side(size_t max_frame_bytes) {
    RouterSideOptions opts;
    opts.reliable_enabled = false;
    opts.header_template_enabled = true;
    opts.max_frame_bytes = max_frame_bytes;
    opts.max_side_transport_templates = 8;
    return opts;
}

class Relay {
public:
    /// Run `f` with plain transit enabled or disabled for this relay.
    template <class F>
    auto with(F&& f) const {
        switch_::set_disabled(!plain_);
        if constexpr (std::is_void_v<decltype(f(*router))>) {
            f(*router);
            switch_::set_disabled(false);
        } else {
            auto result = f(*router);
            switch_::set_disabled(false);
            return result;
        }
    }

    Relay(const ManualClock& now, bool plain) : plain_(plain) {
        auto hits = delivered;
        router = Router::new_with_clock(RouterConfig::make({EndpointHandler::new_packet_handler(
                                                                endpoint(LOCAL),
                                                                [hits](const Packet&) -> Result<void> {
                                                                    hits->fetch_add(1, std::memory_order_relaxed);
                                                                    return Ok();
                                                                })})
                                            .with_sender("PLAIN_DIFF_RELAY"),
                                        now.boxed());
        add_side("in", 128);
        add_side("out", 1024);
    }

    void add_side(std::string_view name, size_t max_frame_bytes) {
        const size_t index = sides.size();
        auto w = wire;
        const RouterSideId id = with([&](const Router& r) {
            return r.add_side_packed_with_options(
                name,
                [w, index](std::span<const uint8_t> bytes) -> Result<void> {
                    std::lock_guard<std::mutex> lock(*w.mu);
                    w.items->emplace_back(index, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                    return Ok();
                },
                diff_side(max_frame_bytes));
        });
        sides.push_back(id);
    }

    std::shared_ptr<Router> router;
    Wire wire;
    std::shared_ptr<std::atomic<size_t>> delivered = std::make_shared<std::atomic<size_t>>(0);
    std::vector<RouterSideId> sides;

private:
    bool plain_;
};

/// Small deterministic generator (xorshift64*).
struct Rng {
    uint64_t state;
    uint64_t next() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return state * 0x2545'F491'4F6C'DD1DULL;
    }
    uint64_t below(uint64_t n) { return next() % n; }
};

TEST(RoutingPlainTransitDifferential, PlainTransitMatchesTheGeneralPathOverRandomTrafficAndPolicy) {
    const DataType plain_type = data_type("PLAIN_DIFF_BULK", {REMOTE}, ReliableMode::None);
    const DataType wide_type = data_type("PLAIN_DIFF_WIDE", {REMOTE, OTHER}, ReliableMode::None);
    const DataType reliable_type = data_type("PLAIN_DIFF_RELIABLE", {REMOTE}, ReliableMode::Unordered);
    const DataType local_type = data_type("PLAIN_DIFF_LOCAL_BULK", {LOCAL}, ReliableMode::None);
    const std::pair<DataType, std::vector<const char*>> types[] = {
        {plain_type, {REMOTE}},
        {wide_type, {REMOTE, OTHER}},
        {reliable_type, {REMOTE}},
        {local_type, {LOCAL}},
    };

    for (uint64_t seed : {uint64_t{0x5EED'0001}, uint64_t{0x5EED'0002}, uint64_t{0x5EED'0003}}) {
        SCOPED_TRACE(seed);
        ManualClock now;
        now.set(1'700'000'000'000);
        // The source encodes every frame once; both relays get the same bytes.
        auto source = Router::new_with_clock(RouterConfig::make({}).with_sender("PLAIN_DIFF_SOURCE"), now.boxed());
        const Wire source_wire;
        source->add_side_packed_with_options(
            "bus",
            [sink = source_wire](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> lock(*sink.mu);
                sink.items->emplace_back(0, std::vector<uint8_t>(bytes.begin(), bytes.end()));
                return Ok();
            },
            diff_side(128));
        std::array<Relay, 2> relays = {Relay(now, true), Relay(now, false)};
        const auto taken_before = switch_::taken();
        Rng rng{seed};
        std::vector<std::vector<uint8_t>> last_frames;

        for (int step = 0; step < 600; ++step) {
            const uint64_t action = rng.below(16);
            if (action <= 9) {
                // Mostly traffic, some of it repeated (duplicates).
                std::vector<std::vector<uint8_t>> frames;
                if (rng.below(6) == 0 && !last_frames.empty()) {
                    frames = last_frames;
                } else {
                    const auto& [ty, names] = types[rng.below(std::size(types))];
                    std::vector<DataEndpoint> endpoints;
                    for (const char* n : names) endpoints.push_back(endpoint(n));
                    const float v = static_cast<float>(rng.below(1000));
                    const float values[] = {v, v + 0.5f};
                    auto packet = Packet::from_f32_slice(ty, values, endpoints, now.get());
                    ASSERT_TRUE(packet.is_ok());
                    ASSERT_TRUE(source->tx(std::move(packet).value()).is_ok());
                    for (auto& [side, bytes] : source_wire.take()) {
                        (void)side;
                        frames.push_back(std::move(bytes));
                    }
                    last_frames = frames;
                }
                for (const Relay& relay : relays) {
                    for (const auto& frame : frames) {
                        const auto result = relay.with(
                            [&](const Router& r) { return r.rx_packed_queue_from_side(frame, relay.sides[0]); });
                        (void)result;
                    }
                }
            } else if (action <= 11) {
                const uint64_t advance[] = {1, 7, 40, 600};
                now.advance(advance[rng.below(4)]);
            } else if (action == 12) {
                const size_t side = rng.below(relays[0].sides.size());
                const bool enabled = rng.below(4) != 0;
                for (const Relay& relay : relays) {
                    (void)relay.with([&](const Router& r) { return r.set_side_egress_enabled(relay.sides[side], enabled); });
                }
            } else if (action == 13) {
                const bool enabled = rng.below(4) != 0;
                for (const Relay& relay : relays) {
                    (void)relay.with([&](const Router& r) { return r.set_side_ingress_enabled(relay.sides[0], enabled); });
                }
            } else if (action == 14) {
                const size_t dst = rng.below(relays[0].sides.size());
                const bool enabled = rng.below(2) == 0;
                for (const Relay& relay : relays) {
                    (void)relay.with(
                        [&](const Router& r) { return r.set_route(relay.sides[0], relay.sides[dst], enabled); });
                }
            } else {
                // A third link makes untargeted traffic ambiguous until a
                // policy narrows it again.
                if (relays[0].sides.size() < 3) {
                    for (Relay& relay : relays) relay.add_side("aux", 128);
                } else {
                    const bool enabled = rng.below(2) == 0;
                    for (const Relay& relay : relays) {
                        (void)relay.with(
                            [&](const Router& r) { return r.set_route(relay.sides[0], relay.sides[2], enabled); });
                    }
                }
            }
            if (rng.below(3) == 0) {
                for (const Relay& relay : relays) {
                    (void)relay.with([](const Router& r) { return r.drain_queues_with_timeout(0); });
                }
            }
            const Relay& plain = relays[0];
            const Relay& general = relays[1];
            ASSERT_EQ(plain.wire.snapshot(), general.wire.snapshot())
                << "seed " << std::hex << seed << std::dec << ", step " << step << ": side output differs";
            ASSERT_EQ(plain.delivered->load(), general.delivered->load())
                << "seed " << std::hex << seed << std::dec << ", step " << step << ": local delivery differs";
        }
        for (const Relay& relay : relays) {
            ASSERT_TRUE(relay.with([](const Router& r) { return r.drain_queues_with_timeout(0); }).is_ok());
        }
        const Relay& plain = relays[0];
        const Relay& general = relays[1];
        EXPECT_EQ(plain.wire.snapshot(), general.wire.snapshot());
        const auto taken = switch_::taken();
        const size_t forwarded = plain.wire.len();
        EXPECT_TRUE(forwarded > 20 && taken[0] - taken_before[0] > 20 && taken[1] - taken_before[1] > 20)
            << "seed " << std::hex << seed << std::dec << ": too little plain transit to compare (" << forwarded
            << " frames, [" << taken[0] << ", " << taken[1] << "])";
        // Each router draws its own boot epoch; everything else must match.
        auto stats = [](const Relay& relay) {
            auto s = relay.with([](const Router& r) { return r.export_runtime_stats(); });
            s.reliable.anti_replay.origin_epoch = 0;
            return s;
        };
        EXPECT_TRUE(stats(plain) == stats(general))
            << "seed " << std::hex << seed << std::dec << ": runtime statistics differ";
    }
}

}  // namespace
}  // namespace sedsnet::routing_test
