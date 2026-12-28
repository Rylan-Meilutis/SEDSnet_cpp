//! Scratch-only golden generator for the C++ time sync port.
//!
//! Drop into a scratch copy of upstream 6b8f12a as `src/timesync_golden_generator.rs`,
//! add `#[cfg(test)] mod timesync_golden_generator;` to src/lib.rs and run
//! `TIMESYNC_GOLDEN_OUT=<path> cargo test --lib timesync_golden_generator`.
//! The output is tests/unit/data/timesync_golden.txt; tests/unit/timesync_golden_test.cpp
//! recomputes every line with the C++ port and compares.
use crate::packet::Packet;
use crate::timesync::*;
use crate::timesync_discipline::SyncState;
use crate::wire_format::{pack_packet, unpack_packet};
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt::Write;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
    fn wide(&mut self) -> u64 {
        let bits = self.next() % 65;
        if bits == 0 { 0 } else { self.next() >> (64 - bits) }
    }
}

fn hx(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn opt<T: core::fmt::Display>(v: Option<T>) -> String {
    match v {
        Some(v) => format!("{v}"),
        None => "-".into(),
    }
}

fn i128s(v: i128) -> String {
    format!("{v}")
}

fn decode_line(frame: &[u8]) -> String {
    match unpack_packet(frame) {
        Err(e) => format!("U={e:?}"),
        Ok(p) => {
            let a = match decode_timesync_announce(&p) {
                Ok(f) => format!("{}:{}", f.priority, f.time_ms),
                Err(e) => format!("{e:?}"),
            };
            let r = match decode_timesync_request(&p) {
                Ok(f) => format!("{}:{}", f.seq, f.t1_ms),
                Err(e) => format!("{e:?}"),
            };
            let s = match decode_timesync_response(&p) {
                Ok(f) => format!("{}:{}:{}:{}", f.seq, f.t1_ms, f.t2_ms, f.t3_ms),
                Err(e) => format!("{e:?}"),
            };
            format!(
                "U=ok:{}:{}:{}:{} A={a} R={r} S={s}",
                p.data_type().0,
                p.sender(),
                p.timestamp(),
                p.nonce()
            )
        }
    }
}

fn frames() -> Vec<(&'static str, Packet)> {
    let q = encode_timesync_priority(TimeSyncQuality {
        anchored: true,
        stratum: 2,
        priority: 77,
        upstream: timesync_sender_tag("GPS_ROOT"),
    });
    alloc::vec![
        ("announce", build_timesync_announce(100, 1_767_225_600_123).unwrap().with_nonce(0x1234)),
        ("announce_qualified", build_timesync_announce(q, 1_767_225_600_999).unwrap().with_nonce(7)),
        ("announce_sender", build_timesync_announce_with_sender("SOURCE_A", 2, 1_767_225_601_000).unwrap().with_nonce(0)),
        ("announce_epoch", build_timesync_announce(5, 42).unwrap().with_nonce(9).with_time_epoch(3)),
        ("request", build_timesync_request(0x2000_0001 | (0xDEAD_BEEFu64 << 32), 123_456).unwrap().with_nonce(0xffff)),
        ("request_utc", build_timesync_request(5 | TIMESYNC_UTC_REPORT, encode_utc_report_word(-12_345, 9, 0xabcd).unwrap()).unwrap().with_nonce(1)),
        ("response", build_timesync_response(7, 123_456, encode_v2_receive_word(1_767_225_600_123_456, true, 33), encode_v2_transmit_word(6, 1_767_225_600_120_000)).unwrap().with_nonce(2)),
        ("response_zero", build_timesync_response(0, 0, 0, 0).unwrap().with_nonce(0)),
    ]
}

fn wire_section(out: &mut String) {
    for (name, pkt) in frames() {
        let frame = pack_packet(&pkt);
        writeln!(out, "FRAME {name} {}", hx(&frame)).unwrap();
        writeln!(out, "base {}", decode_line(&frame)).unwrap();
        // Single-bit and byte flips, with the stale CRC and with a fixed CRC.
        for i in 0..frame.len() {
            for x in [0x01u8, 0x80, 0xff] {
                let mut m = frame.to_vec();
                m[i] ^= x;
                writeln!(out, "flip {i} {x} {}", decode_line(&m)).unwrap();
                if m.len() > 4 {
                    let n = m.len() - 4;
                    let crc = crate::crc32::crc32(&m[..n]);
                    m[n..].copy_from_slice(&crc.to_le_bytes());
                    writeln!(out, "fix {i} {x} {}", decode_line(&m)).unwrap();
                }
            }
        }
        for n in 0..frame.len() {
            writeln!(out, "trunc {n} {}", decode_line(&frame[..n])).unwrap();
            if n > 4 {
                let mut m = frame[..n].to_vec();
                let k = m.len() - 4;
                let crc = crate::crc32::crc32(&m[..k]);
                m[k..].copy_from_slice(&crc.to_le_bytes());
                writeln!(out, "trfix {n} {}", decode_line(&m)).unwrap();
            }
        }
    }
    // Packet-level decode of wrong word counts.
    for words in 0..6usize {
        let vals: Vec<u64> = (0..words as u64).map(|v| v * 1000 + 1).collect();
        for (ty, name) in [
            (crate::DataType::TimeSyncAnnounce, "A"),
            (crate::DataType::TimeSyncRequest, "R"),
            (crate::DataType::TimeSyncResponse, "S"),
        ] {
            let payload: alloc::sync::Arc<[u8]> = crate::router::encode_slice_le(&vals);
            let line = match Packet::new(ty, &[crate::DataEndpoint::TimeSync], "W", 1, payload) {
                Err(e) => format!("new={e:?}"),
                Ok(p) => {
                    let p = p.with_nonce(0);
                    decode_line(&pack_packet(&p))
                }
            };
            writeln!(out, "WORDS {name} {words} {line}").unwrap();
        }
    }
}

fn numeric_section(out: &mut String) {
    let mut rng = Rng(0x5EED_1234_ABCD_0001);
    let edges = [0u64, 1, 2, u64::MAX, u64::MAX - 1, 1 << 63, (1 << 63) - 1, TIMESYNC_UTC_FLOOR_MS, TIMESYNC_UTC_FLOOR_MS - 1];
    let mut pick = |rng: &mut Rng, i: usize| if i < edges.len() * 3 { edges[rng.next() as usize % edges.len()] } else { rng.wide() };
    for i in 0..800 {
        let (a, b, c, d) = (pick(&mut rng, i), pick(&mut rng, i), pick(&mut rng, i), pick(&mut rng, i));
        let s = compute_offset_delay(a, b, c, d);
        let (n, w) = compute_network_time_sample(a, b, c, d);
        writeln!(out, "OD {a} {b} {c} {d} {} {} {n} {w}", s.offset_ms, s.delay_ms).unwrap();
    }
    for i in 0..800 {
        let p = pick(&mut rng, i);
        let t = pick(&mut rng, i);
        let q = decode_timesync_quality(p, t);
        let e = encode_timesync_priority(TimeSyncQuality {
            anchored: rng.next() & 1 == 0,
            stratum: rng.next() as u8,
            priority: rng.wide(),
            upstream: rng.next() as u32,
        });
        let q2 = decode_timesync_quality(e, t);
        writeln!(
            out,
            "Q {p} {t} {} {} {} {} | {e} {} {} {} {}",
            q.anchored as u8, q.stratum, q.priority, q.upstream, q2.anchored as u8, q2.stratum, q2.priority, q2.upstream
        )
        .unwrap();
    }
    for _ in 0..800 {
        let off = (rng.wide() as i64).wrapping_mul(if rng.next() & 1 == 0 { 1 } else { -1 }) >> (rng.next() % 30);
        let code = rng.next() as u8;
        let cookie = rng.next() as u16;
        let w = encode_utc_report_word(off, code, cookie);
        let raw = rng.next();
        let (o, c) = decode_utc_report_word(raw);
        writeln!(out, "UTC {off} {code} {cookie} {} {raw} {o} {c}", opt(w)).unwrap();
    }
    for _ in 0..800 {
        let t = rng.wide();
        let synced = rng.next() & 1 == 0;
        let code = rng.next() as u8;
        let w = encode_v2_receive_word(t, synced, code);
        let raw = rng.wide();
        let (u, s, c) = decode_v2_receive_word(raw);
        let prev = rng.wide();
        let tw = encode_v2_transmit_word(prev, t);
        let dt = match decode_v2_transmit_word(raw) {
            Some((a, b)) => format!("{a}:{b}"),
            None => "-".into(),
        };
        writeln!(out, "V2 {t} {} {code} {w} {raw} {u} {} {c} {prev} {tw} {dt}", synced as u8, s as u8).unwrap();
    }
    for i in 0..1500 {
        let ns: i128 = match i % 4 {
            0 => i128::from(rng.wide()),
            1 => i128::from(rng.wide()) * i128::from(rng.wide() % 100_000),
            2 => -(i128::from(rng.wide())),
            _ => (i128::from(rng.next()) << 64) | i128::from(rng.next()),
        };
        let line = match NetworkTime::from_unix_ns(ns) {
            None => "-".into(),
            Some(t) => format!(
                "{} {} {} {} {} {} {} {} {}",
                t.year, t.month, t.day, t.hour, t.minute, t.second, t.nanosecond,
                opt(t.as_unix_ms()),
                opt(t.as_unix_ns().map(i128s))
            ),
        };
        writeln!(out, "CAL {} {line}", i128s(ns)).unwrap();
    }
    for _ in 0..600 {
        let t = NetworkTime {
            year: rng.next() as i32 >> (rng.next() % 31),
            month: (rng.next() % 14) as u8,
            day: (rng.next() % 33) as u8,
            hour: (rng.next() % 25) as u8,
            minute: (rng.next() % 61) as u8,
            second: (rng.next() % 61) as u8,
            nanosecond: (rng.next() % 1_000_000_002) as u32,
        };
        writeln!(
            out,
            "CIV {} {} {} {} {} {} {} {} {}",
            t.year, t.month, t.day, t.hour, t.minute, t.second, t.nanosecond,
            opt(t.as_unix_ms()),
            opt(t.as_unix_ns().map(i128s))
        )
        .unwrap();
    }
    for b in 0..=255u8 {
        let line = match decode_health_byte(b) {
            None => "-".into(),
            Some((s, e)) => format!("{} {e}", s as u8),
        };
        writeln!(out, "HB {b} {line}").unwrap();
    }
    for _ in 0..600 {
        let state = [SyncState::Unsynced, SyncState::Acquiring, SyncState::Locked, SyncState::Holdover][(rng.next() % 4) as usize];
        let bound = if rng.next() % 10 == 0 { u64::MAX } else { rng.wide() };
        let status = TimeSyncStatus {
            state,
            stratum: 0,
            error_bound_ns: bound,
            offset_ns: 0,
            rate_ppb: 0,
            last_sample_age_ms: 0,
            is_reference: false,
            epoch: 0,
            newest_seen_epoch: 0,
            holding: false,
            steps: 0,
            last_step: None,
            steps_allowed: false,
        };
        writeln!(out, "HS {} {bound} {}", state as u8, status.health_byte()).unwrap();
    }
    for _ in 0..600 {
        let age = rng.next() as i64 >> (rng.next() % 64);
        let since = rng.wide();
        let (ma, mh) = (rng.wide(), rng.wide());
        writeln!(
            out,
            "FR {age} {since} {ma} {mh} {} {}",
            NetworkStampAge::Age(age).is_fresh(ma, mh) as u8,
            NetworkStampAge::NewerEpoch { since_ms: since }.is_fresh(ma, mh) as u8
        )
        .unwrap();
    }
}

fn slew_section(out: &mut String) {
    let mut rng = Rng(0x0BAD_CAFE_F00D_0002);
    for run in 0..100 {
        let ppm = [0u32, 1, 20, 500, 50_000, 999_999, 2_000_000][(rng.next() % 7) as usize];
        let mut clock = SlewedNetworkClock::new(ppm);
        writeln!(out, "SLEW {run} {ppm}").unwrap();
        let mut now = rng.next() % (1 << 40);
        for _ in 0..12 {
            now += rng.wide() % (1 << 36);
            let op = rng.next() % 5;
            let target = (rng.next() % (1 << 62)) as i64 - if rng.next() % 8 == 0 { 1 << 61 } else { 0 };
            let a = rng.next();
            match op {
                0 => {
                    let rate = (rng.next() % 60_000_001) as i64 - 30_000_000;
                    let step = rng.next() & 1 == 0;
                    clock.discipline_ns(now, target, rate, step);
                    writeln!(out, "op D {now} {target} {rate} {}", step as u8).unwrap();
                }
                1 => {
                    let r = (a % 2_000_000) as u32;
                    clock.steer_unix_ns_at_rate(now, target, r);
                    writeln!(out, "op R {now} {target} {r}").unwrap();
                }
                2 => {
                    clock.steer_unix_ns(now, target);
                    writeln!(out, "op N {now} {target}").unwrap();
                }
                3 => {
                    let ms = rng.wide();
                    clock.step_unix_ms(now, ms);
                    writeln!(out, "op S {now} {ms}").unwrap();
                }
                _ => {
                    let ms = rng.wide();
                    clock.steer_unix_ms(now, ms);
                    writeln!(out, "op M {now} {ms}").unwrap();
                }
            }
            for _ in 0..3 {
                let at = if rng.next() % 4 == 0 { now.saturating_sub(rng.wide() % (1 << 40)) } else { now + rng.wide() % (1 << 44) };
                writeln!(
                    out,
                    "rd {at} {} {} {} {} {} {} {}",
                    opt(clock.read_unix_ns(at).map(i128s)),
                    opt(clock.read_unix_ms(at)),
                    clock.has_unix_time(at) as u8,
                    opt(clock.read_unix_ns_at(at)),
                    clock.pending_signed_ns(at),
                    clock.pending_ns(at),
                    clock.rate_ppb()
                )
                .unwrap();
            }
        }
    }
}

fn clock_section(out: &mut String) {
    let mut rng = Rng(0xC10C_0000_0000_0003);
    let names = ["a", "b", "gps", "tod", "date", "__timesync_remote__"];
    for run in 0..100 {
        let mut clock = NetworkClock::default();
        writeln!(out, "NC {run}").unwrap();
        for _ in 0..10 {
            let name = names[(rng.next() % names.len() as u64) as usize];
            let op = rng.next() % 6;
            let now_ms = rng.next() % 100_000;
            match op {
                0..=2 => {
                    let base = rng.next() % 9_000_000_000_000;
                    let full = PartialNetworkTime::from_unix_ms(base);
                    let mask = rng.next();
                    let t = PartialNetworkTime {
                        year: if mask & 1 != 0 { full.year } else { None },
                        month: if mask & 2 != 0 { full.month } else { None },
                        day: if mask & 4 != 0 { full.day } else { None },
                        hour: if mask & 8 != 0 { full.hour } else { None },
                        minute: if mask & 16 != 0 { full.minute } else { None },
                        second: if mask & 32 != 0 { full.second } else { None },
                        nanosecond: if mask & 64 != 0 { full.nanosecond } else { None },
                    };
                    let prio = rng.next() % 4;
                    let anchor = rng.next() % (1 << 40);
                    let ttl = if rng.next() & 1 == 0 { Some(rng.next() % 50_000) } else { None };
                    clock.update_source(name, prio, t, now_ms, anchor, ttl);
                    writeln!(out, "up {name} {prio} {base} {} {now_ms} {anchor} {}", mask & 127, opt(ttl)).unwrap();
                }
                3 => {
                    clock.remove_source(name);
                    writeln!(out, "rm {name}").unwrap();
                }
                _ => {
                    clock.prune_expired(now_ms);
                    writeln!(out, "pr {now_ms}").unwrap();
                }
            }
            let now = rng.next() % (1 << 45);
            let line = match clock.current_time(now) {
                None => "-".into(),
                Some(r) => {
                    let t = r.time;
                    format!(
                        "{} {} {} {} {} {} {} {}",
                        opt(t.year), opt(t.month), opt(t.day), opt(t.hour), opt(t.minute), opt(t.second),
                        opt(t.nanosecond), opt(r.unix_time_ms)
                    )
                }
            };
            let ms = clock.current_unix_ms_filtered(now, |n| !n.starts_with("__"));
            writeln!(out, "ct {now} {line} | {}", opt(ms)).unwrap();
        }
    }
}

fn tracker_section(out: &mut String) {
    let mut rng = Rng(0x77AC_4E40_0000_0004);
    let senders: [&'static str; 5] = ["SRC_A", "SRC_B", "SRC_C", "GPS_ROOT", "ZED"];
    let local = crate::config::runtime_device_identifier();
    writeln!(out, "LOCAL {local}").unwrap();
    for run in 0..120 {
        let role = [TimeSyncRole::Consumer, TimeSyncRole::Source, TimeSyncRole::Auto][(rng.next() % 3) as usize];
        let cfg = TimeSyncConfig {
            role,
            priority: rng.next() % 4 + 1,
            source_timeout_ms: rng.next() % 5_000 + 100,
            consumer_promotion_enabled: rng.next() & 1 == 0,
            ..Default::default()
        };
        let mut tracker = TimeSyncTracker::new(cfg);
        let anchored = rng.next() & 1 == 0;
        tracker.set_local_time_anchored(anchored);
        writeln!(out, "TR {run} {} {} {} {} {}", role as u8, cfg.priority, cfg.source_timeout_ms, cfg.consumer_promotion_enabled as u8, anchored as u8).unwrap();
        let mut now = 0u64;
        let mut leader = None;
        for _ in 0..16 {
            now += rng.next() % 2_000;
            let op = rng.next() % 4;
            let usable = rng.next() & 1 == 0;
            if op < 3 {
                let sender = senders[(rng.next() % senders.len() as u64) as usize];
                let prio = if rng.next() & 1 == 0 {
                    rng.next() % 6
                } else {
                    let up = if rng.next() % 3 == 0 { timesync_sender_tag(&local) } else { rng.next() as u32 % 3 };
                    encode_timesync_priority(TimeSyncQuality {
                        anchored: rng.next() & 1 == 0,
                        stratum: (rng.next() % 18) as u8,
                        priority: rng.next() % 6,
                        upstream: up,
                    })
                };
                let time = if rng.next() & 1 == 0 { TIMESYNC_UTC_FLOOR_MS + rng.next() % 1_000_000 } else { rng.next() % 1_000_000 };
                let pkt = build_timesync_announce_with_sender(sender, prio, time).unwrap();
                let u = tracker.handle_announce(&pkt, now).unwrap();
                writeln!(out, "an {now} {sender} {prio} {time} {}", (u == TimeSyncUpdate::SourceChanged) as u8).unwrap();
            } else {
                let u = tracker.refresh(now);
                writeln!(out, "rf {now} {}", (u == TimeSyncUpdate::SourceChanged) as u8).unwrap();
            }
            let lead = match tracker.leader(now, usable) {
                None => "-".into(),
                Some(TimeSyncLeader::Local { priority }) => format!("L{priority}"),
                Some(TimeSyncLeader::Remote(s)) => format!("R{}:{}:{}:{}", s.sender, s.priority, s.last_announce_ms, s.last_time_ms),
            };
            let poll = tracker.clone().poll_election(now, usable, &mut leader);
            writeln!(
                out,
                "st {} {lead} {} {} {} {} {} {}",
                usable as u8,
                opt(tracker.local_candidate_priority(now, usable)),
                opt(tracker.local_announce_priority(now, usable)),
                opt(tracker.current_source().map(|s| s.sender.clone())),
                opt(tracker.best_active_source(now).map(|s| s.sender.clone())),
                tracker.is_source_active(now) as u8,
                opt(poll)
            )
            .unwrap();
        }
    }
}

#[test]
fn timesync_golden_generator() {
    let mut out = String::new();
    wire_section(&mut out);
    numeric_section(&mut out);
    slew_section(&mut out);
    clock_section(&mut out);
    tracker_section(&mut out);
    let path = std::env::var("TIMESYNC_GOLDEN_OUT").unwrap_or_else(|_| "timesync_golden.txt".into());
    std::fs::write(path, out).unwrap();
}
