#!/usr/bin/env python3
"""Live SEDSnet interoperability harness (Rust <-> C++).

Runs scripted nodes (tests/interop/node.c, one process per node) linked
against the upstream Rust static library or the C++ port, routes their frames
over simulated links (seeded loss / duplication / reordering) and asserts
network-level outcomes. See tests/interop/README.md.
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import random
import re
import shlex
import shutil
import subprocess
import sys
import time
import traceback
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Optional

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
DEFAULT_UPSTREAM = Path("/Users/rylan/Documents/GitKraken/SEDS/SEDSnet")
UPSTREAM_COMMIT = "2294274"

# Build variants. Each maps to Cargo features (Rust), CMake options (C++) and
# the interface macros node.c is compiled with: the same macros the upstream
# CMake interface defines for those options, so feature-gated APIs compile in
# or out exactly as they do for applications.
VARIANTS = {
    "default": {
        "cargo": [],  # Cargo default: std, timesync, compact-bundle, fec
        "cmake": ["-DSEDSNET_COMPACT_BUNDLE=ON"],
        "defines": ["SEDS_ENABLE_COMPACT_BUNDLE=1", "SEDS_ENABLE_FEC=1", "SEDS_ENABLE_FEC_DECODE=1"],
    },
    "batch": {
        "cargo": ["batch-delta"],
        "cmake": ["-DSEDSNET_COMPACT_BUNDLE=ON", "-DSEDSNET_BATCH_DELTA=ON"],
        "defines": ["SEDS_ENABLE_COMPACT_BUNDLE=1", "SEDS_ENABLE_BATCH_DELTA=1", "SEDS_ENABLE_FEC=1",
                    "SEDS_ENABLE_FEC_DECODE=1"],
    },
}

VERBOSE = False


def log(msg: str) -> None:
    print(msg, flush=True)


def vlog(msg: str) -> None:
    if VERBOSE:
        print("    " + msg, flush=True)


def run(cmd: list[str], cwd: Optional[Path] = None, env: Optional[dict] = None, capture: bool = False) -> str:
    vlog("$ " + " ".join(shlex.quote(str(c)) for c in cmd))
    res = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env, text=True,
                         stdout=subprocess.PIPE if capture else None,
                         stderr=subprocess.STDOUT if capture else None)
    if res.returncode != 0:
        if capture:
            sys.stderr.write(res.stdout or "")
        raise RuntimeError(f"command failed ({res.returncode}): {' '.join(map(str, cmd))}")
    return res.stdout or ""


# ----------------------------------------------------------------------------
# Building node binaries
# ----------------------------------------------------------------------------

class Builder:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.work = Path(args.work_dir).resolve()
        self.work.mkdir(parents=True, exist_ok=True)
        self.cc = os.environ.get("CC", "cc")
        self.nodes: dict[tuple[str, str], Path] = {}
        for spec in args.node or []:
            # --node cpp:default=/path/to/node
            key, _, path = spec.partition("=")
            impl, _, variant = key.partition(":")
            self.nodes[(impl, variant or "default")] = Path(path).resolve()

    # -- Rust ---------------------------------------------------------------
    def upstream_tree(self) -> Path:
        tree = self.work / f"sedsnet-upstream-{UPSTREAM_COMMIT}"
        if self.args.upstream_tree:
            return Path(self.args.upstream_tree).resolve()
        if not (tree / "Cargo.toml").exists():
            src = Path(self.args.upstream).resolve()
            log(f"[build] exporting upstream {UPSTREAM_COMMIT} from {src} into {tree}")
            tree.mkdir(parents=True, exist_ok=True)
            archive = subprocess.run(["git", "-C", str(src), "archive", UPSTREAM_COMMIT], check=True,
                                     stdout=subprocess.PIPE).stdout
            subprocess.run(["tar", "-x", "-C", str(tree)], input=archive, check=True)
        return tree

    def rust_lib(self, variant: str) -> tuple[Path, list[str]]:
        tree = self.upstream_tree()
        target = self.work / f"cargo-target-{variant}"
        feats = VARIANTS[variant]["cargo"]
        cmd = ["cargo", "rustc", "--lib", "--release", "--crate-type", "staticlib", "--target-dir", str(target)]
        if feats:
            cmd += ["--features", ",".join(feats)]
        libs_file = target / "native-static-libs.txt"
        lib = target / "release" / "libsedsnet.a"
        env = dict(os.environ)
        if platform.system() == "Darwin" and platform.mac_ver()[0]:
            # Build Cargo's C objects (zstd) for the OS the node links for.
            env.setdefault("MACOSX_DEPLOYMENT_TARGET", platform.mac_ver()[0])
        log(f"[build] cargo ({variant}{': ' + ','.join(feats) if feats else ''})")
        out = run(cmd + ["--", "--print", "native-static-libs"], cwd=tree, env=env, capture=True)
        m = re.findall(r"native-static-libs: (.*)", out)
        if m:
            libs_file.write_text(m[-1].strip())
        native = libs_file.read_text().split() if libs_file.exists() else []
        return lib, native

    def rust_node(self, variant: str) -> Path:
        key = ("rust", variant)
        if key in self.nodes:
            return self.nodes[key]
        lib, native = self.rust_lib(variant)
        tree = self.upstream_tree()
        out = self.work / f"node-rust-{variant}"
        # The upstream header and this repo's header must be the same ABI.
        ours = (REPO / "C-Headers" / "sedsnet.h").read_bytes()
        theirs = (tree / "C-Headers" / "sedsnet.h").read_bytes()
        if ours != theirs:
            raise RuntimeError("C-Headers/sedsnet.h differs from the upstream header")
        cmd = [self.cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(REPO / "C-Headers")]
        cmd += ["-D" + d for d in VARIANTS[variant]["defines"]]
        cmd += [str(HERE / "node.c"), str(lib), "-o", str(out)]
        cmd += [n for n in native if n not in ("-lSystem", "-lc")]
        if platform.system() == "Darwin":
            cmd += ["-Wl,-w"]  # Cargo's C objects may target a newer macOS minor
        run(cmd)
        self.nodes[key] = out
        return out

    # -- C++ ----------------------------------------------------------------
    def cpp_node(self, variant: str) -> Path:
        key = ("cpp", variant)
        if key in self.nodes:
            return self.nodes[key]
        if self.args.no_cpp_build:
            raise Skip(f"no C++ node for the {variant!r} build variant (--no-cpp-build)")
        bdir = Path(self.args.cpp_build_root).resolve() / f"interop-cpp-{variant}"
        log(f"[build] C++ port ({variant}) in {bdir}")
        gen = ["-G", "Ninja"] if shutil.which("ninja") else []
        run(["cmake", "-S", str(REPO), "-B", str(bdir), *gen, "-DCMAKE_BUILD_TYPE=Release",
             "-DSEDSNET_ENABLE_TESTS=OFF", "-DSEDSNET_ENABLE_RUST_INTEROP=ON",
             *VARIANTS[variant]["cmake"]])
        run(["cmake", "--build", str(bdir), "--target", "sedsnet_interop_node"])
        exe = bdir / "tests" / "interop" / "sedsnet_interop_node"
        if not exe.exists():
            raise RuntimeError(f"C++ interop node not found at {exe}")
        self.nodes[key] = exe
        return exe

    def node(self, impl: str, variant: str) -> Path:
        if impl == "rust":
            return self.rust_node(variant)
        if impl == "cpp":
            return self.cpp_node(variant)
        raise ValueError(f"unknown implementation {impl!r}")


# ----------------------------------------------------------------------------
# Nodes and the simulated network
# ----------------------------------------------------------------------------

class NodeError(RuntimeError):
    pass


@dataclass
class Delivery:
    t: int
    endpoint: str
    ty: str
    sender: str
    host: str
    ts: int
    epoch: int
    payload: str


class Node:
    def __init__(self, net: "Net", name: str, impl: str, binary: Path, index: int):
        self.net = net
        self.name = name
        self.impl = impl
        self.index = index
        self.proc = subprocess.Popen([str(binary)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, bufsize=1)
        self.deliveries: list[Delivery] = []
        self.nvupdates: list[list[str]] = []
        self.p2p: list[list[str]] = []
        self.streams: list[list[str]] = []
        self.tx_log: list[tuple[int, str, str]] = []  # (time, side, hex)
        # Every command with its status and output, for byte-equality runs:
        # return codes, query results and callback events must match too.
        self.transcript: list[str] = []
        self.features: dict[str, int] = {}

    def cmd(self, line: str, ok: bool = True, allow: tuple[int, ...] = ()) -> tuple[int, list[str]]:
        if self.proc.poll() is not None:
            raise NodeError(f"{self.name} ({self.impl}) exited: {self.proc.stderr.read()}")
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        vals: list[str] = []
        while True:
            out = self.proc.stdout.readline()
            if not out:
                raise NodeError(f"{self.name} ({self.impl}) died during {line!r}: {self.proc.stderr.read()}")
            out = out.rstrip("\n")
            if out.startswith(". "):
                rc = int(out[2:])
                break
            self._event(out, vals)
        words = line.split()
        if words[:2] not in (["export", "stats"], ["export", "memory"], ["export", "paths"]):
            self.transcript.append(f"t={self.net.now} {line[:200]} -> {rc} {' | '.join(vals)}")
        if ok and rc < 0 and rc not in allow:
            raise NodeError(f"{self.name} ({self.impl}): {line.split()[0]} -> {rc}")
        return rc, vals

    def val(self, line: str, key: str, ok: bool = True) -> Optional[str]:
        rc, vals = self.cmd(line, ok=ok)
        for v in vals:
            k, _, rest = v.partition(" ")
            if k == key:
                return rest
        return None

    def json(self, what: str, *extra: str) -> object:
        text = self.val(" ".join(["export", what, *extra]), what)
        return json.loads(text) if text is not None else None

    def _event(self, line: str, vals: list[str]) -> None:
        kind, _, rest = line.partition(" ")
        parts = rest.split()
        if kind == "tx":
            side, hexstr = parts[0], parts[1]
            self.tx_log.append((self.net.now, side, hexstr))
            self.net.on_tx(self, side, hexstr)
        elif kind == "deliver":
            ep, ty, sender, host, ts, epoch, payload = parts
            self.transcript.append(f"t={self.net.now} {line}")
            self.deliveries.append(Delivery(self.net.now, ep, ty, sender, host, int(ts), int(epoch), payload))
        elif kind in ("nvupdate", "p2p", "stream"):
            self.transcript.append(f"t={self.net.now} {line}")
            {"nvupdate": self.nvupdates, "p2p": self.p2p, "stream": self.streams}[kind].append(parts)
        elif kind == "val":
            vals.append(rest)
        else:
            raise NodeError(f"{self.name}: unexpected output {line!r}")

    def close(self) -> None:
        if self.proc.poll() is None:
            try:
                self.proc.stdin.write("quit\n")
                self.proc.stdin.flush()
                self.proc.wait(timeout=5)
            except Exception:
                self.proc.kill()

    def got(self, ty: str, endpoint: Optional[str] = None) -> list[Delivery]:
        return [d for d in self.deliveries if d.ty == ty and (endpoint is None or d.endpoint == endpoint)]


def frame_kind(hexstr: str) -> str:
    """Classify a frame by its first byte (SEDSnet 11 markers)."""
    b = int(hexstr[:2], 16)
    if b & 0x60 != 0x60:
        return "canonical"
    return {0x60: "side-full", 0x61: "side-chunk", 0x62: "bundle", 0x63: "bundle", 0x66: "bundle", 0x67: "bundle",
            0x68: "fec-repair", 0x69: "fec-piece", 0x6A: "batch"}.get(b, "compact" if b >= 0x70 else f"0x{b:02x}")


# Built-in control type ids (SEDSnet 11 runtime schema).
CONTROL_TYPES = {
    0: "TELEMETRY_ERROR", 1: "RELIABLE_ACK", 2: "RELIABLE_PACKET_REQUEST", 3: "RELIABLE_PARTIAL_ACK",
    4: "TIME_SYNC_ANNOUNCE", 5: "TIME_SYNC_REQUEST", 6: "TIME_SYNC_RESPONSE", 7: "DISCOVERY_ANNOUNCE",
    8: "DISCOVERY_TIMESYNC_SOURCES", 9: "DISCOVERY_TOPOLOGY", 10: "DISCOVERY_SCHEMA",
    11: "DISCOVERY_TOPOLOGY_REQUEST", 12: "DISCOVERY_SCHEMA_REQUEST", 13: "MANAGED_VARIABLE_REQUEST",
    14: "MANAGED_VARIABLE_VALUE", 15: "DISCOVERY_LEAVE", 16: "DISCOVERY_LINK_CAPABILITIES",
    17: "DISCOVERY_ADDRESS", 18: "P2P_MESSAGE",
}


def frame_type(hexstr: str) -> Optional[int]:
    """Data type of a canonical frame (ULEB128 after the flags byte), else None."""
    if frame_kind(hexstr) != "canonical":
        return None
    b = bytes.fromhex(hexstr[2:24])
    value = shift = 0
    for byte in b:
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value
        shift += 7
    return None


def is_data_frame(hexstr: str) -> bool:
    t = frame_type(hexstr)
    return t is not None and t not in CONTROL_TYPES


@dataclass
class Link:
    name: str
    ends: list[tuple[str, str]]  # (node, side)
    loss: float = 0.0
    dup: float = 0.0
    reorder: float = 0.0
    drop: Optional[Callable[[str, str, str, int], bool]] = None  # (src node, dst node, hex, n) -> drop?
    frames: list[tuple[int, str, str]] = field(default_factory=list)  # (time, src node, hex)
    dropped: int = 0
    up: bool = True


class Net:
    def __init__(self, ctx: "Ctx"):
        self.ctx = ctx
        self.now = 0
        self.nodes: dict[str, Node] = {}
        self.links: dict[str, Link] = {}
        self.attach: dict[tuple[str, str], Link] = {}
        self.queue: list[tuple[str, str, str]] = []  # (dst node, dst side, hex)
        self.held: list[tuple[str, str, str]] = []  # reordered: delivered next step
        self.deferred = 0
        self.rng = random.Random(ctx.seed)

    # -- topology -----------------------------------------------------------
    def node(self, name: str, variant: str = "default") -> Node:
        impl = self.ctx.impl_for(name, len(self.nodes))
        binary = self.ctx.builder.node(impl, variant)
        n = Node(self, name, impl, binary, len(self.nodes))
        self.nodes[name] = n
        _, vals = n.cmd("features")
        n.features = {k: int(v) for k, v in (kv.split("=") for kv in vals[0].split()[1:])}
        # Distinct, reproducible boot epochs make frames deterministic.
        n.cmd(f"boot_epoch {0x1100 + 17 * len(self.nodes)}")
        n.cmd(f"time {self.now}")  # late joiners share the network's clock
        if self.ctx.schema_path:
            n.cmd(f"schema {self.ctx.schema_path}")
        return n

    def link(self, name: str, *ends: str, **kw) -> Link:
        """ends: "node:side" strings."""
        lk = Link(name, [tuple(e.split(":")) for e in ends], **kw)  # type: ignore[misc]
        self.links[name] = lk
        for e in lk.ends:
            self.attach[e] = lk
        return lk

    # -- frame routing ------------------------------------------------------
    def on_tx(self, src: Node, side: str, hexstr: str) -> None:
        lk = self.attach.get((src.name, side))
        if lk is None:
            return
        lk.frames.append((self.now, src.name, hexstr))
        if not lk.up:
            lk.dropped += 1
            return
        for (dn, ds) in lk.ends:
            if dn == src.name:
                continue
            if lk.drop and lk.drop(src.name, dn, hexstr, len(lk.frames)):
                lk.dropped += 1
                continue
            if lk.loss and self.rng.random() < lk.loss:
                lk.dropped += 1
                continue
            copies = 2 if (lk.dup and self.rng.random() < lk.dup) else 1
            for _ in range(copies):
                if lk.reorder and self.rng.random() < lk.reorder:
                    self.held.append((dn, ds, hexstr))
                else:
                    self.queue.append((dn, ds, hexstr))

    def flush(self, max_rounds: int = 64) -> None:
        """Deliver queued frames; frames they trigger are delivered too, up to
        max_rounds exchanges within one instant. Longer cascades continue on
        the next step (as if the links had some latency)."""
        for _ in range(max_rounds):
            if not self.queue:
                return
            batch, self.queue = self.queue, []
            touched: list[str] = []
            for (dn, ds, hexstr) in batch:
                node = self.nodes[dn]
                node.cmd(f"rx {ds} {hexstr}", ok=False)
                if dn not in touched:
                    touched.append(dn)
            for dn in touched:
                self.nodes[dn].cmd("drain", ok=False)
        self.deferred += len(self.queue)
        self.held.extend(self.queue)
        self.queue = []

    def step(self, dt: int = 10) -> None:
        self.now += dt
        self.queue.extend(self.held)
        self.held = []
        for n in self.nodes.values():
            n.cmd(f"advance {dt}")
            n.cmd("periodic", ok=False)
            self.flush()
        self.flush()

    def run(self, ms: int, dt: int = 10, until: Optional[Callable[[], bool]] = None) -> bool:
        end = self.now + ms
        while self.now < end:
            self.step(dt)
            if until is not None and until():
                return True
        return until() if until is not None else True

    def settle(self) -> None:
        """Deliver everything in flight (including held frames) without advancing time."""
        for _ in range(8):
            self.queue.extend(self.held)
            self.held = []
            self.flush()
            if not self.held:
                return

    def close(self) -> None:
        for n in self.nodes.values():
            n.close()

    def kinds(self, link: str, src: Optional[str] = None) -> dict[str, int]:
        out: dict[str, int] = {}
        for (_, s, h) in self.links[link].frames:
            if src is None or s == src:
                k = frame_kind(h)
                out[k] = out.get(k, 0) + 1
        return out


# ----------------------------------------------------------------------------
# Scenarios
# ----------------------------------------------------------------------------

class Skip(Exception):
    pass


def check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


@dataclass
class Ctx:
    builder: Builder
    spec: str  # rust | cpp | mixed | mixed-inv | NODE=impl,...[,*=impl]
    seed: int
    schema_path: Optional[str] = None

    def impl_for(self, node: str, index: int) -> str:
        return impl_for(self.spec, node, index)


def impl_for(spec: str, node: str, index: int) -> str:
    """Implementation of the index-th node created (named `node`) under `spec`."""
    if spec in ("rust", "cpp"):
        return spec
    if spec == "mixed":  # first node C++, then alternating
        return "cpp" if index % 2 == 0 else "rust"
    if spec == "mixed-inv":
        return "rust" if index % 2 == 0 else "cpp"
    table = dict(kv.split("=", 1) for kv in spec.split(","))
    return table.get(node, table.get("*", "rust"))


SCHEMA = {
    "endpoints": [
        {"rust": "Ground", "name": "GROUND", "description": "ground station sink"},
        {"rust": "Logger", "name": "LOGGER", "description": "flight logger"},
        {"rust": "Payload", "name": "PAYLOAD", "description": "payload computer"},
    ],
    "types": [
        {"rust": "Gps", "name": "GPS", "class": "Data", "priority": 80, "reliable": "Off",
         "element": {"kind": "Static", "data_type": "Float32", "count": 3}, "endpoints": ["Ground", "Logger"]},
        {"rust": "Counter", "name": "COUNTER", "class": "Data", "priority": 40, "reliable": "Off",
         "element": {"kind": "Static", "data_type": "UInt32", "count": 1}, "endpoints": ["Ground"]},
        {"rust": "Blob", "name": "BLOB", "class": "Data", "priority": 30, "reliable": "Off",
         "element": {"kind": "Dynamic", "data_type": "Binary"}, "endpoints": ["Ground"]},
        {"rust": "Bulk", "name": "BULK", "class": "Data", "priority": 25, "reliable": "Off",
         "element": {"kind": "Dynamic", "data_type": "Binary"}, "endpoints": ["Payload"]},
        {"rust": "Text", "name": "TEXT", "class": "Data", "priority": 20, "reliable": "Off",
         "element": {"kind": "Dynamic", "data_type": "String"}, "endpoints": ["Ground"]},
        {"rust": "Command", "name": "COMMAND", "class": "Data", "priority": 120, "reliable": "Ordered",
         "element": {"kind": "Static", "data_type": "UInt32", "count": 1}, "endpoints": ["Payload"]},
        {"rust": "Report", "name": "REPORT", "class": "Data", "priority": 110, "reliable": "Ordered",
         "element": {"kind": "Static", "data_type": "UInt32", "count": 1}, "endpoints": ["Logger"]},
        {"rust": "Event", "name": "EVENT", "class": "Data", "priority": 90, "reliable": "Unordered",
         "element": {"kind": "Static", "data_type": "UInt32", "count": 1}, "endpoints": ["Ground"]},
        {"rust": "Secret", "name": "SECRET", "class": "Data", "priority": 70, "reliable": "Off",
         "e2e_encryption": "RequireOn",
         "element": {"kind": "Dynamic", "data_type": "Binary"}, "endpoints": ["Ground"]},
        {"rust": "Mode", "name": "MODE", "class": "Data", "priority": 60, "reliable": "Off",
         "element": {"kind": "Static", "data_type": "UInt8", "count": 4}, "endpoints": ["Ground"]},
        {"rust": "Warn", "name": "WARN", "class": "Warning", "priority": 50, "reliable": "Off",
         "element": {"kind": "Dynamic", "data_type": "String"}, "endpoints": ["Logger"]},
    ],
}

E2E_KEY = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"

SCENARIOS: dict[str, tuple[Callable[[Net], None], str, str]] = {}
# Scenarios that reproduce upstream 11.0.0 defects; run with --known-issues.
KNOWN_ISSUES: set[str] = set()

# Routing note: a router whose own local handlers serve every destination
# endpoint of a type does not send that type to the network (upstream 11.0.0
# behaviour), so scenarios give senders endpoints other than the ones their
# traffic targets.


def scenario(name: str, variant: str = "default", doc: str = "", known_issue: bool = False):
    def deco(fn: Callable[[Net], None]):
        if known_issue:
            KNOWN_ISSUES.add(name)
        first = (fn.__doc__ or "").strip().split("\n\n")[0]
        SCENARIOS[name] = (fn, variant, doc or " ".join(first.split()))
        return fn
    return deco


def u32(v: int) -> str:
    return v.to_bytes(4, "little").hex()


def router(net: Net, name: str, *opts: str, variant: str = "default", tuning: str = "") -> Node:
    n = net.node(name, variant)
    if tuning:
        n.cmd("tuning " + tuning)  # process-wide; set before the router exists
    n.cmd(" ".join(["router", f"name={name}", *opts]))
    return n


RETRY_TUNING = "reliable_retransmit_ms=100 reliable_max_retries=60"


def converge_discovery(net: Net, names: list[str], ms: int = 6000) -> None:
    def ok() -> bool:
        for n in names:
            node = net.nodes[n]
            if node.impl and node.cmd("export topology", ok=False)[0] < 0:
                return False
        return all(known_hosts(net.nodes[a]) >= set(names) - {a} for a in names)
    check(net.run(ms, until=ok), f"discovery did not converge among {names}: " +
          "; ".join(f"{a} knows {sorted(known_hosts(net.nodes[a]))}" for a in names))


def known_hosts(node: Node) -> set[str]:
    topo = node.json("topology")
    out: set[str] = set()
    if isinstance(topo, dict):
        for r in topo.get("routers", []):
            sid = r.get("sender_id") or r.get("sender") or r.get("name")
            if sid and sid != node.name:
                out.add(sid)
    return out


def payloads_u32(ds: list[Delivery]) -> list[int]:
    return [int.from_bytes(bytes.fromhex(d.payload), "little") for d in ds]


def f32s(*vals: float) -> str:
    import struct
    return struct.pack("<" + "f" * len(vals), *vals).hex()


def chain(net: Net, names: list[str], prefix: str = "l", **side_opts: str) -> None:
    """Connect nodes in a line with point-to-point links."""
    opts = " ".join(f"{k}={v}" for k, v in side_opts.items())
    for i in range(len(names) - 1):
        a, b = names[i], names[i + 1]
        side = f"{prefix}{i}"
        net.nodes[a].cmd(f"side {side} {opts}".strip())
        net.nodes[b].cmd(f"side {side} {opts}".strip())
        net.link(side, f"{a}:{side}", f"{b}:{side}")


# ---------------------------------------------------------------- scenarios

@scenario("schema_and_delivery")
def sc_schema_and_delivery(net: Net) -> None:
    """Runtime schema identities agree; typed, byte, string and packet-view
    sends reach the right endpoints exactly once over a duplicating bus."""
    a = router(net, "A", "eps=LOGGER")
    b = router(net, "B", "eps=GROUND")
    c = router(net, "C", "eps=GROUND,LOGGER")
    # Registration calls next to the JSON schema: same identity everywhere.
    for n in (a, b, c):
        n.cmd("endpoint AUX_EP desc=auxiliary")
        n.cmd("dtype AUX_U16 eps=AUX_EP,GROUND static=1 count=2 mdt=3 prio=10")
    ids = {n.name: (n.val("typeinfo GPS", "typeinfo"), n.val("typeinfo AUX_U16", "typeinfo"),
                    n.val("identity endpoint GROUND", "identity")) for n in (a, b, c)}
    check(len(set(ids.values())) == 1, f"schema identities differ between nodes: {ids}")
    for n in (a, b, c):
        n.cmd("side bus")
    net.link("bus", "A:bus", "B:bus", "C:bus", dup=0.3)
    converge_discovery(net, ["A", "B", "C"])
    a.cmd("log_typed GPS f32 1.5,-2.25,100")
    a.cmd("log_typed COUNTER u32 4000000000")
    a.cmd("log BLOB " + bytes(range(40)).hex())
    a.cmd("log_string TEXT hello-sedsnet")
    a.cmd("log_typed AUX_U16 u16 513,65535")
    a.cmd("transmit MODE 0a0b0c0d")
    a.cmd("log COUNTER 07000000 ts=12345")
    b.cmd("log_string WARN low-battery")  # Warning class to LOGGER (A, C)
    net.run(300)
    gps = f32s(1.5, -2.25, 100)
    for n in (b, c):
        got = n.got("GPS", "GROUND")
        check(len(got) == 1 and got[0].payload == gps and got[0].host == "A",
              f"{n.name}: GPS deliveries {got}")
        check(payloads_u32(n.got("COUNTER")) == [4000000000, 7], f"{n.name}: COUNTER {n.got('COUNTER')}")
        check([d.payload for d in n.got("BLOB")] == [bytes(range(40)).hex()], f"{n.name}: BLOB")
        check([bytes.fromhex(d.payload).rstrip(b"\0") for d in n.got("TEXT")] == [b"hello-sedsnet"],
              f"{n.name}: TEXT {n.got('TEXT')}")
        check([d.payload for d in n.got("MODE")] == ["0a0b0c0d"], f"{n.name}: MODE {n.got('MODE')}")
        check([d.payload for d in n.got("AUX_U16")] == ["0102ffff"], f"{n.name}: AUX_U16")
    check([d.ts for d in c.got("COUNTER")][-1:] == [12345], "explicit timestamp lost")
    check(len(c.got("GPS", "LOGGER")) == 1 and len(c.got("GPS", "GROUND")) == 1, "multi-endpoint delivery")
    for n in (a, c):
        check([(d.host, bytes.fromhex(d.payload).rstrip(b"\0")) for d in n.got("WARN")] == [("B", b"low-battery")],
              f"WARN to {n.name}: {n.got('WARN')}")
    check(not b.got("WARN"), "WARN delivered to a node without LOGGER")


@scenario("link_local_endpoint")
def sc_link_local(net: Net) -> None:
    """A link-local-only endpoint is served locally and never crosses a link."""
    names = ["A", "B"]
    for nm in names:
        n = net.node(nm)
        n.cmd("endpoint NEAR link_local=1")
        n.cmd("dtype PING eps=NEAR static=1 count=1 mdt=4")
        n.cmd(f"router name={nm} eps=NEAR{',GROUND' if nm == 'B' else ''}")
    chain(net, names)
    converge_discovery(net, names)
    net.nodes["A"].cmd("log PING 01000000")
    net.nodes["A"].cmd("log COUNTER 02000000")
    net.run(200)
    check(payloads_u32(net.nodes["A"].got("PING")) == [1], "local link-local delivery")
    check(not net.nodes["B"].got("PING"), "link-local packet crossed a link")
    check(payloads_u32(net.nodes["B"].got("COUNTER")) == [2], "ordinary packet on the same link")


@scenario("discovery_topology")
def sc_discovery(net: Net) -> None:
    """Discovery converges on a 4-node line; topology, addresses, client
    stats and leave announcements agree across nodes."""
    names = ["A", "B", "C", "D"]
    eps = {"A": "LOGGER", "B": "GROUND", "C": "PAYLOAD", "D": "GROUND"}
    for nm in names:
        router(net, nm, f"eps={eps[nm]}")
    chain(net, names)
    converge_discovery(net, names)
    a, d = net.nodes["A"], net.nodes["D"]
    topo = a.json("topology")
    routers = {r["sender_id"]: r for r in topo["routers"]}
    check(set(routers) == set(names), f"A topology routers {sorted(routers)}")
    for nm in names:
        check(routers[nm]["reachable_endpoints"] == [eps[nm]],
              f"A sees {nm} endpoints {routers[nm]['reachable_endpoints']}")
    links = {tuple(sorted((l["source"], l["target"]))) for l in topo["links"]}
    for x, y in zip(names, names[1:]):
        check((x, y) in links, f"topology misses link {x}-{y}: {links}")
    check(set(topo["advertised_endpoints"]) >= {"GROUND", "PAYLOAD"}, "advertised endpoints")
    # Addresses: A's neighbour learns A's assigned address; every node's
    # resolution of A maps back to the hostname A.
    own = a.val("my_address", "address")
    check(net.nodes["B"].val("resolve A", "address") == own, "B resolves A to a different address")
    for nm in names[1:]:
        addr = net.nodes[nm].val("resolve A", "address")
        check(net.nodes[nm].val(f"hostname {addr}", "hostname") == "A", f"{nm}: address {addr} is not A")
        check(net.nodes[nm].cmd(f"matches @addr:{addr} A")[0] == 1, f"{nm}: sender match for A")
    check(d.val("sender_id", "sender_id") == "D", "sender id")
    stats = net.nodes["B"].json("client", "A")  # client stats cover hop neighbours
    check(isinstance(stats, dict) and stats.get("sender_id") == "A" and stats.get("connected"),
          f"client stats for A: {stats!r}")
    check(d.json("client", "NOBODY") is None, "unknown client should export null")
    d.cmd("request_topology")
    net.run(100)
    # A planned leave prunes D from every topology immediately.
    d.cmd("leave")
    net.settle()
    for nm in ["A", "B", "C"]:
        check("D" not in known_hosts(net.nodes[nm]), f"{nm} still lists D after its leave")


@scenario("timesync")
def sc_timesync(net: Net) -> None:
    """A time source behind a forwarding router disciplines two consumers;
    network time, date fields and lock state agree."""
    names = ["SRC", "MID", "C1", "C2"]
    for nm in names:
        router(net, nm, "eps=GROUND")
    net.nodes["SRC"].cmd("side l0")
    net.nodes["MID"].cmd("side l0")
    net.link("l0", "SRC:l0", "MID:l0")
    for c in ("C1", "C2"):
        net.nodes["MID"].cmd(f"side {c}")
        net.nodes[c].cmd(f"side {c}")
        net.link(c, f"MID:{c}", f"{c}:{c}")
    net.nodes["SRC"].cmd("timesync role=1 priority=10 announce=500 request=500")
    for nm in ("MID", "C1", "C2"):
        net.nodes[nm].cmd("timesync role=0 priority=100 announce=500 request=500")
    net.nodes["SRC"].cmd("set_time 2026 12 28 12 30 15 250")

    def locked() -> bool:
        return all("state=2" in net.nodes[c].val("tsstatus", "tsstatus") for c in ("MID", "C1", "C2"))
    check(net.run(20000, dt=20, until=locked), "consumers never locked")
    net.run(1000)
    ref = net.nodes["SRC"].val("nettime", "nettime")
    check(ref is not None and "ymd=2026-12-28" in ref, f"source network time {ref}")
    ref_ms = int(ref.split()[0])
    for c in ("C1", "C2", "MID"):
        got = net.nodes[c].val("nettime", "nettime", ok=False)
        check(got is not None and got != "none", f"{c} has no network time")
        check("ymd=2026-12-28" in got, f"{c} date fields: {got}")
        diff = abs(int(got.split()[0]) - ref_ms)
        check(diff <= 50, f"{c} network time off by {diff} ms")
        st = net.nodes[c].val("tsstatus", "tsstatus")
        check("state=2" in st, f"{c} not locked: {st}")
    st = net.nodes["SRC"].val("tsstatus", "tsstatus")
    check("reference=1" in st and "stratum=0" in st, f"source status {st}")
    check("stratum=2" in net.nodes["C1"].val("tsstatus", "tsstatus"), "consumer stratum through MID")


@scenario("reliable_loss")
def sc_reliable_loss(net: Net) -> None:
    """Ordered and unordered reliable types survive 30 % loss, duplication
    and reordering exactly once (ordered: in order) on a hop-reliable link."""
    # Enough retries that 30 % loss never exhausts them: an ordered stream
    # whose sender gives up on a frame stalls at that gap for good.
    a = router(net, "A", "eps=LOGGER", tuning=RETRY_TUNING)
    b = router(net, "B", "eps=GROUND,PAYLOAD", tuning=RETRY_TUNING)
    chain(net, ["A", "B"], reliable="1")
    converge_discovery(net, ["A", "B"])
    lk = net.links["l0"]
    lk.loss, lk.dup, lk.reorder = 0.3, 0.15, 0.15
    for i in range(25):
        a.cmd(f"log COMMAND {u32(i)}")
        a.cmd(f"log EVENT {u32(1000 + i)}")
        net.run(20)
    net.run(8000, until=lambda: len(b.got("COMMAND")) >= 25 and len(b.got("EVENT")) >= 25)
    net.run(500)
    check(payloads_u32(b.got("COMMAND")) == list(range(25)), f"ordered: {payloads_u32(b.got('COMMAND'))}")
    ev = payloads_u32(b.got("EVENT"))
    check(sorted(ev) == list(range(1000, 1025)), f"unordered exactly-once: {ev}")
    check(lk.dropped > 0, "loss model dropped nothing")
    check(a.cmd("pending")[0] == 0, "source still has pending reliable frames")


@scenario("reliable_multihop")
def sc_reliable_multihop(net: Net) -> None:
    """End-to-end reliable delivery over a 4-router chain whose middle hop
    loses 30 % of data frames, in both directions.

    Only data frames are lost: a lost receipt behind a transit router
    stalls the sender on 11.0.0 (see the transit_receipt_loss known issue)."""
    names = ["A", "R1", "R2", "B"]
    router(net, "A", "eps=LOGGER", tuning=RETRY_TUNING)
    router(net, "R1", tuning=RETRY_TUNING)
    router(net, "R2", tuning=RETRY_TUNING)
    router(net, "B", "eps=GROUND,PAYLOAD", tuning=RETRY_TUNING)
    chain(net, names, reliable="1")
    converge_discovery(net, names)
    net.links["l1"].drop = lambda src, dst, h, n: is_data_frame(h) and net.rng.random() < 0.3
    a, b = net.nodes["A"], net.nodes["B"]
    for i in range(15):
        a.cmd(f"log COMMAND {u32(i)}")
        b.cmd(f"log REPORT {u32(100 + i)}")
        net.run(30)
    net.run(15000, until=lambda: len(b.got("COMMAND")) >= 15 and len(a.got("REPORT")) >= 15)
    net.run(500)
    remote = payloads_u32(b.got("COMMAND"))
    check(remote == list(range(15)), f"A->B ordered: {remote}")
    back = payloads_u32(a.got("REPORT"))
    check(back == list(range(100, 115)), f"B->A ordered: {back}")
    check(a.cmd("pending")[0] == 0 and b.cmd("pending")[0] == 0, "pending reliable frames remain")


@scenario("e2e_receipts")
def sc_e2e_receipts(net: Net) -> None:
    """A reliable send stays pending while its destination is cut off and
    completes (receipt received) once the link heals."""
    names = ["A", "R", "B"]
    router(net, "A", "eps=LOGGER")
    router(net, "R")
    router(net, "B", "eps=PAYLOAD")
    chain(net, names, reliable="1")
    converge_discovery(net, names)
    a, b = net.nodes["A"], net.nodes["B"]
    net.links["l1"].up = False
    for i in range(3):
        a.cmd(f"log COMMAND {u32(i)}")
    net.run(300)
    check(a.cmd("pending")[0] >= 1, "nothing pending while the destination is unreachable")
    check(not b.got("COMMAND"), "delivered across a down link")
    net.links["l1"].up = True
    net.run(10000, until=lambda: len(b.got("COMMAND")) >= 3 and a.cmd("pending")[0] == 0)
    check(payloads_u32(b.got("COMMAND")) == [0, 1, 2], f"after heal: {payloads_u32(b.got('COMMAND'))}")
    check(a.cmd("pending")[0] == 0, "receipt never completed the pending send")


@scenario("fec_repair")
def sc_fec(net: Net) -> None:
    """Explicit FEC (k=4, r=1) and AUTO defaults: repair frames cross the
    link and rebuild deterministically dropped frames without retransmission."""
    a = router(net, "A", "eps=LOGGER")
    b = router(net, "B", "eps=GROUND")
    chain(net, ["A", "B"])
    a.cmd("fec l0 k=4 r=1 flush=50")
    b.cmd("fec l0 auto")
    converge_discovery(net, ["A", "B"])
    lk = net.links["l0"]
    count = {"n": 0}

    def drop(src: str, dst: str, h: str, n: int) -> bool:
        if src != "A" or frame_kind(h) != "canonical":
            return False
        count["n"] += 1
        return count["n"] % 6 == 3  # at most one loss per 4-frame block
    lk.drop = drop
    for i in range(48):
        a.cmd(f"log COUNTER {u32(i)}")
        net.run(10)
    net.run(500)
    got = payloads_u32(b.got("COUNTER"))
    check(sorted(got) == list(range(48)) and len(got) == 48, f"FEC delivery: {len(got)} {sorted(got)}")
    kinds = net.kinds("l0", "A")
    check(kinds.get("fec-repair", 0) + kinds.get("fec-piece", 0) > 0, f"no repair frames: {kinds}")
    st = b.val("fec_stats l0", "fec")
    m = re.search(r"recovered=(\d+)", st or "")
    check(m is not None and int(m.group(1)) >= 1, f"receiver recovered nothing: {st}")
    check(int(re.search(r"repairs_sent=(\d+)", a.val("fec_stats l0", "fec")).group(1)) > 0, "sender stats")


@scenario("compact_bundle")
def sc_bundle(net: Net) -> None:
    """Compact-bundle radio sides: bundles (both CRC modes) carry bursts,
    decode on the peer, FEC (RADIO default) rebuilds a lost bundle."""
    a = router(net, "A", "eps=LOGGER")
    b = router(net, "B", "eps=GROUND")
    if not a.features.get("bundle") or not b.features.get("bundle"):
        raise Skip("compact bundles not built")
    for n in (a, b):
        n.cmd("node_table A B")
    chain(net, ["A", "B"])
    a.cmd("bundle l0 1 budget=160")
    b.cmd("bundle l0 1 budget=120 record_crc=1")
    check(a.cmd("bundle_active l0")[0] == 1, "bundle side inactive")
    converge_discovery(net, ["A", "B"])
    for i in range(12):
        a.cmd(f"log COUNTER {u32(i)} queue=1")
        a.cmd(f"log_typed GPS f32 {i},1,2 queue=1")
        b.cmd(f"log REPORT {u32(500 + i)} queue=1")
        b.cmd(f"log_string WARN w{i} queue=1")
    net.run(300)
    check(payloads_u32(b.got("COUNTER")) == list(range(12)), f"A->B {payloads_u32(b.got('COUNTER'))}")
    check(len(b.got("GPS")) == 12, "GPS through bundles")
    check(payloads_u32(a.got("REPORT")) == list(range(500, 512)), f"B->A {payloads_u32(a.got('REPORT'))}")
    check(len(a.got("WARN")) == 12, "WARN through bundles")
    kinds_a, kinds_b = net.kinds("l0", "A"), net.kinds("l0", "B")
    check(kinds_a.get("bundle", 0) > 0 and kinds_b.get("bundle", 0) > 0, f"no bundles: {kinds_a} {kinds_b}")
    # The other implementation's node can unpack this one's bundles.
    bundle = next(h for (_, s, h) in net.links["l0"].frames if s == "A" and frame_kind(h) == "bundle")
    rc, frames = b.cmd(f"bundle_unpack {bundle}")
    check(rc >= 2 and len(frames) == rc, f"unpack: {rc} {frames}")
    for f in frames:
        b.cmd("decode " + f.split()[1])
    # Lose one bundle: the RADIO FEC default on a bundle side rebuilds it.
    lost = {"done": False}

    def drop(src: str, dst: str, h: str, n: int) -> bool:
        if src == "A" and frame_kind(h) == "bundle" and not lost["done"]:
            lost["done"] = True
            return True
        return False
    net.links["l0"].drop = drop
    for i in range(6):
        a.cmd(f"log COUNTER {u32(100 + i)} queue=1")
    net.run(1500)
    tail = sorted(x for x in payloads_u32(b.got("COUNTER")) if x >= 100)
    check(lost["done"], "no bundle was dropped")
    check(tail == list(range(100, 106)), f"lost bundle not rebuilt: {tail}")
    check("recovered=0 " not in (b.val("fec_stats l0", "fec") or ""), "FEC recovered nothing")


@scenario("batch_delta", variant="batch")
def sc_batch(net: Net) -> None:
    """Delta batching (batch-delta build): the router batches best-effort
    data per side once the peer advertises batch decoding; the peer decodes."""
    a = router(net, "A", "eps=LOGGER", variant="batch")
    b = router(net, "B", "eps=GROUND", variant="batch")
    if not a.features.get("batch") or not b.features.get("batch"):
        raise Skip("batch-delta not built")
    for n in (a, b):
        n.cmd("tuning batch_max_delay_ms=40 batch_bypass_priority=200 batch_max_bytes=200")
    chain(net, ["A", "B"])
    converge_discovery(net, ["A", "B"])
    net.run(2000)
    for i in range(20):
        a.cmd(f"log COUNTER {u32(i)}")
        a.cmd(f"log_typed GPS f32 {i},{i},{i}")
    check(a.cmd("batch_pending l0")[0] > 0, "nothing waiting in the batch")
    check(a.cmd("batch_deadline")[0] >= 0, "no batch deadline")
    net.run(300)
    a.cmd("log COUNTER " + u32(99))
    a.cmd("batch_flush")
    net.settle()
    got = payloads_u32(b.got("COUNTER"))
    check(got == list(range(20)) + [99], f"batched delivery: {got}")
    check(len(b.got("GPS")) == 20, "GPS through batches")
    check(net.kinds("l0", "A").get("batch", 0) > 0, f"no batch frames: {net.kinds('l0', 'A')}")


@scenario("managed_variables")
def sc_managed(net: Net) -> None:
    """Network variables: a writer's value propagates, readers get update
    callbacks and refreshes, read-only writes are refused, latest-value
    caches answer requests from a late joiner."""
    names = ["W", "M", "R"]
    router(net, "W", "eps=LOGGER")
    router(net, "M")
    router(net, "R", "eps=GROUND")
    chain(net, names)
    w, m, r = (net.nodes[n] for n in names)
    w.cmd("nv_enable MODE 1 1")
    m.cmd("nv_enable MODE 1 0")  # read-only replica: answers refreshes from its cache
    r.cmd("nv_enable MODE 1 0")
    for n in (w, m, r):
        n.cmd("mv_enable COUNTER")
    converge_discovery(net, names)
    net.run(1000)
    w.cmd("nv_set MODE 01020304")
    net.run(300)
    check(any(u[0] == "MODE" and u[-1] == "01020304" for u in r.nvupdates), f"reader update: {r.nvupdates}")
    got = r.val("nv_get MODE", "nv")
    check(got is not None and got.split()[-1] == "01020304", f"reader cache {got}")
    rc, _ = r.cmd("nv_set MODE 09090909", ok=False)
    check(rc == -11, f"read-only write returned {rc}")
    w.cmd("nv_set MODE 05060708")
    net.run(300)
    check(r.val("mv_cached MODE", "nv").split()[-1] == "05060708", "second value")
    # Latest-value cache for a plain managed variable on every hop.
    w.cmd("log COUNTER " + u32(77))
    net.run(200)
    for n in (w, m, r):
        check((n.val("mv_cached COUNTER", "nv") or "").endswith(u32(77)), f"{n.name} did not cache COUNTER")
    # A late joiner behind the read-only replica M asks for the value
    # (stale get -> refresh request) and M answers from its cache.
    late = router(net, "L", "eps=GROUND")
    late.cmd("nv_enable MODE 1 0")
    m.cmd("side late")
    late.cmd("side late")
    net.link("late", "M:late", "L:late")
    converge_discovery(net, names + ["L"])
    check(late.val("nv_get MODE stale=1", "nv") == "none", "late joiner already had a value")
    net.run(1500, until=lambda: bool(late.nvupdates))
    check([u[-1] for u in late.nvupdates] == ["05060708"], f"late joiner refresh: {late.nvupdates}")
    check((late.val("nv_get MODE", "nv") or "").endswith("05060708"), "late joiner cache")
    late.cmd("mv_request MODE")
    net.run(300)


@scenario("p2p")
def sc_p2p(net: Net) -> None:
    """P2P datagrams by hostname and address, and a stream's full life
    cycle (accept, data both ways, close, reset) over a forwarding router."""
    names = ["A", "M", "B"]
    for nm in names:
        router(net, nm)
    chain(net, names)
    a, b = net.nodes["A"], net.nodes["B"]
    b.cmd("p2p_bind 80")
    b.cmd("stream_bind 81")
    a.cmd("stream_bind 5555")
    converge_discovery(net, names)
    a.cmd("p2p_send B 80 1234 " + b"GET /".hex())
    addr = int(a.val("resolve B", "address"))
    a.cmd(f"p2p_send_addr {addr} 80 1235 abcd")
    net.run(300)
    check([(p[0], p[2], p[3], p[4]) for p in b.p2p] ==
          [("A", "1234", "80", b"GET /".hex()), ("A", "1235", "80", "abcd")], f"datagrams: {b.p2p}")
    sid = a.cmd("stream_open B 81 5555")[0]
    net.run(300)
    a.cmd(f"stream_send {sid} 616263")
    a.cmd(f"stream_send {sid} 646566")
    net.run(300)
    kinds_b = [s[0] for s in b.streams]
    check(kinds_b[:1] == ["1"], f"B accept event: {b.streams}")
    data = [s[-1] for s in b.streams if s[0] == "3"]
    check(data == ["616263", "646566"], f"stream data: {data}")
    peer_id = int(b.streams[0][1])
    b.cmd(f"stream_send {peer_id} 7a7a")
    net.run(300)
    check(any(s[0] == "3" and s[-1] == "7a7a" for s in a.streams), f"reply data: {a.streams}")
    a.cmd(f"stream_close {sid}")
    net.run(500)
    check("4" in [s[0] for s in b.streams], f"close event: {b.streams}")
    sid2 = a.cmd("stream_open B 81 5556")[0]
    net.run(300)
    a.cmd(f"stream_reset {sid2}")
    net.run(500)
    check("5" in [s[0] for s in b.streams], f"reset event: {b.streams}")


@scenario("e2e_encryption")
def sc_e2e(net: Net) -> None:
    """End-to-end sealed payloads: keyed receivers decrypt, a keyless
    receiver and a wrong-key receiver get nothing, a relay forwards the
    sealed frame unchanged without the key, keyless senders are refused."""
    a = router(net, "A", "eps=LOGGER", "e2e=1", "key=7")
    b = router(net, "B", "eps=GROUND", "e2e=1", "key=7")
    c = router(net, "C", "eps=GROUND", "e2e=1", "key=7")
    rel = net.node("REL")
    rel.cmd("relay name=REL")
    d = router(net, "D", "eps=GROUND", "e2e=1", "key=7")
    w = router(net, "W", "eps=GROUND", "e2e=1", "key=7")
    for n in (a, b, d):
        n.cmd(f"key 7 {E2E_KEY}")
    w.cmd("key 7 " + "ff" * 32)
    for n in (a, b, c, w):
        n.cmd("side bus")
    rel.cmd("side bus")
    rel.cmd("side far")
    d.cmd("side far")
    net.link("bus", "A:bus", "B:bus", "C:bus", "W:bus", "REL:bus")
    net.link("far", "REL:far", "D:far")
    converge_discovery(net, ["A", "B", "C", "D", "W"])
    a.cmd("log SECRET " + b"attack at dawn".hex())
    a.cmd("log COUNTER " + u32(5))
    net.run(300)
    want = b"attack at dawn".hex()
    check([x.payload for x in b.got("SECRET")] == [want], f"B: {b.got('SECRET')}")
    check([x.payload for x in d.got("SECRET")] == [want], f"D behind relay: {d.got('SECRET')}")
    check(not c.got("SECRET"), "keyless C decrypted a sealed payload")
    check(not w.got("SECRET"), "wrong-key W decrypted a sealed payload")
    check(payloads_u32(c.got("COUNTER")) == [5], "plaintext traffic to C")
    sealed = [h for (_, s, h) in net.links["bus"].frames if s == "A" and frame_kind(h) == "canonical"
              and int(h[:2], 16) & 0x10]
    check(sealed, "no sealed frame on the wire")
    check(want not in sealed[-1], "plaintext visible in the sealed frame")
    fwd = [h for (_, s, h) in net.links["far"].frames if s == "REL"]
    check(sealed[-1] in fwd, "relay changed the sealed frame")
    rc, _ = c.cmd("log SECRET 00", ok=False)
    check(rc < 0, "keyless sender sealed a RequireOn type")


@scenario("transit_receipt_loss", known_issue=True)
def sc_transit_receipt_loss(net: Net) -> None:
    """Known upstream issue: a reliable frame's receipt lost after a transit
    router forwarded the frame is never recovered.

    The sender retransmits, the transit router drops the copies as
    duplicates (SEDSnet 10 duplicate suppression) and never re-sends the
    receipt, so the send stays pending and an ordered stream stalls."""
    names = ["A", "R1", "R2", "B"]
    a = router(net, "A", "eps=LOGGER", tuning=RETRY_TUNING)
    router(net, "R1", tuning=RETRY_TUNING)
    router(net, "R2", tuning=RETRY_TUNING)
    b = router(net, "B", "eps=GROUND", tuning=RETRY_TUNING)
    chain(net, names)
    converge_discovery(net, names)
    heal = net.now + 2000
    net.links["l1"].drop = lambda src, dst, h, n: src == "R1" and frame_type(h) == 1 and net.now < heal
    b.cmd("log REPORT " + u32(1))
    net.run(6000)
    b.cmd("log REPORT " + u32(2))
    net.run(4000)
    check(payloads_u32(a.got("REPORT")) == [1, 2], f"A got {payloads_u32(a.got('REPORT'))}")
    check(b.cmd("pending")[0] == 0, "B still has pending reliable frames")


@scenario("relay_chain")
def sc_relay(net: Net) -> None:
    """Multi-hop relay chain (router - relay - relay - router, plus a router
    on a relay branch): discovery, delivery both ways, reliable and P2P."""
    a = router(net, "A", "eps=LOGGER")
    r1 = net.node("R1")
    r1.cmd("relay name=R1")
    r2 = net.node("R2")
    r2.cmd("relay name=R2")
    b = router(net, "B", "eps=GROUND")
    c = router(net, "C", "eps=PAYLOAD")
    chain(net, ["A", "R1", "R2", "B"], reliable="1")
    r2.cmd("side br")
    c.cmd("side br")
    net.link("br", "R2:br", "C:br")
    b.cmd("p2p_bind 9")
    converge_discovery(net, ["A", "B", "C"])
    check("R1" in known_hosts(a), f"relay missing from A topology: {known_hosts(a)}")
    for i in range(10):
        a.cmd(f"log COUNTER {u32(i)}")
        a.cmd(f"log COMMAND {u32(i)}")
        b.cmd(f"log_string WARN w{i}")
        net.run(20)
    a.cmd("p2p_send B 9 10 beef")
    net.run(2000)
    check(payloads_u32(b.got("COUNTER")) == list(range(10)), f"B: {payloads_u32(b.got('COUNTER'))}")
    check(payloads_u32(c.got("COMMAND")) == list(range(10)), "reliable through relays to C")
    check(len(a.got("WARN")) == 10, "B->A through relays")
    check([p[-1] for p in b.p2p] == ["beef"], f"p2p through relays: {b.p2p}")
    check(a.cmd("pending")[0] == 0, "pending after relay delivery")
    stats = r1.json("stats")
    check(isinstance(stats, dict) and "sides" in json.dumps(stats), "relay runtime stats export")


@scenario("small_packets")
def sc_small(net: Net) -> None:
    """Bounded and compact side transports: chunked sides (max_frame_bytes),
    template/IPv4-like profiles with priority TX, relay small-packet sides."""
    a = router(net, "A", "eps=LOGGER")
    b = router(net, "B", "eps=GROUND")
    rel = net.node("REL")
    rel.cmd("relay name=REL")
    c = router(net, "C", "eps=PAYLOAD")
    a.cmd("side ch kind=profile profile=3 mfb=40 templates=8 prio=1")
    b.cmd("side ch kind=profile profile=3 mfb=40 templates=8")
    net.link("ch", "A:ch", "B:ch")
    a.cmd("side pr kind=small mfb=0 prio=1")
    rel.cmd("side pr kind=profile profile=1 templates=4")
    net.link("pr", "A:pr", "REL:pr")
    rel.cmd("side cs kind=small mfb=32 reliable=1")
    c.cmd("side cs kind=small mfb=32 reliable=1")
    net.link("cs", "REL:cs", "C:cs")
    converge_discovery(net, ["A", "B", "C"])
    blob = bytes((i * 7) & 0xFF for i in range(150)).hex()
    a.cmd("log BLOB " + blob)
    a.cmd("log BULK " + blob)
    for i in range(10):
        a.cmd(f"log COUNTER {u32(i)}")
        a.cmd(f"log COMMAND {u32(i)}")
        net.run(20)
    net.run(1500)
    check([d.payload for d in b.got("BLOB")] == [blob], "B: BLOB over 40-byte IPv4-like frames")
    check(payloads_u32(b.got("COUNTER")) == list(range(10)), f"B: COUNTER {payloads_u32(b.got('COUNTER'))}")
    check([d.payload for d in c.got("BULK")] == [blob], "C: BULK over 32-byte relay frames")
    check(payloads_u32(c.got("COMMAND")) == list(range(10)), f"C: COMMAND {payloads_u32(c.got('COMMAND'))}")
    ch = net.kinds("ch", "A")
    check(ch.get("side-chunk", 0) > 0, f"no chunks on the bounded side: {ch}")
    check(all(len(h) // 2 <= 40 for (_, s, h) in net.links["ch"].frames), "frame above max_frame_bytes")
    check(all(len(h) // 2 <= 32 for (_, s, h) in net.links["cs"].frames), "relay frame above max_frame_bytes")
    check(ch.get("compact", 0) > 0, f"no compact template frames: {ch}")
    rc, _ = a.cmd("log COMMAND 00000000 ts=1", ok=False)
    check(rc == 0, f"reliable send with a route: {rc}")


@scenario("side_policy")
def sc_policy(net: Net) -> None:
    """Runtime tuning and side controls: payload compression, ingress and
    egress switches, route overrides, side removal, multi-path dedupe."""
    a = router(net, "A", "eps=LOGGER")
    b = router(net, "B", "eps=GROUND")
    for n in (a, b):
        n.cmd("tuning payload_compress_threshold=32")
        n.cmd("side p1")
        n.cmd("side p2")
    net.link("p1", "A:p1", "B:p1")
    net.link("p2", "A:p2", "B:p2")
    converge_discovery(net, ["A", "B"])
    big = (b"telemetry " * 30).hex()
    a.cmd("log BLOB " + big)
    a.cmd("log COUNTER " + u32(1))
    net.run(200)
    check([d.payload for d in b.got("BLOB")] == [big], "compressed BLOB (redundant paths: once)")
    check(payloads_u32(b.got("COUNTER")) == [1], "COUNTER exactly once over two paths")
    comp = [h for lk in ("p1", "p2") for (_, s, h) in net.links[lk].frames
            if s == "A" and frame_kind(h) == "canonical" and int(h[:2], 16) & 0x01]
    check(comp and all(len(h) // 2 < len(big) // 2 for h in comp), "no compressed frame on the wire")
    # Egress off on p1 and a route override off on p2: nothing leaves A.
    a.cmd("egress p1 0")
    a.cmd("route local p2 0")
    a.cmd("log COUNTER " + u32(2))
    net.run(200)
    check(payloads_u32(b.got("COUNTER")) == [1], "traffic left A with egress/routes off")
    a.cmd("route local p2 1")
    net.run(100)
    a.cmd("log COUNTER " + u32(3))
    net.run(200)
    check(3 in payloads_u32(b.got("COUNTER")), "route re-enabled")
    # Ingress off on B for p2: A's frames on p2 are ignored there.
    b.cmd("ingress p2 0")
    a.cmd("remove_side p1")
    a.cmd("log COUNTER " + u32(4))
    net.run(200)
    check(4 not in payloads_u32(b.got("COUNTER")), "ingress-disabled side delivered")
    b.cmd("ingress p2 1")
    a.cmd("log COUNTER " + u32(5))
    net.run(200)
    check(5 in payloads_u32(b.got("COUNTER")), "ingress re-enabled")
    stats = a.json("stats")
    check(isinstance(stats, dict), "runtime stats JSON")
    check(isinstance(a.json("memory"), dict), "memory layout JSON")


# ----------------------------------------------------------------------------
# Runner
# ----------------------------------------------------------------------------

@dataclass
class Outcome:
    status: str  # PASS / FAIL / SKIP
    detail: str
    frames: dict[str, list[tuple[int, str, str]]]
    transcripts: dict[str, list[str]]
    impls: dict[str, str]
    seconds: float


def run_scenario(builder: Builder, name: str, spec: str, seed: int) -> Outcome:
    fn, variant, _ = SCENARIOS[name]
    schema = builder.work / "interop-schema.json"  # fixed path: it appears in transcripts
    schema.write_text(json.dumps(SCHEMA, indent=1))
    ctx = Ctx(builder, spec, seed, str(schema))
    net = Net(ctx)
    t0 = time.monotonic()
    status, detail = "PASS", ""
    try:
        fn(net)
    except Skip as e:
        status, detail = "SKIP", str(e)
    except AssertionError as e:
        status, detail = "FAIL", str(e)
    except (NodeError, RuntimeError) as e:
        status, detail = "FAIL", f"{type(e).__name__}: {e}"
        if VERBOSE:
            traceback.print_exc()
    finally:
        net.close()
    frames = {n.name: n.tx_log for n in net.nodes.values()}
    transcripts = {n.name: n.transcript for n in net.nodes.values()}
    impls = {n.name: n.impl for n in net.nodes.values()}
    return Outcome(status, detail, frames, transcripts, impls, time.monotonic() - t0)


def compare_frames(ref: Outcome, cand: Outcome) -> Optional[str]:
    """First difference between two runs' transmitted frames, or None."""
    for node in ref.frames:
        a, b = ref.frames[node], cand.frames.get(node, [])
        for i, (x, y) in enumerate(zip(a, b)):
            if x != y:
                return (f"{node} frame #{i}: t={x[0]} side={x[1]} ({ref.impls[node]})\n"
                        f"        {x[2]}\n      vs t={y[0]} side={y[1]} ({cand.impls.get(node)})\n        {y[2]}")
        if len(a) != len(b):
            return f"{node}: {len(a)} frames ({ref.impls[node]}) vs {len(b)} ({cand.impls.get(node)})"
    # Same frames: the C API results and callbacks must agree as well.
    for node in ref.transcripts:
        a, b = ref.transcripts[node], cand.transcripts.get(node, [])
        for x, y in zip(a, b):
            if x != y:
                return (f"{node} API transcript ({ref.impls[node]} vs {cand.impls.get(node)}):\n"
                        f"        {x[:400]}\n      vs\n        {y[:400]}")
        if len(a) != len(b):
            return f"{node}: transcript length {len(a)} vs {len(b)}"
    return None


def describe(spec: str) -> str:
    return spec


def main(argv: Optional[list[str]] = None) -> int:
    global VERBOSE
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--impl", action="append", default=None, metavar="SPEC",
                    help="node implementations: rust, cpp, mixed (first node C++, alternating), mixed-inv, "
                         "or NODE=impl,...,*=impl. Repeatable. Default: rust")
    ap.add_argument("--matrix", action="store_true",
                    help="run every scenario under cpp, mixed and mixed-inv, plus --equal cpp (the C++ port check)")
    ap.add_argument("--equal", metavar="SPEC", action="append", default=None,
                    help="byte-equality: run each scenario all-Rust and under SPEC (e.g. cpp, mixed, rust) and "
                         "diff every transmitted frame")
    ap.add_argument("-s", "--scenario", action="append", help="scenario name (repeatable); default all")
    ap.add_argument("--list", action="store_true", help="list scenarios and exit")
    ap.add_argument("--known-issues", action="store_true",
                    help="also run scenarios that reproduce known upstream 11.0.0 defects (expected to fail)")
    ap.add_argument("--seed", type=int, default=20261228, help="link impairment seed")
    ap.add_argument("--upstream", default=os.environ.get("SEDSNET_UPSTREAM", str(DEFAULT_UPSTREAM)),
                    help="upstream SEDSnet git checkout (read-only; exported with git archive)")
    ap.add_argument("--upstream-tree", default=os.environ.get("SEDSNET_UPSTREAM_TREE"),
                    help="already-extracted upstream source tree to build in (instead of exporting)")
    ap.add_argument("--work-dir", default=os.environ.get("SEDSNET_INTEROP_WORK", str(REPO / "build" / "interop")),
                    help="scratch directory for the upstream copy, Cargo targets and node binaries")
    ap.add_argument("--cpp-build-root", default=str(REPO / "build"),
                    help="where the C++ port is configured (interop-cpp-<variant> below it)")
    ap.add_argument("--node", action="append", metavar="IMPL[:VARIANT]=PATH",
                    help="use a prebuilt node binary (e.g. cpp:default=build/x/tests/interop/sedsnet_interop_node)")
    ap.add_argument("--no-cpp-build", action="store_true",
                    help="never configure/build the C++ port; scenarios needing a missing C++ variant are skipped")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args(argv)
    VERBOSE = args.verbose

    if args.list:
        for name, (_, variant, doc) in SCENARIOS.items():
            tag = " (known upstream issue)" if name in KNOWN_ISSUES else ""
            print(f"{name:22} [{variant}]{tag} {doc}")
        return 0
    names = args.scenario or [n for n in SCENARIOS if args.known_issues or n not in KNOWN_ISSUES]
    for n in names:
        if n not in SCENARIOS:
            ap.error(f"unknown scenario {n!r} (see --list)")
    specs = args.impl or ([] if (args.equal and not args.matrix) else ["rust"])
    equals = list(args.equal or [])
    if args.matrix:
        specs = [s for s in ["cpp", "mixed", "mixed-inv"] if s not in specs] + [s for s in specs if s != "rust"]
        if "cpp" not in equals:
            equals.append("cpp")

    builder = Builder(args)
    failures = 0
    results: list[str] = []
    t_all = time.monotonic()
    for spec in specs:
        log(f"== implementations: {describe(spec)}")
        for name in names:
            out = run_scenario(builder, name, spec, args.seed)
            line = f"{out.status:4} {name:22} [{spec}] {out.seconds:5.1f}s"
            if out.detail:
                line += f"  {out.detail}"
            log("  " + line)
            results.append(line)
            failures += out.status == "FAIL"
    for spec in equals:
        log(f"== byte equality: rust vs {spec}")
        for name in names:
            ref = run_scenario(builder, name, "rust", args.seed)
            cand = run_scenario(builder, name, spec, args.seed)
            if "SKIP" in (ref.status, cand.status):
                status, detail = "SKIP", ref.detail or cand.detail
            else:
                diff = compare_frames(ref, cand)
                n = sum(len(v) for v in ref.frames.values())
                status = "FAIL" if diff else "PASS"
                detail = f"first difference: {diff}" if diff else f"{n} frames identical"
                if ref.status == "FAIL" or cand.status == "FAIL":
                    status = "FAIL"
                    detail += f" (assertions: rust {ref.status} {ref.detail} / {spec} {cand.status} {cand.detail})"
            line = f"{status:4} {name:22} [rust={spec}] {ref.seconds + cand.seconds:5.1f}s  {detail}"
            log("  " + line)
            results.append(line)
            failures += status == "FAIL"
    log(f"== {len(results)} runs, {failures} failed, {time.monotonic() - t_all:.1f}s")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
