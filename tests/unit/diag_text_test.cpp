// Port of upstream src/diag_text.rs `matches_core_fmt` (expected strings are the
// Rust `format!` output) and error code tests from src/error.rs.
#include <gtest/gtest.h>

#include <cstdio>

#include "diag_text.hpp"
#include "error.hpp"

using namespace sedsnet;

// Upstream: #[cfg(all(test, feature = "std"))] mod matches_core_fmt.
#if SEDSNET_FEATURE_STD
TEST(DiagText, Integers) {
    for (uint64_t value : {0ull, 1ull, 9ull, 10ull, 255ull, 4096ull, 4294967295ull, 18446744073709551615ull}) {
        std::string out;
        diag_text::push_dec(out, value);
        EXPECT_EQ(out, std::to_string(value));
        for (int width : {0, 1, 8, 16, 20}) {
            std::string hex;
            diag_text::push_hex(hex, value, width);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%0*llx", width, static_cast<unsigned long long>(value));
            EXPECT_EQ(hex, buf);
        }
    }
}

TEST(DiagText, ErrorText) {
    struct Case {
        TelemetryError e;
        const char* debug;
    };
    // The literal is "quote \" back \\ tab\t nl\n cr\r nul\0 esc\u{1b} del\u{7f} é ✓" (49 bytes).
    const Case cases[] = {
        {TelemetryError::GenericError(), "GenericError(None)"},
#if SEDSNET_FEATURE_STD
        {TelemetryError::GenericError(SharedStr(std::string_view(
             "quote \" back \\ tab\t nl\n cr\r nul\0 esc\x1b del\x7f \xc3\xa9 \xe2\x9c\x93", 49))),
         "GenericError(Some(\"quote \\\" back \\\\ tab\\t nl\\n cr\\r nul\\0 esc\\u{1b} del\\u{7f} \xc3\xa9 "
         "\xe2\x9c\x93\"))"},
#endif
        {TelemetryError::InvalidType(), "InvalidType"},
        {TelemetryError::SizeMismatch(0, SIZE_MAX),
         sizeof(size_t) == 8 ? "SizeMismatch { expected: 0, got: 18446744073709551615 }"
                             : "SizeMismatch { expected: 0, got: 4294967295 }"},
        {TelemetryError::SizeMismatchError(), "SizeMismatchError"},
        {TelemetryError::EmptyEndpoints(), "EmptyEndpoints"},
        {TelemetryError::TimestampInvalid(), "TimestampInvalid"},
        {TelemetryError::MissingPayload(), "MissingPayload"},
        {TelemetryError::HandlerError("handler said 'no'"), "HandlerError(\"handler said 'no'\")"},
        {TelemetryError::BadArg(), "BadArg"},
        {TelemetryError::PermissionDenied(), "PermissionDenied"},
        {TelemetryError::Pack("pack"), "Pack(\"pack\")"},
        {TelemetryError::Unpack("decompression failed"), "Unpack(\"decompression failed\")"},
        {TelemetryError::Io("memory pressure"), "Io(\"memory pressure\")"},
        {TelemetryError::InvalidUtf8(), "InvalidUtf8"},
        {TelemetryError::TypeMismatch(12345, 7), "TypeMismatch { expected: 12345, got: 7 }"},
        {TelemetryError::InvalidLinkId("link"), "InvalidLinkId(\"link\")"},
        {TelemetryError::PacketTooLarge(""), "PacketTooLarge(\"\")"},
    };
    struct Endpoint {
        DataEndpoint endpoint;
        const char* debug;
    };
    const Endpoint endpoints[] = {
        {DataEndpoint::TELEMETRY_ERROR, "SEDSNET_ERROR"},
        {DataEndpoint::TIME_SYNC, "SEDSNET_TIME_SYNC"},
        {DataEndpoint::DISCOVERY, "SEDSNET_DISCOVERY"},
        {DataEndpoint(0xdeadbeef), "DataEndpoint(3735928559)"},
    };
    struct Device {
        const char* device;
        const char* debug;
    };
    const Device devices[] = {
        {"RF", "\"RF\""},
        {"", "\"\""},
        {"dev \"x\"\n", "\"dev \\\"x\\\"\\n\""},
    };
    for (const auto& device : devices) {
        for (const auto& c : cases) {
            std::string out;
            diag_text::push_debug_error(out, c.e);
            EXPECT_EQ(out, c.debug);
            EXPECT_EQ(c.e.to_string(), c.debug);
            EXPECT_EQ(diag_text::tx_handler_failed(device.device, c.e),
                      std::string("TX Handler failed on device ") + device.debug + ": " + c.debug);
            for (const auto& endpoint : endpoints) {
                EXPECT_EQ(diag_text::handler_failed(endpoint.endpoint, false, device.device, c.e),
                          std::string("Handler for endpoint ") + endpoint.debug + " failed on device " +
                              device.debug + ": " + c.debug);
                EXPECT_EQ(diag_text::handler_failed(endpoint.endpoint, true, device.device, c.e),
                          std::string("Handler for endpoint Some(") + endpoint.debug + ") failed on device " +
                              device.debug + ": " + c.debug);
            }
            EXPECT_EQ(diag_text::handler_failed(std::nullopt, true, device.device, c.e),
                      std::string("Handler for endpoint None failed on device ") + device.debug + ": " + c.debug);
        }
    }
}

#endif  // SEDSNET_FEATURE_STD

TEST(Error, CodesMatchTheCAbi) {
    using K = TelemetryErrorCode;
    EXPECT_EQ(static_cast<int32_t>(TelemetryError::GenericError().to_error_code()), -2);
    EXPECT_EQ(TelemetryError::InvalidType().to_error_code(), K::InvalidType);
    EXPECT_EQ(static_cast<int32_t>(TelemetryError::SizeMismatch(1, 2).to_error_code()), -4);
    EXPECT_EQ(static_cast<int32_t>(TelemetryError::BadArg().to_error_code()), -10);
    EXPECT_EQ(static_cast<int32_t>(TelemetryError::Unpack("x").to_error_code()), -13);
    EXPECT_EQ(static_cast<int32_t>(TelemetryError::PacketTooLarge("x").to_error_code()), -18);
    EXPECT_EQ(telemetry_error_code::MAX, -3);
    EXPECT_EQ(telemetry_error_code::MIN, -18);
    EXPECT_FALSE(telemetry_error_code::try_from_i32(-1).has_value());
    EXPECT_FALSE(telemetry_error_code::try_from_i32(-19).has_value());
    EXPECT_EQ(telemetry_error_code::try_from_i32(-14), K::Io);
    EXPECT_STREQ(telemetry_error_code::as_str(K::Io), "{IO Error}");
    EXPECT_STREQ(telemetry_error_code::as_str(K::GenericError), "GenericError");
    EXPECT_EQ(TelemetryError::Unpack("a"), TelemetryError::Unpack("a"));
    EXPECT_NE(TelemetryError::Unpack("a"), TelemetryError::Unpack("b"));
    EXPECT_NE(TelemetryError::Unpack("a"), TelemetryError::Pack("a"));
}
