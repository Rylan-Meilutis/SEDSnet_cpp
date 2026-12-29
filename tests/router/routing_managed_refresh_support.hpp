// Port of upstream src/tests/router_managed_refresh.rs: the shared fixture
// of the generic managed-cache refresh regressions (routing_managed_refresh_*
// tests). Upstream's `describe` / `snapshots` only print JSON trace lines;
// they are not reproduced.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "../unit/test_support.hpp"
#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "side_transport.hpp"
#include "wire_format.hpp"

namespace sedsnet::managed_refresh_test {

using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;

/// `Wire = Arc<Mutex<Vec<Vec<u8>>>>`.
struct WireBuf {
    std::mutex m;
    std::vector<std::vector<uint8_t>> frames;
    void push(std::span<const uint8_t> b) {
        std::lock_guard<std::mutex> lk(m);
        frames.emplace_back(b.begin(), b.end());
    }
    std::vector<std::vector<uint8_t>> take() {
        std::lock_guard<std::mutex> lk(m);
        return std::exchange(frames, {});
    }
};
using Wire = std::shared_ptr<WireBuf>;

struct PriorityFrame {
    size_t from = 0;
    size_t to = 0;
    uint8_t priority = 0;
    size_t len = 0;
    bool sdt = false;
};

struct PriorityLog {
    std::mutex m;
    std::vector<PriorityFrame> frames;
};

struct Link {
    size_t from = 0;
    size_t to = 0;
    RouterSideId side = 0;
    Wire wire;
    std::shared_ptr<std::atomic<bool>> blocked;
};

using Frame = std::tuple<size_t, size_t, std::vector<uint8_t>>;

/// `churn_schema()`: (endpoint, best-effort type, reliable type).
inline std::tuple<DataEndpoint, DataType, DataType> churn_schema() {
    static const std::tuple<DataEndpoint, DataType, DataType> schema = [] {
        test::ensure_common_test_schema();
        const DataEndpoint ep = config::register_endpoint("GENERIC_REFRESH_CHURN_ENDPOINT", false).value();
        auto make = [&](const char* name, ReliableMode mode) {
            return config::register_data_type_with_description(
                       name, "Distinct unrelated traffic for real bounded-cache eviction",
                       MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                       std::span<const DataEndpoint>(&ep, 1), mode, 1)
                .value();
        };
        return std::make_tuple(ep, make("GENERIC_REFRESH_CHURN_BEST_EFFORT", ReliableMode::None),
                               make("GENERIC_REFRESH_CHURN_RELIABLE", ReliableMode::Ordered));
    }();
    return schema;
}

/// `schema()`: (type, endpoint).
inline std::pair<DataType, DataEndpoint> schema() {
    static const std::pair<DataType, DataEndpoint> s = [] {
        test::ensure_common_test_schema();
        const DataEndpoint ep = config::register_endpoint("GENERIC_REFRESH_TEST_ENDPOINT", false).value();
        const DataType ty = config::register_data_type_with_description(
                                "GENERIC_REFRESH_TEST_VALUE", "Generic managed-cache refresh regression",
                                MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                                std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16)
                                .value();
        return std::make_pair(ty, ep);
    }();
    return s;
}

inline bool envelope_is(std::span<const uint8_t> bytes, DataType ty) {
    auto e = wire_format::peek_envelope(bytes);
    return e.is_ok() && e.value().ty == ty;
}

inline sedsnet::SharedSlice<uint8_t> bytes_of(std::vector<uint8_t> v) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(v));
}

inline std::vector<uint8_t> payload_of(const Packet& p) {
    auto s = p.payload();
    return {s.begin(), s.end()};
}

/// The address advertisement every fixture link exchanges.
inline Packet address_ad(const Router& src, DataType ty, const RouterSideOptions& opts, uint64_t at) {
    const auto address = src.current_address();
    const std::string hostname(src.sender());
    discovery::AddressAdvertisement ad;
    ad.hostname = hostname;
    ad.address = address;
    ad.requested_address = address;
    ad.mode = 2;
    ad.state = 1;
    ad.birth_ms = 1;
    ad.owner_hash = static_cast<uint64_t>(address);
    ad.reachable_endpoints = {std::get<0>(churn_schema())};
    ad.reachable_network_variables = {ty};
    ad.reachable_timesync_sources = {};
    ad.link_capabilities = opts.link_capabilities();
    return discovery::build_discovery_address(hostname, at, ad).value();
}

struct Fixture {
    std::vector<std::shared_ptr<Router>> routers;
    std::vector<Link> links;
    std::shared_ptr<std::atomic<uint64_t>> clock;
    std::shared_ptr<std::atomic<bool>> rejected;
    std::shared_ptr<std::atomic<uint64_t>> callbacks;
    DataType ty;
    DataEndpoint ep;
    std::string name;
    uint32_t errors = 0;
    std::vector<Frame> frames;
    std::vector<std::shared_ptr<std::atomic<uint64_t>>> observer_callbacks;
    std::shared_ptr<PriorityLog> priorities;

    static RouterSideOptions link_options() {
        return RouterSideOptions{}.with_small_packet_transport(192).with_point_to_point();
    }

    Fixture(std::string fixture_name, const std::vector<std::pair<size_t, size_t>>& edges, bool reject_initial,
            DataType value_ty, DataEndpoint value_ep)
        : clock(std::make_shared<std::atomic<uint64_t>>(0)),
          rejected(std::make_shared<std::atomic<bool>>(reject_initial)),
          callbacks(std::make_shared<std::atomic<uint64_t>>(0)),
          ty(value_ty),
          ep(value_ep),
          name(std::move(fixture_name)),
          priorities(std::make_shared<PriorityLog>()) {
        size_t max = 0;
        for (const auto& [a, b] : edges) max = std::max({max, a, b});
        const DataEndpoint churn_ep = std::get<0>(churn_schema());
        for (size_t i = 0; i < max + 1; ++i) {
            auto c = clock;
            RouterConfig cfg =
                RouterConfig::make({router::EndpointHandler::new_packet_handler(
                                       churn_ep, [](const Packet&) -> Result<void> { return Ok(); })})
                    .with_sender(i == 0 ? std::string("writer") : "refresh-node-" + std::to_string(i));
            routers.push_back(Router::new_with_clock(
                std::move(cfg), router::make_fn_clock([c] { return c->load(std::memory_order_relaxed); })));
        }
        for (size_t i = 0; i < routers.size(); ++i) {
            if (routers[i]
                    ->enable_network_variable(ty, i == 0 ? NetworkVariablePermissions::READ_WRITE
                                                         : NetworkVariablePermissions::READ_ONLY)
                    .is_err())
                std::abort();
        }
        std::weak_ptr<Router> weak = routers.back();
        auto reject = rejected;
        auto count = callbacks;
        const DataType t = ty;
        if (routers.back()
                ->on_network_variable_update(ty,
                                             [weak, reject, count, t](const Packet&) -> Result<void> {
                                                 count->fetch_add(1, std::memory_order_relaxed);
                                                 if (reject->exchange(false, std::memory_order_seq_cst)) {
                                                     auto r = weak.lock();
                                                     if (!r || !r->invalidate_network_variable_cache(t)) std::abort();
                                                     return Err(TelemetryError::Io("expected callback rejection"));
                                                 }
                                                 return Ok();
                                             })
                .is_err())
            std::abort();
        for (size_t i = 0; i < routers.size(); ++i) observer_callbacks.push_back(std::make_shared<std::atomic<uint64_t>>(0));
        for (size_t i = 0; i + 1 < routers.size(); ++i) {
            auto n = observer_callbacks[i];
            if (routers[i]
                    ->on_network_variable_update(ty,
                                                 [n](const Packet&) -> Result<void> {
                                                     n->fetch_add(1, std::memory_order_relaxed);
                                                     return Ok();
                                                 })
                    .is_err())
                std::abort();
        }
        const RouterSideOptions opts = link_options();
        std::vector<std::tuple<size_t, size_t, RouterSideId, RouterSideId>> adjacent;
        for (const auto& [left, right] : edges) {
            Wire a = std::make_shared<WireBuf>();
            Wire b = std::make_shared<WireBuf>();
            auto a_busy = std::make_shared<std::atomic<bool>>(false);
            auto b_busy = std::make_shared<std::atomic<bool>>(false);
            const RouterSideId ls = routers[left]->add_side_packed_with_priority_and_options(
                "forward", side_tx(left, right, a_busy, a), opts);
            const RouterSideId rs = routers[right]->add_side_packed_with_priority_and_options(
                "return", side_tx(right, left, b_busy, b), opts);
            links.push_back(Link{left, right, rs, a, a_busy});
            links.push_back(Link{right, left, ls, b, b_busy});
            adjacent.emplace_back(left, right, ls, rs);
        }
        for (const auto& [left, right, ls, rs] : adjacent) {
            for (auto [src, dst, side] : {std::make_tuple(left, right, rs), std::make_tuple(right, left, ls)}) {
                if (routers[dst]->rx_from_side(address_ad(*routers[src], ty, opts, 1), side).is_err()) std::abort();
            }
        }
        pump(0, 100);
    }

    /// The fixture's priority-recording, refusable side TX callback.
    ArcFn<Result<void>(std::span<const uint8_t>, uint8_t)> side_tx(size_t from, size_t to,
                                                                   std::shared_ptr<std::atomic<bool>> busy, Wire out) {
        auto record = priorities;
        const DataType t = ty;
        return [from, to, busy, out, record, t](std::span<const uint8_t> bytes, uint8_t priority) -> Result<void> {
            const bool sdt = side_transport::side_frame_kind(bytes).has_value();
            {
                std::lock_guard<std::mutex> lk(record->m);
                record->frames.push_back(PriorityFrame{from, to, priority, bytes.size(), sdt});
            }
            if (busy->load(std::memory_order_relaxed) && (sdt || envelope_is(bytes, t))) {
                return Err(TelemetryError::Io("side tx busy"));
            }
            out->push(bytes);
            return Ok();
        };
    }

    void pump(uint64_t start, uint64_t count) {
        for (uint64_t now = start; now < start + count; ++now) {
            clock->store(now, std::memory_order_relaxed);
            for (size_t i = 0; i < routers.size(); ++i) {
                auto r = routers[i]->process_all_queues_with_timeout(0);
                if (r.is_err()) {
                    errors += 1;
                    std::fprintf(stderr, "%s process_error router%zu at%llu: %s\n", name.c_str(), i,
                                 static_cast<unsigned long long>(now), r.error().to_string().c_str());
                }
            }
            for (const Link& l : links) {
                for (auto& bytes : l.wire->take()) {
                    if (envelope_is(bytes, ty) || envelope_is(bytes, DataType::MANAGED_VARIABLE_REQUEST) ||
                        envelope_is(bytes, DataType::RELIABLE_ACK)) {
                        frames.emplace_back(l.from, l.to, bytes);
                    }
                    auto r = routers[l.to]->rx_packed_from_side(bytes, l.side);
                    if (r.is_err()) {
                        errors += 1;
                        std::fprintf(stderr, "%s RX_error %zu->%zu at%llu: %s\n", name.c_str(), l.from, l.to,
                                     static_cast<unsigned long long>(now), r.error().to_string().c_str());
                    }
                }
            }
        }
    }

    void publish(uint16_t revision, uint8_t value) const {
        const uint64_t now = clock->load(std::memory_order_relaxed);
        const Packet packet =
            Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), "writer", now, bytes_of({value})).value().with_nonce(revision);
        if (routers[0]->set_network_variable(packet).is_err()) std::abort();
    }

    const Link& link(size_t from, size_t to) const {
        auto it = std::find_if(links.begin(), links.end(), [&](const Link& l) { return l.from == from && l.to == to; });
        if (it == links.end()) std::abort();
        return *it;
    }

    uint64_t now() const { return clock->load(std::memory_order_relaxed); }
};

/// `committed(name, edges, reject)`.
inline Fixture committed(const char* name, const std::vector<std::pair<size_t, size_t>>& edges, bool reject) {
    const auto [ty, ep] = schema();
    Fixture f(name, edges, reject, ty, ep);
    f.publish(1, 1);
    f.pump(100, 300);
    const Packet original = f.routers[0]->cached_managed_variable(ty).value();
    for (const auto& r : f.routers) {
        const Packet value = r->cached_managed_variable(ty).value();
        EXPECT_EQ(value.packet_id(), original.packet_id());
        EXPECT_EQ(value.timestamp(), 99u);
        EXPECT_EQ(payload_of(value), std::vector<uint8_t>{1});
        EXPECT_FALSE(r->has_pending_reliable_tx_type(ty));
    }
    EXPECT_FALSE(f.rejected->load(std::memory_order_relaxed));
    return f;
}

/// `invalidate_request_and_assert`.
inline void invalidate_request_and_assert(Fixture& f) {
    const size_t target = f.routers.size() - 1;
    const Packet original = f.routers[0]->cached_managed_variable(f.ty).value();
    EXPECT_TRUE(f.routers[target]->invalidate_network_variable_cache(f.ty));
    {
        auto got = f.routers[target]->get_network_variable(f.ty, std::nullopt);
        ASSERT_TRUE(got.is_ok());
        EXPECT_FALSE(got.value().has_value());
    }
    const uint64_t now = f.now() + 1;
    f.pump(now, 5000);
    const auto value = f.routers[target]->cached_managed_variable(f.ty);
    ASSERT_TRUE(value.has_value())
        << "an explicit refresh must restore a committed generic managed value through proxies";
    EXPECT_EQ(value->packet_id(), original.packet_id()) << "source identity/revision preserved";
    EXPECT_EQ(value->timestamp(), original.timestamp());
    EXPECT_EQ(std::string_view(value->sender()), std::string_view(original.sender()));
    EXPECT_EQ(payload_of(*value), payload_of(original));
}

/// `hops(f, packet_id)`: router 1's queued `ToSide` copies of the value.
inline size_t hops(const Fixture& f, uint64_t packet_id) {
    auto state = f.routers[1]->state.lock();
    size_t n = 0;
    for (const auto& queued : state->transmit_queue.iter()) {
        const auto* to_side = queued.item.as_to_side();
        if (!to_side) continue;
        auto ty = Router::item_data_type(to_side->data);
        if (ty.is_ok() && ty.value() == f.ty && Router::get_hash(to_side->data) == packet_id) ++n;
    }
    return n;
}

/// `pending_grants(f)`: router 1's armed refresh grants for the value.
inline size_t pending_grants(const Fixture& f) {
    auto state = f.routers[1]->state.lock();
    size_t n = 0;
    for (const auto& [side, route] : state->discovery_routes.get()) {
        for (const auto& request : route.requested_network_variables) {
            if (request.ty == f.ty && request.refresh_pending) ++n;
        }
    }
    return n;
}

/// The first recorded frame `from -> to` whose envelope type is `ty`.
inline std::vector<uint8_t> first_frame(const Fixture& f, size_t from, size_t to, DataType ty) {
    for (const auto& [a, b, bytes] : f.frames) {
        if (a == from && b == to && envelope_is(bytes, ty)) return bytes;
    }
    std::abort();
}

inline size_t count_frames(const Fixture& f, size_t from, size_t to, DataType ty, size_t skip = 0) {
    size_t n = 0;
    for (size_t i = skip; i < f.frames.size(); ++i) {
        const auto& [a, b, bytes] = f.frames[i];
        if (a == from && b == to && envelope_is(bytes, ty)) ++n;
    }
    return n;
}

}  // namespace sedsnet::managed_refresh_test
