// Tests for src/routing_config.rs (SideOptions presets, link capability
// derivation, RoutingRole) and src/binding_options.rs (profile defaults).
// Upstream exercises these through routers (tests/shared_side_configuration.rs,
// src/tests/batch_delta.rs honest_capability_bits); the expectations below
// follow routing_config.rs line by line.
#include <gtest/gtest.h>

#include "binding_options.hpp"
#include "discovery.hpp"
#include "fec.hpp"
#include "router.hpp"
#include "routing_config.hpp"

namespace {

using namespace sedsnet;
using routing_config::SideOptions;
using router::SideTransportProfile;

TEST(RoutingConfig, DefaultsMatchUpstream) {
    SideOptions o;
    EXPECT_FALSE(o.reliable_enabled);
    EXPECT_FALSE(o.link_local_enabled);
    EXPECT_FALSE(o.header_template_enabled);
    EXPECT_EQ(o.max_frame_bytes, 0u);
    EXPECT_EQ(o.compact_header_target_bytes, 0u);
    EXPECT_EQ(o.max_side_transport_templates, 64u);
    EXPECT_FALSE(o.omit_unchanged_compact_timestamps);
    EXPECT_TRUE(o.compact_timestamp_omission_types.is_empty());
    EXPECT_EQ(o.side_transport_profile, SideTransportProfile::Canonical);
    EXPECT_TRUE(o.ingress_enabled);
    EXPECT_TRUE(o.egress_enabled);
    EXPECT_FALSE(o.compact_bundle);
    EXPECT_FALSE(o.point_to_point);
#if SEDSNET_FEATURE_FEC
    EXPECT_EQ(o.fec, fec::FecParams::AUTO);
#endif
    EXPECT_EQ(o.effective_transport_profile(), SideTransportProfile::Canonical);
}

TEST(RoutingConfig, Presets) {
    auto small = SideOptions{}.with_small_packet_transport(110);
    EXPECT_TRUE(small.header_template_enabled);
    EXPECT_EQ(small.max_frame_bytes, 110u);
    EXPECT_EQ(small.compact_header_target_bytes, 40u);
    EXPECT_EQ(small.side_transport_profile, SideTransportProfile::Ipv6Like);

    auto v4 = SideOptions{}.with_ipv4_like_compact_header_target();
    EXPECT_TRUE(v4.header_template_enabled);
    EXPECT_TRUE(v4.omit_unchanged_compact_timestamps);
    EXPECT_EQ(v4.compact_header_target_bytes, 20u);
    EXPECT_EQ(v4.side_transport_profile, SideTransportProfile::Ipv4Like);

    auto v6 = SideOptions{}.with_ipv6_like_compact_header_target();
    EXPECT_EQ(v6.compact_header_target_bytes, 40u);
    EXPECT_EQ(v6.side_transport_profile, SideTransportProfile::Ipv6Like);
    EXPECT_FALSE(v6.omit_unchanged_compact_timestamps);

    auto tmpl = SideOptions{}.with_template_transport().with_point_to_point().with_compact_bundle();
    EXPECT_TRUE(tmpl.header_template_enabled);
    EXPECT_TRUE(tmpl.point_to_point);
    EXPECT_TRUE(tmpl.compact_bundle);
    EXPECT_EQ(tmpl.side_transport_profile, SideTransportProfile::Template);

    auto omit = SideOptions{}.with_omitted_unchanged_compact_timestamps_for_type(DataType(42));
    EXPECT_TRUE(omit.header_template_enabled);
    EXPECT_FALSE(omit.omit_unchanged_compact_timestamps);
    EXPECT_TRUE(omit.compact_timestamp_omission_types.contains(DataType(42)));
    EXPECT_FALSE(omit.compact_timestamp_omission_types.contains(DataType(41)));
    EXPECT_TRUE(SideOptions{}.with_omitted_unchanged_compact_timestamps().omit_unchanged_compact_timestamps);

    auto fec_off = SideOptions{}.with_fec(fec::FecParams::OFF);
#if SEDSNET_FEATURE_FEC
    EXPECT_EQ(fec_off.fec, fec::FecParams::OFF);
#else
    (void)fec_off;
#endif
}

TEST(RoutingConfig, EffectiveTransportProfile) {
    SideOptions chunked;
    chunked.max_frame_bytes = 64;
    EXPECT_EQ(chunked.effective_transport_profile(), SideTransportProfile::Template);
    SideOptions tmpl;
    tmpl.header_template_enabled = true;
    EXPECT_EQ(tmpl.effective_transport_profile(), SideTransportProfile::Template);
    SideOptions declared;
    declared.side_transport_profile = SideTransportProfile::Ipv4Like;
    EXPECT_EQ(declared.effective_transport_profile(), SideTransportProfile::Canonical);
    declared.max_frame_bytes = 1;
    EXPECT_EQ(declared.effective_transport_profile(), SideTransportProfile::Ipv4Like);
}

uint32_t expected_base_flags() {
    uint32_t flags = discovery::LINK_CAPABILITY_END_TO_END_RELIABILITY | discovery::LINK_CAPABILITY_CRYPTO;
#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
    if (routing_config::zstd_decode_capable()) flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
#else
    flags |= discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION;
#endif
#if SEDSNET_FEATURE_BATCH_DELTA
    flags |= discovery::LINK_CAPABILITY_BATCH_DELTA | discovery::LINK_CAPABILITY_BATCH_LZ;
#if SEDSNET_FEATURE_BATCH_ZSTD
    if (routing_config::zstd_decode_capable()) flags |= discovery::LINK_CAPABILITY_BATCH_ZSTD;
#endif
#endif
#if SEDSNET_FEC_RX
    flags |= discovery::LINK_CAPABILITY_FEC_DECODE;
#endif
    return flags;
}

TEST(RoutingConfig, LinkCapabilitiesFollowTheOptions) {
    auto caps = SideOptions{}.link_capabilities();
    EXPECT_EQ(caps.version, 1u);
    // AUTO FEC starts with repairs off: no LINK_CAPABILITY_FEC.
    EXPECT_EQ(caps.flags, expected_base_flags());
    EXPECT_EQ(caps.profile, discovery::LINK_PROFILE_CANONICAL);
    EXPECT_EQ(caps.max_frame_bytes, 0u);
    EXPECT_EQ(caps.compact_header_target_bytes, 0u);
    EXPECT_EQ(caps.max_side_transport_templates, 64u);

    auto o = SideOptions{}.with_small_packet_transport(110).with_ipv4_like_compact_header_target();
    o.reliable_enabled = true;
    o.max_side_transport_templates = SIZE_MAX;
    caps = o.link_capabilities();
    EXPECT_EQ(caps.flags, expected_base_flags() | discovery::LINK_CAPABILITY_HEADER_TEMPLATES |
                              discovery::LINK_CAPABILITY_CHUNKING | discovery::LINK_CAPABILITY_RELIABILITY |
                              discovery::LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS);
    EXPECT_EQ(caps.profile, discovery::LINK_PROFILE_IPV4_LIKE);
    EXPECT_EQ(caps.max_frame_bytes, 110u);
    EXPECT_EQ(caps.compact_header_target_bytes, 20u);
    EXPECT_EQ(caps.max_side_transport_templates, UINT32_MAX);

    auto per_type = SideOptions{}.with_omitted_unchanged_compact_timestamps_for_type(DataType(7));
    EXPECT_NE(per_type.link_capabilities().flags & discovery::LINK_CAPABILITY_OMIT_UNCHANGED_TIMESTAMPS, 0u);
}

#if SEDSNET_FEATURE_FEC
TEST(RoutingConfig, FecCapabilityOnlyWhenRepairsAreSent) {
    auto bit = [](const SideOptions& o) { return (o.link_capabilities().flags & discovery::LINK_CAPABILITY_FEC) != 0; };
    EXPECT_FALSE(bit(SideOptions{}));
    // A compact-bundle AUTO side is a radio and sends from the start.
    EXPECT_TRUE(bit(SideOptions{}.with_compact_bundle()));
    EXPECT_TRUE(bit(SideOptions{}.with_fec(fec::FecParams::RADIO)));
    EXPECT_FALSE(bit(SideOptions{}.with_fec(fec::FecParams::OFF)));
    EXPECT_FALSE(bit(SideOptions{}.with_fec(fec::FecParams::OFF).with_compact_bundle()));
    EXPECT_TRUE(bit(SideOptions{}.with_fec(fec::FecParams::make(4, 1, 0))));
}
#endif

#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
TEST(RoutingConfig, HonestCodecCapsFollowTheDecoder) {
    bool was = routing_config::zstd_decode_capable();
#if SEDSNET_FEATURE_STD
    EXPECT_TRUE(was);
#else
    EXPECT_FALSE(was);
#endif
    routing_config::set_zstd_decode_capable(false);
    EXPECT_EQ(SideOptions{}.link_capabilities().flags & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION, 0u);
    routing_config::set_zstd_decode_capable(true);
    EXPECT_NE(SideOptions{}.link_capabilities().flags & discovery::LINK_CAPABILITY_PAYLOAD_COMPRESSION, 0u);
    routing_config::set_zstd_decode_capable(was);
}
#endif

TEST(RoutingConfig, RoutingRoleLocalServices) {
    EXPECT_TRUE(routing_config::local_services(routing_config::RoutingRole::Router));
    EXPECT_FALSE(routing_config::local_services(routing_config::RoutingRole::Relay));
}

TEST(RoutingConfig, ProfileNamesAndCodes) {
    EXPECT_STREQ(router::side_transport_profile_as_str(SideTransportProfile::Ipv6Like), "ipv6_like");
    EXPECT_STREQ(router::side_transport_profile_as_str(SideTransportProfile::Canonical), "canonical");
    EXPECT_EQ(router::side_transport_profile_discovery_code(SideTransportProfile::Template),
              discovery::LINK_PROFILE_TEMPLATE);
    EXPECT_EQ(router::side_transport_profile_discovery_code(SideTransportProfile::Ipv4Like),
              discovery::LINK_PROFILE_IPV4_LIKE);
}

TEST(RoutingConfig, CompactTimestampOmissionPolicy) {
    auto p = router::CompactTimestampOmissionPolicy::none();
    EXPECT_TRUE(p.is_empty());
    p.insert(DataType(9));
    p.insert(DataType(3));
    p.insert(DataType(9));
    EXPECT_FALSE(p.is_empty());
    EXPECT_TRUE(p.contains(DataType(3)));
    EXPECT_TRUE(p.contains(DataType(9)));
    EXPECT_FALSE(p.contains(DataType(4)));
    EXPECT_EQ(p, router::CompactTimestampOmissionPolicy::none().with_data_type(DataType(3)).with_data_type(DataType(9)));
    EXPECT_TRUE(router::CompactTimestampOmissionPolicy::all().contains(DataType(1234)));
}

TEST(BindingOptions, SideOptionsForProfile) {
    using binding_options::relay_side_options_for_profile;
    using binding_options::router_side_options_for_profile;
    auto canonical = router_side_options_for_profile(true, SideTransportProfile::Canonical, 128, 7, 9);
    EXPECT_TRUE(canonical.reliable_enabled);
    EXPECT_FALSE(canonical.header_template_enabled);
    EXPECT_EQ(canonical.max_frame_bytes, 128u);
    EXPECT_EQ(canonical.compact_header_target_bytes, 0u);
    EXPECT_EQ(canonical.max_side_transport_templates, 9u);
    EXPECT_EQ(canonical.side_transport_profile, SideTransportProfile::Canonical);

    auto tmpl = router_side_options_for_profile(false, SideTransportProfile::Template, 0, 7, 64);
    EXPECT_TRUE(tmpl.header_template_enabled);
    EXPECT_EQ(tmpl.compact_header_target_bytes, 0u);

    auto v6 = router_side_options_for_profile(false, SideTransportProfile::Ipv6Like, 0, 0, 64);
    EXPECT_TRUE(v6.header_template_enabled);
    EXPECT_EQ(v6.compact_header_target_bytes, 40u);
    EXPECT_EQ(router_side_options_for_profile(false, SideTransportProfile::Ipv6Like, 0, 33, 64).compact_header_target_bytes,
              33u);

    auto v4 = relay_side_options_for_profile(false, SideTransportProfile::Ipv4Like, 0, 0, 64);
    EXPECT_TRUE(v4.header_template_enabled);
    EXPECT_TRUE(v4.omit_unchanged_compact_timestamps);
    EXPECT_EQ(v4.compact_header_target_bytes, 20u);
    EXPECT_EQ(v4.side_transport_profile, SideTransportProfile::Ipv4Like);
}

TEST(Fec, ParamsPresets) {
    EXPECT_TRUE(fec::FecParams::AUTO.is_auto());
    EXPECT_TRUE(fec::FecParams::AUTO.sends_repairs());
    EXPECT_FALSE(fec::FecParams::OFF.sends_repairs());
    EXPECT_FALSE(fec::FecParams::RADIO.is_auto());
    EXPECT_EQ(fec::FecParams{}, fec::FecParams::AUTO);
    auto p = fec::FecParams::make(3, 2, 100).with_adaptive(true).with_window(9);
    EXPECT_EQ(p.k, 3);
    EXPECT_EQ(p.r, 2);
    EXPECT_EQ(p.flush_ms, 100u);
    EXPECT_TRUE(p.adaptive);
    EXPECT_EQ(p.window, 9);
}

}  // namespace
