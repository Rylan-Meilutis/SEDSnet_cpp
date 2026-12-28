// A small, strict JSON reader with serde_json's acceptance rules, used for
// schema loading (upstream uses serde + serde_json for these inputs).
//
// Two parse modes mirror serde_json:
// - typed/content parsing (`parse_content`, `parse_string`, `parse_number`):
//   strings must be valid UTF-8 with valid escapes and no lone surrogates,
//   numbers whose float value overflows are rejected ("number out of
//   range", decided by serde_json's non-`float_roundtrip` float
//   construction, not by correct rounding), and arrays/objects nest at
//   most 127 levels (serde_json's recursion limit of 128 counted from the
//   outermost container);
// - ignoring (`ignore_value`, serde's `IgnoredAny`): only the syntax is
//   checked (escape syntax, control characters, number grammar) with no
//   UTF-8, surrogate, range or depth checks, exactly like serde_json's
//   `ignore_value`.
// Number grammar: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?; integers
// stay u64/i64 until they overflow, `-0` is a float.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace sedsnet::json {

/// A fully parsed JSON value (serde's buffered `Content`), objects keep
/// their entries in document order, duplicates included.
struct JsonValue {
    enum class Kind : uint8_t { Null, Bool, U64, I64, F64, String, Array, Object };
    Kind kind = Kind::Null;
    bool b = false;
    uint64_t u = 0;
    int64_t i = 0;
    double f = 0.0;
    std::string s;
    std::vector<JsonValue> array;
    std::vector<std::pair<std::string, JsonValue>> object;
};

/// A parsed JSON number (serde_json's `ParserNumber`).
struct JsonNumber {
    enum class Kind : uint8_t { U64, I64, F64 };
    Kind kind = Kind::U64;
    uint64_t u = 0;
    int64_t i = 0;
    double f = 0.0;
};

class JsonParser {
public:
    explicit JsonParser(std::span<const uint8_t> input) : in_(input) {}

    /// Skips whitespace; returns the next byte without consuming it, or -1 at EOF.
    int peek_ws();
    /// Consumes one byte (after `peek_ws`).
    void eat() { ++pos_; }
    /// `deserializer.end()`: only whitespace remains.
    bool at_end();

    /// Enter / leave an array or object in typed mode (recursion limit).
    bool enter();
    void leave() { --depth_; }

    /// Typed: a string (the opening quote is the next non-space byte).
    bool parse_string(std::string& out);
    /// Typed: a number (the next non-space byte starts it).
    bool parse_number(JsonNumber& out);
    /// Typed: the literal `null` / `true` / `false`.
    bool parse_null();
    bool parse_bool(bool& out);
    /// Typed: any value, buffered (serde's `Content`).
    bool parse_content(JsonValue& out);
    /// `IgnoredAny`: skip one value, checking syntax only.
    bool ignore_value();

    /// Inside an array after `[` (or after an element): returns 1 when an
    /// element follows (consuming a separating comma), 0 at `]` (consumed),
    /// -1 on error. `first` is true before the first element.
    int array_next(bool first);
    /// Inside an object after `{` (or after a value): returns 1 when a key
    /// follows (the key is parsed strictly into `key` and the colon is
    /// consumed), 0 at `}` (consumed), -1 on error.
    int object_next(bool first, std::string& key);

private:
    bool parse_ident(const char* rest);
    bool ignore_str();
    bool ignore_integer();
    // serde_json's float construction (see parse_number).
    bool parse_decimal(bool positive, uint64_t significand, int32_t exponent_before_decimal_point, double& out);
    bool parse_exponent(bool positive, uint64_t significand, int32_t starting_exp, double& out);
    static bool f64_from_parts(bool positive, uint64_t significand, int32_t exponent, double& out);

    std::span<const uint8_t> in_;
    size_t pos_ = 0;
    int depth_ = 0;
};

}  // namespace sedsnet::json
