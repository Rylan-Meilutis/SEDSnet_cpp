// Port of src/error.rs.
#include "error.hpp"
#include "platform.hpp"

#include "diag_text.hpp"

namespace sedsnet {

namespace telemetry_error_code {

const char* as_str(TelemetryErrorCode code) {
    switch (code) {
        case TelemetryErrorCode::GenericError: return "GenericError";
        case TelemetryErrorCode::InvalidType: return "{Invalid Type}";
        case TelemetryErrorCode::SizeMismatch: return "{Size Mismatch}";
        case TelemetryErrorCode::SizeMismatchError: return "{Size Mismatch Error}";
        case TelemetryErrorCode::EmptyEndpoints: return "{Empty Endpoints}";
        case TelemetryErrorCode::TimestampInvalid: return "{Timestamp Invalid}";
        case TelemetryErrorCode::MissingPayload: return "{Missing Payload}";
        case TelemetryErrorCode::HandlerError: return "{Handler Error}";
        case TelemetryErrorCode::BadArg: return "{Bad Arg}";
        case TelemetryErrorCode::PermissionDenied: return "{Permission Denied}";
        case TelemetryErrorCode::Pack: return "{Pack Error}";
        case TelemetryErrorCode::Unpack: return "{Unpack Error}";
        case TelemetryErrorCode::Io: return "{IO Error}";
        case TelemetryErrorCode::InvalidUtf8: return "{Invalid UTF-8}";
        case TelemetryErrorCode::TypeMismatch: return "{Type Mismatch}";
        case TelemetryErrorCode::InvalidLinkId: return "{Invalid Link ID}";
        case TelemetryErrorCode::PacketTooLarge: return "{Packet Too Large}";
    }
    return "GenericError";
}

std::optional<TelemetryErrorCode> try_from_i32(int32_t x) {
    // `try_enum_from_i32`: every value in [MIN, MAX] is a discriminant.
    if (x < MIN || x > MAX) return std::nullopt;
    return static_cast<TelemetryErrorCode>(x);
}

}  // namespace telemetry_error_code

TelemetryErrorCode TelemetryError::to_error_code() const {
    switch (kind_) {
        case Kind::GenericError: return TelemetryErrorCode::GenericError;
        case Kind::InvalidType: return TelemetryErrorCode::InvalidType;
        case Kind::SizeMismatch: return TelemetryErrorCode::SizeMismatch;
        case Kind::SizeMismatchError: return TelemetryErrorCode::SizeMismatchError;
        case Kind::EmptyEndpoints: return TelemetryErrorCode::EmptyEndpoints;
        case Kind::TimestampInvalid: return TelemetryErrorCode::TimestampInvalid;
        case Kind::MissingPayload: return TelemetryErrorCode::MissingPayload;
        case Kind::HandlerError: return TelemetryErrorCode::HandlerError;
        case Kind::BadArg: return TelemetryErrorCode::BadArg;
        case Kind::PermissionDenied: return TelemetryErrorCode::PermissionDenied;
        case Kind::Pack: return TelemetryErrorCode::Pack;
        case Kind::Unpack: return TelemetryErrorCode::Unpack;
        case Kind::Io: return TelemetryErrorCode::Io;
        case Kind::InvalidUtf8: return TelemetryErrorCode::InvalidUtf8;
        case Kind::TypeMismatch: return TelemetryErrorCode::TypeMismatch;
        case Kind::InvalidLinkId: return TelemetryErrorCode::InvalidLinkId;
        case Kind::PacketTooLarge: return TelemetryErrorCode::PacketTooLarge;
    }
    return TelemetryErrorCode::GenericError;
}

std::string TelemetryError::to_string() const {
    std::string out;
    diag_text::push_debug_error(out, *this);
    return out;
}

bool operator==(const TelemetryError& a, const TelemetryError& b) {
    if (a.kind_ != b.kind_) return false;
    using K = TelemetryError::Kind;
    switch (a.kind_) {
        case K::GenericError:
#if SEDSNET_FEATURE_STD
            if (a.generic_.has_value() != b.generic_.has_value()) return false;
            return !a.generic_.has_value() || *a.generic_ == *b.generic_;
#else
            return true;
#endif
        case K::SizeMismatch:
        case K::TypeMismatch:
            return a.expected() == b.expected() && a.got() == b.got();
        case K::HandlerError:
        case K::Pack:
        case K::Unpack:
        case K::Io:
        case K::InvalidLinkId:
        case K::PacketTooLarge:
            return a.message() == b.message();
        default:
            return true;
    }
}

}  // namespace sedsnet

namespace sedsnet::result_detail {
// Rust's `unwrap` / `unwrap_err` on the wrong variant panics.
void bad_access(bool want_ok) noexcept {
    if (want_ok) SEDSNET_PANIC("called `Result::unwrap()` on an `Err` value");
    SEDSNET_PANIC("called `Result::unwrap_err()` on an `Ok` value");
}
}  // namespace sedsnet::result_detail
