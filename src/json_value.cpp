// Strict JSON reader with serde_json's acceptance rules (see json_value.hpp).
#include "json_value.hpp"

#include <climits>
#include <cmath>
#include <cstdint>

namespace sedsnet::json {

namespace {

bool is_ws(uint8_t c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r'; }

int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void push_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

/// Rust `str::from_utf8` validity.
bool valid_utf8(const std::string& s) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len;
        uint32_t min;
        uint32_t cp;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            min = 0x80;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            min = 0x800;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            min = 0x10000;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += len;
    }
    return true;
}

}  // namespace

int JsonParser::peek_ws() {
    while (pos_ < in_.size() && is_ws(in_[pos_])) ++pos_;
    if (pos_ >= in_.size()) return -1;
    return in_[pos_];
}

bool JsonParser::at_end() { return peek_ws() == -1; }

bool JsonParser::enter() {
    ++depth_;
    if (depth_ >= 128) {
        --depth_;
        return false;
    }
    return true;
}

bool JsonParser::parse_ident(const char* rest) {
    for (const char* r = rest; *r != '\0'; ++r) {
        if (pos_ >= in_.size() || in_[pos_] != static_cast<uint8_t>(*r)) return false;
        ++pos_;
    }
    return true;
}

bool JsonParser::parse_null() {
    if (peek_ws() != 'n') return false;
    ++pos_;
    return parse_ident("ull");
}

bool JsonParser::parse_bool(bool& out) {
    int c = peek_ws();
    if (c == 't') {
        ++pos_;
        out = true;
        return parse_ident("rue");
    }
    if (c == 'f') {
        ++pos_;
        out = false;
        return parse_ident("alse");
    }
    return false;
}

bool JsonParser::parse_string(std::string& out) {
    if (peek_ws() != '"') return false;
    ++pos_;
    out.clear();
    while (true) {
        if (pos_ >= in_.size()) return false;
        uint8_t c = in_[pos_++];
        if (c == '"') break;
        if (c < 0x20) return false;
        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            continue;
        }
        if (pos_ >= in_.size()) return false;
        uint8_t e = in_[pos_++];
        switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                auto read_hex4 = [&](uint32_t& v) {
                    if (pos_ + 4 > in_.size()) return false;
                    v = 0;
                    for (int k = 0; k < 4; ++k) {
                        int h = hex_val(in_[pos_ + k]);
                        if (h < 0) return false;
                        v = (v << 4) | static_cast<uint32_t>(h);
                    }
                    pos_ += 4;
                    return true;
                };
                uint32_t n1;
                if (!read_hex4(n1)) return false;
                if (n1 >= 0xDC00 && n1 <= 0xDFFF) return false;  // lone trailing surrogate
                if (n1 >= 0xD800 && n1 <= 0xDBFF) {
                    // A leading surrogate must be followed by `\u` + trailing surrogate.
                    if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') return false;
                    pos_ += 2;
                    uint32_t n2;
                    if (!read_hex4(n2)) return false;
                    if (n2 < 0xDC00 || n2 > 0xDFFF) return false;
                    uint32_t cp = (((n1 - 0xD800) << 10) | (n2 - 0xDC00)) + 0x10000;
                    push_utf8(out, cp);
                } else {
                    push_utf8(out, n1);
                }
                break;
            }
            default: return false;
        }
    }
    return valid_utf8(out);
}

bool JsonParser::parse_number(JsonNumber& out) {
    // serde_json's `parse_integer` / `parse_number` / `parse_decimal` /
    // `parse_exponent` without the `float_roundtrip` feature (upstream does
    // not enable it): floats are built from a u64 significand and a decimal
    // exponent with `f64_from_parts`, digits past u64 overflow are dropped,
    // and "number out of range" is decided by that computation (so e.g.
    // `1.7976931348623158e308` is rejected although it rounds to f64::MAX).
    int c0 = peek_ws();
    if (c0 == -1) return false;
    bool positive = true;
    if (in_[pos_] == '-') {
        positive = false;
        ++pos_;
    }
    if (pos_ >= in_.size()) return false;  // EOF while parsing value
    uint8_t c = in_[pos_++];
    uint64_t significand = 0;
    auto is_digit = [&](size_t at) { return at < in_.size() && in_[at] >= '0' && in_[at] <= '9'; };
    // `overflow!(a * 10 + b, u64::MAX)`.
    auto overflows = [](uint64_t a, uint64_t b) {
        return a > UINT64_MAX / 10 || (a == UINT64_MAX / 10 && b > UINT64_MAX % 10);
    };
    double f = 0.0;
    if (c == '0') {
        // There can be only one leading '0'.
        if (is_digit(pos_)) return false;
    } else if (c >= '1' && c <= '9') {
        significand = c - '0';
        while (is_digit(pos_)) {
            uint64_t digit = in_[pos_] - '0';
            if (overflows(significand, digit)) {
                // `parse_long_integer`: further integer digits only scale.
                int32_t exponent = 0;
                while (is_digit(pos_)) {
                    ++pos_;
                    exponent += 1;
                }
                if (pos_ < in_.size() && in_[pos_] == '.') {
                    if (!parse_decimal(positive, significand, exponent, f)) return false;
                } else if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
                    if (!parse_exponent(positive, significand, exponent, f)) return false;
                } else if (!f64_from_parts(positive, significand, exponent, f)) {
                    return false;
                }
                out.kind = JsonNumber::Kind::F64;
                out.f = f;
                return true;
            }
            ++pos_;
            significand = significand * 10 + digit;
        }
    } else {
        return false;
    }
    // `parse_number`.
    if (pos_ < in_.size() && in_[pos_] == '.') {
        if (!parse_decimal(positive, significand, 0, f)) return false;
        out.kind = JsonNumber::Kind::F64;
        out.f = f;
        return true;
    }
    if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
        if (!parse_exponent(positive, significand, 0, f)) return false;
        out.kind = JsonNumber::Kind::F64;
        out.f = f;
        return true;
    }
    if (positive) {
        out.kind = JsonNumber::Kind::U64;
        out.u = significand;
        return true;
    }
    int64_t neg = static_cast<int64_t>(0ull - significand);
    if (neg >= 0) {
        // Underflow, or `-0`: a float.
        out.kind = JsonNumber::Kind::F64;
        out.f = -static_cast<double>(significand);
        return true;
    }
    out.kind = JsonNumber::Kind::I64;
    out.i = neg;
    return true;
}

namespace {
// serde_json's `POW10` table.
constexpr double kPow10[309] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9,
    1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19,
    1e20, 1e21, 1e22, 1e23, 1e24, 1e25, 1e26, 1e27, 1e28, 1e29,
    1e30, 1e31, 1e32, 1e33, 1e34, 1e35, 1e36, 1e37, 1e38, 1e39,
    1e40, 1e41, 1e42, 1e43, 1e44, 1e45, 1e46, 1e47, 1e48, 1e49,
    1e50, 1e51, 1e52, 1e53, 1e54, 1e55, 1e56, 1e57, 1e58, 1e59,
    1e60, 1e61, 1e62, 1e63, 1e64, 1e65, 1e66, 1e67, 1e68, 1e69,
    1e70, 1e71, 1e72, 1e73, 1e74, 1e75, 1e76, 1e77, 1e78, 1e79,
    1e80, 1e81, 1e82, 1e83, 1e84, 1e85, 1e86, 1e87, 1e88, 1e89,
    1e90, 1e91, 1e92, 1e93, 1e94, 1e95, 1e96, 1e97, 1e98, 1e99,
    1e100, 1e101, 1e102, 1e103, 1e104, 1e105, 1e106, 1e107, 1e108, 1e109,
    1e110, 1e111, 1e112, 1e113, 1e114, 1e115, 1e116, 1e117, 1e118, 1e119,
    1e120, 1e121, 1e122, 1e123, 1e124, 1e125, 1e126, 1e127, 1e128, 1e129,
    1e130, 1e131, 1e132, 1e133, 1e134, 1e135, 1e136, 1e137, 1e138, 1e139,
    1e140, 1e141, 1e142, 1e143, 1e144, 1e145, 1e146, 1e147, 1e148, 1e149,
    1e150, 1e151, 1e152, 1e153, 1e154, 1e155, 1e156, 1e157, 1e158, 1e159,
    1e160, 1e161, 1e162, 1e163, 1e164, 1e165, 1e166, 1e167, 1e168, 1e169,
    1e170, 1e171, 1e172, 1e173, 1e174, 1e175, 1e176, 1e177, 1e178, 1e179,
    1e180, 1e181, 1e182, 1e183, 1e184, 1e185, 1e186, 1e187, 1e188, 1e189,
    1e190, 1e191, 1e192, 1e193, 1e194, 1e195, 1e196, 1e197, 1e198, 1e199,
    1e200, 1e201, 1e202, 1e203, 1e204, 1e205, 1e206, 1e207, 1e208, 1e209,
    1e210, 1e211, 1e212, 1e213, 1e214, 1e215, 1e216, 1e217, 1e218, 1e219,
    1e220, 1e221, 1e222, 1e223, 1e224, 1e225, 1e226, 1e227, 1e228, 1e229,
    1e230, 1e231, 1e232, 1e233, 1e234, 1e235, 1e236, 1e237, 1e238, 1e239,
    1e240, 1e241, 1e242, 1e243, 1e244, 1e245, 1e246, 1e247, 1e248, 1e249,
    1e250, 1e251, 1e252, 1e253, 1e254, 1e255, 1e256, 1e257, 1e258, 1e259,
    1e260, 1e261, 1e262, 1e263, 1e264, 1e265, 1e266, 1e267, 1e268, 1e269,
    1e270, 1e271, 1e272, 1e273, 1e274, 1e275, 1e276, 1e277, 1e278, 1e279,
    1e280, 1e281, 1e282, 1e283, 1e284, 1e285, 1e286, 1e287, 1e288, 1e289,
    1e290, 1e291, 1e292, 1e293, 1e294, 1e295, 1e296, 1e297, 1e298, 1e299,
    1e300, 1e301, 1e302, 1e303, 1e304, 1e305, 1e306, 1e307, 1e308};
}  // namespace

bool JsonParser::parse_decimal(bool positive, uint64_t significand, int32_t exponent_before_decimal_point,
                               double& out) {
    ++pos_;  // '.'
    int32_t exponent_after_decimal_point = 0;
    while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
        uint64_t digit = in_[pos_] - '0';
        if (significand > UINT64_MAX / 10 || (significand == UINT64_MAX / 10 && digit > UINT64_MAX % 10)) {
            // `parse_decimal_overflow`: ignore all further digits.
            int32_t exponent = exponent_before_decimal_point + exponent_after_decimal_point;
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
            if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
                return parse_exponent(positive, significand, exponent, out);
            }
            return f64_from_parts(positive, significand, exponent, out);
        }
        ++pos_;
        significand = significand * 10 + digit;
        exponent_after_decimal_point -= 1;
    }
    // At least one digit after the decimal point.
    if (exponent_after_decimal_point == 0) return false;
    int32_t exponent = exponent_before_decimal_point + exponent_after_decimal_point;
    if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
        return parse_exponent(positive, significand, exponent, out);
    }
    return f64_from_parts(positive, significand, exponent, out);
}

bool JsonParser::parse_exponent(bool positive, uint64_t significand, int32_t starting_exp, double& out) {
    ++pos_;  // 'e' / 'E'
    bool positive_exp = true;
    if (pos_ < in_.size() && in_[pos_] == '+') {
        ++pos_;
    } else if (pos_ < in_.size() && in_[pos_] == '-') {
        ++pos_;
        positive_exp = false;
    }
    if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') return false;
    int32_t exp = in_[pos_++] - '0';
    while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
        int32_t digit = in_[pos_++] - '0';
        if (exp > INT32_MAX / 10 || (exp == INT32_MAX / 10 && digit > INT32_MAX % 10)) {
            // `parse_exponent_overflow`: an error instead of +/- infinity.
            if (significand != 0 && positive_exp) return false;
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
            out = positive ? 0.0 : -0.0;
            return true;
        }
        exp = exp * 10 + digit;
    }
    int64_t wide = positive_exp ? int64_t(starting_exp) + exp : int64_t(starting_exp) - exp;  // saturating
    int32_t final_exp = wide > INT32_MAX ? INT32_MAX : wide < INT32_MIN ? INT32_MIN : static_cast<int32_t>(wide);
    return f64_from_parts(positive, significand, final_exp, out);
}

bool JsonParser::f64_from_parts(bool positive, uint64_t significand, int32_t exponent, double& out) {
    double f = static_cast<double>(significand);
    while (true) {
        // `POW10.get(exponent.wrapping_abs() as usize)`.
        uint32_t index = exponent < 0 ? 0u - static_cast<uint32_t>(exponent) : static_cast<uint32_t>(exponent);
        if (exponent != INT32_MIN && index < 309) {
            double pow = kPow10[index];
            if (exponent >= 0) {
                f *= pow;
                if (std::isinf(f)) return false;  // number out of range
            } else {
                f /= pow;
            }
            break;
        }
        if (f == 0.0) break;
        if (exponent >= 0) return false;  // number out of range
        f /= 1e308;
        exponent += 308;
    }
    out = positive ? f : -f;
    return true;
}

bool JsonParser::parse_content(JsonValue& out) {
    int c = peek_ws();
    switch (c) {
        case 'n':
            out.kind = JsonValue::Kind::Null;
            return parse_null();
        case 't':
        case 'f':
            out.kind = JsonValue::Kind::Bool;
            return parse_bool(out.b);
        case '"':
            out.kind = JsonValue::Kind::String;
            return parse_string(out.s);
        case '[': {
            if (!enter()) return false;
            ++pos_;
            out.kind = JsonValue::Kind::Array;
            bool first = true;
            while (true) {
                int next = array_next(first);
                if (next < 0) return false;
                if (next == 0) break;
                first = false;
                JsonValue element;
                if (!parse_content(element)) return false;
                out.array.push_back(std::move(element));
            }
            leave();
            return true;
        }
        case '{': {
            if (!enter()) return false;
            ++pos_;
            out.kind = JsonValue::Kind::Object;
            bool first = true;
            while (true) {
                std::string key;
                int next = object_next(first, key);
                if (next < 0) return false;
                if (next == 0) break;
                first = false;
                JsonValue value;
                if (!parse_content(value)) return false;
                out.object.emplace_back(std::move(key), std::move(value));
            }
            leave();
            return true;
        }
        default: {
            if (c == '-' || (c >= '0' && c <= '9')) {
                JsonNumber n;
                if (!parse_number(n)) return false;
                switch (n.kind) {
                    case JsonNumber::Kind::U64: out.kind = JsonValue::Kind::U64; out.u = n.u; break;
                    case JsonNumber::Kind::I64: out.kind = JsonValue::Kind::I64; out.i = n.i; break;
                    case JsonNumber::Kind::F64: out.kind = JsonValue::Kind::F64; out.f = n.f; break;
                }
                return true;
            }
            return false;
        }
    }
}

int JsonParser::array_next(bool first) {
    int c = peek_ws();
    if (c == ']') {
        ++pos_;
        return 0;
    }
    if (c == -1) return -1;
    if (!first) {
        if (c != ',') return -1;
        ++pos_;
        c = peek_ws();
        if (c == ']' || c == -1) return -1;  // trailing comma / EOF
    }
    return 1;
}

int JsonParser::object_next(bool first, std::string& key) {
    int c = peek_ws();
    if (c == '}') {
        ++pos_;
        return 0;
    }
    if (c == -1) return -1;
    if (!first) {
        if (c != ',') return -1;
        ++pos_;
        c = peek_ws();
    }
    if (c != '"') return -1;  // trailing comma / key must be a string / EOF
    if (!parse_string(key)) return -1;
    if (peek_ws() != ':') return -1;
    ++pos_;
    return 1;
}

bool JsonParser::ignore_str() {
    // After the opening quote: escape syntax and control characters only.
    while (true) {
        if (pos_ >= in_.size()) return false;
        uint8_t c = in_[pos_++];
        if (c == '"') return true;
        if (c == '\\') {
            if (pos_ >= in_.size()) return false;
            uint8_t e = in_[pos_++];
            switch (e) {
                case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't': break;
                case 'u':
                    if (pos_ + 4 > in_.size()) return false;
                    for (int k = 0; k < 4; ++k) {
                        if (hex_val(in_[pos_ + k]) < 0) return false;
                    }
                    pos_ += 4;
                    break;
                default: return false;
            }
        } else if (c < 0x20) {
            return false;
        }
    }
}

bool JsonParser::ignore_integer() {
    if (pos_ >= in_.size()) return false;
    uint8_t c = in_[pos_++];
    if (c == '0') {
        if (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') return false;
    } else if (c >= '1' && c <= '9') {
        while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
    } else {
        return false;
    }
    if (pos_ < in_.size() && in_[pos_] == '.') {
        ++pos_;
        bool digit = false;
        while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
            ++pos_;
            digit = true;
        }
        if (!digit) return false;
    }
    if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
        ++pos_;
        if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) ++pos_;
        if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') return false;
        while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') ++pos_;
    }
    return true;
}

bool JsonParser::ignore_value() {
    // Iterative, like serde_json's `ignore_value`: no recursion limit.
    std::vector<uint8_t> stack;
    while (true) {
        int c = peek_ws();
        bool opened = false;
        switch (c) {
            case 'n': ++pos_; if (!parse_ident("ull")) return false; break;
            case 't': ++pos_; if (!parse_ident("rue")) return false; break;
            case 'f': ++pos_; if (!parse_ident("alse")) return false; break;
            case '"': ++pos_; if (!ignore_str()) return false; break;
            case '[':
            case '{':
                ++pos_;
                stack.push_back(static_cast<uint8_t>(c));
                opened = true;
                break;
            default:
                if (c == '-') {
                    ++pos_;
                    if (!ignore_integer()) return false;
                } else if (c >= '0' && c <= '9') {
                    if (!ignore_integer()) return false;
                } else {
                    return false;
                }
        }
        bool accept_comma = !opened;
        if (stack.empty()) return true;
        // Close finished containers / find the next element.
        while (true) {
            uint8_t frame = stack.back();
            int p = peek_ws();
            if (p == -1) return false;
            if (p == ',' && accept_comma) {
                ++pos_;
                break;
            }
            if ((p == ']' && frame == '[') || (p == '}' && frame == '{')) {
                ++pos_;
                stack.pop_back();
                if (stack.empty()) return true;
                accept_comma = true;
                continue;
            }
            if (accept_comma) return false;  // expected comma or end
            break;
        }
        if (stack.back() == '{') {
            if (peek_ws() != '"') return false;
            ++pos_;
            if (!ignore_str()) return false;
            if (peek_ws() != ':') return false;
            ++pos_;
        }
    }
}

}  // namespace sedsnet::json
