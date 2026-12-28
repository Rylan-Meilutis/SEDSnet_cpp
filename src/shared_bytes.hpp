// Port of src/shared_bytes.rs: shared wire bytes. The optional arena keeps
// full-slice views pinned until exclusive queue parking. Default builds
// retain the original Arc representation.
//
// Naming in this port: the root-level `sedsnet::SharedBytes` (shared_slice.hpp)
// is always Rust's `Arc<[u8]>`, which the foundation modules use for packed
// frames and payloads. Upstream's own `crate::shared_bytes::SharedBytes` is
// `sedsnet::shared_bytes::SharedBytes` below: `Arc<[u8]>` by default and
// `SmallPayload<0>` (heap or arena-parked bytes) under
// `compact-packet-store`, exactly as upstream:
//
//     #[cfg(not(feature = "compact-packet-store"))]
//     pub type SharedBytes = alloc::sync::Arc<[u8]>;
//     #[cfg(feature = "compact-packet-store")]
//     pub type SharedBytes = crate::small_payload::SmallPayload<0>;
//
// The root-level helpers (`sedsnet::same_owner`, `equal_bytes`,
// `with_slice`) operate on `Arc<[u8]>`; the `shared_bytes::` ones on the
// arena-aware type (identical to the root ones in default builds).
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

/// `shared_bytes::same_owner` on `Arc<[u8]>`: storage-owner identity.
inline bool same_owner(const SharedBytes& left, const SharedBytes& right) { return left.ptr_eq(right); }

/// `shared_bytes::equal_bytes` on `Arc<[u8]>`: bounded sequential comparison.
Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right);

/// `shared_bytes::with_slice` on `Arc<[u8]>`: queue inspection without retaining a pin.
template <class F>
auto with_slice(const SharedBytes& bytes, F&& read) -> Result<decltype(read(std::span<const uint8_t>()))> {
    return read(bytes.span());
}

namespace shared_bytes {

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
/// Upstream `SharedBytes` with `compact-packet-store`.
using SharedBytes = SmallPayload<0>;

/// Queue inspection must not retain a full-slice pin after classification.
template <class F>
auto with_slice(const SharedBytes& bytes, F&& read) -> Result<decltype(read(std::span<const uint8_t>()))> {
    return bytes.with_slice(std::forward<F>(read));
}

/// Immutable storage-owner identity, without decoding/pinning bytes under Core.
bool same_owner(const SharedBytes& left, const SharedBytes& right);

/// Bounded sequential field reads avoid nested arena locks and persistent pins.
/// A hash match is never authority for merging two retained commands.
Result<bool> equal_bytes(const SharedBytes& left, const SharedBytes& right);
#else
/// Upstream `SharedBytes` in default builds: `Arc<[u8]>`.
using SharedBytes = sedsnet::SharedBytes;
using sedsnet::equal_bytes;
using sedsnet::same_owner;
using sedsnet::with_slice;
#endif

/// `convert`: between owned and arena-aware bytes using the destination
/// type (`T: Into<U>`): `Arc<[u8]>`, `Vec<u8>` and `SharedBytes`.
template <class U, class T>
U convert(T&& bytes) {
    using Src = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<Src, U>) {
        return std::forward<T>(bytes);
    } else if constexpr (std::is_same_v<Src, std::vector<uint8_t>>) {
        if constexpr (std::is_same_v<U, sedsnet::SharedBytes>) {
            return sedsnet::SharedBytes::from_vector(std::forward<T>(bytes));
        } else {
            return U::from_vector(std::forward<T>(bytes));
        }
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    else if constexpr (std::is_same_v<Src, sedsnet::SharedBytes> && std::is_same_v<U, SharedBytes>) {
        return SharedBytes::from_arc(std::forward<T>(bytes));
    } else if constexpr (std::is_same_v<Src, SharedBytes> && std::is_same_v<U, sedsnet::SharedBytes>) {
        return bytes.to_arc();
    }
#endif
    else {
        static_assert(std::is_same_v<Src, U>, "no conversion between these byte types");
    }
}

}  // namespace shared_bytes

}  // namespace sedsnet
