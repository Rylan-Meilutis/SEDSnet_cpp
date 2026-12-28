// PARTIAL PORT: src/routing_config.rs — only the zstd decode capability
// (`set_zstd_decode_capable` / `zstd_decode_capable`, feature
// honest-codec-caps) is ported. Still missing: `SideOptions` (router/relay
// side options, `with_small_packet_transport`, link capability derivation),
// `RoutingRole` and every other item of routing_config.rs.
#pragma once

namespace sedsnet::routing_config {

#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
/// `set_zstd_decode_capable`: hosted builds start capable, embedded not.
void set_zstd_decode_capable(bool capable);
/// `zstd_decode_capable`.
bool zstd_decode_capable();
#endif

}  // namespace sedsnet::routing_config
