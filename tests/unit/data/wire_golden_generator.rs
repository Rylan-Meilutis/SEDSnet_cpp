//! Scratch-only golden-bytes generator for the C++ port.
use crate::config::{
    RuntimeTuningConfig, register_data_type, register_endpoint, runtime_tuning_config,
    set_runtime_tuning_config,
};
use crate::wire_format::*;
use crate::{
    DataEndpoint, DataType, MessageClass, MessageDataType, MessageElement, ReliableMode, message_meta,
    packet::Packet,
};
use alloc::sync::Arc;
use alloc::vec::Vec;

fn hx(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

std::thread_local! {
    static FRAMES: core::cell::RefCell<Vec<(String, Vec<u8>)>> = const { core::cell::RefCell::new(Vec::new()) };
}

fn stash(name: &str, frame: &[u8]) {
    FRAMES.with(|f| f.borrow_mut().push((name.to_string(), frame.to_vec())));
}

fn eps_str(eps: &[DataEndpoint]) -> String {
    eps.iter().map(|e| e.0.to_string()).collect::<Vec<_>>().join(",")
}

fn describe(frame: &[u8]) -> String {
    let mut out = String::new();
    match unpack_packet(frame) {
        Ok(p) => out += &format!(
            "U=ok:{}:{}:{}:{}:[{}]:{}:{}:{:?}:{}",
            p.data_type().0, p.timestamp(), p.nonce(), p.time_epoch(), eps_str(p.endpoints()),
            hx(p.payload()), p.packet_id(), p.wire_shape(), p.wire_target_senders().len()
        ),
        Err(e) => out += &format!("U={e:?}"),
    }
    match peek_envelope(frame) {
        Ok(e) => out += &format!(
            " E=ok:{}:{}:{}:{}:[{}]:{:?}:{}",
            e.ty.0, e.source_address, e.timestamp_ms, e.time_epoch, eps_str(&e.endpoints), e.wire_shape,
            e.target_senders.len()
        ),
        Err(e) => out += &format!(" E={e:?}"),
    }
    match packet_id_from_wire(frame) {
        Ok(id) => out += &format!(" I=ok:{id}"),
        Err(e) => out += &format!(" I={e:?}"),
    }
    match peek_frame_info(frame) {
        Ok(f) => out += &format!(" F=ok:{:?}", f.reliable.map(|h| (h.flags, h.seq, h.ack))),
        Err(e) => out += &format!(" F={e:?}"),
    }
    match peek_routing_frame_info(frame) {
        Ok(r) => out += &format!(
            " R=ok:{:?}:{}:{}:{}:{:?}:{:?}",
            r.origin(frame).map(|o| (o.epoch, o.seq)), r.empty_payload, r.payload_offset, r.nonce,
            plain_packet_id(frame, &r), framed_packet_id(frame, &r)
        ),
        Err(e) => out += &format!(" R={e:?}"),
    }
    out += &format!(" S={:?}", scheduling_type(frame).map(|t| t.0));
    out
}

fn with_crc(data: &[u8]) -> Vec<u8> {
    let mut v = data.to_vec();
    append_crc32(&mut v);
    v
}

fn mutations() -> String {
    let mut out = String::new();
    let frames = FRAMES.with(|f| f.borrow().clone());
    const PICK: &[&str] = &[
        "f32_schema_default", "f32_one_endpoint_nonce5", "f32_unsorted_dup_endpoints", "f32_epoch_128",
        "f64_negzero_nan", "u8_200_compressible", "str_trailing_nul", "bin_small", "telemetry_error_type0",
        "timesync_announce_epoch300", "rel_default_unsequenced", "rel_hdr_1", "rel_hdr_3", "rel_origin_seq42",
        "plain_with_origin", "relu_hdr", "contract_dyn_shape_targets", "contract_with_reliable", "contract_epoch",
        "frozen_reliable_ack", "frozen_discovery_schema", "ack_only", "with_origin_again", "nodata",
    ];
    for (name, frame) in frames {
        if !PICK.contains(&name.as_str()) {
            continue;
        }
        out += &format!("FRAME {name} {}\n", hx(&frame));
        let data = &frame[..frame.len() - 4];
        out += &format!("base {}\n", describe(&frame));
        let mut bad = frame.clone();
        let l = bad.len() - 1;
        bad[l] ^= 0x10;
        out += &format!("crc {}\n", describe(&bad));
        for n in 0..6.min(frame.len()) {
            out += &format!("raw{n} {}\n", describe(&frame[..n]));
        }
        for n in 0..data.len() {
            out += &format!("t{n} {}\n", describe(&with_crc(&data[..n])));
        }
        for i in 0..data.len() {
            for m in [0x01u8, 0x80, 0xff] {
                let mut d = data.to_vec();
                d[i] ^= m;
                out += &format!("x{i}^{m:02x} {}\n", describe(&with_crc(&d)));
            }
        }
        let mut d = data.to_vec();
        d.push(0);
        out += &format!("ext0 {}\n", describe(&with_crc(&d)));
    }
    out
}

fn emit_pkt(name: &str, pkt: &Packet, frame: &[u8]) {
    stash(name, frame);
    println!("CASE {name}");
    println!("frame={}", hx(frame));
    println!("id={}", pkt.packet_id());
    println!("wire={}", packet_wire_size(pkt));
    println!("hdr={}", header_size_bytes(pkt));
    println!("disp={}", pkt);
    println!("hexs={}", pkt.to_hex_string());
    match unpack_packet(frame) {
        Ok(back) => {
            println!("back_id={}", back.packet_id());
            println!("back_disp={}", back);
        }
        Err(e) => println!("back_err={e:?}"),
    }
    match packet_id_from_wire(frame) {
        Ok(id) => println!("wire_id={id}"),
        Err(e) => println!("wire_id_err={e:?}"),
    }
    println!("END");
}

fn emit_frame(name: &str, frame: &[u8]) {
    stash(name, frame);
    println!("CASE {name}");
    println!("frame={}", hx(frame));
    match unpack_packet(frame) {
        Ok(back) => {
            println!("back_id={}", back.packet_id());
            println!("back_disp={}", back);
        }
        Err(e) => println!("back_err={e:?}"),
    }
    match packet_id_from_wire(frame) {
        Ok(id) => println!("wire_id={id}"),
        Err(e) => println!("wire_id_err={e:?}"),
    }
    println!("END");
}

fn le<T: Copy, const N: usize>(vals: &[T], f: impl Fn(T) -> [u8; N]) -> Arc<[u8]> {
    let mut v = Vec::new();
    for &x in vals {
        v.extend_from_slice(&f(x));
    }
    Arc::from(v)
}

fn mk(ty: DataType, eps: &[DataEndpoint], sender: &str, ts: u64, nonce: u16, p: Arc<[u8]>) -> Packet {
    Packet::new_with_nonce(ty, eps, sender, ts, nonce, p).unwrap()
}

#[test]
fn wire_golden_dump() {
    crate::tests::ensure_common_test_schema();
    let ea = register_endpoint("GOLD_EP_A", false).unwrap();
    let eb = register_endpoint("GOLD_EP_B", false).unwrap();
    let ec = register_endpoint("GOLD_EP_C", false).unwrap();
    use MessageClass as C;
    use MessageDataType as D;
    use MessageElement::{Dynamic, Static};
    let none = ReliableMode::None;
    let t_f32 = register_data_type("GOLD_F32", Static(3, D::Float32, C::Data), &[ea, eb], none, 0).unwrap();
    let t_f64 = register_data_type("GOLD_F64", Static(2, D::Float64, C::Data), &[ea], none, 0).unwrap();
    let t_u8 = register_data_type("GOLD_U8DYN", Dynamic(D::UInt8, C::Data), &[eb], none, 0).unwrap();
    let t_str = register_data_type("GOLD_STR", Dynamic(D::String, C::Data), &[ea], none, 0).unwrap();
    let t_bin = register_data_type("GOLD_BIN", Dynamic(D::Binary, C::Data), &[ec], none, 0).unwrap();
    let t_err = register_data_type("GOLD_ERRSTR", Dynamic(D::String, C::Error), &[ea], none, 0).unwrap();
    let t_rel = register_data_type("GOLD_REL", Static(2, D::UInt32, C::Data), &[ea], ReliableMode::Ordered, 5).unwrap();
    let t_relu = register_data_type("GOLD_RELU", Dynamic(D::UInt16, C::Warning), &[eb], ReliableMode::Unordered, 1).unwrap();
    let t_i128 = register_data_type("GOLD_I128", Static(2, D::Int128, C::Data), &[ea], none, 0).unwrap();
    let t_u128 = register_data_type("GOLD_U128", Static(1, D::UInt128, C::Data), &[ea], none, 0).unwrap();
    let t_bool = register_data_type("GOLD_BOOL", Static(4, D::Bool, C::Data), &[ea], none, 0).unwrap();
    let t_i16 = register_data_type("GOLD_I16", Static(3, D::Int16, C::Warning), &[ea], none, 0).unwrap();
    let t_i64 = register_data_type("GOLD_I64DYN", Dynamic(D::Int64, C::Data), &[ea], none, 0).unwrap();
    let t_u64 = register_data_type("GOLD_U64", Static(1, D::UInt64, C::Data), &[ea, eb, ec], none, 0).unwrap();
    let t_i8 = register_data_type("GOLD_I8", Static(2, D::Int8, C::Data), &[eb], none, 0).unwrap();
    let t_u16 = register_data_type("GOLD_U16", Static(2, D::UInt16, C::Data), &[eb], none, 0).unwrap();
    let t_u32 = register_data_type("GOLD_U32", Static(2, D::UInt32, C::Data), &[eb], none, 0).unwrap();
    let t_i32 = register_data_type("GOLD_I32", Static(2, D::Int32, C::Data), &[eb], none, 0).unwrap();
    let t_nod = register_data_type("GOLD_NODATA", Static(0, D::NoData, C::Data), &[ea], none, 0).unwrap();
    println!("TYPES f32={} f64={} rel={} ea={} eb={} ec={}", t_f32.0, t_f64.0, t_rel.0, ea.0, eb.0, ec.0);

    let f32le = |v: &[f32]| le(v, f32::to_le_bytes);
    let f64le = |v: &[f64]| le(v, f64::to_le_bytes);

    // --- endpoints / nonce / epoch ---
    let p = mk(t_f32, &[ea, eb], "GOLD_GS", 1000, 0, f32le(&[1.0, -2.5, 0.1]));
    emit_pkt("f32_schema_default", &p, &pack_packet(&p));
    let p = mk(t_f32, &[ea], "GOLD_GS", 1000, 5, f32le(&[1.0, -2.5, 0.1]));
    emit_pkt("f32_one_endpoint_nonce5", &p, &pack_packet(&p));
    let p = mk(t_f32, &[eb, ea, eb], "GOLD_GS", 1000, 16383, f32le(&[3.25, 0.0, -0.0]));
    emit_pkt("f32_unsorted_dup_endpoints", &p, &pack_packet(&p));
    let p = mk(t_f32, &[ec], "GOLD_FC", 59_999, 300, f32le(&[f32::MAX, f32::MIN_POSITIVE, 1e-10]));
    emit_pkt("f32_foreign_endpoint", &p, &pack_packet(&p));
    let p = mk(t_f32, &[ec, ea, eb], "GOLD_FC", 61_001, 65535, f32le(&[f32::NAN, f32::INFINITY, f32::NEG_INFINITY]));
    emit_pkt("f32_many_endpoints_nan_inf", &p, &pack_packet(&p));
    for epoch in [1u16, 127, 128, 65534] {
        let p = mk(t_f32, &[ea, eb], "GOLD_GS", 7_200_123, 2, f32le(&[0.5, 1.5, 2.5])).with_time_epoch(epoch);
        emit_pkt(&format!("f32_epoch_{epoch}"), &p, &pack_packet(&p));
    }
    // --- floats and precision ---
    let p = mk(t_f64, &[ea], "GOLD_GS", 1_793_000_000_000, 0, f64le(&[0.125, 2.5]));
    emit_pkt("f64_ties_p8", &p, &pack_packet(&p));
    let p = mk(t_f64, &[ea], "GOLD_GS", 1_793_000_000_001, 1, f64le(&[-0.0, f64::NAN]));
    emit_pkt("f64_negzero_nan", &p, &pack_packet(&p));
    let p = mk(t_f64, &[ea], "GOLD_GS", 1_793_000_000_002, 1, f64le(&[1e300, 123456789.123456789]));
    emit_pkt("f64_large", &p, &pack_packet(&p));
    let p = mk(t_f64, &[ea], "GOLD_GS", 1_793_000_000_003, 1, f64le(&[f64::NEG_INFINITY, 5e-324]));
    emit_pkt("f64_neginf_denorm", &p, &pack_packet(&p));
    let base = runtime_tuning_config();
    for prec in [2usize, 0, 1, 20] {
        set_runtime_tuning_config(RuntimeTuningConfig { string_precision: prec, ..base }).unwrap();
        let p = mk(t_f64, &[ea], "GOLD_GS", 5000, 0, f64le(&[0.125, 0.375]));
        emit_pkt(&format!("f64_p{prec}_a"), &p, &pack_packet(&p));
        let p = mk(t_f64, &[ea], "GOLD_GS", 5000, 0, f64le(&[2.5, 3.5]));
        emit_pkt(&format!("f64_p{prec}_b"), &p, &pack_packet(&p));
        let p = mk(t_f64, &[ea], "GOLD_GS", 5000, 0, f64le(&[-0.5, 0.05]));
        emit_pkt(&format!("f64_p{prec}_c"), &p, &pack_packet(&p));
        let p = mk(t_f32, &[ea, eb], "GOLD_GS", 5000, 0, f32le(&[0.125, 2.675, 1.5]));
        emit_pkt(&format!("f32_p{prec}"), &p, &pack_packet(&p));
        let p = mk(t_f32, &[ea, eb], "GOLD_GS", 5000, 0, f32le(&[0.5, -1.5, 0.1]));
        emit_pkt(&format!("f32_p{prec}_b"), &p, &pack_packet(&p));
    }
    set_runtime_tuning_config(base).unwrap();
    // --- integers ---
    let p = mk(t_i128, &[ea], "GOLD_GS", 1, 0, le(&[i128::MIN, i128::MAX], i128::to_le_bytes));
    emit_pkt("i128", &p, &pack_packet(&p));
    let p = mk(t_u128, &[ea], "GOLD_GS", 1, 0, le(&[u128::MAX], u128::to_le_bytes));
    emit_pkt("u128", &p, &pack_packet(&p));
    let p = mk(t_bool, &[ea], "GOLD_GS", 2, 0, Arc::from([1u8, 0, 1, 1]));
    emit_pkt("bool", &p, &pack_packet(&p));
    let p = mk(t_i16, &[ea], "GOLD_GS", 3, 0, le(&[-1i16, 32767, -32768], i16::to_le_bytes));
    emit_pkt("i16_warning", &p, &pack_packet(&p));
    let p = mk(t_i64, &[ea], "GOLD_GS", 4, 0, le(&[i64::MIN, 0, i64::MAX], i64::to_le_bytes));
    emit_pkt("i64_dyn", &p, &pack_packet(&p));
    let p = mk(t_u64, &[ea, eb, ec], "GOLD_GS", u64::MAX, 0, le(&[u64::MAX], u64::to_le_bytes));
    emit_pkt("u64_max_ts", &p, &pack_packet(&p));
    let p = mk(t_i8, &[eb], "GOLD_GS", 3_600_000, 0, le(&[-128i8, 127], i8::to_le_bytes));
    emit_pkt("i8", &p, &pack_packet(&p));
    let p = mk(t_u16, &[eb], "GOLD_GS", 3_599_999, 0, le(&[0u16, 65535], u16::to_le_bytes));
    emit_pkt("u16", &p, &pack_packet(&p));
    let p = mk(t_u32, &[eb], "GOLD_GS", 999_999_999_999, 0, le(&[1u32, u32::MAX], u32::to_le_bytes));
    emit_pkt("u32", &p, &pack_packet(&p));
    let p = mk(t_i32, &[eb], "GOLD_GS", 1_000_000_000_000, 0, le(&[i32::MIN, -7], i32::to_le_bytes));
    emit_pkt("i32", &p, &pack_packet(&p));
    let p = mk(t_nod, &[ea], "GOLD_GS", 10, 0, Arc::from([0u8; 0]));
    emit_pkt("nodata", &p, &pack_packet(&p));
    // --- dynamic / compressible ---
    let p = mk(t_u8, &[eb], "GOLD_GS", 11, 0, Arc::from([0u8; 0]));
    emit_pkt("u8_empty", &p, &pack_packet(&p));
    let v: Vec<u8> = (0..200u32).map(|i| (i % 7) as u8).collect();
    let p = mk(t_u8, &[eb], "GOLD_GS", 12, 3, Arc::from(v));
    emit_pkt("u8_200_compressible", &p, &pack_packet(&p));
    let v: Vec<u8> = (0..128u32).map(|i| (i % 3) as u8).collect();
    let p = mk(t_u8, &[eb], "GOLD_GS", 12, 4, Arc::from(v));
    emit_pkt("u8_128_threshold", &p, &pack_packet(&p));
    let v: Vec<u8> = (0..129u32).map(|i| (i % 3) as u8).collect();
    let p = mk(t_u8, &[eb], "GOLD_GS", 12, 4, Arc::from(v));
    emit_pkt("u8_129", &p, &pack_packet(&p));
    let v: Vec<u8> = (0..300u32).map(|i| (i.wrapping_mul(2654435761) >> 13) as u8).collect();
    let p = mk(t_u8, &[eb], "GOLD_GS", 12, 5, Arc::from(v));
    emit_pkt("u8_300_incompressible", &p, &pack_packet(&p));
    let p = mk(t_str, &[ea], "GOLD_GS", 13, 0, Arc::from(*b"hello"));
    emit_pkt("str_hello", &p, &pack_packet(&p));
    let p = mk(t_str, &[ea], "GOLD_GS", 13, 1, Arc::from(*b"nul\0\0"));
    emit_pkt("str_trailing_nul", &p, &pack_packet(&p));
    let s: String = "abc".repeat(100);
    let p = mk(t_str, &[ea], "GOLD_LONG_PREFIX_SENDER", 14, 0, Arc::from(s.as_bytes()));
    emit_pkt("str_300_compressible", &p, &pack_packet(&p));
    let p = mk(t_str, &[ea], "GOLD_GS", 13, 2, Arc::from("héllo ✓".as_bytes()));
    emit_pkt("str_utf8", &p, &pack_packet(&p));
    let p = mk(t_bin, &[ec], "GOLD_GS", 15, 0, Arc::from([0xdeu8, 0xad, 0xbe, 0xef]));
    emit_pkt("bin_small", &p, &pack_packet(&p));
    let v: Vec<u8> = (0..500u32).map(|i| (i / 50) as u8).collect();
    let p = mk(t_bin, &[ec], "GOLD_GS", 16, 9, Arc::from(v));
    emit_pkt("bin_500_compressible", &p, &pack_packet(&p));
    let p = mk(t_err, &[ea], "GOLD_GS", 17, 0, Arc::from(*b"bad thing"));
    emit_pkt("err_class_string", &p, &pack_packet(&p));
    let p = mk(DataType::TelemetryError, message_meta(DataType::TelemetryError).endpoints_ref(), "GOLD_GS", 18, 0, Arc::from(*b"boom"));
    emit_pkt("telemetry_error_type0", &p, &pack_packet(&p));
    let p = mk(DataType::TelemetryError, &[DataEndpoint::TelemetryError, ea], "GOLD_GS", 18, 3, Arc::from(*b"boom2"));
    emit_pkt("telemetry_error_explicit", &p, &pack_packet(&p));
    let p = mk(DataType::TelemetryError, message_meta(DataType::TelemetryError).endpoints_ref(), "GOLD_GS", 19, 0, Arc::from(alloc::vec![b'A'; 4096]));
    emit_pkt("telemetry_error_4096", &p, &pack_packet(&p));
    let ts_ep = message_meta(DataType::TimeSyncAnnounce).endpoints_ref()[0];
    let p = mk(DataType::TimeSyncAnnounce, &[ts_ep], "GOLD_GS", 1_793_000_000_000, 77, le(&[5u64, 6], u64::to_le_bytes));
    emit_pkt("timesync_announce", &p, &pack_packet(&p));
    let p = p.with_time_epoch(300);
    emit_pkt("timesync_announce_epoch300", &p, &pack_packet(&p));

    // --- reliable ---
    let rp = mk(t_rel, &[ea], "GOLD_GS", 20, 0, le(&[1u32, 2], u32::to_le_bytes));
    emit_pkt("rel_default_unsequenced", &rp, &pack_packet(&rp));
    let rp9 = mk(t_rel, &[ea], "GOLD_GS", 20, 9, le(&[1u32, 2], u32::to_le_bytes));
    emit_pkt("rel_default_nonce9", &rp9, &pack_packet(&rp9));
    for (i, (flags, seq, ack)) in [
        (0u8, 1u32, 0u32),
        (RELIABLE_FLAG_UNORDERED, 300, 299),
        (0, 0, 5),
        (0, u32::MAX, u32::MAX),
        (RELIABLE_FLAG_UNSEQUENCED, 0, 0),
        (RELIABLE_FLAG_UNSEQUENCED | RELIABLE_FLAG_UNORDERED, 7, 0),
    ]
    .into_iter()
    .enumerate()
    {
        let f = pack_packet_with_reliable(&rp9, ReliableHeader { flags, seq, ack });
        emit_pkt(&format!("rel_hdr_{i}"), &rp9, &f);
    }
    let mut ro = rp9.clone();
    ro.set_reliable_origin(Some(ReliableOrigin { epoch: 3, seq: 7 }));
    emit_pkt("rel_origin_default", &ro, &pack_packet(&ro));
    let f = pack_packet_with_reliable(&ro, ReliableHeader { flags: 0, seq: 42, ack: 41 });
    emit_pkt("rel_origin_seq42", &ro, &f);
    let mut ro2 = rp9.clone();
    ro2.set_reliable_origin(Some(ReliableOrigin { epoch: 0xffff, seq: 0xfffe }));
    emit_pkt("rel_origin_max", &ro2, &pack_packet(&ro2));
    let mut po = mk(t_f32, &[ea, eb], "GOLD_GS", 21, 0, f32le(&[1.0, 2.0, 3.0]));
    po.set_reliable_origin(Some(ReliableOrigin { epoch: 2, seq: 1 }));
    emit_pkt("plain_with_origin", &po, &pack_packet(&po));
    let ru = mk(t_relu, &[eb], "GOLD_GS", 22, 0, le(&[1u16, 2, 3], u16::to_le_bytes));
    emit_pkt("relu_warning", &ru, &pack_packet(&ru));
    let f = pack_packet_with_reliable(&ru, ReliableHeader { flags: RELIABLE_FLAG_UNORDERED, seq: 128, ack: 127 });
    emit_pkt("relu_hdr", &ru, &f);

    // --- wire contracts ---
    let shape = Static(3, D::Float32, C::Data);
    let cp = mk(t_f32, &[ea, eb], "GOLD_GS", 23, 0, f32le(&[1.0, 2.0, 3.0]));
    let f = pack_packet_with_wire_contract(&cp, None, Some(shape), &[]).unwrap();
    emit_pkt("contract_shape_only", &cp, &f);
    let f = pack_packet_with_wire_contract(&cp, None, None, &[1, u64::MAX]).unwrap();
    emit_pkt("contract_targets_only", &cp, &f);
    let f = pack_packet_with_wire_contract(&cp, None, Some(Dynamic(D::Float32, C::Warning)), &[0x0102030405060708]).unwrap();
    emit_pkt("contract_dyn_shape_targets", &cp, &f);
    let f = pack_packet_with_wire_contract(&cp, Some(ReliableHeader { flags: 0, seq: 3, ack: 2 }), Some(shape), &[9]).unwrap();
    emit_pkt("contract_with_reliable", &cp, &f);
    let f = pack_packet_with_wire_contract(&rp9, Some(ReliableHeader { flags: 0, seq: 3, ack: 2 }), Some(Static(2, D::UInt32, C::Data)), &[9, 10]).unwrap();
    emit_pkt("contract_reliable_type", &rp9, &f);
    let ce = cp.clone().with_time_epoch(4);
    let f = pack_packet_with_wire_contract(&ce, None, Some(shape), &[5]).unwrap();
    emit_pkt("contract_epoch", &ce, &f);
    let cx = mk(t_f32, &[ec], "GOLD_GS", 23, 1, f32le(&[1.0, 2.0, 3.0]));
    let f = pack_packet_with_wire_contract(&cx, None, Some(shape), &[]).unwrap();
    emit_pkt("contract_explicit_endpoint", &cx, &f);
    let frozen = Packet::new_with_wire_contract(
        DataType::ReliableAck,
        message_meta(DataType::ReliableAck).endpoints_ref(),
        "E2EACK:GOLD_GS",
        1791737696510,
        1234,
        Arc::from(0x9c2a63d6d7d44100u64.to_le_bytes()),
        Some(Static(2, D::UInt32, C::Data)),
        Arc::from([0xa7fcbb129e92435fu64, 0x41426f62de53eb28]),
    )
    .unwrap();
    emit_pkt("frozen_reliable_ack", &frozen, &pack_packet(&frozen));
    let frozen2 = Packet::new_with_wire_contract(
        DataType::DiscoverySchema,
        &[DataEndpoint::Discovery],
        "GOLD_PEER",
        1234,
        7,
        Arc::from([1u8, 2, 3]),
        Some(Dynamic(D::Binary, C::Data)),
        Arc::from([1u64, u64::MAX, 42]),
    )
    .unwrap();
    emit_pkt("frozen_discovery_schema", &frozen2, &pack_packet(&frozen2));
    let big = Packet::new_with_nonce(DataType::DiscoverySchema, &[DataEndpoint::Discovery], "GOLD_HOST", 123, 0, Arc::from(alloc::vec![b'A'; 300])).unwrap();
    emit_pkt("discovery_uncompressed", &big, &pack_packet(&big));

    // --- ACK-only and rewrites ---
    emit_frame("ack_only", &pack_reliable_ack("GOLD_NODE", t_rel, 12345, 7));
    emit_frame("ack_only_zero", &pack_reliable_ack("GOLD_GS", t_rel, 0, 0));
    emit_frame("ack_only_big", &pack_reliable_ack("GOLD_GS", DataType::TelemetryError, u64::MAX, u32::MAX));
    let base_frame = pack_packet_with_reliable(&rp9, ReliableHeader { flags: 0, seq: 1, ack: 0 });
    let mut buf = base_frame.to_vec();
    let r = rewrite_reliable_header(&mut buf, RELIABLE_FLAG_UNORDERED, 2, 0);
    println!("REWRITE inplace_same_len={:?}", r);
    emit_frame("rewrite_inplace", &buf);
    let mut buf = base_frame.to_vec();
    let r = rewrite_reliable_header(&mut buf, 0, 300, 299);
    println!("REWRITE inplace_grow={:?}", r);
    emit_frame("rewrite_inplace_grow", &buf);
    let o = rewrite_reliable_header_owned(&base_frame, 0, 300, 299).unwrap();
    emit_frame("rewrite_owned_grow", o.as_deref().unwrap_or(&[]));
    println!("OWNED some={}", o.is_some());
    let o = rewrite_reliable_header_owned(&base_frame, RELIABLE_FLAG_UNSEQUENCED, 0, 0).unwrap();
    emit_frame("rewrite_owned_unseq", o.as_deref().unwrap_or(&[]));
    println!("OWNED some={}", o.is_some());
    let plain = pack_packet(&cp);
    let o = rewrite_reliable_header_owned(&plain, 0, 1, 0).unwrap();
    println!("OWNED plain some={}", o.is_some());
    let o = with_reliable_origin(&base_frame, ReliableOrigin { epoch: 5, seq: 9 }).unwrap();
    println!("ORIGIN some={}", o.is_some());
    emit_frame("with_origin", o.as_deref().unwrap_or(&[]));
    let o2 = with_reliable_origin(o.as_deref().unwrap(), ReliableOrigin { epoch: 300, seq: 400 }).unwrap();
    println!("ORIGIN2 some={}", o2.is_some());
    emit_frame("with_origin_again", o2.as_deref().unwrap_or(&[]));
    let o = with_reliable_origin(&plain, ReliableOrigin { epoch: 1, seq: 1 }).unwrap();
    println!("ORIGIN plain some={}", o.is_some());
    emit_frame("with_origin_plain", o.as_deref().unwrap_or(&[]));
    let ts_frame = pack_packet(&mk(DataType::TimeSyncAnnounce, &[ts_ep], "GOLD_GS", 5, 1, le(&[5u64, 6], u64::to_le_bytes)));
    let o = with_reliable_origin(&ts_frame, ReliableOrigin { epoch: 1, seq: 1 }).unwrap();
    println!("ORIGIN control some={}", o.is_some());
    std::fs::write(std::env::var("MUT_OUT").unwrap(), mutations()).unwrap();
}

#[test]
fn cost_dump() {
    println!("SIZEOF packet={} ssp={}", core::mem::size_of::<Packet>(), core::mem::size_of::<crate::config::StandardSmallPayload>());
    for len in [0usize, 1, 32, 63, 64, 65, 128, 1024] {
        let bytes = alloc::vec![0x5au8; len];
        let p = Packet::new_with_wire_contract(
            DataType(900001), &[DataEndpoint(900002)], "cost-source", 12345, 71,
            Arc::<[u8]>::from(&bytes[..]),
            Some(MessageElement::Static(len, MessageDataType::UInt8, MessageClass::Data)),
            Arc::<[u64]>::from([]),
        ).unwrap();
        println!("COST len={len} cost={} id={} wire={}", p.queue_byte_cost_saturated(), p.packet_id(), hx(&pack_packet(&p)[..core::cmp::min(40, pack_packet(&p).len())]));
    }
}
