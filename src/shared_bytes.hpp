// Port of src/shared_bytes.rs: shared wire bytes. The optional arena keeps
// full-slice views pinned until exclusive queue parking. Default builds
// retain the original Arc representation.
//
//     #[cfg(not(feature = "compact-packet-store"))]
//     pub type SharedBytes = alloc::sync::Arc<[u8]>;
//     #[cfg(feature = "compact-packet-store")]
//     pub type SharedBytes = crate::small_payload::SmallPayload<0>;
//
// Upstream's lib.rs re-exports it (`pub use shared_bytes::SharedBytes`), so
// `crate::SharedBytes` everywhere is this arena-aware type. Here it is
// `sedsnet::SharedBytes`, also reachable as `sedsnet::shared_bytes::SharedBytes`.
// Where upstream writes an explicit `Arc<[u8]>` the port writes
// `SharedSlice<uint8_t>` (shared_slice.hpp); the two are the same type in
// default builds and distinct under `compact-packet-store`.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "error.hpp"
#include "shared_slice.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "small_payload.hpp"
#endif

namespace sedsnet {

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
/// `crate::SharedBytes` with `compact-packet-store`: heap or arena-parked bytes.
using SharedBytes = SmallPayload<0>;
#else
/// `crate::SharedBytes` in default builds: `Arc<[u8]>`.
using SharedBytes = SharedSlice<uint8_t>;
#endif

namespace shared_bytes {

using sedsnet::SharedBytes;

/// `convert`: between owned and arena-aware bytes using the destination
/// type (`T: Into<U>`): `Arc<[u8]>`, `Vec<u8>` and `SharedBytes`.
template <class U, class T>
U convert(T&& bytes) {
    using Src = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<Src, U>) {
        return std::forward<T>(bytes);
    } else if constexpr (std::is_same_v<Src, std::vector<uint8_t>>) {
        return U::from_vector(std::forward<T>(bytes));
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    else if constexpr (std::is_same_v<Src, SharedSlice<uint8_t>> && std::is_same_v<U, SharedBytes>) {
        return SharedBytes::from_arc(std::forward<T>(bytes));
    } else if constexpr (std::is_same_v<Src, SharedBytes> && std::is_same_v<U, SharedSlice<uint8_t>>) {
        return bytes.to_arc();
    }
#endif
    else {
        static_assert(std::is_same_v<Src, U>, "no conversion between these byte types");
    }
}

/// Queue inspection must not retain a full-slice pin after classification.
template <class F>
auto with_slice(const SharedBytes& bytes, F&& read) -> Result<decltype(read(std::span<const uint8_t>()))> {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    return bytes.with_slice(std::forward<F>(read));
#else
    return read(bytes.span());
#endif
}

/// Immutable storage-owner identity, without decoding/pinning bytes under Core.
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
bool same_owner(const SharedBytes& left, const SharedBytes& right);
#else
inline bool same_owner(const SharedBytes& left, const SharedBytes& right) { return left.ptr_eq(right); }
#endif

/// Bounded sequential field reads avoid nested arena locks and persistent pins.
/// A hash match is never authority for merging two retained commands.
Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right);

}  // namespace shared_bytes

}  // namespace sedsnet
