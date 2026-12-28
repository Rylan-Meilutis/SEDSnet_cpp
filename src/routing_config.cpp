// Port of src/routing_config.rs.
#include "routing_config.hpp"

#include <atomic>
#include <cstdint>

namespace sedsnet::routing_config {

namespace {
uint32_t clamp_u32(size_t v) { return v > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(v); }
}  // namespace

SideOptions SideOptions::with_small_packet_transport(size_t max_frame_bytes_) const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.max_frame_bytes = max_frame_bytes_;
    o.compact_header_target_bytes = router::IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES;
    o.side_transport_profile = router::SideTransportProfile::Ipv6Like;
    return o;
}

SideOptions SideOptions::with_ipv4_like_compact_header_target() const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.compact_header_target_bytes = router::IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES;
    o.omit_unchanged_compact_timestamps = true;
    o.side_transport_profile = router::SideTransportProfile::Ipv4Like;
    return o;
}

SideOptions SideOptions::with_ipv6_like_compact_header_target() const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.compact_header_target_bytes = router::IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES;
    o.side_transport_profile = router::SideTransportProfile::Ipv6Like;
    return o;
}

SideOptions SideOptions::with_point_to_point() const {
    SideOptions o = *this;
    o.point_to_point = true;
    return o;
}

SideOptions SideOptions::with_fec(fec::FecParams params) const {
    SideOptions o = *this;
#if SEDSNET_FEATURE_FEC
    o.fec = params;
#else
    (void)params;
#endif
    return o;
}

SideOptions SideOptions::with_compact_bundle() const {
    SideOptions o = *this;
    o.compact_bundle = true;
    return o;
}

SideOptions SideOptions::with_template_transport() const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.side_transport_profile = router::SideTransportProfile::Template;
    return o;
}

SideOptions SideOptions::with_omitted_unchanged_compact_timestamps() const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.omit_unchanged_compact_timestamps = true;
    return o;
}

SideOptions SideOptions::with_omitted_unchanged_compact_timestamps_for_type(DataType ty) const {
    SideOptions o = *this;
    o.header_template_enabled = true;
    o.compact_timestamp_omission_types.insert(ty);
    return o;
}

router::SideTransportProfile SideOptions::effective_transport_profile() const {
    if (!header_template_enabled && max_frame_bytes == 0) return router::SideTransportProfile::Canonical;
    if (side_transport_profile == router::SideTransportProfile::Canonical) return router::SideTransportProfile::Template;
    return side_transport_profile;
}

discovery::LinkCapabilities SideOptions::link_capabilities() const {
    uint32_t flags = discovery::LINK_CAPABILITY_END_TO_END_RELIABILITY;
    if (header_template_enabled) flags |= discovery::LINK_CAPABILITY_HEADER_TEMPLATES;
    if (max_frame_bytes != 0) flags |= discovery::LINK_CAPABILITY_CHUNKING;
    if (reliable_enabled) flags |= discovery::LINK_CAPABILITY_RELIABILITY;
    if (omit_unchanged_compact_timestamps || !compact_timestamp_omission_types.is_empty())
        flags |= discovery::LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS;
    flags |= discovery::LINK_CAPABILITY_CRYPTO;
#if !SEDSNET_FEATURE_HONEST_CODEC_CAPS
    flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
#else
    if (zstd_decode_capable()) flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    flags |= discovery::LINK_CAPABILITY_BATCH_DELTA | discovery::LINK_CAPABILITY_BATCH_LZ;
#if SEDSNET_FEATURE_BATCH_ZSTD
    if (zstd_decode_capable()) flags |= discovery::LINK_CAPABILITY_BATCH_ZSTD;
#endif
#endif
#if SEDSNET_FEATURE_FEC
    // An AUTO side starts with repairs off (a compact-bundle AUTO side is a
    // radio and sends from the start, like `FecParams::RADIO`).
    if (fec.sends_repairs() && (!fec.is_auto() || compact_bundle)) flags |= discovery::LINK_CAPABILITY_FEC;
#endif
#if SEDSNET_FEC_RX
    flags |= discovery::LINK_CAPABILITY_FEC_DECODE;
#endif
    discovery::LinkCapabilities caps;
    caps.version = 1;
    caps.flags = flags;
    caps.profile = router::side_transport_profile_discovery_code(effective_transport_profile());
    caps.max_frame_bytes = clamp_u32(max_frame_bytes);
    caps.compact_header_target_bytes = clamp_u32(compact_header_target_bytes);
    caps.max_side_transport_templates = clamp_u32(max_side_transport_templates);
    return caps;
}

#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
namespace {
std::atomic<bool> ZSTD_DECODE_CAPABLE{
#if SEDSNET_FEATURE_STD
    true
#else
    false
#endif
};
}  // namespace

void set_zstd_decode_capable(bool capable) { ZSTD_DECODE_CAPABLE.store(capable, std::memory_order_relaxed); }
bool zstd_decode_capable() { return ZSTD_DECODE_CAPABLE.load(std::memory_order_relaxed); }
#endif

}  // namespace sedsnet::routing_config
