// Port of src/diag_text.rs.
#include "diag_text.hpp"

#include "error.hpp"

namespace sedsnet::diag_text {

namespace {

void push_debug_static(std::string& out, const char* variant, std::string_view text) {
    out += variant;
    out.push_back('(');
    push_debug_str(out, text);
    out.push_back(')');
}

void push_debug_sizes(std::string& out, const char* variant, size_t expected, size_t got) {
    out += variant;
    out += " { expected: ";
    push_dec(out, expected);
    out += ", got: ";
    push_dec(out, got);
    out += " }";
}

}  // namespace

void push_dec(std::string& out, uint64_t value) {
    char digits[20];
    size_t at = sizeof(digits);
    uint64_t rest = value;
    do {
        digits[--at] = static_cast<char>('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    out.append(digits + at, sizeof(digits) - at);
}

void push_hex(std::string& out, uint64_t value, size_t width) {
    size_t digits = 1;
    while (digits < 16 && (value >> (4 * digits)) != 0) digits += 1;
    size_t capped = width < 16 ? width : 16;
    if (capped > digits) digits = capped;
    for (size_t i = 16; i < width; ++i) out.push_back('0');
    for (size_t index = digits; index-- > 0;) {
        uint8_t nibble = static_cast<uint8_t>((value >> (4 * index)) & 0xf);
        out.push_back(static_cast<char>(nibble < 10 ? '0' + nibble : 'a' + nibble - 10));
    }
}

void push_debug_str(std::string& out, std::string_view text) {
    out.push_back('"');
    for (char ch : text) {
        auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            case '\0': out += "\\0"; break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    out += "\\u{";
                    push_hex(out, c, 0);
                    out.push_back('}');
                } else {
                    out.push_back(ch);  // multi-byte UTF-8 copied unchanged
                }
        }
    }
    out.push_back('"');
}

void push_debug_endpoint(std::string& out, DataEndpoint endpoint) {
    if (auto name = endpoint.debug_name()) {
        out += *name;
    } else {
        out += "DataEndpoint(";
        push_dec(out, endpoint.value);
        out.push_back(')');
    }
}

void push_debug_error(std::string& out, const TelemetryError& error) {
    using K = TelemetryError::Kind;
    switch (error.kind()) {
        case K::GenericError:
            if (!error.generic_text()) {
                out += "GenericError(None)";
            } else {
                out += "GenericError(Some(";
                push_debug_str(out, error.generic_text()->view());
                out += "))";
            }
            break;
        case K::InvalidType: out += "InvalidType"; break;
        case K::SizeMismatch: push_debug_sizes(out, "SizeMismatch", error.expected(), error.got()); break;
        case K::SizeMismatchError: out += "SizeMismatchError"; break;
        case K::EmptyEndpoints: out += "EmptyEndpoints"; break;
        case K::TimestampInvalid: out += "TimestampInvalid"; break;
        case K::MissingPayload: out += "MissingPayload"; break;
        case K::HandlerError: push_debug_static(out, "HandlerError", error.message()); break;
        case K::BadArg: out += "BadArg"; break;
        case K::PermissionDenied: out += "PermissionDenied"; break;
        case K::Pack: push_debug_static(out, "Pack", error.message()); break;
        case K::Unpack: push_debug_static(out, "Unpack", error.message()); break;
        case K::Io: push_debug_static(out, "Io", error.message()); break;
        case K::InvalidUtf8: out += "InvalidUtf8"; break;
        case K::TypeMismatch: push_debug_sizes(out, "TypeMismatch", error.expected(), error.got()); break;
        case K::InvalidLinkId: push_debug_static(out, "InvalidLinkId", error.message()); break;
        case K::PacketTooLarge: push_debug_static(out, "PacketTooLarge", error.message()); break;
    }
}

std::string handler_failed(std::optional<DataEndpoint> endpoint, bool endpoint_is_option, std::string_view device,
                           const TelemetryError& error) {
    std::string out = "Handler for endpoint ";
    if (endpoint && !endpoint_is_option) {
        push_debug_endpoint(out, *endpoint);
    } else if (endpoint) {
        out += "Some(";
        push_debug_endpoint(out, *endpoint);
        out.push_back(')');
    } else {
        out += "None";
    }
    out += " failed on device ";
    push_debug_str(out, device);
    out += ": ";
    push_debug_error(out, error);
    return out;
}

std::string tx_handler_failed(std::string_view device, const TelemetryError& error) {
    std::string out = "TX Handler failed on device ";
    push_debug_str(out, device);
    out += ": ";
    push_debug_error(out, error);
    return out;
}

std::string concat(std::span<const std::string_view> parts) {
    size_t total = 0;
    for (auto p : parts) total += p.size();
    std::string out;
    out.reserve(total);
    for (auto p : parts) out += p;
    return out;
}

}  // namespace sedsnet::diag_text
