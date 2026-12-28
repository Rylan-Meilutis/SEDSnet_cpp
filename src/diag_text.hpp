// Port of src/diag_text.rs: formatting-free text for router diagnostics,
// equal to the `Debug` / `Display` forms upstream prints.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "config/ids.hpp"

namespace sedsnet {
class TelemetryError;
}

namespace sedsnet::diag_text {

/// `push_dec`.
void push_dec(std::string& out, uint64_t value);
/// `push_hex`: lowercase, zero-padded to `width` (`{:0width$x}`).
void push_hex(std::string& out, uint64_t value, size_t width);
/// `push_debug_str`: `str`'s `Debug` form.
void push_debug_str(std::string& out, std::string_view text);
/// `push_debug_endpoint`.
void push_debug_endpoint(std::string& out, DataEndpoint endpoint);
/// `push_debug_error`: derived `Debug` of a `TelemetryError`.
void push_debug_error(std::string& out, const TelemetryError& error);
/// `handler_failed`.
std::string handler_failed(std::optional<DataEndpoint> endpoint, bool endpoint_is_option, std::string_view device,
                           const TelemetryError& error);
/// `tx_handler_failed`.
std::string tx_handler_failed(std::string_view device, const TelemetryError& error);
/// `concat`.
std::string concat(std::span<const std::string_view> parts);

}  // namespace sedsnet::diag_text
