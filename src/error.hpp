// Port of src/error.rs: TelemetryError, TelemetryErrorCode and the
// `TelemetryResult<T>` alias (here `sedsnet::Result<T>`).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "shared_slice.hpp"

namespace sedsnet {

/// Numeric error codes used on the C/Python FFI boundary (upstream
/// `TelemetryErrorCode`, `#[repr(i32)]`).
enum class TelemetryErrorCode : int32_t {
    GenericError = -2,
    InvalidType = -3,
    SizeMismatch = -4,
    SizeMismatchError = -5,
    EmptyEndpoints = -6,
    TimestampInvalid = -7,
    MissingPayload = -8,
    HandlerError = -9,
    BadArg = -10,
    PermissionDenied = -11,
    Pack = -12,
    Unpack = -13,
    Io = -14,
    InvalidUtf8 = -15,
    TypeMismatch = -16,
    InvalidLinkId = -17,
    PacketTooLarge = -18,
};

namespace telemetry_error_code {
/// `TelemetryErrorCode::MAX` (InvalidType).
inline constexpr int32_t MAX = static_cast<int32_t>(TelemetryErrorCode::InvalidType);
/// `TelemetryErrorCode::MIN` (PacketTooLarge).
inline constexpr int32_t MIN = static_cast<int32_t>(TelemetryErrorCode::PacketTooLarge);
/// `TelemetryErrorCode::as_str`.
const char* as_str(TelemetryErrorCode code);
/// `TelemetryErrorCode::try_from_i32`: `None` outside `[MIN, MAX]`.
std::optional<TelemetryErrorCode> try_from_i32(int32_t x);
}  // namespace telemetry_error_code

/// Rich error type (upstream `enum TelemetryError`).
///
/// Variants carrying `&'static str` keep a pointer to a string literal; the
/// `GenericError` text is a shared string. Equality compares the variant and
/// its contents, like the derived `PartialEq`.
class TelemetryError {
public:
    enum class Kind : uint8_t {
        GenericError,
        InvalidType,
        SizeMismatch,
        SizeMismatchError,
        EmptyEndpoints,
        TimestampInvalid,
        MissingPayload,
        HandlerError,
        BadArg,
        PermissionDenied,
        Pack,
        Unpack,
        Io,
        InvalidUtf8,
        TypeMismatch,
        InvalidLinkId,
        PacketTooLarge,
    };

    // ---- Constructors, one per upstream variant ----
    static TelemetryError GenericError(std::optional<SharedStr> text = std::nullopt) {
        TelemetryError e(Kind::GenericError);
        e.generic_ = std::move(text);
        return e;
    }
    static TelemetryError InvalidType() { return TelemetryError(Kind::InvalidType); }
    static TelemetryError SizeMismatch(size_t expected, size_t got) {
        TelemetryError e(Kind::SizeMismatch);
        e.expected_ = expected;
        e.got_ = got;
        return e;
    }
    static TelemetryError SizeMismatchError() { return TelemetryError(Kind::SizeMismatchError); }
    static TelemetryError EmptyEndpoints() { return TelemetryError(Kind::EmptyEndpoints); }
    static TelemetryError TimestampInvalid() { return TelemetryError(Kind::TimestampInvalid); }
    static TelemetryError MissingPayload() { return TelemetryError(Kind::MissingPayload); }
    static TelemetryError HandlerError(const char* msg) { return with_static(Kind::HandlerError, msg); }
    static TelemetryError BadArg() { return TelemetryError(Kind::BadArg); }
    static TelemetryError PermissionDenied() { return TelemetryError(Kind::PermissionDenied); }
    static TelemetryError Pack(const char* msg) { return with_static(Kind::Pack, msg); }
    static TelemetryError Unpack(const char* msg) { return with_static(Kind::Unpack, msg); }
    static TelemetryError Io(const char* msg) { return with_static(Kind::Io, msg); }
    static TelemetryError InvalidUtf8() { return TelemetryError(Kind::InvalidUtf8); }
    static TelemetryError TypeMismatch(size_t expected, size_t got) {
        TelemetryError e(Kind::TypeMismatch);
        e.expected_ = expected;
        e.got_ = got;
        return e;
    }
    static TelemetryError InvalidLinkId(const char* msg) { return with_static(Kind::InvalidLinkId, msg); }
    static TelemetryError PacketTooLarge(const char* msg) { return with_static(Kind::PacketTooLarge, msg); }

    // ---- Accessors ----
    Kind kind() const { return kind_; }
    /// The `&'static str` of HandlerError/Pack/Unpack/Io/InvalidLinkId/PacketTooLarge
    /// (empty for other variants).
    std::string_view message() const { return msg_ ? std::string_view(msg_) : std::string_view(); }
    /// The `Option<Arc<str>>` of GenericError.
    const std::optional<SharedStr>& generic_text() const { return generic_; }
    /// `expected` of SizeMismatch / TypeMismatch.
    size_t expected() const { return expected_; }
    /// `got` of SizeMismatch / TypeMismatch.
    size_t got() const { return got_; }

    /// `TelemetryError::to_error_code`.
    TelemetryErrorCode to_error_code() const;

    /// `Display` (equal to the derived `Debug` form upstream).
    std::string to_string() const;

    bool is(Kind k) const { return kind_ == k; }
    /// `matches!(e, TelemetryError::<kind>(msg))`.
    bool is(Kind k, std::string_view msg) const { return kind_ == k && message() == msg; }

    friend bool operator==(const TelemetryError& a, const TelemetryError& b);
    friend bool operator!=(const TelemetryError& a, const TelemetryError& b) { return !(a == b); }

private:
    explicit TelemetryError(Kind k) : kind_(k) {}
    static TelemetryError with_static(Kind k, const char* msg) {
        TelemetryError e(k);
        e.msg_ = msg;
        return e;
    }

    Kind kind_;
    const char* msg_ = nullptr;
    std::optional<SharedStr> generic_;
    size_t expected_ = 0;
    size_t got_ = 0;
};

/// Marker returned by `Err(...)`: converts to any `Result<T>`.
struct ErrValue {
    TelemetryError error;
};
inline ErrValue Err(TelemetryError e) { return ErrValue{std::move(e)}; }

/// `TelemetryResult<T>` = `Result<T, TelemetryError>`.
template <class T>
class [[nodiscard]] Result {
public:
    using value_type = T;
    Result(const T& v) : v_(std::in_place_index<0>, v) {}  // NOLINT(google-explicit-constructor)
    Result(T&& v) : v_(std::in_place_index<0>, std::move(v)) {}  // NOLINT
    template <class U,
              std::enable_if_t<std::is_constructible_v<T, U&&> && !std::is_same_v<std::decay_t<U>, T> &&
                                   !std::is_same_v<std::decay_t<U>, ErrValue> &&
                                   !std::is_same_v<std::decay_t<U>, TelemetryError> &&
                                   !std::is_same_v<std::decay_t<U>, Result<T>>,
                               int> = 0>
    Result(U&& v) : v_(std::in_place_index<0>, T(std::forward<U>(v))) {}  // NOLINT
    Result(ErrValue e) : v_(std::in_place_index<1>, std::move(e.error)) {}  // NOLINT
    Result(TelemetryError e) : v_(std::in_place_index<1>, std::move(e)) {}  // NOLINT

    bool is_ok() const { return v_.index() == 0; }
    bool is_err() const { return v_.index() == 1; }
    explicit operator bool() const { return is_ok(); }

    T& value() & { return std::get<0>(v_); }
    const T& value() const& { return std::get<0>(v_); }
    T&& value() && { return std::get<0>(std::move(v_)); }
    T* operator->() { return &std::get<0>(v_); }
    const T* operator->() const { return &std::get<0>(v_); }
    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }

    const TelemetryError& error() const& { return std::get<1>(v_); }
    TelemetryError&& error() && { return std::get<1>(std::move(v_)); }

    /// `Result::ok()`.
    std::optional<T> ok() const& {
        if (is_ok()) return value();
        return std::nullopt;
    }
    std::optional<T> ok() && {
        if (is_ok()) return std::move(*this).value();
        return std::nullopt;
    }
    /// `unwrap_or`.
    T value_or(T fallback) const& { return is_ok() ? value() : std::move(fallback); }

private:
    std::variant<T, TelemetryError> v_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    Result() = default;
    Result(ErrValue e) : err_(std::move(e.error)) {}  // NOLINT
    Result(TelemetryError e) : err_(std::move(e)) {}  // NOLINT

    bool is_ok() const { return !err_.has_value(); }
    bool is_err() const { return err_.has_value(); }
    explicit operator bool() const { return is_ok(); }
    const TelemetryError& error() const& { return *err_; }
    TelemetryError&& error() && { return std::move(*err_); }
    void value() const {}

private:
    std::optional<TelemetryError> err_;
};

/// `Ok(())`.
inline Result<void> Ok() { return Result<void>(); }

}  // namespace sedsnet

#define SEDS_CONCAT_INNER(a, b) a##b
#define SEDS_CONCAT(a, b) SEDS_CONCAT_INNER(a, b)

/// Rust `expr?;` for a `Result<...>` whose value is not needed.
#define SEDS_TRY(expr)                                                \
    do {                                                              \
        auto&& seds_try_result_ = (expr);                             \
        if (seds_try_result_.is_err()) {                              \
            return ::sedsnet::Err(std::move(seds_try_result_).error()); \
        }                                                             \
    } while (0)

/// Rust `let lhs = expr?;`: declares/assigns `lhs` from a successful result.
/// Usage: `SEDS_TRY_ASSIGN(auto value, parse(x));`
#define SEDS_TRY_ASSIGN(lhs, expr) SEDS_TRY_ASSIGN_IMPL(SEDS_CONCAT(seds_try_tmp_, __LINE__), lhs, expr)
#define SEDS_TRY_ASSIGN_IMPL(tmp, lhs, expr)          \
    auto tmp = (expr);                                \
    if (tmp.is_err()) {                               \
        return ::sedsnet::Err(std::move(tmp).error()); \
    }                                                 \
    lhs = std::move(tmp).value()
