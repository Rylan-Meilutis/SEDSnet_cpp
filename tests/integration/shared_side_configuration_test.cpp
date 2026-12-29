// Port of upstream tests/shared_side_configuration.rs: the legacy router and
// relay names are one side-configuration contract.
#include <gtest/gtest.h>

#include <type_traits>

#include "fec.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "routing_config.hpp"

namespace shared_side_configuration {

using namespace sedsnet;
using relay::RelaySideOptions;
using router::CompactTimestampOmissionPolicy;
using router::RouterSideOptions;
using router::SideTransportProfile;
using routing_config::SideOptions;

// Rust's `let router: RouterSideOptions = relay;` compiles only because the
// three names are one type.
static_assert(std::is_same_v<RelaySideOptions, SideOptions>);
static_assert(std::is_same_v<RouterSideOptions, SideOptions>);

TEST(SharedSideConfiguration, LegacySideConfigurationNamesAreInterchangeableWithoutTranslation) {
    // Exercise an exhaustive legacy struct literal, not only Default: removing or
    // renaming a field would break existing applications even if presets worked.
    RelaySideOptions relay;
    relay.reliable_enabled = true;
    relay.link_local_enabled = true;
    relay.ingress_enabled = false;
    relay.egress_enabled = true;
    relay.header_template_enabled = true;
    relay.max_frame_bytes = 64;
    relay.compact_header_target_bytes = 40;
    relay.max_side_transport_templates = 3;
    relay.omit_unchanged_compact_timestamps = true;
    relay.compact_timestamp_omission_types = CompactTimestampOmissionPolicy::none();
    relay.side_transport_profile = SideTransportProfile::Ipv6Like;
    relay.compact_bundle = false;
    relay.point_to_point = true;
#if SEDSNET_FEATURE_FEC
    relay.fec = fec::FecParams::OFF;
#endif
    RouterSideOptions router = relay;
    router.egress_enabled = false;
    const SideOptions shared = router;
    EXPECT_TRUE(!shared.ingress_enabled && !shared.egress_enabled);
    EXPECT_TRUE(shared.reliable_enabled && shared.link_local_enabled);
    EXPECT_EQ(shared.max_frame_bytes, 64u);
    EXPECT_EQ(shared.max_side_transport_templates, 3u);
    EXPECT_EQ(shared.effective_transport_profile(), SideTransportProfile::Ipv6Like);
}

TEST(SharedSideConfiguration, SharedPresetsKeepSmallLinkAndDefaultReliabilityContracts) {
    const SideOptions defaults{};
    EXPECT_FALSE(defaults.reliable_enabled);
    EXPECT_TRUE(defaults.ingress_enabled && defaults.egress_enabled);
    EXPECT_EQ(defaults.effective_transport_profile(), SideTransportProfile::Canonical);
    const RelaySideOptions small = RelaySideOptions{}.with_small_packet_transport(64);
    EXPECT_FALSE(small.reliable_enabled);
    EXPECT_EQ(small.max_frame_bytes, 64u);
    EXPECT_EQ(small.effective_transport_profile(), SideTransportProfile::Ipv6Like);
    const RouterSideOptions ipv4 = small.with_ipv4_like_compact_header_target();
    EXPECT_TRUE(ipv4.omit_unchanged_compact_timestamps);
    EXPECT_EQ(ipv4.max_frame_bytes, 64u);
    EXPECT_EQ(ipv4.effective_transport_profile(), SideTransportProfile::Ipv4Like);
}

}  // namespace shared_side_configuration
