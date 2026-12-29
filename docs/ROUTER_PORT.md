# Router port (src/router.rs + src/router/**)

This is the working plan for porting upstream's router (sedsnet 11.0.0,
commit `6b8f12a`; about 25k non-test lines in ~80 files) in parallel. Read
docs/PORTING.md first; this file adds the router-specific map and
conventions. Upstream is the specification.

## State of the skeleton

- **Every type** defined in src/router.rs and src/router/**.rs (non-test)
  is ported with its exact field set, field order, defaults and feature
  gates, in the header that mirrors its upstream file (table below).
- **Every method** of `impl Router`, `impl RouterInner` and of every other
  router type is declared, with the upstream gates. `Router` methods are in
  `src/router.hpp`, `RouterInner` methods in `src/router/state.hpp`, each
  group headed `// ---- router/<file>.rs ----`. Other types declare their
  methods in their own header, also headed by the upstream file.
- **Implemented** (bodies complete and faithful): router.rs's own non-test
  code, config.rs, construct.rs, state.rs, state_memory.rs, state_queues.rs,
  state_fairness.rs, services_state.rs, reliable_state.rs,
  discovery_state.rs, p2p_types.rs, queue_items.rs.
- **Stubs**: every other upstream router file has `src/router/<file>.cpp`
  with only `#include "router.hpp"` and
  `// TODO(router-port): implement methods from router/<file>.rs`.
- The static library builds without warnings in the host build, the
  embedded build (`-DSEDSNET_EMBEDDED_BUILD=ON -DSEDSNET_BATCH_ZSTD=ON
  -DSEDSNET_COMPACT_BUNDLE=ON`), a host build with `LATEST_VALUE_EGRESS`,
  `COMPACT_PACKET_STORE` and `BATCH_ZSTD`, and an embedded build with
  `FAIR_ADMISSION`, `LATEST_VALUE_EGRESS`, `FEC_DECODE_XOR` and
  `PATH_ESTIMATION`; the implemented files also compile cleanly with
  arm-none-eabi-g++ (Cortex-M4, `-fno-exceptions -fno-rtti`) and host GCC.
  Undefined members are expected until the TODO files are filled in; no
  unit test links the router yet.

## File map

Columns: upstream file; the C++ file its method bodies go in; the header
holding its types (`—`: the file defines no types, only `impl` blocks);
then how many functions it defines, by owner (`Router`, `RouterInner`,
other router types, free functions). Counts are upstream `fn` items outside
`#[cfg(test)]`: `#[cfg]` alternatives of one function count separately,
trait impls (`Default`, `Drop`, `Deref`, `PartialEq`, `ByteCost`, ...) are
counted (they become constructors, destructors, accessors or operators),
`Debug::fmt` impls are not (no Debug formatting in the port). "Gate" is the
upstream module gate (`mod x` under `#[cfg(feature = ...)]`): wrap the whole
.cpp body in it.

| upstream | C++ bodies | C++ types | Router | RouterInner | other | free | total | gate | status |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| `router.rs` | `src/router.cpp` | `src/router.hpp` | 0 | 0 | 0 | 5 | 5 |  | **implemented** |
| `router/addressing.rs` | `src/router/addressing.cpp` | — | 23 | 0 | 0 | 0 | 23 |  | TODO |
| `router/admission.rs` | `src/router/admission.cpp` | `src/router/admission.hpp` | 0 | 0 | 8 | 3 | 11 |  | TODO |
| `router/batch_tx.rs` | `src/router/batch_tx.cpp` | `src/router/batch_tx.hpp` | 13 | 0 | 2 | 6 | 21 | batch-delta | TODO |
| `router/bound_control.rs` | `src/router/bound_control.cpp` | `src/router/bound_control.hpp` | 7 | 0 | 0 | 1 | 8 |  | TODO |
| `router/completion.rs` | `src/router/completion.cpp` | `src/router/completion.hpp` | 7 | 0 | 11 | 5 | 23 | std | TODO |
| `router/config.rs` | `src/router/config.cpp` | `src/router/config.hpp` | 0 | 0 | 32 | 0 | 32 |  | **implemented** |
| `router/construct.rs` | `src/router/construct.cpp` | — | 2 | 0 | 0 | 0 | 2 |  | **implemented** |
| `router/discovery_announce.rs` | `src/router/discovery_announce.cpp` | — | 5 | 0 | 0 | 0 | 5 |  | TODO |
| `router/discovery_keepalive.rs` | `src/router/discovery_keepalive.cpp` | — | 6 | 0 | 0 | 0 | 6 |  | TODO |
| `router/discovery_learn.rs` | `src/router/discovery_learn.cpp` | — | 1 | 0 | 0 | 0 | 1 |  | TODO |
| `router/discovery_snapshot.rs` | `src/router/discovery_snapshot.cpp` | — | 3 | 0 | 0 | 0 | 3 |  | TODO |
| `router/discovery_state.rs` | `src/router/discovery_state.cpp` | `src/router/discovery_state.hpp` | 0 | 0 | 16 | 2 | 18 |  | **implemented** |
| `router/discovery_topology.rs` | `src/router/discovery_topology.cpp` | — | 24 | 0 | 0 | 0 | 24 |  | TODO |
| `router/e2e_ack.rs` | `src/router/e2e_ack.cpp` | — | 15 | 0 | 0 | 0 | 15 |  | TODO |
| `router/e2e_backpressure.rs` | `src/router/e2e_backpressure.cpp` | `src/router/e2e_backpressure.hpp` | 6 | 0 | 2 | 0 | 8 |  | TODO |
| `router/e2e_destinations.rs` | `src/router/e2e_destinations.cpp` | — | 7 | 0 | 0 | 0 | 7 |  | TODO |
| `router/fec_side.rs` | `src/router/fec_side.cpp` | `src/router/fec_side.hpp` | 33 | 0 | 7 | 4 | 44 |  | TODO |
| `router/forwarded_receipts.rs` | `src/router/forwarded_receipts.cpp` | — | 8 | 0 | 0 | 0 | 8 |  | TODO |
| `router/handlers.rs` | `src/router/handlers.cpp` | `src/router/handlers.hpp` | 0 | 0 | 18 | 1 | 19 |  | TODO |
| `router/hop_offer.rs` | `src/router/hop_offer.cpp` | — | 6 | 0 | 0 | 0 | 6 |  | TODO |
| `router/ingress.rs` | `src/router/ingress.cpp` | — | 14 | 0 | 0 | 0 | 14 |  | TODO |
| `router/internal_packets.rs` | `src/router/internal_packets.cpp` | — | 2 | 0 | 0 | 0 | 2 |  | TODO |
| `router/isr_queue.rs` | `src/router/isr_queue.cpp` | `src/router/isr_queue.hpp` | 0 | 0 | 9 | 0 | 9 |  | TODO |
| `router/item_routing.rs` | `src/router/item_routing.cpp` | — | 32 | 0 | 0 | 0 | 32 |  | TODO |
| `router/latest.rs` | `src/router/latest.cpp` | `src/router/latest.hpp` | 2 | 11 | 5 | 3 | 21 | latest-value-egress | TODO |
| `router/local_ordered.rs` | `src/router/local_ordered.cpp` | `src/router/local_ordered.hpp` | 10 | 4 | 2 | 0 | 16 |  | TODO |
| `router/logging.rs` | `src/router/logging.cpp` | `src/router/logging.hpp` | 0 | 0 | 0 | 5 | 5 |  | TODO |
| `router/memory_stats.rs` | `src/router/memory_stats.cpp` | — | 14 | 0 | 0 | 0 | 14 |  | TODO |
| `router/network_time.rs` | `src/router/network_time.cpp` | — | 26 | 0 | 0 | 0 | 26 |  | TODO |
| `router/network_variables.rs` | `src/router/network_variables.cpp` | — | 13 | 0 | 0 | 0 | 13 |  | TODO |
| `router/p2p.rs` | `src/router/p2p.cpp` | — | 10 | 0 | 0 | 0 | 10 |  | TODO |
| `router/p2p_api.rs` | `src/router/p2p_api.cpp` | — | 30 | 0 | 0 | 0 | 30 |  | TODO |
| `router/p2p_types.rs` | `src/router/p2p_types.cpp` | `src/router/p2p_types.hpp` | 0 | 0 | 2 | 0 | 2 |  | **implemented** |
| `router/plain_tx.rs` | `src/router/plain_tx.cpp` | — | 5 | 0 | 0 | 0 | 5 |  | TODO |
| `router/prepared_managed.rs` | `src/router/prepared_managed.cpp` | `src/router/prepared_managed.hpp` | 4 | 0 | 1 | 0 | 5 | std | TODO |
| `router/prepared_p2p.rs` | `src/router/prepared_p2p.cpp` | `src/router/prepared_p2p.hpp` | 6 | 2 | 0 | 0 | 8 | std | TODO |
| `router/prepared_queue.rs` | `src/router/prepared_queue.cpp` | `src/router/prepared_queue.hpp` | 3 | 0 | 1 | 0 | 4 | std | TODO |
| `router/prepared_queue/accounting.rs` | `src/router/prepared_queue/accounting.cpp` | — | 0 | 5 | 0 | 0 | 5 | std | TODO |
| `router/public_io.rs` | `src/router/public_io.cpp` | — | 23 | 0 | 0 | 0 | 23 |  | TODO |
| `router/queue_items.rs` | `src/router/queue_items.cpp` | `src/router/queue_items.hpp` | 0 | 0 | 25 | 0 | 25 |  | **implemented** |
| `router/queue_processing.rs` | `src/router/queue_processing.cpp` | — | 21 | 0 | 0 | 0 | 21 |  | TODO |
| `router/receipts.rs` | `src/router/receipts.cpp` | — | 9 | 0 | 0 | 0 | 9 |  | TODO |
| `router/reliable_state.rs` | `src/router/reliable_state.cpp` | `src/router/reliable_state.hpp` | 0 | 0 | 8 | 0 | 8 |  | **implemented** |
| `router/reliable_timeouts.rs` | `src/router/reliable_timeouts.cpp` | — | 3 | 0 | 0 | 0 | 3 |  | TODO |
| `router/reliable_tx.rs` | `src/router/reliable_tx.cpp` | — | 14 | 0 | 0 | 0 | 14 |  | TODO |
| `router/replay_window.rs` | `src/router/replay_window.cpp` | `src/router/replay_window.hpp` | 0 | 0 | 9 | 4 | 13 |  | TODO |
| `router/route_plan.rs` | `src/router/route_plan.cpp` | `src/router/route_plan.hpp` | 8 | 0 | 10 | 0 | 18 |  | TODO |
| `router/route_selection.rs` | `src/router/route_selection.cpp` | `src/router/route_selection.hpp` | 19 | 0 | 1 | 0 | 20 |  | TODO |
| `router/routing_api.rs` | `src/router/routing_api.cpp` | — | 19 | 0 | 0 | 0 | 19 |  | TODO |
| `router/rx_dispatch.rs` | `src/router/rx_dispatch.cpp` | — | 3 | 0 | 0 | 0 | 3 |  | TODO |
| `router/rx_item.rs` | `src/router/rx_item.cpp` | — | 2 | 0 | 0 | 0 | 2 |  | TODO |
| `router/rx_queue.rs` | `src/router/rx_queue.cpp` | — | 22 | 0 | 0 | 0 | 22 |  | TODO |
| `router/schema_sync.rs` | `src/router/schema_sync.cpp` | — | 9 | 0 | 0 | 0 | 9 |  | TODO |
| `router/services_state.rs` | `src/router/services_state.cpp` | `src/router/services_state.hpp` | 0 | 0 | 13 | 0 | 13 |  | **implemented** |
| `router/side_events.rs` | `src/router/side_events.cpp` | — | 18 | 0 | 0 | 0 | 18 |  | TODO |
| `router/side_frames.rs` | `src/router/side_frames.cpp` | — | 13 | 0 | 0 | 0 | 13 |  | TODO |
| `router/side_rx_decode.rs` | `src/router/side_rx_decode.cpp` | — | 4 | 0 | 0 | 0 | 4 |  | TODO |
| `router/side_stats.rs` | `src/router/side_stats.cpp` | `src/router/side_stats.hpp` | 2 | 0 | 34 | 1 | 37 |  | TODO |
| `router/side_transport.rs` | `src/router/side_transport.cpp` | `src/router/side_transport.hpp` | 0 | 0 | 16 | 0 | 16 |  | TODO |
| `router/side_tx.rs` | `src/router/side_tx.cpp` | — | 7 | 0 | 0 | 0 | 7 |  | TODO |
| `router/sides.rs` | `src/router/sides.cpp` | — | 13 | 0 | 0 | 0 | 13 |  | TODO |
| `router/state.rs` | `src/router/state.cpp` | `src/router/state.hpp` | 0 | 3 | 2 | 1 | 6 |  | **implemented** |
| `router/state_fairness.rs` | `src/router/state_fairness.cpp` | — | 0 | 38 | 0 | 0 | 38 |  | **implemented** |
| `router/state_memory.rs` | `src/router/state_memory.cpp` | — | 0 | 23 | 0 | 0 | 23 |  | **implemented** |
| `router/state_queues.rs` | `src/router/state_queues.cpp` | — | 0 | 16 | 0 | 0 | 16 |  | **implemented** |
| `router/stats.rs` | `src/router/stats.cpp` | — | 7 | 0 | 0 | 0 | 7 |  | TODO |
| `router/targeted_packet.rs` | `src/router/targeted_packet.cpp` | `src/router/targeted_packet.hpp` | 1 | 0 | 11 | 0 | 12 |  | TODO |
| `router/timesync_service.rs` | `src/router/timesync_service.cpp` | `src/router/timesync_service.hpp` | 14 | 0 | 1 | 0 | 15 |  | TODO |
| `router/timesync_v2.rs` | `src/router/timesync_v2.cpp` | `src/router/timesync_v2.hpp` | 0 | 0 | 31 | 3 | 34 | timesync | TODO |
| `router/timesync_v2/epoch_status.rs` | `src/router/timesync_v2/epoch_status.cpp` | — | 18 | 0 | 0 | 0 | 18 | timesync | TODO |
| `router/timesync_v2/exchange.rs` | `src/router/timesync_v2/exchange.cpp` | — | 9 | 0 | 0 | 0 | 9 | timesync | TODO |
| `router/timesync_v2/follow.rs` | `src/router/timesync_v2/follow.cpp` | — | 9 | 0 | 0 | 0 | 9 | timesync | TODO |
| `router/timesync_v2/stamps.rs` | `src/router/timesync_v2/stamps.cpp` | — | 10 | 0 | 0 | 0 | 10 | timesync | TODO |
| `router/tx_dispatch.rs` | `src/router/tx_dispatch.cpp` | — | 22 | 0 | 0 | 0 | 22 |  | TODO |
| `router/tx_retry.rs` | `src/router/tx_retry.cpp` | — | 1 | 0 | 0 | 0 | 1 |  | TODO |
| **total** | | | 637 | 102 | 277 | 44 | 1060 | | |
| **still TODO** | | | 635 | 22 | 179 | 36 | 872 | | |


Header-only items (complete, no .cpp work): `router/common.hpp` (shared
vocabulary, not an upstream file), `router/constants.hpp` (router.rs's
three public side-transport constants, split out so routing_config.hpp can
use them), `router/rust_sizes.hpp` (Rust layout sizes, see below),
`router/bound_control.hpp` (its two constants and the `const fn`
`is_bound_network_control`), `Tracked<T>`, the `DiscoveryRoutes`
accessors and its generic `touch`, `Router::endpoint_overlap_count`,
`CompactTimestampOmissionPolicy`, `DispatchContext`, `ManagedTypes::filter_bit`
and the small inline accessors written next to their fields.

Test-only upstream files get no .cpp: `router/hop_timeout_causal_tests.rs`,
`router/topology_binding_tests.rs`, `router/published_p2p_tuple_causal.rs`,
`router/latest/tests*.rs`, `router/prepared_managed/tests.rs`,
`router/prepared_p2p/tests*.rs`, `router/prepared_queue/tests.rs` (see
"Upstream tests").

## Conventions

### Where code goes

- Include `"router.hpp"` and nothing else from `src/router/`: the router
  type headers refer to each other and are not self-sufficient; router.hpp
  includes them in the one order that compiles.
- Inside `src/router/`, quote includes resolve against the directory
  first, so `"config.hpp"` and `"side_transport.hpp"` would pick up the
  router's own files. Write `"../config.hpp"` / `"../side_transport.hpp"`
  for the root modules there (and `"router/config.hpp"` for the router's).
- `router/side_transport.hpp` has two include guards instead of
  `#pragma once`: routing_config.hpp includes it for the profile types,
  and router.hpp includes it again after defining `SEDSNET_ROUTER_TYPES` to
  get `SideTransportState`.
- A method from upstream `src/router/<f>.rs` is defined in
  `src/router/<f>.cpp`, whatever class it belongs to. Private helpers you
  need: declare them in the same declaration group (keep the group's
  upstream gate) or make them file-local in your .cpp.
- Generic upstream methods are member templates and need their body where
  the callers can see it: either define them in the type's header (below
  its class) or define them in the .cpp with explicit instantiations for
  the types used. These are `Router::fec_side_locked`,
  `Router::run_side_chunk_transfer`, `Router::decode_required_schema`,
  `Router::log` / `log_queue` / `log_ts` / `log_queue_ts` / `log_dispatch`,
  `with_view` (latest.rs), `encode_slice_le` and `log_raw_with_origin`
  (logging.rs). `DiscoveryRoutes::touch` and
  `Router::endpoint_overlap_count` are already defined.

### Signatures and naming

- Rust item names are kept. `&self` methods are `const` members, `&mut
  self` methods non-const, associated functions `static`, by-value `self`
  methods `&&`-qualified (`into_packet() &&`).
- `new` is a C++ keyword: `Type::new(..)` is a constructor where the type
  has no default state (`IsrRxQueue`, `EpochState`, `TimeSyncRuntime`,
  `ActiveRoutingConfig`, `Router`), else `static Type make(..)` (as in the
  rest of the port).
- When a Rust field and method share a name, the field keeps the name and
  the method gets `_value` (`TimeSyncV2::sub_minimum_rejects_value()`,
  `last_round_trip_ms_value()`, `EpochState::last_step_value()`), except
  `Router::sender`: the public `sender()` keeps its name and the field is
  `sender_`. `RouterConfig`'s private fields carry a `_` suffix because
  their accessors use the Rust names.
- Rust by-value builders (`RouterConfig::with_x(mut self) -> Self`) are
  `const` members returning the modified copy.
- Keyword clashes in parameters: `explicit` -> `explicit_request`,
  `protected` -> `protected_bytes`, `auto` field -> `auto_`.

### Type mapping (router additions to PORTING.md)

| Rust | C++ |
| --- | --- |
| `RouterSideId` | `size_t` (router/common.hpp) |
| `crate::SharedBytes` | `SharedBytes` (`router::SharedBytes` = `sedsnet::SharedBytes`, arena-aware under `compact-packet-store`) |
| `Arc<[u8]>` | `sedsnet::SharedSlice<uint8_t>` (written fully qualified inside the router) |
| `Arc<str>` | `SharedStr`; `Arc<[T]>` -> `SharedSlice<T>` |
| `OrdMap`, `RouterMap`, `OrdSet` | `OrdMap`, `OrdSet` (src/small_map.hpp): `std::map` / `std::set` on hosted builds, upstream's sorted-vector `SmallMap` / `SmallSet` on embedded no-std builds (same order; inserting or erasing invalidates references into the table, as with upstream's `Vec`) |
| `VecDeque<T>` | `sedsnet::VecDeque<T>` (vec_deque.hpp, fallible reserve, same as the queues) |
| `Option<&T>` / `Option<&mut T>` | `const T*` / `T*` |
| `Option<NonZeroUsize>` | `std::optional<size_t>` holding the non-zero value |
| `Box<T>` | `std::unique_ptr<T>`; `router::Box<T>` (deep-copying, compared by pointee) for boxed fields of `#[derive(Clone)]` types; `peer_record::PeerMap<T>` for `OrdMap<String, Box<T>>` |
| `Arc<T>` (shared state) | `std::shared_ptr<T>`; `Weak<T>` -> `std::weak_ptr<T>` |
| `Arc<AtomicU32>` etc. | `std::shared_ptr<std::atomic<uint32_t>>` |
| enum with payloads | struct holding a `std::variant` of one struct per variant, plus factory functions named like the variants (`RouterTxItem::ToSide{...}`, `RouterItem::from_packet`, `AddressAssignmentMode::Static(a)`) and `as_x()` accessors returning pointers |
| `Result<T, E>` with `E` not `TelemetryError` | `router::Expected<T, E>` (`Expected<void, E>` for `Result<(), E>`) |
| `Result<((), usize), (TelemetryError, usize)>` | `Expected<size_t, std::pair<TelemetryError, size_t>>` |
| tuples, `[T; N]` | `std::pair` / `std::tuple`, `std::array` |
| `TelemetryResult<&T>` | `Result<const T*>` |
| struct borrowing `&'a Router` / `&'a [T]` | `const Router*` / `std::span` fields |
| `Cell<..>` / `UnsafeCell<..>` inside a `&self` type | `mutable` member |

### Closures and callbacks

- Borrowed callables (`&dyn Fn(A) -> R`, `&mut dyn FnMut`, `impl FnMut`,
  `impl FnOnce`, non-`'static` `F: FnMut`) are `DynFnMut<R(A...)>`
  (dyn_fn.hpp): non-owning, no allocation, no RTTI. Pass a lambda; it must
  outlive the call (it does when passed as a temporary argument).
- Stored callables (`Arc<dyn Fn(..) + Send + Sync>`, `F: Fn + Send + Sync +
  'static` parameters that the router keeps) are `ArcFn<R(A...)>`
  (dyn_fn.hpp): shared, reference-counted, copy = `Arc::clone`, `ptr_eq` =
  `Arc::ptr_eq`. Endpoint and side handlers (`EndpointHandlerFn`,
  `RouterTxHandlerFn`), address-change, network-variable, P2P port/stream
  handlers all use it. A handler that compares owners (`same_hop_side_owner`,
  `same_control_side_owner`) compares with `ptr_eq` on the variant's
  `ArcFn`.
- `trait Clock` is the abstract class `Clock` (virtual `now_ms`, default
  `now_ns` = `now_ms * 1_000_000` saturating). `impl<T: Fn() -> u64> Clock
  for T` is `FnClock<F>` / `make_fn_clock(f)`; `StdMonotonicClock` (std) is
  in handlers.hpp. `Box<dyn Clock>` is `std::unique_ptr<Clock>`, `Arc<dyn
  Clock>` is `std::shared_ptr<Clock>`.

### Ownership and sharing

- Upstream owners hold `Arc<Router>` (C API `SedsRouter { inner:
  Arc<Router> }`); here `std::shared_ptr<Router>`. `Router` is neither
  copyable nor movable (mutexes, atomics): `Router(RouterConfig,
  std::unique_ptr<Clock>)` builds it in place (that is `new_with_clock`),
  `Router::make(cfg)` (std; `Router::new`) and `Router::new_with_clock`
  return `std::shared_ptr<Router>`.
- RAII guards that upstream drops (`ReliableLocalAdmissionGuard`,
  `QueuedTxActivityGuard`, `FecReplayGuard`, `ParentLease`, `ChildUnwind`,
  `ClaimUnwind`, `LocalGroupUnwind`, `IsrRxQueueGuard`, `IntentGuard`) are
  move-only; moving disarms the source (its pointer becomes null and its
  destructor does nothing), which reproduces Rust's destructive move. Never
  copy-construct a guard; return them by value or in `std::optional`.
- Interior mutability: `Router` methods are `const` and mutate through its
  `RouterMutex` members and `mutable std::atomic` members, using upstream's
  memory orderings. Router fields are public so helper types and
  `RouterInner` code reach them as upstream's module-private fields.

### Locking model

- Each upstream mutex is a `lock::RouterMutex<T>` (lock.hpp) with the same
  contents: `Router::state` (`RouterInner`), `Router::sender_`,
  `Router::retry_trackers` (std), `Router::timesync` (boxed, local roles
  only), `HeardStamp::inner`, and `TrackerInner::ledger` (completion.rs).
  `lock()` returns a guard (`*guard`, `guard->field`, `guard.get()`);
  `try_lock()` exists on std builds only (upstream's `try_*` APIs return
  `CoreBusy`/`Busy` when it fails).
- On embedded builds `RouterMutex` is the application's global
  `telemetry_lock`/`telemetry_unlock` (as upstream), so lock nesting must be
  exactly upstream's: take the same locks in the same order, and never hold
  a guard across a user callback (side TX handler, endpoint handler,
  network-variable, address-change or P2P handler) unless upstream does.
  Release by ending the guard's scope where upstream drops it (upstream
  often scopes `{ let mut st = self.state.lock(); ... }` explicitly; keep
  those scopes).
- Reentry gates: no-std builds use `Router::side_tx_gate`
  (`ReentryGate::try_enter()` -> `std::optional<ReentryGate::Guard>`); std
  builds use the per-side `SideTransportState::tx_callback_gate`
  (`std::shared_ptr<ReentryGate>`, freshly allocated by the default
  constructor like upstream's `Default`) with `Router::side_tx_activity`
  (`SideTxActivity::try_enter(gate)` -> `ActiveSideTxGuard`).
  `SideTxAdmission` holds that guard for one offer.
- `Tracked<T>` (admission.rs) and `DiscoveryRoutes` (route_plan.rs) model
  upstream's `Deref`/`DerefMut` with explicit `get()` (read, no effect) and
  `get_mut()` (advances the generation; `DiscoveryRoutes` also drops its
  cached charge). There is deliberately no `operator->`: use `get()` for
  every read so a read never invalidates cached route plans, and `get_mut()`
  exactly where upstream takes `&mut` (including `for .. in &mut
  st.discovery_routes`). `DiscoveryRoutes::find(side)` is the read-only
  `get(&side)`; `touch(side, f)` is the liveness-only update.

### Memory accounting and sizes

- Upstream charges queue and metadata budgets with `size_of::<T>()` of Rust
  types; peers observe those decisions (what is admitted or evicted). The
  router therefore uses `router::rust_size::*` (router/rust_sizes.hpp),
  measured with rustc on 64-bit (aarch64, std and embedded features) and
  32-bit ARM (thumbv7em embedded, arm-linux-androideabi std), with
  `compact-packet-store` and `latest-value-egress` variants, never `sizeof`
  of the C++ type. `std` and embedded differ on some types even at the same
  pointer width, and types embedding a `Packet` follow `MAX_STACK_PAYLOAD`
  (`packet::PACKET_STRUCT_BYTES`, from the enum layout rules in
  small_payload.hpp `rust_layout`). Add a constant there (measured, for
  every pointer width and feature set that changes it) when your file
  needs another size.
- `queue::RustSizeOf` is specialized for `RouterRxItem` and `TxQueued`
  (queue element caps). `peer_record::try_box` and `allocation_bytes<T>()`
  charge `T::RUST_SIZE`, which every boxed record class declares
  (`DiscoverySenderState`, `AddressBookEntry`, `RemoteTimeSyncSource`,
  `TimeSyncSource`, `NetworkTimeSourceState`); a type without one fails to
  compile. Router accounting code uses `rust_size::allocation_bytes(n)`.
- `size_of` of primitives (`u64`, `u8`, `bool`) is the same in C++ and is
  written with `sizeof`.

### Other rules

- Panics (`assert!`, `expect`, `unreachable!`) call `SEDSNET_PANIC("<upstream
  message>")` (src/platform.hpp): on bare metal that reports through
  `telemetry_panic_hook` and halts, as upstream's panic handler does; hosted
  builds print the message and abort. Never call `std::abort()` directly.
  `debug_assert!` is omitted.
- Feature gates: `#[cfg(feature = "x-y")]` -> `#if SEDSNET_FEATURE_X_Y`;
  `cfg(sedsnet_fec_rx)` -> `SEDSNET_FEC_RX` and `cfg(sedsnet_fec_xor)` ->
  `SEDSNET_FEC_XOR` (both from fec.hpp). Module gates are in the table.
- `#[cfg(test)]` items are compiled only into `sedsnet_testhooks`, the
  library build the router and C API test executables link, behind
  `#if SEDSNET_TEST_HOOKS` (with `&& SEDSNET_FEATURE_STD` where upstream
  writes `cfg(all(test, feature = "std"))`), at upstream's call sites:
  `fair_tag_test_switch`, `plain_transit_test_switch`,
  `test_dispatch_counter` (router.hpp), `LOCAL_ADMISSION_CHECKS` and the
  `managed_order_side_gate_causal` observation slots
  (router/test_hooks.hpp), the CRC verification counters (crc32.hpp,
  wire_format.hpp), `Router::send_reliable_to_side*`,
  `Router::send_queued_to_side`, `Router::ingest_address_advertisement`,
  `SharedSlice::downgrade` and the rest found by
  `grep -rn SEDSNET_TEST_HOOKS src`. The shipped library never has them.
  `#[cfg(test)]` helpers that only read router state
  (`debug_queue_lengths`, `debug_end_to_end_tracked_count`, ...) are
  rebuilt from public members in the test support headers instead.
- Upstream's cfg(test) schema registry seeds itself (`seed_test_schema`:
  telemetry_config.test.json, then the IPC overlay) on the first schema
  *query*. The C++ library has no implicit seeding, so a ported test that
  relies on it calls `test::seed_test_schema()` at the point upstream's
  first query happens, or registers just the test-schema type it needs
  when that must not depend on what ran earlier in the process. Order
  matters: after `ensure_common_test_schema()`
  the test.json part conflicts and is rejected whole, leaving only the IPC
  overlay (this is what the multipath simulations see upstream); before it,
  the whole test schema lands.
- Statics are C++17 inline variables in the headers (`ROUTER_INSTANCE_SEQ`,
  `BOOT_ENTROPY`, `TIMESYNC_NONCE`, `SERIAL`, thread-local `INTENT`);
  `EXEMPT_CACHE` (32 atomics initialised to `u32::MAX`) is declared
  `extern` in batch_tx.hpp and must be defined in router/batch_tx.cpp.
- `latest.rs`'s lazy `Endpoints` iterator is `EndpointList` (the C++
  wire_format port collects endpoints; there is no `RoutingEndpointIter`).
- Upstream `const _: () = assert!(size_of ...)` layout witnesses are not
  reproduced for C++ layouts; the Rust sizes they pin are the
  `rust_size::*` values.

## Upstream tests by file group

Upstream router tests live in src/tests/** (included from router.rs and
src/tests/mod.rs) and in src/router/**. Grouped by the code they mostly
exercise (many cross groups; port a test once its whole path is in):

- **State, memory accounting and admission** (config, construct, state*,
  services_state, queue_items, admission, isr_queue): `bounded_fair_queue_tests`,
  `bounded_rx_priority_tests`, `fair_victim_differential`,
  `chunk_assembly_memory_tests`, `shared_chunk_budget_router`,
  `compression_memory_tests`, `active_queued_types`, `pending_type_metadata`,
  `peer_record_footprint`, `unroutable_backoff`, `side_busy_skip`,
  `router_unit_tests`, `shared_routing_roles`, `concurrency_tests`,
  `cold_control_codegen_equivalence`, `unit_retry_sharing_equivalence`,
  `topology_scratch_sharing_equivalence`.
- **Queue processing, TX dispatch and retry** (queue_processing, tx_dispatch,
  tx_retry, plain_tx, side_tx, local_ordered, e2e_backpressure, completion,
  prepared_queue): `accepted_tx_ownership`, `accepted_route_ownership`,
  `try_tx_queue_role_tests`, `queued_producer_maintenance_tests`,
  `retry_backpressure_native/` (completion tracker, owner retries),
  `timeout_tests`, `handler_failure_tests`, `managed_order_side_gate_causal/`,
  `independent_side_tx_router`, `plain_transit_differential`, `crc_once`,
  `router_cold_cycle_trace/`, `toside_inspection_metadata`,
  `packed_offer_sharing_trace`, `router/prepared_queue/tests.rs`.
- **Reliable delivery and receipts** (reliable_tx, reliable_timeouts,
  hop_offer, receipts, forwarded_receipts, e2e_ack, e2e_destinations,
  bound_control, replay_window, internal_packets): `reliable_tests`,
  `reliable_tx_window_backpressure`, `hop_first_offer_ownership`,
  `hop_outage_resync`, `router/hop_timeout_causal_tests.rs`,
  `physical_hop_witness`, `ack_return_identity`, `ack_split_horizon`,
  `proxy_upstream_receipt`, `returning_owner`, `schema_bound_receipt_tests`,
  `schema_bound_receipt_relay`, `network_control_receipt_tests`,
  `network_request_periodic_loss`, `replay_ownership_router`,
  `anti_replay_tests`, `relay_legacy_contracts/`.
- **Discovery, schema sync, addressing and route selection** (discovery_*,
  schema_sync, addressing, route_plan, route_selection, routing_api,
  ingress, rx_item, rx_dispatch, rx_queue): `router_tests/discovery_tests*`,
  `router_tests/schema_sync_tests`, `discovery_liveness/`,
  `discovery_bootstrap_causal`, `actual_bootstrap_arbitration`,
  `borrowed_election`, `forget_peer`, `scoped_schema_recovery_audit/`,
  `schema_prefix_admission`, `schema_receive_progress`,
  `schema_response_admission/`, `queued_schema_identity_tests`,
  `sender_identity_match`, `silent_station_sim`, `route_plan_cache`,
  `failover_min_selection`, `multipath_scheduling`, `multipath_sim`,
  `best_effort_endpoint_fanout`, `router/topology_binding_tests.rs`,
  `ingress_target_filter`, `radio_trace_decoder`.
- **Side transport, framing, FEC, batching, compact bundles** (side_transport,
  side_frames, side_rx_decode, side_events, side_stats, sides, fec_side,
  batch_tx): `side_template_index`, `untemplated_transport`, `side_peek`,
  `compact_summary_tests`, `compact_bundle`, `batch_router`, `batch_delta`,
  `batch_delta_report`, `fec_tests`, `payload_codec_negotiation`,
  `dedupe_tests/` (header templates, template recovery, router dedupe),
  `best_effort_dedupe_tests`, `zstd_frame_golden`.
- **Managed variables, P2P, prepared and targeted packets** (network_variables,
  p2p, p2p_api, prepared_managed, prepared_p2p, targeted_packet, latest,
  public_io, stats, memory_stats): `own_network_variable`,
  `router_managed_refresh/`, `relay_managed_burst`, `p2p_address_tests`,
  `p2p_stream_busy_order`, `router/published_p2p_tuple_causal.rs`,
  `router/prepared_managed/tests.rs`, `router/prepared_p2p/tests*.rs`,
  `router/latest/tests*.rs` (canonical catalog, cursor and control,
  eviction policy, fragmented reports, report pressure, turn credit).
- **Time sync** (network_time, timesync_service, timesync_v2/**):
  `router_tests/timesync_tests`, `timesync_hierarchy`, `timesync_interleaved`,
  `timesync_nonce_e2e`, `timesync_radio_sim`, `timesync_step_epoch/`,
  `c_api_timesync_epoch`.
- **Relay role** (relay.rs over the shared router engine; port after the
  router): `relay_tests`, `relay_reliable_tests`, `relay_ack_recovery`,
  `relay_ack_split_horizon`, `relay_control_priority`,
  `relay_restart_transport/`, `reliable_tx_window_backpressure_relay`,
  `replay_ownership_relay`, `shared_chunk_budget_relay`,
  `independent_side_tx_relay`, `payload_codec_relay`.
- Not router-specific (or mixed suites): `error_display_tests`,
  `data_conversion_types`, `c_api_cache_invalidation`,
  `c_api_sender_identity_match`, `tests2`, `tests_extra`, `tests_more`.
