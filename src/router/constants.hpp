// The public side-transport constants of src/router.rs, in their own header
// so routing_config.hpp and binding_options.hpp can use them (and the
// router/side_transport.hpp profile types) without including the whole
// router; router.hpp re-exports them.
#pragma once

#include <cstddef>

#include "router/side_transport.hpp"

namespace sedsnet::router {

/// `IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES`.
inline constexpr size_t IPV4_LIKE_COMPACT_HEADER_TARGET_BYTES = 20;
/// `IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES`.
inline constexpr size_t IPV6_LIKE_COMPACT_HEADER_TARGET_BYTES = 40;
/// `DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT`.
inline constexpr size_t DEFAULT_SIDE_TRANSPORT_TEMPLATE_LIMIT = 64;

}  // namespace sedsnet::router
