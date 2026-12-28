// Port of src/routing_config.rs: configuration shared by every routing role.
//
// `router::RouterSideOptions` and `relay::RelaySideOptions` are both this
// `SideOptions` upstream (`pub use ... as ...`).
#pragma once

#include <cstddef>
#include <cstdint>

#include "config/ids.hpp"
#include "discovery.hpp"
#include "fec.hpp"
#include "router/constants.hpp"

namespace sedsnet::routing_config {

/// `SideOptions`.
struct SideOptions {
    /// Enables the router's per-link reliable transport layer on this side.
    bool reliable_enabled = false;
    /// Marks the side as eligible for link-local-only endpoints and
    /// discovery routes.
    bool link_local_enabled = false;
    /// Enables a side-local header-template dictionary for packed transport.
    bool header_template_enabled = false;
    /// Maximum number of bytes to emit per packed TX callback (0: no
    /// chunking).
    size_t max_frame_bytes = 0;
    /// Target total side-transport overhead for compact follow-up frames.
    size_t compact_header_target_bytes = 0;
    /// Maximum side-local header templates retained for TX and RX
    /// dictionaries.
    size_t max_side_transport_templates = router::DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT;
    /// Omits the timestamp field from compact follow-up frames when it is
    /// unchanged.
    bool omit_unchanged_compact_timestamps = false;
    /// Optional per-data-type timestamp omission policy for compact
    /// follow-up frames.
    router::CompactTimestampOmissionPolicy compact_timestamp_omission_types =
        router::CompactTimestampOmissionPolicy::none();
    /// Declared compact-link profile for stats and future negotiation.
    router::SideTransportProfile side_transport_profile = router::SideTransportProfile::Canonical;
    /// Allows packets received from this side to enter router processing.
    bool ingress_enabled = true;
    /// Allows the router to transmit packets toward this side.
    bool egress_enabled = true;
    /// Uses compact bundles on this side (feature `compact-bundle`).
    bool compact_bundle = false;
    /// The application states that this side reaches exactly one peer (a
    /// point-to-point link).
    bool point_to_point = false;
#if SEDSNET_FEATURE_FEC
    /// Packet-level FEC this side sends (feature `fec`). Defaults to
    /// `FecParams::AUTO`.
    fec::FecParams fec = fec::FecParams::AUTO;
#endif

    /// `with_small_packet_transport`: header-template reuse and, when
    /// `max_frame_bytes > 0`, router-managed chunking/reassembly.
    SideOptions with_small_packet_transport(size_t max_frame_bytes) const;
    /// `with_ipv4_like_compact_header_target`.
    SideOptions with_ipv4_like_compact_header_target() const;
    /// `with_ipv6_like_compact_header_target`.
    SideOptions with_ipv6_like_compact_header_target() const;
    /// `with_point_to_point`.
    SideOptions with_point_to_point() const;
    /// `with_fec`: ignored in builds without the `fec` feature.
    SideOptions with_fec(fec::FecParams params) const;
    /// `with_compact_bundle`.
    SideOptions with_compact_bundle() const;
    /// `with_template_transport`.
    SideOptions with_template_transport() const;
    /// `with_omitted_unchanged_compact_timestamps`.
    SideOptions with_omitted_unchanged_compact_timestamps() const;
    /// `with_omitted_unchanged_compact_timestamps_for_type`.
    SideOptions with_omitted_unchanged_compact_timestamps_for_type(DataType ty) const;
    /// `effective_transport_profile`.
    router::SideTransportProfile effective_transport_profile() const;
    /// `link_capabilities`: the capability record discovery advertises for
    /// this side.
    discovery::LinkCapabilities link_capabilities() const;
};

#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
/// `set_zstd_decode_capable`: hosted builds start capable, embedded not.
void set_zstd_decode_capable(bool capable);
/// `zstd_decode_capable`.
bool zstd_decode_capable();
#endif

/// `RoutingRole`: immutable internal presets for the shared engine.
enum class RoutingRole {
    Router,
    Relay,
};

/// `RoutingRole::local_services`.
constexpr bool local_services(RoutingRole role) { return role == RoutingRole::Router; }

}  // namespace sedsnet::routing_config
