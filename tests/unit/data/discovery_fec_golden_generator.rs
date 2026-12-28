//! Scratch-only golden generator for the C++ port: discovery messages and
//! packet FEC. Discovery lines go to $CPP_GOLDEN_OUT, FEC lines to
//! $CPP_GOLDEN_FEC_OUT; FEC decode cases read the wire (FENC lines) of
//! $CPP_GOLDEN_WIRE instead of encoding when it is set (XOR builds).
//!
//! In a scratch copy of upstream 6b8f12a, save as src/cpp_golden.rs, add
//! `#[cfg(test)] mod cpp_golden;` to src/lib.rs, then:
//!   CPP_GOLDEN_OUT=disc_std.txt CPP_GOLDEN_FEC_OUT=fec_rs.txt cargo test --lib cpp_golden
//!   CPP_GOLDEN_FEC_OUT=fec_xor_enc.txt cargo test --lib --features fec-xor cpp_golden_fec
//!   CPP_GOLDEN_FEC_OUT=fec_xor_dec.txt CPP_GOLDEN_WIRE=fec_rs.txt cargo test --lib --features fec-xor cpp_golden_fec
//!   (fec-decode-xor: --no-default-features --features std,timesync,fec-decode-xor gives the same file)
//! discovery_golden_embedded_generator.rs (tests/cpp_golden_emb.rs) runs with
//! --no-default-features --features embedded, then
//! discovery_fec_golden_compact.py writes the files in this directory.
#![allow(dead_code, unused_imports, unused_variables, unused_mut)]
extern crate std;
use crate::config::{
    OwnedDataTypeDefinition, OwnedEndpointDefinition, OwnedRuntimeSchemaSnapshot,
    RuntimeSchemaSnapshot, EndpointDefinition, DataTypeDefinition,
};
use crate::discovery::*;
use crate::packet::Packet;
use crate::{DataEndpoint, DataType, E2eEncryptionPolicy, MessageClass, MessageDataType, MessageElement, ReliableMode, TelemetryError, TelemetryResult};
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;
use std::format;
use std::io::Write;

fn hx(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}
fn unhx(s: &str) -> Vec<u8> {
    (0..s.len() / 2).map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap()).collect()
}
fn fnv(s: &str) -> String {
    let mut h: u64 = 0xcbf29ce484222325;
    for b in s.as_bytes() {
        h ^= *b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    format!("{h:016x}")
}
fn err_s(e: &TelemetryError) -> String {
    format!("{e:?}")
}
fn eps(e: &[DataEndpoint]) -> String {
    e.iter().map(|x| x.0.to_string()).collect::<Vec<_>>().join(",")
}
fn tys(e: &[DataType]) -> String {
    e.iter().map(|x| x.0.to_string()).collect::<Vec<_>>().join(",")
}
fn strs<S: AsRef<str>>(e: &[S]) -> String {
    e.iter().map(|x| x.as_ref().to_string()).collect::<Vec<_>>().join("|")
}
fn caps(c: &LinkCapabilities) -> String {
    format!(
        "{},{},{},{},{},{}",
        c.version, c.flags, c.profile, c.max_frame_bytes, c.compact_header_target_bytes, c.max_side_transport_templates
    )
}
fn addr(a: &AddressAdvertisement) -> String {
    format!(
        "{};{};{};{};{};{};{};{};{};{};{}",
        a.hostname, a.address, a.requested_address, a.mode, a.state, a.birth_ms, a.owner_hash,
        eps(&a.reachable_endpoints), tys(&a.reachable_network_variables), strs(&a.reachable_timesync_sources),
        caps(&a.link_capabilities)
    )
}
fn boards(b: &[TopologyBoardNode]) -> String {
    b.iter()
        .map(|n| format!("{}:{}:{}:{}", n.sender_id, eps(&n.reachable_endpoints), strs(&n.reachable_timesync_sources), strs(&n.connections)))
        .collect::<Vec<_>>()
        .join("/")
}
fn element(e: &MessageElement) -> String {
    match e {
        MessageElement::Static(c, d, k) => format!("S{},{},{}", c, crate::config::message_data_type_code(*d), crate::config::message_class_code(*k)),
        MessageElement::Dynamic(d, k) => format!("D{},{}", crate::config::message_data_type_code(*d), crate::config::message_class_code(*k)),
    }
}
fn schema(s: &OwnedRuntimeSchemaSnapshot) -> String {
    let mut out = String::new();
    for e in &s.endpoints {
        out += &format!("E{},{},{},{};", e.id.0, e.link_local_only as u8, e.name, e.description);
    }
    for t in &s.types {
        out += &format!(
            "T{},{},{},{},{},{},{},{};",
            t.id.0, t.name, t.description, element(&t.element), crate::config::reliable_code(t.reliable), t.priority,
            crate::config::e2e_encryption_policy_code(t.e2e_encryption), eps(&t.endpoints)
        );
    }
    out
}
fn res<T>(r: TelemetryResult<T>, f: impl Fn(&T) -> String) -> String {
    match r {
        Ok(v) => format!("O:{}", fnv(&f(&v))),
        Err(e) => format!("E:{}", err_s(&e)),
    }
}

fn mutations(payload: &[u8]) -> Vec<(String, Vec<u8>)> {
    let mut out = Vec::new();
    out.push(("base".to_string(), payload.to_vec()));
    for n in 0..payload.len() {
        out.push((format!("t{n}"), payload[..n].to_vec()));
    }
    for i in 0..payload.len() {
        for b in [0u8, 3, 7] {
            let mut p = payload.to_vec();
            p[i] ^= 1 << b;
            out.push((format!("f{i}.{b}"), p));
        }
    }
    let mut p = payload.to_vec();
    p.push(0);
    out.push(("x".to_string(), p));
    out
}

fn mk(ty: DataType, payload: &[u8]) -> TelemetryResult<Packet> {
    Packet::new(ty, &[DataEndpoint::Discovery], "GS", 0, payload.to_vec().into())
}

fn sample_caps() -> LinkCapabilities {
    LinkCapabilities {
        version: 1,
        flags: LINK_CAPABILITY_CHUNKING | LINK_CAPABILITY_FEC | LINK_CAPABILITY_FEC_DECODE,
        profile: LINK_PROFILE_TEMPLATE,
        max_frame_bytes: 255,
        compact_header_target_bytes: 40,
        max_side_transport_templates: 8,
    }
}
fn sample_address() -> AddressAdvertisement {
    AddressAdvertisement {
        hostname: "flight-computer".into(),
        address: 0x0A00_0002,
        requested_address: 0x0A00_0002,
        mode: ADDRESS_MODE_REQUESTED,
        state: ADDRESS_STATE_APPROVED,
        birth_ms: 123_456_789,
        owner_hash: 0xDEAD_BEEF_0123_4567,
        reachable_endpoints: vec![DataEndpoint(4001), DataEndpoint::Discovery, DataEndpoint(77), DataEndpoint(4001)],
        reachable_network_variables: vec![DataType(5005), DataType(42), DataType(5005)],
        reachable_timesync_sources: vec!["gps".into(), "".into(), "atomic".into(), "gps".into()],
        link_capabilities: sample_caps(),
    }
}
fn sample_boards() -> Vec<TopologyBoardNode> {
    vec![
        TopologyBoardNode {
            sender_id: "VB".into(),
            reachable_endpoints: vec![DataEndpoint(401), DataEndpoint::TimeSync, DataEndpoint(400)],
            reachable_timesync_sources: vec!["UTC".into(), "GPS".into()],
            connections: vec!["GS".into(), "VB".into(), "AB".into()],
        },
        TopologyBoardNode {
            sender_id: "AB".into(),
            reachable_endpoints: vec![DataEndpoint(400)],
            reachable_timesync_sources: vec!["UTC".into()],
            connections: vec!["GS".into()],
        },
        TopologyBoardNode {
            sender_id: "GS".into(),
            reachable_endpoints: vec![],
            reachable_timesync_sources: vec![],
            connections: vec!["AB".into(), "VB".into()],
        },
    ]
}
fn canonical_boards() -> Vec<TopologyBoardNode> {
    let mut b = sample_boards();
    normalize_topology_boards(&mut b);
    b
}
fn sample_owned_schema() -> OwnedRuntimeSchemaSnapshot {
    OwnedRuntimeSchemaSnapshot {
        endpoints: vec![
            OwnedEndpointDefinition { id: DataEndpoint(0x7100_0001), name: "GOLD_SINK".into(), description: "golden sink".into(), link_local_only: false },
            OwnedEndpointDefinition { id: DataEndpoint(0x7100_0002), name: "GOLD_IPC".into(), description: String::new(), link_local_only: true },
        ],
        types: vec![
            OwnedDataTypeDefinition {
                id: DataType(0x7200_0001),
                name: "GOLD_F32".into(),
                description: "three floats".into(),
                element: MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data),
                endpoints: vec![DataEndpoint(0x7100_0001)],
                reliable: ReliableMode::Ordered,
                priority: 7,
                e2e_encryption: E2eEncryptionPolicy::PreferOn,
            },
            OwnedDataTypeDefinition {
                id: DataType(0x7200_0002),
                name: "GOLD_STR".into(),
                description: String::new(),
                element: MessageElement::Dynamic(MessageDataType::String, MessageClass::Warning),
                endpoints: vec![DataEndpoint(0x7100_0001), DataEndpoint(0x7100_0002)],
                reliable: ReliableMode::None,
                priority: 200,
                e2e_encryption: E2eEncryptionPolicy::RequireOn,
            },
        ],
    }
}

fn out_file(var: &str) -> Option<std::fs::File> {
    std::env::var(var).ok().map(|p| std::fs::File::create(p).unwrap())
}

fn discovery_lines(o: &mut impl Write) {
    let ts = 1_700_000_000_123u64;
    let mut built: Vec<(&str, Packet)> = Vec::new();
    built.push(("announce", build_discovery_announce("GS", ts, &[DataEndpoint(77), DataEndpoint::Discovery, DataEndpoint(4001), DataEndpoint(77)]).unwrap()));
    built.push(("announce_empty", build_discovery_announce("GS", ts, &[]).unwrap()));
    built.push(("timesync_sources", build_discovery_timesync_sources("GS", ts, &["gps", "atomic", "gps", ""]).unwrap()));
    built.push(("topology_request", build_discovery_topology_request("GS", ts).unwrap()));
    built.push(("schema_request", build_discovery_schema_request("GS", ts).unwrap()));
    built.push(("scoped_schema_request", build_scoped_discovery_schema_request("GS", ts, &[0x0A00_0002, 7, 0xFFFF_FFFF]).unwrap()));
    built.push(("leave", build_discovery_leave("GS", ts).unwrap()));
    built.push(("link_capabilities", build_discovery_link_capabilities("GS", ts, sample_caps()).unwrap()));
    built.push(("address", build_discovery_address("flight-computer", ts, &sample_address()).unwrap()));
    built.push(("managed_variable_request", build_managed_variable_request("GS", ts, DataType(5005)).unwrap()));
    built.push(("topology", build_discovery_topology("GS", ts, &sample_boards()).unwrap()));
    built.push(("topology_canonical", build_discovery_topology("GS", ts, &canonical_boards()).unwrap()));
    let cb = canonical_boards();
    built.push(("topology_delta", build_discovery_topology_delta("GS", ts, &cb[1..], &["ZZ".into(), "OLD".into(), "ZZ".into()]).unwrap()));
    built.push(("topology_delta_noncanonical", build_discovery_topology_delta("GS", ts, &sample_boards()[..2], &[]).unwrap()));
    built.push(("schema_owned", build_discovery_schema_from_owned_snapshot("GS", ts, sample_owned_schema()).unwrap()));
    static EPS: [DataEndpoint; 2] = [DataEndpoint(0x7100_0001), DataEndpoint(0x7100_0002)];
    let static_schema = RuntimeSchemaSnapshot {
        endpoints: vec![EndpointDefinition { id: DataEndpoint(0x7100_0001), name: "GOLD_SINK", description: "golden sink", link_local_only: true }],
        types: vec![DataTypeDefinition {
            id: DataType(0x7200_0003),
            name: "GOLD_U16",
            description: "pair",
            element: MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Error),
            endpoints: &EPS,
            reliable: ReliableMode::Unordered,
            priority: 3,
            e2e_encryption: E2eEncryptionPolicy::PreferOff,
        }],
    };
    built.push(("schema_static", build_discovery_schema_from_snapshot("GS", ts, static_schema).unwrap()));
    for (name, pkt) in &built {
        let framed = crate::wire_format::pack_packet(&pkt.clone().with_nonce(7));
        writeln!(o, "MSG {name} {} {} {}", pkt.data_type().0, hx(pkt.payload()), hx(&framed)).unwrap();
    }
    // Delta derivation and election.
    let mut prev = canonical_boards();
    let mut cur = prev.clone();
    cur[0].connections.push("ZZ".into());
    cur.remove(1);
    cur.push(TopologyBoardNode { sender_id: "NEW".into(), reachable_endpoints: vec![DataEndpoint(9)], reachable_timesync_sources: vec![], connections: vec![] });
    normalize_topology_boards(&mut cur);
    let (b, r) = topology_delta(&prev, &cur);
    writeln!(o, "DELTA {} {}", fnv(&boards(&b)), fnv(&strs(&r))).unwrap();
    writeln!(o, "LINKS {}", topology_links_from_boards(&sample_boards()).iter().map(|l| format!("{}-{}", l.source, l.target)).collect::<Vec<_>>().join(",")).unwrap();
    let (se, ss) = summarize_topology_boards(&sample_boards());
    writeln!(o, "SUMMARY {} {}", eps(&se), strs(&ss)).unwrap();
    writeln!(o, "ELECT {} {}", elect_discovery_master("GS", &sample_boards()), elect_discovery_master("ZZZ", &[])).unwrap();

    let retained = canonical_boards();
    let topo_cases: Vec<(&str, Vec<u8>)> = built.iter().filter(|(n, _)| n.starts_with("topology") && *n != "topology_request").map(|(n, p)| (*n, p.payload().to_vec())).collect();
    for (name, pkt) in &built {
        let payload = pkt.payload().to_vec();
        for (m, p) in mutations(&payload) {
            let line = match *name {
                "announce" | "announce_empty" => res(decode_discovery_payload(&p), |v| eps(v)),
                "timesync_sources" => res(decode_discovery_timesync_sources_payload(&p), |v| strs(v)),
                "scoped_schema_request" | "schema_request" => match schema_request_targets(&p) {
                    Some(t) => format!("O:{}", hx(t)),
                    None => "N".into(),
                },
                "link_capabilities" | "topology_request" | "leave" => match mk(DataType::DiscoveryLinkCapabilities, &p) {
                    Ok(pk) => res(decode_discovery_link_capabilities(&pk), caps),
                    Err(e) => format!("P:{}", err_s(&e)),
                },
                "address" => {
                    let v = match decode_address_view(&p) {
                        Ok(v) => format!(
                            "O:{}",
                            fnv(&format!(
                                "{};{};{};{};{};{};{};{};{};{};{}",
                                v.hostname, v.address, v.requested_address, v.mode, v.state, v.birth_ms, v.owner_hash,
                                eps(&v.endpoints().collect::<Vec<_>>()), tys(&v.variables().collect::<Vec<_>>()),
                                strs(&v.sources().collect::<Vec<_>>()), caps(&v.link_capabilities)
                            ))
                        ),
                        Err(e) => format!("E:{}", err_s(&e)),
                    };
                    let d = match mk(DataType::DiscoveryAddress, &p) {
                        Ok(pk) => res(decode_discovery_address(&pk), addr),
                        Err(e) => format!("P:{}", err_s(&e)),
                    };
                    format!("{v} {d}")
                }
                "managed_variable_request" => match mk(DataType::ManagedVariableRequest, &p) {
                    Ok(pk) => res(decode_managed_variable_request(&pk), |t| t.0.to_string()),
                    Err(e) => format!("P:{}", err_s(&e)),
                },
                n if n.starts_with("topology") => {
                    let full = res(decode_discovery_topology_payload(&p), |b| boards(b));
                    let upd = match mk(DataType::DiscoveryTopology, &p) {
                        Ok(pk) => res(decode_discovery_topology_update(&pk), |u| {
                            let mut r = retained.clone();
                            let changed = apply_topology_update(&mut r, u.clone());
                            format!("{}#{}#{}#{}#{}", u.incremental, boards(&u.boards), strs(&u.removed), changed, boards(&r))
                        }),
                        Err(e) => format!("P:{}", err_s(&e)),
                    };
                    let m = match topology_payload_matches_retained(&p, &retained) {
                        None => "N".to_string(),
                        Some(b) => b.to_string(),
                    };
                    let inc = topology_payload_is_incremental(&p);
                    format!("{full} {upd} {m} {inc}")
                }
                n if n.starts_with("schema") => {
                    let d = res(decode_discovery_schema_payload(&p), schema);
                    let c = res(scan_changes(&p), |(k, s)| format!("{k}#{}", schema(s)));
                    format!("{d} {c}")
                }
                _ => continue,
            };
            writeln!(o, "DEC {name} {m} {line}").unwrap();
        }
    }
}

fn scan_changes(p: &[u8]) -> TelemetryResult<(bool, OwnedRuntimeSchemaSnapshot)> {
    let known = discovery_schema_payload_is_fully_known(p)?;
    let changed = decode_schema_changes(p)?;
    Ok((known, changed))
}

// ------------------------------------------------------------------ FEC

#[cfg(sedsnet_fec_rx)]
mod fecgen {
    use super::*;
    use crate::crc32::crc32;
    use crate::fec::*;

    pub fn frame(seed: u32, len: usize) -> Vec<u8> {
        let mut f: Vec<u8> = (0..len)
            .map(|i| (seed.wrapping_mul(2654435761).wrapping_add(i as u32 * 7919) >> 8) as u8)
            .collect();
        f[0] &= 0x1F;
        let crc = crc32(&f);
        f.extend_from_slice(&crc.to_le_bytes());
        f
    }

    pub struct Case {
        pub name: String,
        pub wire: Vec<Vec<u8>>,
        pub r: u8,
    }

    pub const CASES: &[(u8, u8, usize, u32, usize, usize)] = &[
        // k, r, mtu, frames, base len, len step
        (4, 1, 0, 8, 20, 3),
        (2, 1, 0, 6, 30, 0),
        (8, 2, 0, 16, 10, 13),
        (5, 3, 24, 10, 33, 5),
        (10, 4, 40, 10, 5, 37),
        (3, 2, 16, 9, 20, 1),
        (16, 1, 64, 20, 60, 0),
        (6, 2, 20, 6, 30, 1),
        (32, 4, 0, 32, 8, 3),
        (4, 1, 24, 8, 40, 5),
        (7, 3, 0, 10, 12, 11),
    ];

    #[cfg(feature = "fec")]
    pub fn encode(k: u8, r: u8, mtu: usize, n: u32, base: usize, step: usize) -> Vec<Vec<u8>> {
        let mut enc = FecEncoder::new(FecParams::new(k, r, 0));
        let mut wire = Vec::new();
        for s in 0..n {
            let f = frame(1000 * u32::from(k) + 10 * u32::from(r) + s, base + step * (s as usize % 7));
            wire.push(f.clone());
            if enc.protect(&f, 0) {
                enc.emit_repairs_split(mtu, |b| {
                    wire.push(b.to_vec());
                    Ok::<(), ()>(())
                })
                .unwrap();
            }
        }
        enc.emit_repairs_split(mtu, |b| {
            wire.push(b.to_vec());
            Ok::<(), ()>(())
        })
        .unwrap();
        wire
    }

    pub fn decode(wire: &[Vec<u8>], lost: &[usize], window: u8) -> String {
        let mut dec = FecDecoder::new(window);
        let mut got = String::new();
        for (n, f) in wire.iter().enumerate() {
            if lost.contains(&n) {
                continue;
            }
            if is_repair(f) {
                dec.accept_repair(f, |r| {
                    got += &hx(r);
                    got += ",";
                });
            } else {
                dec.accept_source(f);
            }
        }
        let s = dec.stats();
        format!(
            "{} {} {} {} {:?} {} {}",
            s.recovered_frames, s.unrecoverable_blocks, s.repair_frames_received, s.loss_permille,
            dec.recent_loss_permille(), dec.window(), fnv(&got)
        )
    }

    pub fn patterns(n: usize, r: u8) -> Vec<Vec<usize>> {
        let mut out: Vec<Vec<usize>> = (0..n).map(|i| vec![i]).collect();
        for a in 0..n {
            for b in a + 1..n {
                out.push(vec![a, b]);
            }
        }
        if r >= 3 && n <= 20 {
            for a in 0..n {
                for b in a + 1..n {
                    for c in b + 1..n {
                        out.push(vec![a, b, c]);
                    }
                }
            }
        }
        out
    }

    pub fn dec_lines(o: &mut impl Write, cases: &[Case]) {
        for c in cases {
            for (wi, window) in [0u8, 12].iter().enumerate() {
                writeln!(o, "FDEC {} w{} - {}", c.name, window, decode(&c.wire, &[], *window)).unwrap();
            }
            for lost in patterns(c.wire.len(), c.r) {
                let key = lost.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(".");
                writeln!(o, "FDEC {} w0 {} {}", c.name, key, decode(&c.wire, &lost, 0)).unwrap();
            }
            // Mutated repairs: flip bits of the first two repairs, with the
            // first source lost.
            let repairs: Vec<usize> = c.wire.iter().enumerate().filter(|(_, f)| is_repair(f)).map(|(i, _)| i).take(2).collect();
            for &ri in &repairs {
                for i in 0..c.wire[ri].len() {
                    for b in [0u8, 4, 7] {
                        let mut w = c.wire.clone();
                        w[ri][i] ^= 1 << b;
                        // Fix the CRC so the mutation reaches the parser.
                        let n = w[ri].len() - 4;
                        let crc = crc32(&w[ri][..n]);
                        w[ri][n..].copy_from_slice(&crc.to_le_bytes());
                        writeln!(o, "FMUT {} r{} {}.{} {}", c.name, ri, i, b, decode(&w, &[0], 0)).unwrap();
                    }
                }
            }
        }
    }
}

#[test]
fn cpp_golden_discovery() {
    let Some(mut o) = out_file("CPP_GOLDEN_OUT") else { return };
    discovery_lines(&mut o);
}

#[cfg(sedsnet_fec_rx)]
#[test]
fn cpp_golden_fec() {
    use crate::fec::*;
    use fecgen::*;
    let Some(mut o) = out_file("CPP_GOLDEN_FEC_OUT") else { return };
    let mut cases = Vec::new();
    if let Ok(path) = std::env::var("CPP_GOLDEN_WIRE") {
        let text = std::fs::read_to_string(path).unwrap();
        for line in text.lines() {
            let parts: Vec<&str> = line.split(' ').collect();
            if parts[0] == "FENC" {
                let r: u8 = parts[3].parse().unwrap();
                cases.push(Case { name: parts[1].to_string(), wire: parts[6].split(',').map(unhx).collect(), r });
            }
        }
    } else {
        #[cfg(feature = "fec")]
        for &(k, r, mtu, n, base, step) in CASES {
            let wire = encode(k, r, mtu, n, base, step);
            let name = format!("k{k}r{r}m{mtu}");
            writeln!(
                o,
                "FENC {name} {k} {r} {mtu} {} {}",
                FEC_MAX_R,
                wire.iter().map(|f| hx(f)).collect::<Vec<_>>().join(",")
            )
            .unwrap();
            cases.push(Case { name, wire, r });
        }
    }
    dec_lines(&mut o, &cases);
}
