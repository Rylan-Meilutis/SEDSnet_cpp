//! Embedded-build schema goldens for the C++ port (upstream's lib tests do
//! not build without std, so this is an integration test using the public
//! API): save as tests/cpp_golden_emb.rs in a scratch copy of upstream and run
//!   CPP_GOLDEN_OUT=disc_emb.txt cargo test --no-default-features --features embedded --test cpp_golden_emb
#![allow(dead_code, unused_imports, unused_variables)]
use sedsnet::config::{OwnedDataTypeDefinition, OwnedEndpointDefinition, OwnedRuntimeSchemaSnapshot, RuntimeSchemaSnapshot, EndpointDefinition, DataTypeDefinition};
use sedsnet::discovery::*;
use sedsnet::packet::Packet;
use sedsnet::config::{DataEndpoint, DataType};
use sedsnet::{E2eEncryptionPolicy, MessageClass, MessageDataType, MessageElement, ReliableMode, TelemetryError, TelemetryResult};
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
        MessageElement::Static(c, d, k) => format!("S{},{},{}", c, (*d as u8), (*k as u8)),
        MessageElement::Dynamic(d, k) => format!("D{},{}", (*d as u8), (*k as u8)),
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
            t.id.0, t.name, t.description, element(&t.element), (t.reliable as u8), t.priority,
            (t.e2e_encryption as u8), eps(&t.endpoints)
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


#[test]
fn cpp_golden_embedded_schema() {
    let Ok(path) = std::env::var("CPP_GOLDEN_OUT") else { return };
    let mut o = std::fs::File::create(path).unwrap();
    let ts = 1_700_000_000_123u64;
    let mut built: Vec<(&str, Packet)> = Vec::new();
    built.push(("schema_owned", build_discovery_schema_from_owned_snapshot("GS", ts, sample_owned_schema()).unwrap()));
    static EPS: [DataEndpoint; 2] = [DataEndpoint(0x7100_0001), DataEndpoint(0x7100_0002)];
    let static_schema = RuntimeSchemaSnapshot {
        endpoints: vec![EndpointDefinition { id: DataEndpoint(0x7100_0001), name: "GOLD_SINK", description: "golden sink", link_local_only: true }],
        types: vec![DataTypeDefinition {
            id: DataType(0x7200_0003), name: "GOLD_U16", description: "pair",
            element: MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Error),
            endpoints: &EPS, reliable: ReliableMode::Unordered, priority: 3, e2e_encryption: E2eEncryptionPolicy::PreferOff,
        }],
    };
    built.push(("schema_static", build_discovery_schema_from_snapshot("GS", ts, static_schema).unwrap()));
    // The std encoding (with descriptions, versions 1-3) decoded by an embedded node.
    let mut v2 = built[1].1.payload().to_vec();
    for (name, pkt) in &built {
        writeln!(o, "MSG {name} {} {}", pkt.data_type().0, hx(pkt.payload())).unwrap();
    }
    for (name, pkt) in &built {
        for (m, p) in mutations(pkt.payload()) {
            writeln!(o, "DEC {name} {m} {}", res(decode_discovery_schema_payload(&p), schema)).unwrap();
        }
    }
}
