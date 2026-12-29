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
#include <new>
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
#if SEDSNET_FEATURE_STD
    static TelemetryError GenericError(std::optional<SharedStr> text = std::nullopt) {
        TelemetryError e(Kind::GenericError);
        e.generic_ = std::move(text);
        return e;
    }
#else
    // Upstream builds `GenericError(Some(text))` only in its std `From`
    // conversions, so no-std builds only ever hold `GenericError(None)`.
    // Leaving the text out keeps TelemetryError (and every Result) trivially
    // copyable, which removes the copy/destroy code at each `?`.
    static TelemetryError GenericError(std::nullopt_t = std::nullopt) { return TelemetryError(Kind::GenericError); }
#endif
    static TelemetryError InvalidType() { return TelemetryError(Kind::InvalidType); }
    static TelemetryError SizeMismatch(size_t expected, size_t got) {
        TelemetryError e(Kind::SizeMismatch);
        e.sizes_ = Sizes{expected, got};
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
        e.sizes_ = Sizes{expected, got};
        return e;
    }
    static TelemetryError InvalidLinkId(const char* msg) { return with_static(Kind::InvalidLinkId, msg); }
    static TelemetryError PacketTooLarge(const char* msg) { return with_static(Kind::PacketTooLarge, msg); }

    // ---- Accessors ----
    Kind kind() const { return kind_; }
    /// The `&'static str` of HandlerError/Pack/Unpack/Io/InvalidLinkId/PacketTooLarge
    /// (empty for other variants).
    std::string_view message() const {
        return (!is_mismatch() && msg_ != nullptr) ? std::string_view(msg_) : std::string_view();
    }
    /// The `Option<Arc<str>>` of GenericError.
#if SEDSNET_FEATURE_STD
    const std::optional<SharedStr>& generic_text() const { return generic_; }
#else
    std::optional<SharedStr> generic_text() const { return std::nullopt; }
#endif
    /// `expected` of SizeMismatch / TypeMismatch.
    size_t expected() const { return is_mismatch() ? sizes_.expected : 0; }
    /// `got` of SizeMismatch / TypeMismatch.
    size_t got() const { return is_mismatch() ? sizes_.got : 0; }
    /// SizeMismatch / TypeMismatch (the variants that carry `expected`).
    bool is_mismatch() const { return kind_ == Kind::SizeMismatch || kind_ == Kind::TypeMismatch; }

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
    // No variant carries both a message and sizes, so they share storage
    // (12 bytes on 32-bit targets, like upstream's enum) and building a
    // message or unit variant is two stores.
    struct Sizes {
        size_t expected;
        size_t got;
    };
    union {
        const char* msg_ = nullptr;
        Sizes sizes_;
    };
#if SEDSNET_FEATURE_STD
    std::optional<SharedStr> generic_;
#endif
};

/// Marker returned by `Err(...)`: converts to any `Result<T>`.
struct ErrValue {
    TelemetryError error;
};
inline ErrValue Err(TelemetryError e) { return ErrValue{std::move(e)}; }
/// What SEDS_TRY / SEDS_TRY_ASSIGN return: a reference to the failed
/// result's error, copied straight into the caller's result (no temporary).
struct ErrRef {
    const TelemetryError& error;
};

/// `TelemetryResult<T>` = `Result<T, TelemetryError>`.
namespace result_detail {
[[noreturn]] void bad_access(bool want_ok) noexcept;
}  // namespace result_detail

/// `TelemetryResult<T>`: a tagged union (not `std::variant`, whose
/// visitation tables and exception paths cost flash on every instantiation).
/// Special members are trivial whenever `T`'s are, like a Rust move.
template <class T>
class [[nodiscard]] Result {
    static constexpr bool kTrivialCopy =
        std::is_trivially_copy_constructible_v<T> && std::is_trivially_copy_constructible_v<TelemetryError>;
    static constexpr bool kTrivialMove =
        std::is_trivially_move_constructible_v<T> && std::is_trivially_move_constructible_v<TelemetryError>;
    static constexpr bool kTrivialCopyAssign = kTrivialCopy && std::is_trivially_copy_assignable_v<T> &&
                                               std::is_trivially_copy_assignable_v<TelemetryError> &&
                                               std::is_trivially_destructible_v<T> &&
                                               std::is_trivially_destructible_v<TelemetryError>;
    static constexpr bool kTrivialMoveAssign = kTrivialMove && std::is_trivially_move_assignable_v<T> &&
                                               std::is_trivially_move_assignable_v<TelemetryError> &&
                                               std::is_trivially_destructible_v<T> &&
                                               std::is_trivially_destructible_v<TelemetryError>;
    static constexpr bool kTrivialDtor =
        std::is_trivially_destructible_v<T> && std::is_trivially_destructible_v<TelemetryError>;

public:
    using value_type = T;
    Result(const T& v) : ok_(true) { ::new (static_cast<void*>(&val_)) T(v); }  // NOLINT(google-explicit-constructor)
    Result(T&& v) : ok_(true) { ::new (static_cast<void*>(&val_)) T(std::move(v)); }  // NOLINT
    template <class U,
              std::enable_if_t<std::is_constructible_v<T, U&&> && !std::is_same_v<std::decay_t<U>, T> &&
                                   !std::is_same_v<std::decay_t<U>, ErrValue> &&
                                   !std::is_same_v<std::decay_t<U>, ErrRef> &&
                                   !std::is_same_v<std::decay_t<U>, TelemetryError> &&
                                   !std::is_same_v<std::decay_t<U>, Result<T>>,
                               int> = 0>
    Result(U&& v) : ok_(true) {  // NOLINT
        ::new (static_cast<void*>(&val_)) T(std::forward<U>(v));
    }
    Result(ErrValue e) : ok_(false) { ::new (static_cast<void*>(&err_)) TelemetryError(std::move(e.error)); }  // NOLINT
    Result(ErrRef e) : ok_(false) { ::new (static_cast<void*>(&err_)) TelemetryError(e.error); }  // NOLINT
    Result(TelemetryError e) : ok_(false) { ::new (static_cast<void*>(&err_)) TelemetryError(std::move(e)); }  // NOLINT

    Result(const Result&) requires kTrivialCopy = default;
    Result(const Result& o) : ok_(o.ok_) {
        if (ok_) ::new (static_cast<void*>(&val_)) T(o.val_);
        else ::new (static_cast<void*>(&err_)) TelemetryError(o.err_);
    }
    Result(Result&&) requires kTrivialMove = default;
    Result(Result&& o) noexcept(std::is_nothrow_move_constructible_v<T>) : ok_(o.ok_) {
        if (ok_) ::new (static_cast<void*>(&val_)) T(std::move(o.val_));
        else ::new (static_cast<void*>(&err_)) TelemetryError(std::move(o.err_));
    }
    Result& operator=(const Result&) requires kTrivialCopyAssign = default;
    Result& operator=(const Result& o) {
        if (this != &o) {
            if (ok_ && o.ok_) {
                val_ = o.val_;
            } else if (!ok_ && !o.ok_) {
                err_ = o.err_;
            } else {
                destroy();
                ok_ = o.ok_;
                if (ok_) ::new (static_cast<void*>(&val_)) T(o.val_);
                else ::new (static_cast<void*>(&err_)) TelemetryError(o.err_);
            }
        }
        return *this;
    }
    Result& operator=(Result&&) requires kTrivialMoveAssign = default;
    Result& operator=(Result&& o) noexcept(std::is_nothrow_move_assignable_v<T>) {
        if (this != &o) {
            if (ok_ && o.ok_) {
                val_ = std::move(o.val_);
            } else if (!ok_ && !o.ok_) {
                err_ = std::move(o.err_);
            } else {
                destroy();
                ok_ = o.ok_;
                if (ok_) ::new (static_cast<void*>(&val_)) T(std::move(o.val_));
                else ::new (static_cast<void*>(&err_)) TelemetryError(std::move(o.err_));
            }
        }
        return *this;
    }
    ~Result() requires kTrivialDtor = default;
    ~Result() { destroy(); }

    bool is_ok() const { return ok_; }
    bool is_err() const { return !ok_; }
    explicit operator bool() const { return is_ok(); }

    [[gnu::always_inline]] T& value() & { return checked_val(); }
    [[gnu::always_inline]] const T& value() const& { return const_cast<Result*>(this)->checked_val(); }
    [[gnu::always_inline]] T value() && { return std::move(checked_val()); }
    T* operator->() { return &checked_val(); }
    const T* operator->() const { return &const_cast<Result*>(this)->checked_val(); }
    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }

    [[gnu::always_inline]] const TelemetryError& error() const& { return const_cast<Result*>(this)->checked_err(); }
    [[gnu::always_inline]] TelemetryError error() && { return std::move(checked_err()); }

    std::optional<T> ok() const& {
        if (is_ok()) return value();
        return std::nullopt;
    }
    std::optional<T> ok() && {
        if (is_ok()) return std::move(*this).value();
        return std::nullopt;
    }
    T value_or(T fallback) const& { return is_ok() ? value() : std::move(fallback); }

    // For SEDS_TRY / SEDS_TRY_ASSIGN, which have just checked the variant
    // (Rust's `?` is a match, not a checked unwrap).
    T&& unchecked_value() && { return std::move(val_); }
    const TelemetryError& unchecked_error() const { return err_; }

private:
    void destroy() {
        if constexpr (!kTrivialDtor) {
            if (ok_) val_.~T();
            else err_.~TelemetryError();
        }
    }
    [[gnu::always_inline]] T& checked_val() {
        if (!ok_) result_detail::bad_access(true);
        return val_;
    }
    [[gnu::always_inline]] TelemetryError& checked_err() {
        if (ok_) result_detail::bad_access(false);
        return err_;
    }

    bool ok_;
    union {
        T val_;
        TelemetryError err_;
    };
};

template <>
class [[nodiscard]] Result<void> {
public:
    Result() = default;
    Result(ErrValue e) : err_(std::move(e.error)) {}  // NOLINT
    Result(TelemetryError e) : err_(std::move(e)) {}  // NOLINT
    Result(ErrRef e) : err_(e.error) {}  // NOLINT

    bool is_ok() const { return !err_.has_value(); }
    bool is_err() const { return err_.has_value(); }
    explicit operator bool() const { return is_ok(); }
    const TelemetryError& error() const& { return *err_; }
    TelemetryError error() && { return std::move(*err_); }
    void value() const {}
    const TelemetryError& unchecked_error() const { return *err_; }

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
            return ::sedsnet::ErrRef{seds_try_result_.unchecked_error()}; \
        }                                                             \
    } while (0)

/// Rust `let lhs = expr?;`: declares/assigns `lhs` from a successful result.
/// Usage: `SEDS_TRY_ASSIGN(auto value, parse(x));`
#define SEDS_TRY_ASSIGN(lhs, expr) SEDS_TRY_ASSIGN_IMPL(SEDS_CONCAT(seds_try_tmp_, __LINE__), lhs, expr)
#define SEDS_TRY_ASSIGN_IMPL(tmp, lhs, expr)          \
    auto tmp = (expr);                                \
    if (tmp.is_err()) {                               \
        return ::sedsnet::ErrRef{tmp.unchecked_error()}; \
    }                                                 \
    lhs = std::move(tmp).unchecked_value()
