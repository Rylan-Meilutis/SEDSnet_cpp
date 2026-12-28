// Text renderings of schema definitions and errors shared by the schema
// tests. They match the scratch Rust generator that produced the expected
// strings (Debug forms of elements, enums and `TelemetryError`).
#pragma once

#include <cstdio>
#include <string>
#include <string_view>

#include "config.hpp"
#include "error.hpp"

namespace sedsnet::test {

/// Printable ASCII except `\`, `|` and `"`; every other byte as `\xHH`.
inline std::string render_escaped(std::string_view s) {
    std::string out;
    for (unsigned char b : s) {
        if (b >= 0x20 && b < 0x7f && b != '\\' && b != '|' && b != '"') {
            out.push_back(static_cast<char>(b));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", b);
            out += buf;
        }
    }
    return out;
}

inline std::string render_ep(const config::OwnedEndpointDefinition& def) {
    return "E{" + std::to_string(def.id.value) + ",\"" + render_escaped(def.name) + "\",\"" +
           render_escaped(def.description) + "\"," + (def.link_local_only ? "1" : "0") + "}";
}

inline std::string render_ty(const config::OwnedDataTypeDefinition& def) {
    std::string eps;
    for (size_t i = 0; i < def.endpoints.size(); ++i) {
        if (i) eps += ",";
        eps += std::to_string(def.endpoints[i].value);
    }
    return "T{" + std::to_string(def.id.value) + ",\"" + render_escaped(def.name) + "\",\"" +
           render_escaped(def.description) + "\"," + def.element.debug_string() + ",[" + eps + "]," +
           debug_name(def.reliable) + "," + std::to_string(def.priority) + "," + debug_name(def.e2e_encryption) +
           "}";
}

inline std::string render_snapshot(const config::OwnedRuntimeSchemaSnapshot& s) {
    std::string out;
    for (const auto& ep : s.endpoints) out += (out.empty() ? "" : " ") + render_ep(ep);
    for (const auto& ty : s.types) out += (out.empty() ? "" : " ") + render_ty(ty);
    return out;
}

/// Rust `format!("{:?}", err)` for the variants the schema layer returns.
inline std::string render_error(const TelemetryError& e) {
    using K = TelemetryError::Kind;
    auto with = [&](const char* name) { return std::string(name) + "(\"" + std::string(e.message()) + "\")"; };
    switch (e.kind()) {
        case K::BadArg: return "BadArg";
        case K::InvalidType: return "InvalidType";
        case K::Unpack: return with("Unpack");
        case K::Pack: return with("Pack");
        case K::Io: return with("Io");
        case K::PacketTooLarge: return with("PacketTooLarge");
        case K::HandlerError: return with("HandlerError");
        case K::InvalidLinkId: return with("InvalidLinkId");
        default: return "Other(" + e.to_string() + ")";
    }
}

template <class T>
std::string render_result_unit(const Result<T>& r) {
    return r.is_ok() ? std::string("OK") : "ERR " + render_error(r.error());
}

}  // namespace sedsnet::test
