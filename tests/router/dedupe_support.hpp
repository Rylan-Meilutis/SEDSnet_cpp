// Helpers for the dedupe group's router tests: ports of the helpers in
// upstream src/tests/dedupe_tests.rs (`zero_clock`, `best_effort_type`,
// `wire_for_value`, `advertise_side`) and of the patterns those tests repeat
// (a receiver side id filled in after the sender exists, finding a side's
// runtime stats by name). Group-local.
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "diagnostics.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "routing_support.hpp"
#include "wire_format.hpp"

namespace sedsnet::dedupe_test {

using router::EndpointHandler;
using router::Router;
using router::RouterConfig;
using router::RouterSideId;
using router::RouterSideOptions;
using routing_test::ensure_common_test_schema;
using routing_test::StepClock;

/// `zero_clock()`: a clock that always returns 0.
inline std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([] { return uint64_t{0}; });
}

/// `best_effort_type()`: compression tests need explicitly best-effort
/// traffic (the loaded runtime schema may mark GPS_DATA reliable).
inline DataType best_effort_type() {
    static const DataType TYPE = [] {
        ensure_common_test_schema();
        const DataEndpoint eps[] = {DataEndpoint::named("RADIO"), DataEndpoint::named("SD_CARD")};
        auto ty = config::register_data_type_with_description(
            "DEDUPE_BEST_EFFORT_DATA", "compact transport regression fixture",
            MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None, 1);
        if (ty.is_err()) std::abort();
        return ty.value();
    }();
    return TYPE;
}

inline DataEndpoint sd_card() { return DataEndpoint::named("SD_CARD"); }

/// `Packet::from_f32_slice(ty, values, &[eps..], ts).unwrap()`.
inline Packet f32_packet(DataType ty, std::initializer_list<float> values, std::initializer_list<DataEndpoint> eps,
                         uint64_t ts) {
    const std::vector<float> v(values);
    const std::vector<DataEndpoint> e(eps);
    auto pkt = Packet::from_f32_slice(ty, v, e, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `[a, b, c].into_iter().flat_map(f32::to_le_bytes).collect()` as a shared
/// payload.
inline SharedSlice<uint8_t> f32_le_payload(std::initializer_list<float> values) {
    std::vector<uint8_t> out;
    for (float v : values) {
        uint8_t b[4];
        write_le<float>(v, b);
        out.insert(out.end(), b, b + 4);
    }
    return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(out));
}

/// `Packet::new(ty, &[eps..], sender, ts, payload).unwrap()`.
inline Packet new_packet(DataType ty, std::initializer_list<DataEndpoint> eps, std::string_view sender, uint64_t ts,
                         SharedSlice<uint8_t> payload) {
    const std::vector<DataEndpoint> e(eps);
    auto pkt = Packet::make(ty, e, sender, ts, std::move(payload));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `wire_for_value(v)`.
inline SharedSlice<uint8_t> wire_for_value(uint64_t v) {
    return wire_format::pack_packet(
        f32_packet(best_effort_type(), {static_cast<float>(v), 0.0f, 0.0f}, {sd_card()}, v));
}

/// `advertise_side(relay, side, sender)`.
inline void advertise_side(const relay::Relay& relay, size_t side, std::string_view sender) {
    ensure_common_test_schema();
    const DataEndpoint ep = sd_card();
    auto pkt = discovery::build_discovery_announce(sender, 0, std::span<const DataEndpoint>(&ep, 1));
    if (pkt.is_err()) std::abort();
    if (relay.rx_from_side(side, std::move(pkt).value()).is_err()) std::abort();
}

/// `Arc<Mutex<Option<RouterSideId>>>` holding the receiver's side id, filled
/// in once the receiver side exists.
struct SideSlot {
    std::shared_ptr<std::atomic<size_t>> id = std::make_shared<std::atomic<size_t>>(SIZE_MAX);
    void set(RouterSideId side) const { id->store(side); }
    RouterSideId get() const {
        const size_t side = id->load();
        // `.expect("receiver side id")`
        if (side == SIZE_MAX) std::abort();
        return side;
    }
};

/// A packed side handler forwarding every frame to `receiver` on the side
/// held by `slot` (`move |bytes| receiver_c.rx_packed_from_side(bytes, side)`).
inline ArcFn<Result<void>(std::span<const uint8_t>)> forward_to(std::shared_ptr<Router> receiver, SideSlot slot) {
    return ArcFn<Result<void>(std::span<const uint8_t>)>(
        [receiver, slot](std::span<const uint8_t> bytes) -> Result<void> {
            return receiver->rx_packed_from_side(bytes, slot.get());
        });
}

/// A packet handler counting deliveries.
inline EndpointHandler counting_handler(DataEndpoint ep, std::shared_ptr<std::atomic<size_t>> hits) {
    return EndpointHandler::new_packet_handler(ep, [hits](const Packet&) -> Result<void> {
        hits->fetch_add(1);
        return Ok();
    });
}

/// `stats.sides.iter().find(|side| side.side_name == name).expect(..)`.
inline const diagnostics::RuntimeSideStats& side_named(const diagnostics::RuntimeStatsSnapshot& stats,
                                                       std::string_view name) {
    for (const auto& side : stats.sides) {
        if (side.side_name == name) return side;
    }
    ADD_FAILURE() << "no side named " << name;
    std::abort();
}

/// `side.data_types.iter().find(|item| item.data_type == ty).expect(..)`.
inline const diagnostics::RuntimeTypeStats& type_named(const diagnostics::RuntimeSideStats& side, DataType ty) {
    for (const auto& item : side.data_types) {
        if (item.data_type == ty) return item;
    }
    ADD_FAILURE() << "no stats for type " << ty.as_u32();
    std::abort();
}

/// `RouterSideOptions { header_template_enabled: true, point_to_point: true,
/// ..Default::default() }`.
inline RouterSideOptions template_p2p_side() {
    RouterSideOptions opts;
    opts.header_template_enabled = true;
    opts.point_to_point = true;
    return opts;
}

}  // namespace sedsnet::dedupe_test
