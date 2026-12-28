// `size_of::<T>()` of the Rust router types, for the byte accounting that
// upstream charges with Rust layouts (queue element caps, discovery and
// reliable-state charges, memory counters). Not an upstream file.
//
// C++ layouts differ from Rust's, and these sizes decide shared queue budget
// decisions that peers observe indirectly (which frames are admitted or
// evicted), so the router charges the Rust sizes, never `sizeof`.
//
// Measured with rustc 1.99.1 on upstream 6b8f12a by compile-time probes
// inside `src/router` (a scratch copy):
//   64-bit: aarch64-apple-darwin, default features (`std`) and
//           `--no-default-features --features embedded`;
//   32-bit: thumbv7em-none-eabihf, `--no-default-features --features embedded`;
//   each also with `compact-packet-store` and with `latest-value-egress`.
// Only the types whose size the router code reads are listed. 64-bit
// embedded builds (only ever a host compile check of the embedded
// configuration) use the 64-bit std values except where measured apart.
#pragma once

#include <cstddef>

namespace sedsnet::router::rust_size {

inline constexpr bool P64 = sizeof(void*) == 8;

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
inline constexpr bool CPS = true;
#else
inline constexpr bool CPS = false;
#endif
#if SEDSNET_FEATURE_STD
inline constexpr bool STD = true;
#else
inline constexpr bool STD = false;
#endif
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
inline constexpr bool LVE = true;
#else
inline constexpr bool LVE = false;
#endif

/// `size_of::<usize>()` / `size_of::<RouterSideId>()`.
inline constexpr size_t USIZE = P64 ? 8 : 4;
/// `size_of::<String>()`.
inline constexpr size_t STRING = 3 * USIZE;
/// `size_of::<DataType>()`, `size_of::<DataEndpoint>()`.
inline constexpr size_t DATA_TYPE = 4;
inline constexpr size_t DATA_ENDPOINT = 4;
/// `size_of::<crate::SharedBytes>()` (`Arc<[u8]>`, or `SmallPayload<0>`
/// under `compact-packet-store`).
inline constexpr size_t SHARED_BYTES = CPS ? (P64 ? 80 : 32) : (P64 ? 16 : 8);
/// `size_of::<Packet>()`.
inline constexpr size_t PACKET = P64 ? (CPS ? 168 : 160) : 120;
/// `size_of::<RouterItem>()`.
inline constexpr size_t ROUTER_ITEM = P64 ? (CPS ? 168 : 160) : 120;
/// `size_of::<RouterRxItem>()`.
inline constexpr size_t ROUTER_RX_ITEM = P64 ? (CPS ? 192 : 184) : 136;
/// `size_of::<RouterTxItem>()`.
inline constexpr size_t ROUTER_TX_ITEM = P64 ? (CPS ? 192 : 184) : 136;
/// `size_of::<TxQueued>()`.
inline constexpr size_t TX_QUEUED = P64 ? (CPS ? 216 : 208) : 160;
/// `size_of::<(TxQueued, usize)>()`.
inline constexpr size_t TX_QUEUED_USIZE = P64 ? (CPS ? 224 : 216) : 168;
/// `size_of::<TxClaim>()`, `size_of::<Option<TxClaim>>()`.
inline constexpr size_t TX_CLAIM = 8;
inline constexpr size_t OPTION_TX_CLAIM = 8;
/// `size_of::<(RouterTxItem, TxClaim)>()`.
inline constexpr size_t ROUTER_TX_ITEM_CLAIM = P64 ? (CPS ? 200 : 192) : 144;
/// `size_of::<QueuedDelivery>()`, `size_of::<ControlRxMode>()`.
inline constexpr size_t QUEUED_DELIVERY = 1;
inline constexpr size_t CONTROL_RX_MODE = 1;
/// `size_of::<DispatchContext>()`.
inline constexpr size_t DISPATCH_CONTEXT = LVE ? 40 : 32;
/// `size_of::<ReliableSent>()` and `size_of::<(u32, ReliableSent)>()`.
inline constexpr size_t RELIABLE_SENT = CPS ? (P64 ? 96 : 48) : (P64 ? 32 : 24);
inline constexpr size_t U32_RELIABLE_SENT = CPS ? (P64 ? 104 : 56) : (P64 ? 40 : 32);
/// `size_of::<ReliableRxState>()`.
inline constexpr size_t RELIABLE_RX_STATE = P64 ? 40 : 32;
/// `size_of::<((RouterSideId, u32), ReliableRxState)>()`.
inline constexpr size_t RELIABLE_RX_ENTRY = P64 ? 56 : 40;
/// `size_of::<(RouterSideId, u32)>()`.
inline constexpr size_t SIDE_U32 = P64 ? 16 : 8;
/// `size_of::<EndToEndReliableSent>()`.
inline constexpr size_t END_TO_END_RELIABLE_SENT = P64 ? (STD ? (CPS ? 232 : 224) : 208) : 160;
/// `size_of::<ManagedVariableSubscription>()`.
inline constexpr size_t MANAGED_VARIABLE_SUBSCRIPTION = 56;
/// `size_of::<ManagedVariableCacheEntry>()`.
inline constexpr size_t MANAGED_VARIABLE_CACHE_ENTRY = P64 ? (CPS ? 200 : 192) : 144;
/// `size_of::<LocalServicesState>()`.
inline constexpr size_t LOCAL_SERVICES_STATE = P64 ? (STD ? 200 : 184) : 92;
/// `size_of::<DiscoverySideState>()`.
inline constexpr size_t DISCOVERY_SIDE_STATE = P64 ? 128 : 72;
/// `size_of::<DiscoverySenderState>()`.
inline constexpr size_t DISCOVERY_SENDER_STATE = P64 ? 192 : 128;
/// `size_of::<AddressBookEntry>()`.
inline constexpr size_t ADDRESS_BOOK_ENTRY = P64 ? 56 : 48;
/// `size_of::<P2pStreamSession>()`.
inline constexpr size_t P2P_STREAM_SESSION = P64 ? 40 : 28;
/// `size_of::<PriorSessionLayout>()` (p2p_types.rs layout witness: equal to
/// `P2P_STREAM_SESSION` on every target, as upstream asserts).
inline constexpr size_t PRIOR_SESSION_LAYOUT = P64 ? 40 : 28;
static_assert(PRIOR_SESSION_LAYOUT == P2P_STREAM_SESSION);
/// `size_of::<ManagedItem>()` and `size_of::<PreparedManagedBatch>()`
/// (prepared_managed.rs, `std` only). The 32-bit values were measured on
/// arm-linux-androideabi (32-bit ARM with `std`); compact-packet-store does
/// not change them there.
inline constexpr size_t MANAGED_ITEM = P64 ? (CPS ? 280 : 272) : 184;
inline constexpr size_t PREPARED_MANAGED_BATCH = P64 ? 184 : 104;
/// `size_of::<FrozenRecipient>()`.
inline constexpr size_t FROZEN_RECIPIENT = P64 ? 64 : 56;
/// `size_of::<TypeRuntimeStatsInner>()`.
inline constexpr size_t TYPE_RUNTIME_STATS_INNER = P64 ? 48 : 40;
/// `size_of::<SideHeaderTemplate>()`.
inline constexpr size_t SIDE_HEADER_TEMPLATE = P64 ? 32 : 24;
/// `size_of::<crate::side_transport::SideTxProgress>()`.
inline constexpr size_t SIDE_TX_PROGRESS = (!P64 && LVE) ? 96 : 128;

/// `crate::peer_record::allocation_bytes::<T>()` for a Rust size: pointee +
/// `Box<T>` + four words of slack.
constexpr size_t allocation_bytes(size_t rust_size) { return rust_size + USIZE + 4 * USIZE; }

}  // namespace sedsnet::router::rust_size
