// Port of the types of src/router/latest.rs (feature `latest-value-egress`):
// canonical latest-value egress. The `impl RouterInner` / `impl Router`
// methods are declared in router/state.hpp and router.hpp; all bodies are in
// router/latest.cpp.
#pragma once

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS

#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <variant>

#include "endpoint_list.hpp"
#include "packet.hpp"
#include "router/common.hpp"
#include "router/queue_items.hpp"
#include "shared_bytes.hpp"
#include "wire_format.hpp"

namespace sedsnet::router {

/// `managed_turn_item`.
bool managed_turn_item(const TxQueued& queued, std::optional<RouterSideId> side, size_t max_frame_bytes);

/// `Endpoints<'a>`: a frame's endpoints, from a `Packet` or a packed frame's
/// routing envelope. The C++ wire_format port has no lazy
/// `RoutingEndpointIter`, so this is the collected list (inline up to four).
using Endpoints = EndpointList;

/// `View<'a>`: a queued item seen as a packet or a packed frame's routing
/// info (borrowed; valid while the inspected item is).
struct View {
    std::variant<const Packet*, wire_format::RoutingFrameInfo> v;

    // ---- router/latest.rs ----
    DataType ty() const;
    uint32_t source() const;
    std::pair<uint16_t, uint64_t> stamp() const;
    Endpoints endpoints() const;
};

/// `with_view`: `inspect(view)` for a packet or a parseable packed frame.
/// Generic upstream; `R` is `bool` or `Option<..>` at its call sites, so the
/// definition belongs in this header (or router/latest.cpp with explicit
/// instantiations).
template <class R, class F>
std::optional<R> with_view(const RouterItem& data, F&& inspect);

/// `same_endpoints`.
bool same_endpoints(Endpoints a, Endpoints b);

template <class R, class F>
std::optional<R> with_view(const RouterItem& data, F&& inspect) {
    if (const Packet* packet = data.as_packet()) {
        if (packet->validate().is_err() || packet->wire_shape().has_value() || !packet->wire_target_senders().empty()) {
            return std::nullopt;
        }
        return std::optional<R>(inspect(View{packet}));
    }
    auto inspected = shared_bytes::with_slice(*data.as_packed(), [&](std::span<const uint8_t> raw) -> std::optional<R> {
        // Compressed/encrypted or contract-bearing owners may already have
        // codec/receipt obligations; they are deliberately never replaceable.
        // A contract carrying only the time epoch is checked by the peek.
        if (raw.empty() || (raw[0] & 0x11) != 0) {
            return std::nullopt;
        }
        auto frame = wire_format::peek_latest_plain_frame_info(raw);
        if (frame.is_err()) {
            return std::nullopt;
        }
        if (frame.value().envelope.is_reliable || frame.value().reliable.has_value()) {
            return std::nullopt;
        }
        return std::optional<R>(inspect(View{std::move(frame).value()}));
    });
    if (inspected.is_err()) {
        return std::nullopt;
    }
    return std::move(inspected).value();
}

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_LATEST_VALUE_EGRESS
