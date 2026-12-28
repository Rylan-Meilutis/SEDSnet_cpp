// Port of src/packet/display.rs: human-readable packet formatting and
// UTC/uptime timestamp rendering. Output matches upstream's `format!`
// strings byte for byte.
#include <cmath>
#include <cstdio>
#include <vector>

#include "packet.hpp"
#include "wide_div.hpp"

namespace sedsnet::packet {

namespace {

constexpr uint64_t EPOCH_MS_THRESHOLD = 1000000000000ull;
constexpr size_t DEFAULT_STRING_CAPACITY = 96;

void push_u64(std::string& out, uint64_t v) { out += std::to_string(v); }

/// `Display` of a `u128`.
std::string u128_to_string(uint64_t hi, uint64_t lo) {
    if (hi == 0) return std::to_string(lo);
    char digits[40];
    size_t n = 0;
    while (hi != 0 || lo != 0) {
        uint64_t qhi = hi / 10;
        uint64_t rhi = hi % 10;
        auto qr = wide_div::div_wide(rhi, lo, 10);  // rhi < 10: always fits
        hi = qhi;
        lo = qr->first;
        digits[n++] = static_cast<char>('0' + qr->second);
    }
    std::string out;
    while (n > 0) out.push_back(digits[--n]);
    return out;
}

std::string value_to_string(u128 v) { return u128_to_string(v.hi, v.lo); }

std::string value_to_string(i128 v) {
    if (v.hi >= 0) return u128_to_string(static_cast<uint64_t>(v.hi), v.lo);
    // Two's complement magnitude.
    uint64_t lo = ~v.lo + 1;
    uint64_t hi = ~static_cast<uint64_t>(v.hi) + (lo == 0 ? 1 : 0);
    return "-" + u128_to_string(hi, lo);
}

template <class T>
std::string value_to_string(T v) {
    if constexpr (std::is_same_v<T, uint8_t> || std::is_same_v<T, uint16_t> || std::is_same_v<T, uint32_t> ||
                  std::is_same_v<T, uint64_t>) {
        return std::to_string(static_cast<uint64_t>(v));
    } else {
        return std::to_string(static_cast<int64_t>(v));
    }
}

/// `format!("{:.*}", precision, v)` for f32/f64.
std::string float_to_string(double v, size_t precision) {
    if (std::isnan(v)) return "NaN";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    int prec = precision > 100000 ? 100000 : static_cast<int>(precision);
    int needed = std::snprintf(nullptr, 0, "%.*f", prec, v);
    if (needed < 0) return std::string();
    std::vector<char> buf(static_cast<size_t>(needed) + 1);
    std::snprintf(buf.data(), buf.size(), "%.*f", prec, v);
    return std::string(buf.data(), static_cast<size_t>(needed));
}

/// Zero-padded decimal (`{:0width$}`).
void push_padded(std::string& out, uint64_t v, size_t width) {
    std::string digits = std::to_string(v);
    for (size_t i = digits.size(); i < width; ++i) out.push_back('0');
    out += digits;
}

void push_padded_signed(std::string& out, int64_t v, size_t width) {
    // `{:04}` of a negative year pads after the sign: "-001".
    if (v < 0) {
        out.push_back('-');
        std::string digits = std::to_string(-(v + 1) + 1ull);
        for (size_t i = digits.size() + 1; i < width; ++i) out.push_back('0');
        out += digits;
        return;
    }
    push_padded(out, static_cast<uint64_t>(v), width);
}

struct Civil {
    int32_t y;
    uint32_t m;
    uint32_t d;
};

/// Howard Hinnant's civil-from-days.
Civil civil_from_days(int64_t z) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int32_t y = static_cast<int32_t>(yoe) + static_cast<int32_t>(era) * 400;
    int32_t doy = static_cast<int32_t>(doe - (365 * yoe + yoe / 4 - yoe / 100));
    int32_t mp = (5 * doy + 2) / 153;
    int32_t d = doy - (153 * mp + 2) / 5 + 1;
    int32_t m = mp + (mp < 10 ? 3 : -9);
    y = y + (m <= 2 ? 1 : 0);
    return Civil{y, static_cast<uint32_t>(m), static_cast<uint32_t>(d)};
}

/// `append_human_time`.
void append_human_time(std::string& out, uint64_t total_ms) {
    if (total_ms >= EPOCH_MS_THRESHOLD) {
        uint64_t secs = total_ms / 1000;
        uint64_t sub_ms = total_ms % 1000;
        int64_t days = static_cast<int64_t>(secs / 86400);
        uint32_t sod = static_cast<uint32_t>(secs % 86400);
        Civil c = civil_from_days(days);
        uint32_t hour = sod / 3600;
        uint32_t min = (sod % 3600) / 60;
        uint32_t sec = sod % 60;
        push_padded_signed(out, c.y, 4);
        out.push_back('-');
        push_padded(out, c.m, 2);
        out.push_back('-');
        push_padded(out, c.d, 2);
        out.push_back(' ');
        push_padded(out, hour, 2);
        out.push_back(':');
        push_padded(out, min, 2);
        out.push_back(':');
        push_padded(out, sec, 2);
        out.push_back('.');
        push_padded(out, static_cast<uint32_t>(sub_ms), 3);
        out.push_back('Z');
    } else {
        uint64_t hours = total_ms / 3600000;
        uint64_t minutes = (total_ms % 3600000) / 60000;
        uint64_t seconds = (total_ms % 60000) / 1000;
        uint64_t milliseconds = total_ms % 1000;
        if (hours > 0) {
            push_u64(out, hours);
            out += "h ";
            push_padded(out, minutes, 2);
            out += "m ";
            push_padded(out, seconds, 2);
            out += "s ";
            push_padded(out, milliseconds, 3);
            out += "ms";
        } else if (minutes > 0) {
            push_u64(out, minutes);
            out += "m ";
            push_padded(out, seconds, 2);
            out += "s ";
            push_padded(out, milliseconds, 3);
            out += "ms";
        } else {
            push_u64(out, seconds);
            out += "s ";
            push_padded(out, milliseconds, 3);
            out += "ms";
        }
    }
}

}  // namespace

std::string Packet::header_string() const {
    std::string out;
    out.reserve(DEFAULT_STRING_CAPACITY);
    out += "Type: ";
    out += get_message_name(ty_).view();
    out += ", Data Size: ";
    push_u64(out, payload_.size());
    out += ", Sender: ";
    out += sender_.view();
    out += ", Endpoints: [";
    bool first = true;
    for (DataEndpoint ep : endpoints_) {
        if (!first) out += ", ";
        first = false;
        out += ep.as_str().view();
    }
    out += "], Timestamp: ";
    push_u64(out, timestamp_);
    out += " (";
    append_human_time(out, timestamp_);
    out.push_back(')');
    return out;
}

std::optional<std::string_view> Packet::data_as_utf8_ref() const {
    if (effective_data_type() != MessageDataType::String) return std::nullopt;
    std::span<const uint8_t> bytes = payload();
    size_t end = bytes.size();
    while (end > 0 && bytes[end - 1] == 0) --end;
    if (end == 0) return std::nullopt;
    if (!detail::utf8_valid(bytes.first(end))) return std::nullopt;
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), end);
}

template <class T>
void Packet::data_to_string(std::string& s) const {
    constexpr size_t width = le_width_v<T>;
    std::span<const uint8_t> bytes = payload();
    bool first = true;
    for (size_t off = 0; off < bytes.size(); off += width) {
        if (bytes.size() - off < width) break;
        if (!first) s += ", ";
        first = false;
        T v = read_le<T>(bytes.data() + off);
        if constexpr (std::is_floating_point_v<T>) {
            s += float_to_string(static_cast<double>(v), config::runtime_string_precision());
        } else {
            s += value_to_string(v);
        }
    }
}

std::string Packet::as_string() const {
    std::string s = "{";
    s += header_string();
    if (payload_.empty()) {
        s += ", Data: (<NoData>)}";
        return s;
    }
    switch (effective_message_class()) {
        case MessageClass::Data: s += ", Data: ("; break;
        case MessageClass::Error: s += ", Error: ("; break;
        case MessageClass::Warning: s += ", Warning: ("; break;
    }
    if (auto msg = data_as_utf8_ref()) {
        s.push_back('"');
        s += *msg;
        s += "\")}";
        return s;
    }
    switch (effective_data_type()) {
        case MessageDataType::Float64: data_to_string<double>(s); break;
        case MessageDataType::Float32: data_to_string<float>(s); break;
        case MessageDataType::UInt128: data_to_string<u128>(s); break;
        case MessageDataType::UInt64: data_to_string<uint64_t>(s); break;
        case MessageDataType::UInt32: data_to_string<uint32_t>(s); break;
        case MessageDataType::UInt16: data_to_string<uint16_t>(s); break;
        case MessageDataType::UInt8: data_to_string<uint8_t>(s); break;
        case MessageDataType::Int128: data_to_string<i128>(s); break;
        case MessageDataType::Int64: data_to_string<int64_t>(s); break;
        case MessageDataType::Int32: data_to_string<int32_t>(s); break;
        case MessageDataType::Int16: data_to_string<int16_t>(s); break;
        case MessageDataType::Int8: data_to_string<int8_t>(s); break;
        case MessageDataType::Bool: {
            std::span<const uint8_t> bytes = payload();
            for (size_t i = 0; i < bytes.size(); ++i) {
                s += bytes[i] != 0 ? "true" : "false";
                if (i + 1 < bytes.size()) s += ", ";
            }
            break;
        }
        case MessageDataType::String: break;  // handled by data_as_utf8_ref
        case MessageDataType::Binary: return to_hex_string();
        case MessageDataType::NoData: s += "<no data>"; break;
    }
    s += ")}";
    return s;
}

std::string Packet::to_hex_string() const {
    std::string s = header_string();
    s += ", Data (hex):";
    static constexpr char kHex[] = "0123456789abcdef";
    for (uint8_t b : payload()) {
        s += " 0x";
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 0xF]);
    }
    return s;
}

}  // namespace sedsnet::packet
