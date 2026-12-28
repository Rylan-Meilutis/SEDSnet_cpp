// Port of src/router/handlers.rs: endpoint and side handler types, router
// sides and clocks. Method bodies are in router/handlers.cpp, except the
// trait default `Clock::now_ns` and the `Fn() -> u64` clock adapter, which
// are part of the type definitions.
//
// Handler closures (`Arc<dyn Fn(...) + Send + Sync>`) are `ArcFn`.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>

#include "../config.hpp"
#include "packet.hpp"
#include "router/common.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// `FrameHint<'a>`: the frame path scheduling places. Borrows `data`.
struct FrameHint {
    const RouterItem* data = nullptr;
    DataType ty;

    // ---- router/handlers.rs ----
    static FrameHint of(const RouterItem& data, DataType ty);
    uint64_t bytes() const;
    static uint64_t wire_bytes(const RouterItem& data);
    bool urgent() const;
#if SEDSNET_FEATURE_PATH_ESTIMATION
    std::optional<DataType> ordered() const;
#endif
};

/// `RouteSelectionOrigin<'a>`: `Flood` or `Discovered(FrameHint)`.
struct RouteSelectionOrigin {
    /// `Some` for `Discovered`; `None` for `Flood`.
    std::optional<FrameHint> discovered;

    static RouteSelectionOrigin Flood() { return RouteSelectionOrigin{}; }
    static RouteSelectionOrigin Discovered(FrameHint hint) { return RouteSelectionOrigin{hint}; }
};

/// Packet handler function type (`PacketHandlerFn`).
using PacketHandlerFn = ArcFn<Result<void>(const Packet&)>;
/// Packed handler function type (`PackedHandlerFn`).
using PackedHandlerFn = ArcFn<Result<void>(std::span<const uint8_t>)>;
/// `PrioritizedPackedHandlerFn`.
using PrioritizedPackedHandlerFn = ArcFn<Result<void>(std::span<const uint8_t>, uint8_t)>;

/// Endpoint handler function enum (`EndpointHandlerFn`): `Packet(..)` or
/// `Packed(..)`.
struct EndpointHandlerFn {
    std::variant<PacketHandlerFn, PackedHandlerFn> v;

    static EndpointHandlerFn Packet(PacketHandlerFn f) { return EndpointHandlerFn{std::variant<PacketHandlerFn, PackedHandlerFn>(std::in_place_index<0>, std::move(f))}; }
    static EndpointHandlerFn Packed(PackedHandlerFn f) { return EndpointHandlerFn{std::variant<PacketHandlerFn, PackedHandlerFn>(std::in_place_index<1>, std::move(f))}; }
    const PacketHandlerFn* as_packet() const { return std::get_if<0>(&v); }
    const PackedHandlerFn* as_packed() const { return std::get_if<1>(&v); }
};

/// Endpoint handler for a specific data endpoint (`EndpointHandler`).
struct EndpointHandler {
    DataEndpoint endpoint;
    EndpointHandlerFn handler;

    // ---- router/handlers.rs ----
    static EndpointHandler new_packet_handler(DataEndpoint endpoint, PacketHandlerFn f);
#if SEDSNET_FEATURE_STD
    static EndpointHandler new_packet_handler_for(config::OwnedEndpointDefinition endpoint, PacketHandlerFn f);
#else
    static EndpointHandler new_packet_handler_for(config::EndpointDefinition endpoint, PacketHandlerFn f);
#endif
#if SEDSNET_FEATURE_STD
    static Result<EndpointHandler> new_packet_handler_by_name(std::string_view endpoint_name, PacketHandlerFn f);
#endif
    static EndpointHandler new_packed_handler(DataEndpoint endpoint, PackedHandlerFn f);
    static EndpointHandler new_packed_handler_for(config::EndpointDefinition endpoint, PackedHandlerFn f);
#if SEDSNET_FEATURE_STD
    static Result<EndpointHandler> new_packed_handler_by_name(std::string_view endpoint_name, PackedHandlerFn f);
#endif
    DataEndpoint get_endpoint() const;
    const EndpointHandlerFn& get_handler() const;
};

/// TX handler for a router side (`RouterTxHandlerFn`): `Packed`,
/// `PackedWithPriority` or `Packet`.
struct RouterTxHandlerFn {
    std::variant<PackedHandlerFn, PrioritizedPackedHandlerFn, PacketHandlerFn> v;

    static RouterTxHandlerFn Packed(PackedHandlerFn f) { return RouterTxHandlerFn{decltype(v)(std::in_place_index<0>, std::move(f))}; }
    static RouterTxHandlerFn PackedWithPriority(PrioritizedPackedHandlerFn f) { return RouterTxHandlerFn{decltype(v)(std::in_place_index<1>, std::move(f))}; }
    static RouterTxHandlerFn Packet(PacketHandlerFn f) { return RouterTxHandlerFn{decltype(v)(std::in_place_index<2>, std::move(f))}; }
    const PackedHandlerFn* as_packed() const { return std::get_if<0>(&v); }
    const PrioritizedPackedHandlerFn* as_packed_with_priority() const { return std::get_if<1>(&v); }
    const PacketHandlerFn* as_packet() const { return std::get_if<2>(&v); }
};

/// One side of the router – a name + TX handler (`RouterSide`).
struct RouterSide {
    SharedStr name;
    RouterTxHandlerFn tx_handler;
    RouterSideOptions opts;
};

/// `endpoint_is_router_internal` (router/handlers.cpp).
bool endpoint_is_router_internal(DataEndpoint endpoint);

/// `trait Clock` (`Arc<dyn Clock + Send + Sync>` is `std::shared_ptr<Clock>`).
class Clock {
public:
    virtual ~Clock() = default;
    /// Return the current time in milliseconds.
    virtual uint64_t now_ms() const = 0;
    /// Return the current time in nanoseconds. The default implementation
    /// derives this from `now_ms`.
    virtual uint64_t now_ns() const { return sat_mul_u64(now_ms(), 1'000'000); }
};

/// `impl<T: Fn() -> u64> Clock for T`.
template <class F>
class FnClock final : public Clock {
public:
    explicit FnClock(F f) : f_(std::move(f)) {}
    uint64_t now_ms() const override { return f_(); }

private:
    F f_;
};

/// A boxed `Fn() -> u64` clock (`Box::new(|| ..)` as `Box<dyn Clock>`).
template <class F>
std::unique_ptr<Clock> make_fn_clock(F f) {
    return std::make_unique<FnClock<F>>(std::move(f));
}

#if SEDSNET_FEATURE_STD
/// `StdMonotonicClock` (router/handlers.cpp): milliseconds/nanoseconds since
/// construction on a steady clock.
class StdMonotonicClock final : public Clock {
public:
    StdMonotonicClock();  // `Default`
    uint64_t now_ms() const override;
    uint64_t now_ns() const override;

private:
    int64_t start_ns_ = 0;  // `start: Instant` (steady_clock nanoseconds)
};
#endif

}  // namespace sedsnet::router
