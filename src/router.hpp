// PARTIAL PORT: src/router.rs — only the side-transport constants
// (`IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES`,
// `IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES`,
// `DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT`) and the re-exports of
// router/side_transport.hpp are ported, for routing_config. Still missing:
// `Router` and every other item of router.rs and src/router/*.
// `RouterSideOptions` is `routing_config::SideOptions`.
#pragma once

#include <cstddef>

#include "router/side_transport.hpp"

namespace sedsnet::router {

inline constexpr size_t IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES = 20;
inline constexpr size_t IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES = 40;
inline constexpr size_t DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT = 64;

}  // namespace sedsnet::router
