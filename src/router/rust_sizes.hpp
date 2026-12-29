// `size_of::<T>()` of the Rust router types, for the byte accounting that
// upstream charges with Rust layouts (queue element caps, discovery and
// reliable-state charges, memory counters). Not an upstream file.
//
// C++ layouts differ from Rust's, and these sizes decide shared queue budget
// decisions that peers observe indirectly (which frames are admitted or
// evicted), so the router charges the Rust sizes, never `sizeof`.
//
// Measured with rustc 1.99.1 on upstream 6b8f12a by compile-time probes
// inside the crate (a scratch copy):
//   64-bit: aarch64-apple-darwin, default features (`std`) and
//           `--no-default-features --features embedded`;
//   32-bit: thumbv7em-none-eabihf, `--no-default-features --features embedded`,
//           and arm-linux-androideabi, default features (32-bit ARM `std`);
//   each also with `compact-packet-store` and with `latest-value-egress`,
//   and the `Packet`-bearing types also at `MAX_STACK_PAYLOAD` = 1..300.
// Only the types whose size the router code reads are listed. Types that
// embed a `Packet` are its measured size plus a fixed tail, so they follow
// `MAX_STACK_PAYLOAD` like `packet::PACKET_STRUCT_BYTES` does. Targets with
// 4-byte `u64` alignment (i686) lay out differently and are not modelled.
#pragma once

#include <cstddef>

#include "packet.hpp"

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
/// `size_of::<crate::SharedBytes>()`: `Arc<[u8]>`, or `SmallPayload<0>`
/// (the size of `ParkedPayload`) under `compact-packet-store`.
inline constexpr size_t SHARED_BYTES = CPS ? sedsnet::rust_layout::small_payload_managed(0) : 2 * USIZE;
/// `size_of::<Packet>()` (= `size_of::<RouterItem>()`, which niches into it).
inline constexpr size_t PACKET = packet::PACKET_STRUCT_BYTES;
inline constexpr size_t ROUTER_ITEM = PACKET;
/// `size_of::<RouterRxItem>()`, `size_of::<RouterTxItem>()`.
inline constexpr size_t ROUTER_RX_ITEM = PACKET + (P64 ? 24 : 16);
inline constexpr size_t ROUTER_TX_ITEM = PACKET + (P64 ? 24 : 16);
/// `size_of::<TxQueued>()`.
inline constexpr size_t TX_QUEUED = PACKET + (P64 ? 48 : 40);
/// `size_of::<(TxQueued, usize)>()`.
inline constexpr size_t TX_QUEUED_USIZE = PACKET + (P64 ? 56 : 48);
/// `size_of::<TxClaim>()`, `size_of::<Option<TxClaim>>()`.
inline constexpr size_t TX_CLAIM = 8;
inline constexpr size_t OPTION_TX_CLAIM = 8;
/// `size_of::<(RouterTxItem, TxClaim)>()`.
inline constexpr size_t ROUTER_TX_ITEM_CLAIM = PACKET + (P64 ? 32 : 24);
/// `size_of::<QueuedDelivery>()`, `size_of::<ControlRxMode>()`.
inline constexpr size_t QUEUED_DELIVERY = 1;
inline constexpr size_t CONTROL_RX_MODE = 1;
/// `size_of::<DispatchContext>()`.
inline constexpr size_t DISPATCH_CONTEXT = LVE ? 40 : 32;
/// `size_of::<ReliableSent>()` and `size_of::<(u32, ReliableSent)>()`
/// (a `crate::SharedBytes` and 16 bytes of scalars on every target).
inline constexpr size_t RELIABLE_SENT = SHARED_BYTES + 16;
inline constexpr size_t U32_RELIABLE_SENT = RELIABLE_SENT + 8;
/// `size_of::<ReliableRxState>()`.
inline constexpr size_t RELIABLE_RX_STATE = P64 ? 40 : 32;
/// `size_of::<((RouterSideId, u32), ReliableRxState)>()`.
inline constexpr size_t RELIABLE_RX_ENTRY = P64 ? 56 : 40;
/// `size_of::<(RouterSideId, u32)>()`.
inline constexpr size_t SIDE_U32 = P64 ? 16 : 8;
/// `size_of::<EndToEndReliableSent>()`.
inline constexpr size_t END_TO_END_RELIABLE_SENT = PACKET + (P64 ? (STD ? 64 : 48) : (STD ? 48 : 40));
/// `size_of::<ManagedVariableSubscription>()`.
inline constexpr size_t MANAGED_VARIABLE_SUBSCRIPTION = 56;
/// `size_of::<ManagedVariableCacheEntry>()`.
inline constexpr size_t MANAGED_VARIABLE_CACHE_ENTRY = PACKET + (P64 ? 32 : 24);
/// `size_of::<LocalServicesState>()`.
inline constexpr size_t LOCAL_SERVICES_STATE = P64 ? (STD ? 200 : 184) : (STD ? 112 : 92);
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
/// (prepared_managed.rs, `std` only; 32-bit values from
/// arm-linux-androideabi).
inline constexpr size_t MANAGED_ITEM = PACKET + (P64 ? 112 : 64);
inline constexpr size_t PREPARED_MANAGED_BATCH = P64 ? 184 : 104;
/// `size_of::<FrozenRecipient>()`.
inline constexpr size_t FROZEN_RECIPIENT = P64 ? 64 : 56;
/// `size_of::<TypeRuntimeStatsInner>()`.
inline constexpr size_t TYPE_RUNTIME_STATS_INNER = P64 ? 48 : 40;
/// `size_of::<SideHeaderTemplate>()`.
inline constexpr size_t SIDE_HEADER_TEMPLATE = P64 ? 32 : 24;
/// `size_of::<crate::side_transport::SideTxProgress>()`.
inline constexpr size_t SIDE_TX_PROGRESS = (!P64 && LVE) ? 96 : 128;

// Measured values for the default `MAX_STACK_PAYLOAD` (64), so a layout
// rule that drifts from rustc fails to compile on the affected target.
static_assert(config::STACK_PAYLOAD_SIZE != 64 ||
              PACKET == (P64 ? ((CPS && STD) ? 168 : 160) : 120));
static_assert(config::STACK_PAYLOAD_SIZE != 64 || TX_QUEUED == (P64 ? ((CPS && STD) ? 216 : 208) : 160));
static_assert(SHARED_BYTES == (CPS ? (P64 ? (STD ? 80 : 64) : (STD ? 40 : 32)) : (P64 ? 16 : 8)));
static_assert(U32_RELIABLE_SENT == (CPS ? (P64 ? (STD ? 104 : 88) : (STD ? 64 : 56)) : (P64 ? 40 : 32)));

/// `crate::peer_record::allocation_bytes::<T>()` for a Rust size: pointee +
/// `Box<T>` + four words of slack.
constexpr size_t allocation_bytes(size_t rust_size) { return rust_size + USIZE + 4 * USIZE; }

}  // namespace sedsnet::router::rust_size
