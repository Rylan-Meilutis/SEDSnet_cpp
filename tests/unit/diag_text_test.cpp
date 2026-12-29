// Port of src/diag_text.rs `matches_core_fmt` (expected strings are the
// Rust `format!` output) and error code tests from src/error.rs.
#include <gtest/gtest.h>

#include <cstdio>

#include "diag_text.hpp"
#include "error.hpp"

using namespace sedsnet;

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

TEST(DiagText, ErrorDebugText) {
    struct Case {
        TelemetryError e;
        const char* debug;
    };
    const Case cases[] = {
        {TelemetryError::GenericError(), "GenericError(None)"},
#if SEDSNET_FEATURE_STD
        {TelemetryError::GenericError(SharedStr(std::string_view("quote \" back \\ tab\t nl\n cr\r nul\0 esc\x1b del\x7f \xc3\xa9", 45))),
         "GenericError(Some(\"quote \\\" back \\\\ tab\\t nl\\n cr\\r nul\\0 esc\\u{1b} del\\u{7f} \xc3\xa9\"))"},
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
    for (const auto& c : cases) {
        EXPECT_EQ(c.e.to_string(), c.debug);
        EXPECT_EQ(diag_text::tx_handler_failed("RF", c.e), std::string("TX Handler failed on device \"RF\": ") + c.debug);
        EXPECT_EQ(diag_text::handler_failed(DataEndpoint::TIME_SYNC, false, "dev \"x\"\n", c.e),
                  std::string("Handler for endpoint SEDSNET_TIME_SYNC failed on device \"dev \\\"x\\\"\\n\": ") +
                      c.debug);
        EXPECT_EQ(diag_text::handler_failed(DataEndpoint::DISCOVERY, true, "", c.e),
                  std::string("Handler for endpoint Some(SEDSNET_DISCOVERY) failed on device \"\": ") + c.debug);
        EXPECT_EQ(diag_text::handler_failed(std::nullopt, true, "", c.e),
                  std::string("Handler for endpoint None failed on device \"\": ") + c.debug);
        EXPECT_EQ(diag_text::handler_failed(DataEndpoint(0xdeadbeef), false, "", c.e),
                  std::string("Handler for endpoint DataEndpoint(3735928559) failed on device \"\": ") + c.debug);
    }
}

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
