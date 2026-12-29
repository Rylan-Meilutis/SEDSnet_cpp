// Port of src/router/handlers.rs.
#include "router.hpp"
#include "platform.hpp"

#include <chrono>
#include <cstdlib>

#include "../config.hpp"
#include "discovery.hpp"
#include "message_meta.hpp"

namespace sedsnet::router {

FrameHint FrameHint::of(const RouterItem& data, DataType ty) { return FrameHint{&data, ty}; }

uint64_t FrameHint::bytes() const { return wire_bytes(*data); }

uint64_t FrameHint::wire_bytes(const RouterItem& data) {
    if (const SharedBytes* bytes = data.as_packed()) {
        return static_cast<uint64_t>(bytes->len());
    }
    return static_cast<uint64_t>(data.as_packet()->payload().size()) + 24;
}

bool FrameHint::urgent() const { return type_is_urgent(ty); }

#if SEDSNET_FEATURE_PATH_ESTIMATION
std::optional<DataType> FrameHint::ordered() const {
    if (reliable_mode(ty) == ReliableMode::Ordered) {
        return ty;
    }
    return std::nullopt;
}
#endif

bool endpoint_is_router_internal(DataEndpoint endpoint) {
#if SEDSNET_FEATURE_TIMESYNC
    if (endpoint == DataEndpoint::TIME_SYNC) {
        return true;
    }
#endif
    return discovery::is_discovery_endpoint(endpoint);
}

EndpointHandler EndpointHandler::new_packet_handler(DataEndpoint endpoint, PacketHandlerFn f) {
    // assert!: "reserved internal endpoint handlers must not be user-registered"
    if (endpoint_is_router_internal(endpoint)) SEDSNET_PANIC("reserved internal endpoint handlers must not be user-registered");
#if SEDSNET_FEATURE_STD
    // expect("endpoint handler endpoint registration failed")
    if (config::ensure_endpoint_id(endpoint, false).is_err()) SEDSNET_PANIC("endpoint handler endpoint registration failed");
#endif
    return EndpointHandler{endpoint, EndpointHandlerFn::Packet(std::move(f))};
}

#if SEDSNET_FEATURE_STD
EndpointHandler EndpointHandler::new_packet_handler_for(config::OwnedEndpointDefinition endpoint, PacketHandlerFn f) {
    return new_packet_handler(endpoint.id, std::move(f));
}
#else
EndpointHandler EndpointHandler::new_packet_handler_for(config::EndpointDefinition endpoint, PacketHandlerFn f) {
    return new_packet_handler(endpoint.id, std::move(f));
}
#endif

#if SEDSNET_FEATURE_STD
Result<EndpointHandler> EndpointHandler::new_packet_handler_by_name(std::string_view endpoint_name, PacketHandlerFn f) {
    auto endpoint = config::endpoint_definition_by_name(endpoint_name);
    if (!endpoint.has_value()) {
        return TelemetryError::BadArg();
    }
    return new_packet_handler(endpoint->id, std::move(f));
}
#endif

EndpointHandler EndpointHandler::new_packed_handler(DataEndpoint endpoint, PackedHandlerFn f) {
    // assert!: "reserved internal endpoint handlers must not be user-registered"
    if (endpoint_is_router_internal(endpoint)) SEDSNET_PANIC("reserved internal endpoint handlers must not be user-registered");
#if SEDSNET_FEATURE_STD
    // expect("endpoint handler endpoint registration failed")
    if (config::ensure_endpoint_id(endpoint, false).is_err()) SEDSNET_PANIC("endpoint handler endpoint registration failed");
#endif
    return EndpointHandler{endpoint, EndpointHandlerFn::Packed(std::move(f))};
}

EndpointHandler EndpointHandler::new_packed_handler_for(config::EndpointDefinition endpoint, PackedHandlerFn f) {
    return new_packed_handler(endpoint.id, std::move(f));
}

#if SEDSNET_FEATURE_STD
Result<EndpointHandler> EndpointHandler::new_packed_handler_by_name(std::string_view endpoint_name, PackedHandlerFn f) {
    auto endpoint = config::endpoint_definition_by_name(endpoint_name);
    if (!endpoint.has_value()) {
        return TelemetryError::BadArg();
    }
    return new_packed_handler(endpoint->id, std::move(f));
}
#endif

DataEndpoint EndpointHandler::get_endpoint() const { return endpoint; }

const EndpointHandlerFn& EndpointHandler::get_handler() const { return handler; }

#if SEDSNET_FEATURE_STD
namespace {
int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

StdMonotonicClock::StdMonotonicClock() : start_ns_(steady_now_ns()) {}

uint64_t StdMonotonicClock::now_ms() const {
    const int64_t elapsed = steady_now_ns() - start_ns_;
    return elapsed <= 0 ? 0 : static_cast<uint64_t>(elapsed / 1'000'000);
}

uint64_t StdMonotonicClock::now_ns() const {
    const int64_t elapsed = steady_now_ns() - start_ns_;
    return elapsed <= 0 ? 0 : static_cast<uint64_t>(elapsed);
}
#endif

}  // namespace sedsnet::router
