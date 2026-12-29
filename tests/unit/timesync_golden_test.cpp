// Golden comparison against upstream Rust for the time sync module.
//
// tests/unit/data/timesync_golden.txt was produced by
// tests/unit/data/timesync_golden_generator.rs inside a scratch copy of
// upstream 6b8f12a (see that file). This test replays the generator with the
// C++ port, line by line: every time sync wire message (announce, qualified
// announce, explicit sender, time epoch, request, UTC-report request,
// response, zero response) packed byte for byte, the decode result of every
// single-byte mutation (stale and recomputed CRC) and truncation, wrong
// payload word counts, and side-by-side random runs of the offset/delay
// math, quality words, UTC-report and v2 words, calendar conversion, health
// bytes, stamp freshness, the slewed clock, the network clock and the
// tracker's election.
#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <vector>

#include "config/tuning.hpp"
#include "crc32.hpp"
#include "test_support.hpp"
#include "timesync.hpp"
#include "wire_format.hpp"

using namespace sedsnet;
using namespace sedsnet::timesync;

namespace {

struct Rng {
    uint64_t s;
    uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint64_t wide() {
        uint64_t bits = next() % 65;
        if (bits == 0) return 0;
        return next() >> (64 - bits);
    }
};

std::string i128s(i128 v) {
    bool neg = i128_is_negative(v);
    i128 m = neg ? -v : v;
    // m may be i128::MIN (stays negative); handle via unsigned digits.
    uint64_t hi = static_cast<uint64_t>(m.hi), lo = m.lo;
    if (hi == 0 && lo == 0) return "0";
    std::string digits;
    while (hi != 0 || lo != 0) {
        // divide (hi:lo) by 10
        uint64_t qhi = hi / 10, rem = hi % 10;
        uint64_t qlo = 0;
        for (int i = 63; i >= 0; --i) {
            rem = (rem << 1) | ((lo >> i) & 1);
            if (rem >= 10) {
                rem -= 10;
                qlo |= uint64_t{1} << i;
            }
        }
        digits.push_back(static_cast<char>('0' + rem));
        hi = qhi;
        lo = qlo;
    }
    if (neg) digits.push_back('-');
    return std::string(digits.rbegin(), digits.rend());
}

template <class T>
std::string num(T v) {
    if constexpr (std::is_same_v<T, uint8_t> || std::is_same_v<T, int8_t>) return std::to_string(static_cast<int>(v));
    else return std::to_string(v);
}
template <class T>
std::string opt(const std::optional<T>& v) {
    if (!v) return "-";
    if constexpr (std::is_same_v<T, std::string>) return *v;
    else if constexpr (std::is_same_v<T, i128>) return i128s(*v);
    else return num(*v);
}

std::string hx(std::span<const uint8_t> b) { return test::hex(b); }

std::string err(const TelemetryError& e) { return e.to_string(); }

std::string decode_line(std::span<const uint8_t> frame) {
    auto p = wire_format::unpack_packet(frame);
    if (p.is_err()) return "U=" + err(p.error());
    auto a = decode_timesync_announce(*p);
    auto r = decode_timesync_request(*p);
    auto s = decode_timesync_response(*p);
    std::string as = a ? num(a->priority) + ":" + num(a->time_ms) : err(a.error());
    std::string rs = r ? num(r->seq) + ":" + num(r->t1_ms) : err(r.error());
    std::string ss = s ? num(s->seq) + ":" + num(s->t1_ms) + ":" + num(s->t2_ms) + ":" + num(s->t3_ms) : err(s.error());
    return "U=ok:" + num(p->data_type().value) + ":" + std::string(p->sender()) + ":" + num(p->timestamp()) + ":" +
           num(p->nonce()) + " A=" + as + " R=" + rs + " S=" + ss;
}

Packet ok(Result<Packet> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

void wire_section(std::vector<std::string>& out) {
    TimeSyncQuality qq;
    qq.anchored = true;
    qq.stratum = 2;
    qq.priority = 77;
    qq.upstream = timesync_sender_tag("GPS_ROOT");
    const uint64_t q = encode_timesync_priority(qq);
    std::vector<std::pair<std::string, Packet>> frames;
    frames.emplace_back("announce", ok(build_timesync_announce(100, 1'767'225'600'123ULL)).with_nonce(0x1234));
    frames.emplace_back("announce_qualified", ok(build_timesync_announce(q, 1'767'225'600'999ULL)).with_nonce(7));
    frames.emplace_back("announce_sender",
                        ok(build_timesync_announce_with_sender("SOURCE_A", 2, 1'767'225'601'000ULL)).with_nonce(0));
    frames.emplace_back("announce_epoch", ok(build_timesync_announce(5, 42)).with_nonce(9).with_time_epoch(3));
    frames.emplace_back("request",
                        ok(build_timesync_request(0x2000'0001ULL | (0xDEAD'BEEFULL << 32), 123'456)).with_nonce(0xffff));
    frames.emplace_back("request_utc", ok(build_timesync_request(5 | TIMESYNC_UTC_REPORT,
                                                                 *encode_utc_report_word(-12'345, 9, 0xabcd)))
                                           .with_nonce(1));
    frames.emplace_back("response",
                        ok(build_timesync_response(7, 123'456, encode_v2_receive_word(1'767'225'600'123'456ULL, true, 33),
                                                   encode_v2_transmit_word(6, 1'767'225'600'120'000ULL)))
                            .with_nonce(2));
    frames.emplace_back("response_zero", ok(build_timesync_response(0, 0, 0, 0)).with_nonce(0));

    for (auto& [name, pkt] : frames) {
        auto packed = wire_format::pack_packet(pkt);
        std::vector<uint8_t> frame(packed.begin(), packed.end());
        out.push_back("FRAME " + name + " " + hx(frame));
        out.push_back("base " + decode_line(frame));
        for (size_t i = 0; i < frame.size(); ++i) {
            for (uint8_t x : {uint8_t{0x01}, uint8_t{0x80}, uint8_t{0xff}}) {
                auto m = frame;
                m[i] ^= x;
                out.push_back("flip " + num(i) + " " + num(x) + " " + decode_line(m));
                if (m.size() > 4) {
                    size_t n = m.size() - 4;
                    uint32_t crc = crc32::crc32(std::span<const uint8_t>(m.data(), n));
                    for (int k = 0; k < 4; ++k) m[n + k] = static_cast<uint8_t>(crc >> (8 * k));
                    out.push_back("fix " + num(i) + " " + num(x) + " " + decode_line(m));
                }
            }
        }
        for (size_t n = 0; n < frame.size(); ++n) {
            out.push_back("trunc " + num(n) + " " + decode_line(std::span<const uint8_t>(frame.data(), n)));
            if (n > 4) {
                std::vector<uint8_t> m(frame.begin(), frame.begin() + static_cast<long>(n));
                size_t k = m.size() - 4;
                uint32_t crc = crc32::crc32(std::span<const uint8_t>(m.data(), k));
                for (int j = 0; j < 4; ++j) m[k + j] = static_cast<uint8_t>(crc >> (8 * j));
                out.push_back("trfix " + num(n) + " " + decode_line(m));
            }
        }
    }
    for (size_t words = 0; words < 6; ++words) {
        std::vector<uint8_t> payload;
        for (uint64_t v = 0; v < words; ++v) {
            uint64_t w = v * 1000 + 1;
            for (int k = 0; k < 8; ++k) payload.push_back(static_cast<uint8_t>(w >> (8 * k)));
        }
        const std::pair<DataType, const char*> types[3] = {{DataType::TIME_SYNC_ANNOUNCE, "A"},
                                                           {DataType::TIME_SYNC_REQUEST, "R"},
                                                           {DataType::TIME_SYNC_RESPONSE, "S"}};
        for (auto [ty, name] : types) {
            const DataEndpoint eps[1] = {DataEndpoint::TIME_SYNC};
            auto p = Packet::make(ty, eps, "W", 1, SharedSlice<uint8_t>::copy_from(payload));
            std::string line;
            if (p.is_err()) {
                line = "new=" + err(p.error());
            } else {
                auto packed = wire_format::pack_packet(std::move(p).value().with_nonce(0));
                line = decode_line(packed.span());
            }
            out.push_back(std::string("WORDS ") + name + " " + num(words) + " " + line);
        }
    }
}

void numeric_section(std::vector<std::string>& out) {
    Rng rng{0x5EED'1234'ABCD'0001ULL};
    const uint64_t edges[] = {0,
                              1,
                              2,
                              UINT64_MAX,
                              UINT64_MAX - 1,
                              uint64_t{1} << 63,
                              (uint64_t{1} << 63) - 1,
                              TIMESYNC_UTC_FLOOR_MS,
                              TIMESYNC_UTC_FLOOR_MS - 1};
    const size_t ne = sizeof(edges) / sizeof(edges[0]);
    auto pick = [&](size_t i) { return i < ne * 3 ? edges[rng.next() % ne] : rng.wide(); };
    for (size_t i = 0; i < 800; ++i) {
        uint64_t a = pick(i), b = pick(i), c = pick(i), d = pick(i);
        auto s = compute_offset_delay(a, b, c, d);
        auto [n, w] = compute_network_time_sample(a, b, c, d);
        out.push_back("OD " + num(a) + " " + num(b) + " " + num(c) + " " + num(d) + " " + num(s.offset_ms) + " " +
                      num(s.delay_ms) + " " + num(n) + " " + num(w));
    }
    for (size_t i = 0; i < 800; ++i) {
        uint64_t p = pick(i);
        uint64_t t = pick(i);
        auto q = decode_timesync_quality(p, t);
        TimeSyncQuality in;
        in.anchored = (rng.next() & 1) == 0;
        in.stratum = static_cast<uint8_t>(rng.next());
        in.priority = rng.wide();
        in.upstream = static_cast<uint32_t>(rng.next());
        uint64_t e = encode_timesync_priority(in);
        auto q2 = decode_timesync_quality(e, t);
        out.push_back("Q " + num(p) + " " + num(t) + " " + num(int(q.anchored)) + " " + num(q.stratum) + " " +
                      num(q.priority) + " " + num(q.upstream) + " | " + num(e) + " " + num(int(q2.anchored)) + " " +
                      num(q2.stratum) + " " + num(q2.priority) + " " + num(q2.upstream));
    }
    for (int i = 0; i < 800; ++i) {
        int64_t base = static_cast<int64_t>(rng.wide());
        int64_t sign = (rng.next() & 1) == 0 ? 1 : -1;
        int64_t prod = static_cast<int64_t>(static_cast<uint64_t>(base) * static_cast<uint64_t>(sign));
        int64_t off = prod >> (rng.next() % 30);
        uint8_t code = static_cast<uint8_t>(rng.next());
        uint16_t cookie = static_cast<uint16_t>(rng.next());
        auto w = encode_utc_report_word(off, code, cookie);
        uint64_t raw = rng.next();
        auto [o, c] = decode_utc_report_word(raw);
        out.push_back("UTC " + num(off) + " " + num(code) + " " + num(cookie) + " " + opt(w) + " " + num(raw) + " " +
                      num(o) + " " + num(c));
    }
    for (int i = 0; i < 800; ++i) {
        uint64_t t = rng.wide();
        bool synced = (rng.next() & 1) == 0;
        uint8_t code = static_cast<uint8_t>(rng.next());
        uint64_t w = encode_v2_receive_word(t, synced, code);
        uint64_t raw = rng.wide();
        auto [u, s, c] = decode_v2_receive_word(raw);
        uint64_t prev = rng.wide();
        uint64_t tw = encode_v2_transmit_word(prev, t);
        auto dtw = decode_v2_transmit_word(raw);
        std::string dt = dtw ? num(dtw->first) + ":" + num(dtw->second) : "-";
        out.push_back("V2 " + num(t) + " " + num(int(synced)) + " " + num(code) + " " + num(w) + " " + num(raw) + " " +
                      num(u) + " " + num(int(s)) + " " + num(c) + " " + num(prev) + " " + num(tw) + " " + dt);
    }
    auto civ_line = [&](const NetworkTime& t) {
        return num(t.year) + " " + num(t.month) + " " + num(t.day) + " " + num(t.hour) + " " + num(t.minute) + " " +
               num(t.second) + " " + num(t.nanosecond) + " " + opt(t.as_unix_ms()) + " " + opt(t.as_unix_ns());
    };
    for (int i = 0; i < 1500; ++i) {
        i128 ns;
        switch (i % 4) {
            case 0: ns = i128_from_u64(rng.wide()); break;
            case 1: {
                i128 a = i128_from_u64(rng.wide());
                i128 b = i128_from_u64(rng.wide() % 100'000);
                ns = a * b;
                break;
            }
            case 2: ns = -i128_from_u64(rng.wide()); break;
            default: {
                uint64_t hi = rng.next();
                uint64_t lo = rng.next();
                ns.hi = static_cast<int64_t>(hi);
                ns.lo = lo;
            }
        }
        auto t = NetworkTime::from_unix_ns(ns);
        out.push_back("CAL " + i128s(ns) + " " + (t ? civ_line(*t) : std::string("-")));
    }
    for (int i = 0; i < 600; ++i) {
        NetworkTime t;
        int32_t y = static_cast<int32_t>(static_cast<uint32_t>(rng.next()));
        t.year = y >> (rng.next() % 31);
        t.month = static_cast<uint8_t>(rng.next() % 14);
        t.day = static_cast<uint8_t>(rng.next() % 33);
        t.hour = static_cast<uint8_t>(rng.next() % 25);
        t.minute = static_cast<uint8_t>(rng.next() % 61);
        t.second = static_cast<uint8_t>(rng.next() % 61);
        t.nanosecond = static_cast<uint32_t>(rng.next() % 1'000'000'002);
        out.push_back("CIV " + civ_line(t));
    }
    for (int b = 0; b <= 255; ++b) {
        auto d = decode_health_byte(static_cast<uint8_t>(b));
        out.push_back("HB " + num(b) + " " + (d ? num(int(d->first)) + " " + num(d->second) : std::string("-")));
    }
    for (int i = 0; i < 600; ++i) {
        using timesync_discipline::SyncState;
        const SyncState states[4] = {SyncState::Unsynced, SyncState::Acquiring, SyncState::Locked, SyncState::Holdover};
        SyncState state = states[rng.next() % 4];
        uint64_t bound = rng.next() % 10 == 0 ? UINT64_MAX : rng.wide();
        TimeSyncStatus status;
        status.state = state;
        status.error_bound_ns = bound;
        out.push_back("HS " + num(int(state)) + " " + num(bound) + " " + num(status.health_byte()));
    }
    for (int i = 0; i < 600; ++i) {
        uint64_t r = rng.next();
        int64_t age = static_cast<int64_t>(r) >> (rng.next() % 64);
        uint64_t since = rng.wide();
        uint64_t ma = rng.wide();
        uint64_t mh = rng.wide();
        out.push_back("FR " + num(age) + " " + num(since) + " " + num(ma) + " " + num(mh) + " " +
                      num(int(NetworkStampAge::Age(age).is_fresh(ma, mh))) + " " +
                      num(int(NetworkStampAge::NewerEpoch(since).is_fresh(ma, mh))));
    }
}

void slew_section(std::vector<std::string>& out) {
    Rng rng{0x0BAD'CAFE'F00D'0002ULL};
    for (int run = 0; run < 100; ++run) {
        const uint32_t ppms[7] = {0, 1, 20, 500, 50'000, 999'999, 2'000'000};
        uint32_t ppm = ppms[rng.next() % 7];
        auto clock = SlewedNetworkClock::make(ppm);
        out.push_back("SLEW " + num(run) + " " + num(ppm));
        uint64_t now = rng.next() % (uint64_t{1} << 40);
        for (int step = 0; step < 12; ++step) {
            now += rng.wide() % (uint64_t{1} << 36);
            uint64_t op = rng.next() % 5;
            int64_t t0 = static_cast<int64_t>(rng.next() % (uint64_t{1} << 62));
            int64_t target = t0 - (rng.next() % 8 == 0 ? (int64_t{1} << 61) : 0);
            uint64_t a = rng.next();
            switch (op) {
                case 0: {
                    int64_t rate = static_cast<int64_t>(rng.next() % 60'000'001) - 30'000'000;
                    bool st = (rng.next() & 1) == 0;
                    clock.discipline_ns(now, target, rate, st);
                    out.push_back("op D " + num(now) + " " + num(target) + " " + num(rate) + " " + num(int(st)));
                    break;
                }
                case 1: {
                    uint32_t r = static_cast<uint32_t>(a % 2'000'000);
                    clock.steer_unix_ns_at_rate(now, target, r);
                    out.push_back("op R " + num(now) + " " + num(target) + " " + num(r));
                    break;
                }
                case 2:
                    clock.steer_unix_ns(now, target);
                    out.push_back("op N " + num(now) + " " + num(target));
                    break;
                case 3: {
                    uint64_t ms = rng.wide();
                    clock.step_unix_ms(now, ms);
                    out.push_back("op S " + num(now) + " " + num(ms));
                    break;
                }
                default: {
                    uint64_t ms = rng.wide();
                    clock.steer_unix_ms(now, ms);
                    out.push_back("op M " + num(now) + " " + num(ms));
                }
            }
            for (int k = 0; k < 3; ++k) {
                uint64_t at;
                if (rng.next() % 4 == 0) {
                    uint64_t sub = rng.wide() % (uint64_t{1} << 40);
                    at = now > sub ? now - sub : 0;
                } else {
                    at = now + rng.wide() % (uint64_t{1} << 44);
                }
                out.push_back("rd " + num(at) + " " + opt(clock.read_unix_ns(at)) + " " + opt(clock.read_unix_ms(at)) +
                              " " + num(int(clock.has_unix_time(at))) + " " + opt(clock.read_unix_ns_at(at)) + " " +
                              num(clock.pending_signed_ns(at)) + " " + num(clock.pending_ns(at)) + " " +
                              num(clock.rate_ppb()));
            }
        }
    }
}

void clock_section(std::vector<std::string>& out) {
    Rng rng{0xC10C'0000'0000'0003ULL};
    const char* names[6] = {"a", "b", "gps", "tod", "date", "__timesync_remote__"};
    for (int run = 0; run < 100; ++run) {
        NetworkClock clock;
        out.push_back("NC " + num(run));
        for (int step = 0; step < 10; ++step) {
            const char* name = names[rng.next() % 6];
            uint64_t op = rng.next() % 6;
            uint64_t now_ms = rng.next() % 100'000;
            if (op <= 2) {
                uint64_t base = rng.next() % 9'000'000'000'000ULL;
                auto full = PartialNetworkTime::from_unix_ms(base);
                uint64_t mask = rng.next();
                PartialNetworkTime t;
                if (mask & 1) t.year = full.year;
                if (mask & 2) t.month = full.month;
                if (mask & 4) t.day = full.day;
                if (mask & 8) t.hour = full.hour;
                if (mask & 16) t.minute = full.minute;
                if (mask & 32) t.second = full.second;
                if (mask & 64) t.nanosecond = full.nanosecond;
                uint64_t prio = rng.next() % 4;
                uint64_t anchor = rng.next() % (uint64_t{1} << 40);
                std::optional<uint64_t> ttl;
                if ((rng.next() & 1) == 0) ttl = rng.next() % 50'000;
                clock.update_source(name, prio, t, now_ms, anchor, ttl);
                out.push_back(std::string("up ") + name + " " + num(prio) + " " + num(base) + " " + num(mask & 127) +
                              " " + num(now_ms) + " " + num(anchor) + " " + opt(ttl));
            } else if (op == 3) {
                clock.remove_source(name);
                out.push_back(std::string("rm ") + name);
            } else {
                clock.prune_expired(now_ms);
                out.push_back("pr " + num(now_ms));
            }
            uint64_t now = rng.next() % (uint64_t{1} << 45);
            auto r = clock.current_time(now);
            std::string line = "-";
            if (r) {
                const auto& t = r->time;
                line = opt(t.year) + " " + opt(t.month) + " " + opt(t.day) + " " + opt(t.hour) + " " + opt(t.minute) +
                       " " + opt(t.second) + " " + opt(t.nanosecond) + " " + opt(r->unix_time_ms);
            }
            auto ms = clock.current_unix_ms_filtered(now, [](std::string_view n) { return !n.starts_with("__"); });
            out.push_back("ct " + num(now) + " " + line + " | " + opt(ms));
        }
    }
}

void tracker_section(std::vector<std::string>& out) {
    Rng rng{0x77AC'4E40'0000'0004ULL};
    const char* senders[5] = {"SRC_A", "SRC_B", "SRC_C", "GPS_ROOT", "ZED"};
    const std::string local = config::runtime_device_identifier();
    out.push_back("LOCAL " + local);
    for (int run = 0; run < 120; ++run) {
        const TimeSyncRole roles[3] = {TimeSyncRole::Consumer, TimeSyncRole::Source, TimeSyncRole::Auto};
        TimeSyncConfig cfg;
        cfg.role = roles[rng.next() % 3];
        cfg.priority = rng.next() % 4 + 1;
        cfg.source_timeout_ms = rng.next() % 5'000 + 100;
        cfg.consumer_promotion_enabled = (rng.next() & 1) == 0;
        auto tracker = TimeSyncTracker::make(cfg);
        bool anchored = (rng.next() & 1) == 0;
        tracker.set_local_time_anchored(anchored);
        out.push_back("TR " + num(run) + " " + num(int(cfg.role)) + " " + num(cfg.priority) + " " +
                      num(cfg.source_timeout_ms) + " " + num(int(cfg.consumer_promotion_enabled)) + " " +
                      num(int(anchored)));
        uint64_t now = 0;
        std::optional<TimeSyncLeader> leader;
        for (int step = 0; step < 16; ++step) {
            now += rng.next() % 2'000;
            uint64_t op = rng.next() % 4;
            bool usable = (rng.next() & 1) == 0;
            if (op < 3) {
                const char* sender = senders[rng.next() % 5];
                uint64_t prio;
                if ((rng.next() & 1) == 0) {
                    prio = rng.next() % 6;
                } else {
                    uint32_t up = rng.next() % 3 == 0 ? timesync_sender_tag(local)
                                                      : static_cast<uint32_t>(rng.next()) % 3;
                    TimeSyncQuality qq;
                    qq.anchored = (rng.next() & 1) == 0;
                    qq.stratum = static_cast<uint8_t>(rng.next() % 18);
                    qq.priority = rng.next() % 6;
                    qq.upstream = up;
                    prio = encode_timesync_priority(qq);
                }
                uint64_t time = (rng.next() & 1) == 0 ? TIMESYNC_UTC_FLOOR_MS + rng.next() % 1'000'000
                                                      : rng.next() % 1'000'000;
                auto pkt = ok(build_timesync_announce_with_sender(sender, prio, time));
                auto u = tracker.handle_announce(pkt, now);
                EXPECT_TRUE(u.is_ok());
                out.push_back("an " + num(now) + " " + sender + " " + num(prio) + " " + num(time) + " " +
                              num(int(u.value() == TimeSyncUpdate::SourceChanged)));
            } else {
                auto u = tracker.refresh(now);
                out.push_back("rf " + num(now) + " " + num(int(u == TimeSyncUpdate::SourceChanged)));
            }
            auto l = tracker.leader(now, usable);
            std::string lead = "-";
            if (l && l->is_local()) lead = "L" + num(l->priority);
            if (l && l->is_remote()) {
                lead = "R" + l->remote.sender + ":" + num(l->remote.priority) + ":" + num(l->remote.last_announce_ms) +
                       ":" + num(l->remote.last_time_ms);
            }
            TimeSyncTracker copy = tracker;
            auto poll = copy.poll_election(now, usable, leader);
            const TimeSyncSource* cur = tracker.current_source();
            const TimeSyncSource* best = tracker.best_active_source(now);
            out.push_back("st " + num(int(usable)) + " " + lead + " " + opt(tracker.local_candidate_priority(now, usable)) +
                          " " + opt(tracker.local_announce_priority(now, usable)) + " " +
                          (cur ? cur->sender : std::string("-")) + " " + (best ? best->sender : std::string("-")) + " " +
                          num(int(tracker.is_source_active(now))) + " " + opt(poll));
        }
    }
}

/// The golden file comes from a hosted (std) build, whose unpacking resolves
/// the sender name a source address belongs to. Embedded builds keep no such
/// name table and report `@addr:<address>`, as upstream's embedded builds
/// do, so there the unpacked sender field is not compared.
std::string normalize(const std::string& line) {
#if SEDSNET_FEATURE_STD
    return line;
#else
    std::string out = line;
    size_t at = out.find("U=ok:");
    if (at == std::string::npos) return out;
    size_t ty_end = out.find(':', at + 5);
    size_t sender_end = ty_end == std::string::npos ? std::string::npos : out.find(':', ty_end + 1);
    if (sender_end == std::string::npos) return out;
    if (out.compare(ty_end + 1, 6, "@addr:") == 0) sender_end = out.find(':', sender_end + 1);
    return out.substr(0, ty_end + 1) + "*" + out.substr(sender_end);
#endif
}

}  // namespace

TEST(TimesyncGolden, MatchesUpstreamRustLineByLine) {
    std::vector<std::string> got;
    wire_section(got);
    numeric_section(got);
    slew_section(got);
    clock_section(got);
    tracker_section(got);

    std::istringstream in(test::read_file(test::data_path("timesync_golden.txt")));
    std::vector<std::string> want;
    for (std::string line; std::getline(in, line);) want.push_back(line);
    ASSERT_FALSE(want.empty());

    size_t mismatches = 0;
    for (size_t i = 0; i < std::max(want.size(), got.size()); ++i) {
        const std::string w = i < want.size() ? normalize(want[i]) : "<missing>";
        const std::string g = i < got.size() ? normalize(got[i]) : "<missing>";
        if (w != g) {
            if (++mismatches <= 10) ADD_FAILURE() << "line " << i + 1 << "\n want: " << w << "\n  got: " << g;
        }
    }
    EXPECT_EQ(mismatches, 0u);
    EXPECT_EQ(got.size(), want.size());
}
