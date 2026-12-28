//! Golden generator for the C++ port's side_transport / side_peek /
//! wire_bundle / batch / lz_lite tests (tests/unit/side_bundle_golden_test.cpp).
//!
//! Scratch-only: copy upstream sedsnet (commit 6b8f12a) to a scratch
//! directory, add this file as src/tests/side_bundle_golden.rs with
//! `mod side_bundle_golden;` in src/tests/mod.rs, then run
//!
//!   GOLD_OUT=<file> cargo test --lib --features batch-zstd \
//!       side_bundle_golden_dump -- --nocapture --test-threads=1
//!
//! and copy <file> to tests/unit/data/side_bundle_golden.txt. Every line is
//! `key value`. Frames are lowercase hex; decode outcomes are `ok:<n>:<fnv>`
//! (frames delivered and the FNV-1a 64 of their `len u32 LE | bytes`), or
//! `err:<Debug of the error>`.
use crate::config::DataEndpoint;
use crate::packet::Packet;
use crate::side_peek::{SideFrameKind, SideFramePeeker};
use crate::side_transport::*;
use crate::wire_bundle::batch::{BatchOptions, BatchWriter, OuterCodec, pack_batch, unpack_batch};
use crate::wire_bundle::{BundleWriter, lz_lite, pack_bundle, unpack_bundle};
use crate::wire_format::{self, ReliableHeader, ReliableOrigin};
use crate::{DataType, MessageClass, MessageDataType, MessageElement, ReliableMode, TelemetryResult};
use std::fmt::Write as _;
use std::sync::Arc;

struct Out(String);
impl Out {
    fn put(&mut self, key: &str, value: impl core::fmt::Display) {
        writeln!(self.0, "{key} {value}").unwrap();
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn fnv(frames: &[Vec<u8>]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for f in frames {
        for b in (f.len() as u32).to_le_bytes().iter().chain(f.iter()) {
            h ^= u64::from(*b);
            h = h.wrapping_mul(0x100_0000_01b3);
        }
    }
    h
}

fn outcome(r: TelemetryResult<usize>, frames: &[Vec<u8>]) -> String {
    match r {
        Ok(n) => format!("ok:{n}:{:016x}", fnv(frames)),
        Err(e) => format!("err:{e:?}"),
    }
}

fn bundle_outcome(bytes: &[u8]) -> String {
    let mut frames = Vec::new();
    let r = unpack_bundle(bytes, &mut |f| {
        frames.push(f.to_vec());
        Ok(())
    });
    outcome(r, &frames)
}

fn batch_outcome(bytes: &[u8]) -> String {
    let mut frames = Vec::new();
    let r = unpack_batch(bytes, &mut |f| {
        frames.push(f.to_vec());
        Ok(())
    });
    outcome(r, &frames)
}

fn ty(name: &str, element: MessageElement, reliable: ReliableMode) -> DataType {
    crate::tests::ensure_common_test_schema();
    let ep = DataEndpoint::named("RADIO");
    DataType::try_named(name).unwrap_or_else(|| {
        crate::config::register_data_type(name, element, &[ep], reliable, 10).unwrap()
    })
}
fn f32s(n: usize) -> MessageElement {
    MessageElement::Static(n, MessageDataType::Float32, MessageClass::Data)
}
fn binary() -> MessageElement {
    MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data)
}
fn imu() -> DataType {
    ty("GOLD_SB_IMU", f32s(6), ReliableMode::None)
}
fn baro() -> DataType {
    ty("GOLD_SB_BARO", f32s(3), ReliableMode::None)
}
fn gps() -> DataType {
    ty("GOLD_SB_GPS", f32s(3), ReliableMode::Ordered)
}
fn battery() -> DataType {
    ty("GOLD_SB_BATTERY", f32s(1), ReliableMode::Ordered)
}
fn blob() -> DataType {
    ty("GOLD_SB_BLOB", binary(), ReliableMode::None)
}

fn radio() -> DataEndpoint {
    DataEndpoint::named("RADIO")
}

fn pkt(t: DataType, sender: &str, ts: u64, payload: Vec<u8>, nonce: u16) -> Packet {
    Packet::new(t, &[radio()], sender, ts, Arc::<[u8]>::from(payload))
        .unwrap()
        .with_nonce(nonce)
}

fn noise(seed: u32, n: usize) -> Vec<u8> {
    let mut x = seed;
    (0..n)
        .map(|_| {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            x as u8
        })
        .collect()
}

fn f32_payload(vals: &[f32]) -> Vec<u8> {
    vals.iter().flat_map(|v| v.to_le_bytes()).collect()
}

/// Rebuild a frame's CRC32 after a mutation.
fn fix_crc(mut b: Vec<u8>) -> Vec<u8> {
    if b.len() >= 4 {
        let n = b.len() - 4;
        let crc = crate::crc32::crc32(&b[..n]).to_le_bytes();
        b[n..].copy_from_slice(&crc);
    }
    b
}

/// Mixed frames for bundles (as compact_bundle.rs, deterministic nonces).
fn bundle_frames() -> Vec<Vec<u8>> {
    let mut out: Vec<Vec<u8>> = Vec::new();
    let ts0 = 1_767_225_607_518u64;
    for i in 0..3u64 {
        out.push(
            wire_format::pack_packet(&pkt(imu(), "FC", ts0 + i * 20, vec![i as u8; 24], 0))
                .to_vec(),
        );
    }
    out.push(
        wire_format::pack_packet_with_reliable(
            &pkt(battery(), "PB", ts0 + 5, vec![1, 2, 3, 4], 0),
            ReliableHeader {
                flags: 0,
                seq: 77,
                ack: 3,
            },
        )
        .to_vec(),
    );
    for (i, ts) in [(78u32, ts0 - 40), (79, ts0 - 39)] {
        out.push(
            wire_format::pack_packet_with_wire_contract(
                &pkt(battery(), "PB", ts, vec![9, 9, i as u8, 9], 5),
                Some(ReliableHeader {
                    flags: 0,
                    seq: i,
                    ack: 0,
                }),
                None,
                &[0x1122_3344_5566_7788, 0x99AA_BBCC_DDEE_FF00],
            )
            .unwrap()
            .to_vec(),
        );
    }
    out.push(wire_format::pack_reliable_ack("GS", battery(), ts0 + 1, 77).to_vec());
    let announce = Packet::new(
        DataType::DiscoveryAnnounce,
        &[DataEndpoint::Discovery],
        "RF",
        ts0,
        Arc::<[u8]>::from(radio().as_u32().to_le_bytes().to_vec()),
    )
    .unwrap()
    .with_nonce(9);
    out.push(wire_format::pack_packet(&announce).to_vec());
    // Explicit endpoint list, incompressible 600-byte payload (no zstd).
    let multi = Packet::new(
        blob(),
        &[radio(), DataEndpoint::named("SD_CARD")],
        "RF",
        ts0 + 1_000_000,
        Arc::<[u8]>::from(noise(77, 600)),
    )
    .unwrap()
    .with_nonce(300);
    out.push(wire_format::pack_packet(&multi).to_vec());
    out.push(wire_format::pack_packet(&pkt(blob(), "RF", 0, vec![], 2)).to_vec());
    // Origins: stamped consecutive, unstamped, wrap, time epoch.
    for (seq, src) in [(10u16, "FC"), (11, "FC"), (13, "FC"), (u16::MAX, "PB"), (1, "PB")] {
        let mut p = pkt(imu(), src, ts0 + u64::from(seq), vec![seq as u8; 24], 7);
        p.set_reliable_origin(Some(ReliableOrigin {
            epoch: 0x1234,
            seq,
        }));
        out.push(wire_format::pack_packet(&p).to_vec());
    }
    let epoch = pkt(imu(), "FC", ts0 + 3, vec![4; 24], 0).with_time_epoch(9);
    out.push(wire_format::pack_packet(&epoch).to_vec());
    out
}

/// The node table the bundle tests share.
static NODES: [&str; 9] = ["GS", "RRLS", "RF", "FC", "PB", "AB", "VB", "GB", "DAQ"];

fn table_frames() -> Vec<Vec<u8>> {
    let ts0 = 1_767_225_607_518u64;
    let gs = crate::packet::hash_bytes_u64(0x517C_C1B7_2722_0A95, b"GS");
    let pb = crate::packet::hash_bytes_u64(0x517C_C1B7_2722_0A95, b"PB");
    let mut out = Vec::new();
    for i in 0..3u64 {
        let ack = Packet::new(
            DataType::ReliableAck,
            &[radio()],
            "E2EACK:GS",
            ts0 + i,
            Arc::<[u8]>::from((1000 + i).to_le_bytes().to_vec()),
        )
        .unwrap()
        .with_nonce(i as u16);
        out.push(
            wire_format::pack_packet_with_wire_contract(
                &ack,
                None,
                None,
                &[gs, if i == 1 { 0x55AA } else { pb }],
            )
            .unwrap()
            .to_vec(),
        );
    }
    out.push(wire_format::pack_packet(&pkt(imu(), "PB", ts0 + 9, vec![3; 24], 0)).to_vec());
    out.push(wire_format::pack_packet(&pkt(imu(), "ZZ_UNKNOWN", ts0 + 10, vec![3; 24], 0)).to_vec());
    out
}

/// Interleaved streams for batches (as batch_delta.rs, deterministic).
fn batch_frame(
    t: DataType,
    src: &str,
    ts: u64,
    payload: Vec<u8>,
    origin: u16,
    rel: Option<u32>,
) -> Vec<u8> {
    let mut p = pkt(t, src, ts, payload, 0);
    if origin != 0 {
        p.set_reliable_origin(Some(ReliableOrigin {
            epoch: 0x1234,
            seq: origin,
        }));
    }
    match rel {
        Some(seq) => wire_format::pack_packet_with_reliable(
            &p,
            ReliableHeader {
                flags: 0,
                seq,
                ack: 0,
            },
        )
        .to_vec(),
        None => wire_format::pack_packet(&p).to_vec(),
    }
}

fn batch_frames() -> Vec<Vec<u8>> {
    let ts0 = 1_767_225_607_518u64;
    let mut out = Vec::new();
    for i in 0..6u64 {
        let v = i as f32 * 0.01;
        out.push(batch_frame(
            imu(),
            "FC",
            ts0 + i * 10,
            f32_payload(&[v, 1.0, 9.81, 0.0, v, 0.5]),
            100 + i as u16,
            None,
        ));
        if i % 2 == 0 {
            out.push(batch_frame(
                baro(),
                "FC",
                ts0 + i * 10,
                f32_payload(&[101_325.0 + v, 21.5, 3.0]),
                200 + i as u16,
                None,
            ));
        }
        if i % 3 == 0 {
            out.push(batch_frame(
                gps(),
                "FC",
                ts0 + i * 10,
                f32_payload(&[42.9, -78.8, 180.0 + v]),
                300 + i as u16,
                Some(7 + i as u32),
            ));
        }
    }
    out.push(batch_frame(imu(), "FC", ts0 + 60, f32_payload(&[0.0; 6]), 0, None));
    out.push(batch_frame(imu(), "FC", ts0 + 60, f32_payload(&[0.0; 6]), 0, None));
    out.push(batch_frame(imu(), "FC", ts0 + 5, f32_payload(&[1.0; 6]), 999, None));
    out.push(batch_frame(blob(), "VB", ts0 + 1, b"open".to_vec(), 1, None));
    out.push(batch_frame(blob(), "VB", ts0 + 2, b"closed".to_vec(), 2, None));
    out.push(batch_frame(blob(), "VB", ts0 + 3, Vec::new(), 3, None));
    out.push(wire_format::pack_reliable_ack("GS", gps(), ts0 + 1, 77).to_vec());
    out.push(wire_format::pack_reliable_ack("GS", gps(), ts0 + 2, 78).to_vec());
    out.push(batch_frame(baro(), "PB", ts0, f32_payload(&[1.0, 2.0, 3.0]), u16::MAX, None));
    out.push(batch_frame(baro(), "PB", ts0 + 20, f32_payload(&[1.0, 2.0, 3.0]), 1, None));
    // Repeated GPS with a sequence gap and a retransmit, and a nonce stream.
    out.push(batch_frame(gps(), "FC", ts0 + 600, f32_payload(&[0.0; 3]), 20, Some(50)));
    out.push(batch_frame(gps(), "FC", ts0 + 600, f32_payload(&[0.0; 3]), 20, Some(50)));
    for n in [3u16, 4, 9] {
        let p = pkt(imu(), "FC", ts0 + 61, f32_payload(&[2.0; 6]), n);
        out.push(wire_format::pack_packet(&p).to_vec());
    }
    out
}

fn opts_list() -> Vec<(&'static str, BatchOptions)> {
    let mut v = Vec::new();
    for (cname, codec) in [
        ("none", OuterCodec::None),
        ("lz", OuterCodec::LzLite),
        ("zstd", OuterCodec::Zstd),
    ] {
        for group_crc in [false, true] {
            let name: &'static str = Box::leak(format!("{cname}.{}", u8::from(group_crc)).into_boxed_str());
            v.push((
                name,
                BatchOptions {
                    codec,
                    group_crc,
                    ..BatchOptions::default()
                },
            ));
        }
    }
    v
}

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
}

fn dump_side_transport(o: &mut Out) {
    // Chunk positions and layouts.
    for (len, max) in [
        (1usize, 12usize),
        (3000, 1024),
        (2000, 64),
        (100_000, 64),
        (1053, 192),
        (4096, 110),
        (4096, 128),
        (0, 9),
    ] {
        match chunk_layout(len, max) {
            Ok((b, t)) => o.put(&format!("layout.{len}.{max}"), format!("{b},{t},{}", chunk_wire_overhead(t))),
            Err(e) => o.put(&format!("layout.{len}.{max}"), format!("err:{e:?}")),
        }
    }
    // A canonical noise frame (no zstd) and its chunk sequences.
    let p1 = Packet::new(
        DataType::DiscoverySchema,
        &[DataEndpoint::Discovery],
        "GB",
        1_767_225_607_518,
        Arc::<[u8]>::from(noise(0x5EED_1234, 900)),
    )
    .unwrap()
    .with_nonce(42);
    let raw = wire_format::pack_packet(&p1);
    o.put("p1.raw", hex(&raw));
    for max in [24usize, 32, 64, 110, 128, 192, 1024, 4096] {
        let frames = SideTransportFrames::split(crate::shared_bytes::convert(raw.clone()), max, b"GB").unwrap();
        o.put(&format!("split.{max}.key"), frames.progress_key());
        o.put(&format!("split.{max}.wire_len"), frames.wire_len());
        let all: Vec<_> = frames.collect();
        o.put(&format!("split.{max}.n"), all.len());
        for (i, f) in all.iter().enumerate() {
            o.put(&format!("split.{max}.{i}"), hex(f));
        }
        let mut chunks = Vec::new();
        let r = send_packet_chunks(&p1, max, b"GB", &mut 0, |c| {
            chunks.push(c.to_vec());
            Ok(())
        });
        match r {
            Ok((a, b, c)) => o.put(&format!("spc.{max}.ret"), format!("{a},{b},{c}")),
            Err(e) => o.put(&format!("spc.{max}.ret"), format!("err:{e:?}")),
        }
        o.put(&format!("spc.{max}.fnv"), format!("{:016x}", fnv(&chunks)));
    }
    o.put(
        "progress.canonical",
        canonical_packet_progress_key(0x1234_5678_9ABC_DEF0, 110),
    );
    let single = SideTransportFrames::single(crate::shared_bytes::convert(raw.clone()));
    o.put("single.key", single.progress_key());

    // Template extraction, FULL and COMPACT frames over varied canonical frames.
    let ts0 = 1_767_225_607_518u64;
    let mut canon: Vec<(String, Vec<u8>)> = Vec::new();
    canon.push(("nonce".into(), wire_format::pack_packet(&pkt(imu(), "FC", ts0, vec![7; 24], 300)).to_vec()));
    canon.push(("plain".into(), wire_format::pack_packet(&pkt(imu(), "FC", ts0, vec![7; 24], 0)).to_vec()));
    canon.push((
        "epoch".into(),
        wire_format::pack_packet(&pkt(imu(), "FC", ts0, vec![1; 24], 5).with_time_epoch(2)).to_vec(),
    ));
    canon.push((
        "list".into(),
        wire_format::pack_packet(
            &Packet::new(blob(), &[radio(), DataEndpoint::named("SD_CARD")], "RF", ts0, Arc::<[u8]>::from(noise(3, 40)))
                .unwrap()
                .with_nonce(0),
        )
        .to_vec(),
    ));
    canon.push((
        "contract".into(),
        wire_format::pack_packet_with_wire_contract(
            &pkt(blob(), "PB", ts0, vec![9; 10], 1),
            None,
            None,
            &[0x1122_3344_5566_7788],
        )
        .unwrap()
        .to_vec(),
    ));
    {
        let mut p = pkt(imu(), "FC", ts0, vec![2; 24], 0);
        p.set_reliable_origin(Some(ReliableOrigin { epoch: 7, seq: 9 }));
        canon.push(("origin".into(), wire_format::pack_packet(&p).to_vec()));
    }
    canon.push(("ack".into(), wire_format::pack_packet(&pkt(DataType::ReliableAck, "FC", ts0, 5u64.to_le_bytes().to_vec(), 0)).to_vec()));
    // A sized (fake compressed) frame: flag 0x01 with an explicit size.
    {
        let mut f = wire_format::pack_packet(&pkt(blob(), "FC", ts0, noise(9, 30), 4)).to_vec();
        // Rebuild by hand: flags | type | src | ts | size | nonce | origin | payload.
        let mut parts = extract_side_header_template_view(&f).unwrap();
        parts.flags |= 0x01;
        parts.size = Some(500);
        let mut g = vec![parts.flags];
        g.extend_from_slice(parts.template.header);
        let mut fields = SideHeaderBytes::default();
        fields.uleb128(parts.timestamp);
        fields.uleb128(500);
        fields.uleb128(u64::from(parts.nonce));
        g.extend_from_slice(fields.as_slice());
        g.extend_from_slice(parts.payload);
        g.extend_from_slice(&[0; 4]);
        f = fix_crc(g);
        canon.push(("sized".into(), f));
    }
    for (name, raw) in &canon {
        o.put(&format!("canon.{name}"), hex(raw));
        match extract_side_header_template(raw) {
            Ok(parts) => {
                let t = &parts.template;
                o.put(
                    &format!("tmpl.{name}"),
                    format!(
                        "{:016x},{},{},{:?},{:?},{},{}",
                        t.hash,
                        t.base_flags,
                        hex(t.header()),
                        t.source_address(),
                        t.data_type().map(|d| d.as_u32()),
                        t.is_ack(),
                        t.has_target_contract()
                    ),
                );
                for (id, generation, delta) in [(3u32, 5u8, -40i64), (1, 0, 0), (300, 7, 123_456), (0x1FFF_FFFF, 2, i64::MIN / 4)] {
                    let full = encode_full_frame(raw, id, generation, delta);
                    o.put(&format!("full.{name}.{id}.{generation}"), hex(&full));
                }
                let view = extract_side_header_template_view(raw).unwrap();
                for (id, generation, base) in [(1u32, 6u8, ts0), (300, 7, ts0 + 100), (2, 0, ts0 - 5_000_000)] {
                    let head = compact_frame_head(&view, id, generation, base);
                    let c = frame_with_crc_from_parts(&[head.as_slice(), view.payload]);
                    o.put(&format!("compact.{name}.{id}"), hex(&c));
                    let back = template_id_and_gen(&c)
                        .and_then(|(_, _, off)| reconstruct_side_compact_frame(&parts.template, &c, off, base));
                    o.put(
                        &format!("compact.{name}.{id}.back"),
                        match back {
                            Ok(b) => hex(&b),
                            Err(e) => format!("err:{e:?}"),
                        },
                    );
                }
            }
            Err(e) => o.put(&format!("tmpl.{name}"), format!("err:{e:?}")),
        }
    }

    // Decode of mutated side frames behind a valid CRC.
    let base_raw = &canon[0].1;
    let full = encode_full_frame(base_raw, 3, 5, -40).to_vec();
    let tmpl = extract_side_header_template(base_raw).unwrap().template;
    let view = extract_side_header_template_view(base_raw).unwrap();
    let head = compact_frame_head(&view, 1, 6, ts0);
    let compact = frame_with_crc_from_parts(&[head.as_slice(), view.payload]).to_vec();
    let chunk = SideTransportFrames::split(crate::shared_bytes::convert(raw.clone()), 64, b"GB")
        .unwrap()
        .nth(1)
        .unwrap()
        .to_vec();
    o.put("mut.full.base", hex(&full));
    o.put("mut.compact.base", hex(&compact));
    o.put("mut.chunk.base", hex(&chunk));
    for i in 0..full.len() - 4 {
        for x in [0x01u8, 0x40, 0xFF] {
            let mut b = full.clone();
            b[i] ^= x;
            let b = fix_crc(b);
            let r = match decode_full_frame(&b) {
                Ok((id, g, d, c)) => format!("ok:{id}:{g}:{d}:{}", hex(&c)),
                Err(e) => format!("err:{e:?}"),
            };
            o.put(&format!("mut.full.{i}.{x}"), r);
        }
    }
    for i in 0..compact.len() - 4 {
        for x in [0x01u8, 0x40, 0xFF] {
            let mut b = compact.clone();
            b[i] ^= x;
            let b = fix_crc(b);
            let r = check_frame_crc(&b)
                .and_then(|()| template_id_and_gen(&b))
                .and_then(|(id, g, off)| {
                    reconstruct_side_compact_frame(&tmpl, &b, off, ts0).map(|f| format!("ok:{id}:{g}:{}", hex(&f)))
                });
            o.put(
                &format!("mut.compact.{i}.{x}"),
                r.unwrap_or_else(|e| format!("err:{e:?}")),
            );
        }
    }
    for i in 0..chunk.len().min(12) {
        for x in [0x01u8, 0x40, 0xFF] {
            let mut b = chunk.clone();
            b[i] ^= x;
            let b = fix_crc(b);
            let r = checked_chunk_body(&b)
                .and_then(parse_chunk_header)
                .map(|(t, i, n, h)| format!("ok:{t}:{i}:{n}:{h}"));
            o.put(&format!("mut.chunk.{i}.{x}"), r.unwrap_or_else(|e| format!("err:{e:?}")));
        }
    }
    for cut in 0..chunk.len() {
        let b = fix_crc(chunk[..cut].to_vec());
        let r = checked_chunk_body(&b)
            .and_then(parse_chunk_header)
            .map(|(t, i, n, h)| format!("ok:{t}:{i}:{n}:{h}"));
        o.put(&format!("cut.chunk.{cut}"), r.unwrap_or_else(|e| format!("err:{e:?}")));
    }

    // A side's emitted sequence through the peeker.
    let mut seq: Vec<Vec<u8>> = Vec::new();
    seq.push(canon[1].1.clone());
    seq.push(encode_full_frame(&canon[0].1, 1, 0, 0).to_vec());
    seq.push(compact.clone());
    seq.push(frame_with_crc_from_parts(&[compact_frame_head(&view, 9, 0, ts0).as_slice(), view.payload]).to_vec());
    let big_full = encode_full_frame(&raw, 4, 1, 0);
    for f in SideTransportFrames::split(big_full, 128, b"GB").unwrap() {
        seq.push(f.to_vec());
    }
    for f in SideTransportFrames::split(crate::shared_bytes::convert(raw.clone()), 200, b"GB").unwrap() {
        seq.push(f.to_vec());
    }
    seq.push(wire_format::pack_reliable_ack("GS", gps(), ts0, 5).to_vec());
    seq.push(vec![0x62, 1, 2, 3]);
    for header_templates in [true, false] {
        let mut peeker = SideFramePeeker::new(header_templates);
        for (i, f) in seq.iter().enumerate() {
            if header_templates {
                o.put(&format!("peek.seq.{i}"), hex(f));
            }
            let r = match peeker.peek(f) {
                Some(info) => format!(
                    "{}:{}:{:?}",
                    info.ty.as_u32(),
                    match info.kind {
                        SideFrameKind::Canonical => "canonical",
                        SideFrameKind::Full => "full",
                        SideFrameKind::Compact => "compact",
                        SideFrameKind::Chunk => "chunk",
                    },
                    info.reliable_flags
                ),
                None => "none".into(),
            };
            o.put(&format!("peek.{}.{i}", u8::from(header_templates)), r);
            o.put(
                &format!("peektype.{i}"),
                format!("{:?}", crate::side_peek::peek_side_frame_type(f).map(|t| t.as_u32())),
            );
        }
    }
}

fn dump_bundles(o: &mut Out) {
    crate::wire_bundle::set_node_table(&[]);
    let frames = bundle_frames();
    o.put("bundle.n", frames.len());
    for (i, f) in frames.iter().enumerate() {
        o.put(&format!("bundle.frame.{i}"), hex(f));
        o.put(&format!("bundle.ok.{i}"), crate::wire_bundle::frame_bundleable(f));
    }
    for n in 1..=frames.len() {
        let refs: Vec<&[u8]> = frames[..n].iter().map(Vec::as_slice).collect();
        let b = pack_bundle(&refs).unwrap();
        o.put(&format!("bundle.pack.{n}"), hex(&b));
    }
    for i in 0..frames.len() {
        o.put(&format!("bundle.one.{i}"), hex(&pack_bundle(&[&frames[i]]).unwrap()));
    }
    for (budget, rc) in [(64usize, false), (200, true), (1000, true), (100_000, true)] {
        let mut w = BundleWriter::new(budget, rc);
        let mut costs = Vec::new();
        for f in &frames {
            costs.push(w.cost(f).map_or(-1i64, |c| c as i64).to_string());
            if !w.try_push(f).unwrap() {
                break;
            }
        }
        let count = w.count();
        let b = w.finish();
        o.put(&format!("bundle.writer.{budget}.{}", u8::from(rc)), format!("{count}:{}:{}", costs.join(","), b.map_or("none".into(), |b| hex(&b))));
    }
    // Mutations: whole-bundle CRC, and per-record CRCs (partial delivery).
    let refs: Vec<&[u8]> = frames.iter().map(Vec::as_slice).collect();
    let plain = pack_bundle(&refs).unwrap();
    let mut w = BundleWriter::new(usize::MAX, true);
    for f in &refs {
        assert!(w.try_push(f).unwrap());
    }
    let rc = w.finish().unwrap();
    o.put("bundle.rc", hex(&rc));
    for (name, base) in [("plain", &plain), ("rc", &rc)] {
        for i in 0..base.len() {
            for x in [0x01u8, 0x80] {
                let mut b = base.clone();
                b[i] ^= x;
                o.put(&format!("bmut.{name}.{i}.{x}"), bundle_outcome(&b));
                o.put(&format!("bmutfix.{name}.{i}.{x}"), bundle_outcome(&fix_crc(b)));
            }
        }
        for cut in 0..base.len() {
            o.put(&format!("bcut.{name}.{cut}"), bundle_outcome(&base[..cut]));
        }
    }
    // Fuzz behind a valid CRC (compact_bundle.rs shape, fewer rounds).
    let body = &plain[..plain.len() - 4];
    let mut rng = Rng(0x9E37_79B9_7F4A_7C15);
    for round in 0..2000u32 {
        let candidate = match round % 4 {
            0 => {
                let mut b = body.to_vec();
                for _ in 0..1 + rng.next() % 4 {
                    let i = (rng.next() as usize) % b.len();
                    b[i] = rng.next() as u8;
                }
                b
            }
            1 => {
                let mut b = body.to_vec();
                let i = 1 + (rng.next() as usize) % (b.len() - 1);
                let n = (rng.next() as usize) % 8;
                if rng.next() & 1 == 0 {
                    b.drain(i..(i + n).min(b.len()));
                } else {
                    for _ in 0..n {
                        b.insert(i, rng.next() as u8);
                    }
                }
                b
            }
            _ => {
                let len = (rng.next() as usize) % 96;
                let mut b = vec![crate::wire_bundle::BUNDLE_MARKER];
                b.extend((0..len).map(|_| rng.next() as u8));
                b
            }
        };
        let mut candidate = candidate;
        candidate.extend_from_slice(&[0; 4]);
        let candidate = fix_crc(candidate);
        o.put(&format!("bfuzz.{round}"), format!("{:016x}:{}", fnv(&[candidate.clone()]), bundle_outcome(&candidate)));
    }
    // The node table.
    crate::wire_bundle::set_node_table(&NODES);
    let tf = table_frames();
    for (i, f) in tf.iter().enumerate() {
        o.put(&format!("table.frame.{i}"), hex(f));
    }
    let trefs: Vec<&[u8]> = tf.iter().map(Vec::as_slice).collect();
    let tb = pack_bundle(&trefs).unwrap();
    o.put("table.pack", hex(&tb));
    o.put("table.pack.all", hex(&pack_bundle(&refs).unwrap()));
    let mut w = BundleWriter::new(usize::MAX, true);
    for f in &trefs {
        assert!(w.try_push(f).unwrap());
    }
    o.put("table.rc", hex(&w.finish().unwrap()));
    for i in 0..tb.len() {
        let mut b = tb.clone();
        b[i] ^= 0x01;
        o.put(&format!("tmut.{i}"), bundle_outcome(&fix_crc(b)));
    }
    crate::wire_bundle::set_node_table(&NODES[..3]);
    o.put("table.short.decode", bundle_outcome(&tb));
    crate::wire_bundle::set_node_table(&[]);
    o.put("table.none.decode", bundle_outcome(&tb));
    o.put("table.priority", format!("{:?}", crate::wire_bundle::frame_priority(&tf[3])));
}

fn dump_batches(o: &mut Out) {
    crate::wire_bundle::set_node_table(&[]);
    let frames = batch_frames();
    o.put("batch.n", frames.len());
    for (i, f) in frames.iter().enumerate() {
        o.put(&format!("batch.frame.{i}"), hex(f));
    }
    for (name, opts) in opts_list() {
        for n in 1..=frames.len() {
            let refs: Vec<&[u8]> = frames[..n].iter().map(Vec::as_slice).collect();
            let b = pack_batch(&refs, opts).unwrap();
            o.put(&format!("batch.pack.{name}.{n}"), hex(&b));
            o.put(&format!("batch.unpack.{name}.{n}"), batch_outcome(&b));
        }
    }
    let refs: Vec<&[u8]> = frames.iter().map(Vec::as_slice).collect();
    // Writers: a byte budget, the item limit, encode with another codec.
    let mut w = BatchWriter::new(BatchOptions {
        max_raw_bytes: 120,
        ..BatchOptions::default()
    });
    let pushed: Vec<String> = refs.iter().map(|f| w.try_push(f).unwrap().to_string()).collect();
    o.put("batch.budget120", format!("{}:{}:{}", pushed.join(","), w.raw_len(), hex(&w.finish().unwrap())));
    let mut w = BatchWriter::new(BatchOptions::default());
    for f in &refs[..20] {
        w.try_push(f).unwrap();
    }
    o.put("batch.encode.lz", hex(&w.encode(OuterCodec::LzLite).unwrap()));
    o.put("batch.encode.none", hex(&w.encode(OuterCodec::None).unwrap()));
    o.put("batch.heap", w.heap_bytes());
    // Payload bound and the reader's bound.
    let big: Vec<Vec<u8>> = (0..64u64)
        .map(|i| batch_frame(blob(), "FC", 1_767_225_607_518 + i * 10, noise(0x2545_F491, 2000), 0, None))
        .collect();
    let mut w = BatchWriter::new(BatchOptions {
        node_table: false,
        ..BatchOptions::default()
    });
    let pushed = big.iter().take_while(|f| w.try_push(f).unwrap()).count();
    o.put("batch.bound", format!("{pushed}:{}", hex(&w.finish().unwrap())));
    let mut w = BatchWriter::new(BatchOptions {
        node_table: false,
        ..BatchOptions::default()
    })
    .unbounded();
    for f in &big {
        assert!(w.try_push(f).unwrap());
    }
    let bomb = w.finish().unwrap();
    o.put("batch.bomb", hex(&bomb));
    o.put("batch.bomb.decode", batch_outcome(&bomb));
    // With the node table.
    crate::wire_bundle::set_node_table(&NODES);
    let tb = pack_batch(&refs, BatchOptions::default()).unwrap();
    o.put("batch.table", hex(&tb));
    o.put("batch.table.decode", batch_outcome(&tb));
    crate::wire_bundle::set_node_table(&[]);
    o.put("batch.table.none.decode", batch_outcome(&tb));
    // Mutations of golden batches (single flips, with the CRC fixed or not).
    for (name, opts) in opts_list() {
        let b = pack_batch(&refs, opts).unwrap();
        for i in 0..b.len() {
            let mut m = b.clone();
            m[i] ^= 0x20;
            o.put(&format!("btmut.{name}.{i}"), batch_outcome(&m));
            o.put(&format!("btmutfix.{name}.{i}"), batch_outcome(&fix_crc(m)));
        }
    }
    // Fuzz (batch_delta.rs shape) over the golden batches.
    for (name, opts) in opts_list() {
        let batch = pack_batch(&refs, opts).unwrap();
        let mut seed = 0x9E37_79B9u32;
        let mut rnd = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            seed
        };
        for k in 0..600 {
            let mut b = batch.clone();
            for _ in 0..(rnd() % 4 + 1) {
                let i = rnd() as usize % b.len();
                b[i] = rnd() as u8;
            }
            if rnd() % 5 == 0 {
                b.truncate(rnd() as usize % b.len());
            }
            if rnd() % 2 == 0 && b.len() > 4 {
                b = fix_crc(b);
            }
            o.put(&format!("btfuzz.{name}.{k}"), format!("{:016x}:{}", fnv(&[b.clone()]), batch_outcome(&b)));
        }
    }
    // lz-lite streams.
    let inputs: Vec<(&str, Vec<u8>)> = vec![
        ("empty", vec![]),
        ("one", vec![1]),
        ("two", vec![1, 2]),
        ("abc", b"abcabcabcabcabcabc".to_vec()),
        ("run", vec![7; 300]),
        ("noise", noise(0x1234_5678, 1000)),
        ("body", pack_batch(&refs, BatchOptions::default()).unwrap()),
        ("long", (0..5000u32).map(|i| (i % 7 + i / 300) as u8).collect()),
    ];
    for (name, input) in &inputs {
        let mut c = Vec::new();
        lz_lite::compress(input, &mut c);
        o.put(&format!("lz.c.{name}"), hex(&c));
    }
    let mut d = Vec::new();
    let mut x = 99u32;
    for k in 0..2000 {
        let junk: Vec<u8> = (0..(x % 40) as usize)
            .map(|_| {
                x = x.wrapping_mul(1_103_515_245).wrapping_add(12345);
                (x >> 16) as u8
            })
            .collect();
        let raw = (x % 200) as usize;
        let r = lz_lite::decompress(&junk, raw, &mut d);
        o.put(
            &format!("lz.d.{k}"),
            match r {
                Some(()) => format!("ok:{}", hex(&d)),
                None => "none".into(),
            },
        );
    }
}

#[test]
fn side_bundle_golden_dump() {
    crate::tests::ensure_common_test_schema();
    let mut o = Out(String::new());
    for (name, t) in [("imu", imu()), ("baro", baro()), ("gps", gps()), ("battery", battery()), ("blob", blob())] {
        o.put(&format!("type.{name}"), t.as_u32());
    }
    o.put("ep.radio", radio().as_u32());
    dump_side_transport(&mut o);
    dump_bundles(&mut o);
    dump_batches(&mut o);
    let path = std::env::var("GOLD_OUT").unwrap();
    std::fs::write(path, o.0).unwrap();
}
