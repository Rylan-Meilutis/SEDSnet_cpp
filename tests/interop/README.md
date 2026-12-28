# Live Rust <-> C++ interoperability harness

This directory proves the C++ port is a drop-in replacement for the Rust crate
`sedsnet` 11.0.0 on the wire and at the C ABI. It runs scripted nodes, one
process each, linked against either implementation, connects them over
simulated links and checks what the network does.

- `node.c`: a scriptable SEDSnet node written only against
  `C-Headers/sedsnet.h` (C11 plus POSIX `getline`). The same source links
  against the upstream Rust static library or the C++ port.
- `interop.py`: the driver. It builds the nodes, runs the scenarios with any
  mix of implementations, routes frames between nodes (seeded loss,
  duplication and reordering) and asserts outcomes. It also has a
  byte-equality mode.
- `CMakeLists.txt`: the optional ctest, included from the top-level
  `CMakeLists.txt` when `SEDSNET_ENABLE_RUST_INTEROP=ON`.

## Quick start

```sh
# Prove the harness: every node is the upstream Rust library.
python3 tests/interop/interop.py

# Same scenarios, Rust vs Rust byte equality (frames, return codes, events).
python3 tests/interop/interop.py --equal rust

# Against the C++ port. The driver configures and builds the port in
# build/interop-cpp-<variant> (target sedsnet_interop_node).
python3 tests/interop/interop.py --impl cpp            # all nodes C++
python3 tests/interop/interop.py --impl mixed          # C++ and Rust nodes alternate
python3 tests/interop/interop.py --impl 'A=cpp,*=rust' # pick nodes by name
python3 tests/interop/interop.py --equal cpp           # all-Rust run vs all-C++ run, frame by frame
python3 tests/interop/interop.py --matrix              # cpp, mixed, mixed-inv and --equal cpp

# One scenario, verbose, a different impairment seed.
python3 tests/interop/interop.py -s reliable_loss --seed 7 -v
python3 tests/interop/interop.py --list
```

The first run exports upstream commit `6b8f12a` with `git archive` from the
read-only checkout (`--upstream`, default
`/Users/rylan/Documents/GitKraken/SEDS/SEDSnet`, or `$SEDSNET_UPSTREAM`) into
the work directory (`--work-dir`, default `build/interop`) and builds it with
Cargo there, once per build variant (about a minute each). Later runs reuse
it; the scenarios themselves take a few seconds in total. `--upstream-tree DIR`
builds in an already extracted tree instead. `--node IMPL[:VARIANT]=PATH` uses
a prebuilt node binary.

### As a ctest

```sh
cmake -S . -B build/interop-ctest -G Ninja -DSEDSNET_ENABLE_RUST_INTEROP=ON \
      -DSEDSNET_COMPACT_BUNDLE=ON [-DSEDSNET_BATCH_DELTA=ON]
cmake --build build/interop-ctest
ctest --test-dir build/interop-ctest -L interop --output-on-failure
```

The ctest `sedsnet_rust_interop` runs `interop.py --matrix --no-cpp-build`
with the `sedsnet_interop_node` built in that tree. Scenarios that need a build
variant the tree was not configured for (`batch_delta` without
`SEDSNET_BATCH_DELTA=ON`, `compact_bundle` without `SEDSNET_COMPACT_BUNDLE=ON`)
are skipped. The option is OFF by default because it needs Cargo and the
upstream source (`-DSEDSNET_UPSTREAM_SOURCE=...`), and it does nothing while
the library has no sources.

## Build variants

| Variant | Cargo features | C++ CMake options | Macros node.c is compiled with |
| --- | --- | --- | --- |
| `default` | default (`std`, `timesync`, `compact-bundle`, `fec`) | `SEDSNET_COMPACT_BUNDLE=ON` | `SEDS_ENABLE_COMPACT_BUNDLE`, `SEDS_ENABLE_FEC`, `SEDS_ENABLE_FEC_DECODE` |
| `batch` | default + `batch-delta` | + `SEDSNET_BATCH_DELTA=ON` | the above + `SEDS_ENABLE_BATCH_DELTA` |

The macros are the ones the upstream CMake interface defines for those
options, so node.c's feature-gated code compiles in and out exactly as it
does in an application (it also builds warning-free with none of them).

## Scenarios

| Scenario | Checks |
| --- | --- |
| `schema_and_delivery` | Runtime JSON schema plus `seds_*_register` calls give the same identities on every node; typed (f32, u32, u16), byte, string, packet-view and Warning-class sends reach the right endpoints exactly once over a bus that duplicates 30 % of frames; explicit timestamps survive; compact sender addresses resolve to hostnames. |
| `link_local_endpoint` | A link-local-only endpoint is served locally and its traffic never crosses a link, while ordinary traffic on the same link does. |
| `discovery_topology` | Discovery converges on a 4-node line; topology JSON lists every router, its endpoints and every link; addresses resolve both ways and match sender identities; client stats JSON for a neighbour (and `null` for an unknown); topology request; a leave announcement prunes the node everywhere. |
| `timesync` | A source (role 1) behind a forwarding router disciplines two consumers: all lock (state 2), stratum 0/1/2, network time within 50 ms of the source, date fields match the date set. |
| `reliable_loss` | Ordered and unordered reliable types over a hop-reliable link with 30 % loss, 15 % duplication and 15 % reordering: exactly once, ordered in order; nothing left pending. |
| `reliable_multihop` | End-to-end ordered delivery both ways over a 4-router chain whose middle hop loses 30 % of data frames. |
| `e2e_receipts` | A reliable send stays pending while the destination is cut off and completes (receipt received, pending 0) after the link heals. |
| `fec_repair` | Explicit FEC (k=4, r=1) on one side and AUTO on the other: repair frames cross the link and rebuild deterministically dropped frames (receiver `recovered` > 0) with no retransmission. |
| `compact_bundle` | Compact-bundle sides with a shared node table, bundles packed by node.c's writer with and without per-record CRC, decoded by the peer, unpacked by `seds_compact_bundle_unpack` on the other implementation; one lost bundle is rebuilt by the side's default RADIO FEC (`seds_router_fec_protect_frame` / `_flush_side`). |
| `batch_delta` | (batch build) With `batch_max_delay_ms` set via runtime tuning, the router batches data frames once the peer advertises batch decoding; batch frames (0x6A) appear and decode; pending count, deadline and flush APIs. |
| `managed_variables` | Network variable writer/replica/reader: values propagate with update callbacks, a read-only write is refused (`SEDS_PERMISSION_DENIED`), latest-value caches on every hop, a late joiner's stale get is answered from the replica's cache. |
| `p2p` | P2P datagrams by hostname and by address through a forwarding router; a stream's accept, data both ways, close and reset events. |
| `e2e_encryption` | Software-key E2E sealing: keyed receivers decrypt (also behind a relay), a keyless and a wrong-key receiver get nothing, the plaintext is not on the wire, the relay forwards the sealed frame byte for byte without the key, a keyless sender is refused. |
| `relay_chain` | Router - relay - relay - router plus a router on a relay branch: discovery through relays, delivery both ways, reliable ordered delivery, P2P, relay stats export. |
| `small_packets` | IPv4-like template profile with 40-byte frames and priority TX (compact template frames and chunks), a router -> relay -> router path over 32-byte relay chunk sides; no frame exceeds its side's limit. |
| `side_policy` | Runtime tuning (payload compression threshold, compressed frames decode), duplicate suppression across two redundant paths, egress/ingress switches, route overrides, side removal, stats and memory JSON. |

`transit_receipt_loss` is not run by default (`--known-issues`): it
reproduces an upstream 11.0.0 defect (below) and fails on Rust as well.

Every scenario passes with all nodes on Rust, and `--equal rust` shows the
two Rust runs identical, frame for frame and call for call.

## Byte-equality mode

`--equal SPEC` runs each scenario twice with the same seed: all nodes Rust,
then nodes as in SPEC. It compares, per node, every transmitted frame (time,
side, bytes) and then the API transcript: every command with its return code
and query output (topology and client JSON included; runtime stats, memory
layout and path estimates are excluded as implementation-specific), and every
callback event (deliveries, P2P, stream and network-variable events). The
first difference is printed with both sides.

Frames are deterministic because the clock is virtual (`SedsNowMsFn` and
`seds_set_clock_us` read the same counter, advanced only by the driver), each
node gets a fixed boot epoch (`seds_set_boot_epoch`), the impairment RNG is
seeded and frames are delivered in a fixed order. Cross-implementation equality
also requires matching zstd output where payloads are compressed
(`side_policy`, batches): upstream links zstd 1.6.0.

## node.c protocol

One command per line on stdin; every command ends with `. <rc>` (0 =
`SEDS_OK`, negative = `SedsResult`, positive = a count or id; -1010 = unknown
command). Before it, the node may print:

```
tx <side> <hex> [p=<prio>]                              a transmitted frame
deliver <ep> <type> <sender> <host> <ts> <epoch> <hex>  local endpoint handler
nvupdate <type> <sender> <host> <ts> <epoch> <hex>      network variable callback
p2p <src-host> <src-addr> <sport> <dport> <hex>
stream <kind> <id> <peer-id> <seq> <host> <addr> <lport> <pport> <hex>
val <key> <value...>                                    query results
```

`<host>` is the sender resolved through discovery when it arrives as a
compact `@addr:N`. Hex `-` means empty. Options are `key=value` tokens.

| Group | Commands |
| --- | --- |
| process | `features`, `boot_epoch N`, `boot_entropy N`, `device_id NAME`, `schema PATH`, `endpoint NAME [id= link_local= desc=]`, `dtype NAME eps=A,B [static= count= mdt= class= reliable= prio= e2e= id=]`, `typeinfo NAME`, `identity endpoint|type NAME`, `e2e_policy TYPE N`, `tuning [field=value ...]`, `key ID HEX`, `key_remove ID`, `keys_clear`, `crypto_available`, `node_table NAME...` |
| clock | `advance MS`, `time [MS]` |
| instance | `router [name= e2e= key= eps=A,B budget= recent= start=]`, `relay [name=]`, `free` |
| sides | `side NAME [kind=packed|small|profile reliable= mfb= profile= target= templates= prio=]`, `remove_side`, `block SIDE 0|1` (TX returns `SEDS_IO`), `ingress`, `egress`, `p2p_side` (point to point), `route SRC|local DST 0|1`, `link_estimate SIDE RATE LAT` |
| FEC | `fec SIDE off|auto|radio|k= r= window= adaptive= flush=`, `fec_stats SIDE`, `fec_enabled 0|1`, `fec_loss_hint SIDE N`, `fec_is_repair HEX` |
| bundles | `bundle SIDE 0|1 [budget= record_crc=]` (also turns on node.c's bundle writer: frames handed to the side are packed at the end of each command, most urgent first, and FEC-protected), `bundle_active SIDE`, `bundle_unpack HEX` |
| batches | `batch_flush`, `batch_pending SIDE`, `batch_deadline` |
| traffic | `rx SIDE HEX`, `rxq SIDE HEX`, `log TYPE HEX [ts= queue=]`, `log_typed TYPE u8..u64|i8..i64|f32|f64 V,V..`, `log_string TYPE TEXT`, `transmit TYPE HEX`, `pack TYPE HEX`, `decode HEX` |
| processing | `periodic [timeout]`, `periodic_no_ts`, `process`, `drain`, `poll_discovery`, `poll_timesync`, `work` |
| discovery | `announce`, `leave`, `request_topology`, `request_schema`, `export topology|stats|memory|paths|client NAME`, `address MODE ADDR`, `my_address`, `resolve HOST`, `hostname ADDR`, `sender_id`, `matches SENDER HOST`, `forget_peer HOST` |
| time sync | `timesync [enabled= role= priority= timeout= announce= request= promotion= slew_ppm= step_ms= ref_slew_ppm=]`, `set_time Y M D h m s ms`, `nettime`, `tsstatus` |
| reliable | `pending` |
| variables | `mv_enable TYPE`, `nv_enable TYPE R W` (registers the update callback), `nv_set TYPE HEX`, `mv_seed TYPE HEX`, `nv_get TYPE [stale=]`, `mv_cached TYPE`, `mv_request TYPE` |
| P2P | `p2p_bind PORT`, `p2p_send HOST DPORT SPORT HEX`, `p2p_send_addr ADDR DPORT SPORT HEX`, `stream_bind PORT`, `stream_open HOST DPORT SPORT`, `stream_send ID HEX`, `stream_close ID`, `stream_reset ID` |

The driver steps virtual time in 10 ms ticks: each node gets `advance` and
`periodic`, and frames go out as `rx` on the attached link ends, followed by
`drain`, until the network is quiet (long cascades continue on the next tick).

## Upstream 11.0.0 behaviour the scenarios account for

- A router whose own handlers serve every destination endpoint of a type
  does not send that type to the network, even when other nodes also serve
  that endpoint. Scenarios give senders endpoints other than their targets.
- When one endpoint is reachable over two different sides (two holders), a
  router or relay sends each frame toward one of them only; on a shared bus
  every holder gets it.
- A reliable send with no route to its destination fails with `SEDS_IO`.
- Hosts more than one hop away resolve a peer's hostname to its compact
  identity address, not to the address the peer reports as its own.
- `seds_pkt_pack_len` predicts the size without a packet nonce; packing adds
  one when the timestamp is not newer than an earlier packet of the process,
  and `seds_pkt_pack` then returns the larger size without copying into a
  buffer sized from `seds_pkt_pack_len`.
- A replayed managed-variable value is dropped as a duplicate by a transit
  router that forwarded the original, so a late joiner is answered only by a
  node that caches the variable on its side of that router.
- Ordered reliable streams stall for good at a frame the sender gave up on
  (after `reliable_max_retries`); loss scenarios raise the retry limit.
- Known defect (`transit_receipt_loss`): when the receipt of a reliable frame
  is lost after a transit router forwarded the frame, the sender's
  retransmissions are dropped as duplicates at that router, which never
  re-sends the receipt. The send stays pending and later frames of an ordered
  stream are never delivered. The same happens through relays.
