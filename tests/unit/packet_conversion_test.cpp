// Port of upstream src/tests/data_conversion_types.rs (typed accessors) and
// src/tests/error_display_tests.rs (error formatting).
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "config.hpp"
#include "error.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "test_support.hpp"

namespace {

using namespace sedsnet;

TEST(DataConversionTypes, DataAsF32RoundtripsGps) {
    test::ensure_common_test_schema();
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD"), DataEndpoint::named("RADIO")};
    const float src[] = {1.5f, -2.25f, 3.0f};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), src, eps, 42);
    ASSERT_TRUE(pkt.is_ok()) << pkt.error().to_string();
    auto vals = pkt.value().data_as_f32();
    ASSERT_TRUE(vals.is_ok());
    EXPECT_EQ(vals.value(), std::vector<float>(std::begin(src), std::end(src)));
}

TEST(DataConversionTypes, MismatchedTypedAccessorReturnsTypeMismatch) {
    test::ensure_common_test_schema();
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    const float src[] = {1.0f, 2.0f, 3.0f};
    auto pkt = Packet::from_f32_slice(DataType::named("GPS_DATA"), src, eps, 0);
    ASSERT_TRUE(pkt.is_ok());
    auto res = pkt.value().data_as_u16();
    ASSERT_TRUE(res.is_err());
    EXPECT_TRUE(res.error().is(TelemetryError::Kind::TypeMismatch)) << res.error().to_string();
}

// Upstream looks for any Bool-typed schema type and silently returns when
// none exists (the common test schema has none); register one so the
// decoding is always exercised.
TEST(DataConversionTypes, DataAsBoolDecodesNonzero) {
    test::ensure_common_test_schema();
    std::vector<DataEndpoint> eps{DataEndpoint::named("SD_CARD")};
    DataType bool_ty;
    if (auto existing = DataType::try_named("IDT_BOOL_FLAGS")) {
        bool_ty = *existing;
    } else {
        auto r = config::register_data_type("IDT_BOOL_FLAGS",
                                            MessageElement::Dynamic(MessageDataType::Bool, MessageClass::Data), eps,
                                            ReliableMode::None, 0);
        ASSERT_TRUE(r.is_ok()) << r.error().to_string();
        bool_ty = r.value();
    }
    const bool vals[] = {true};
    auto pkt = Packet::from_bool_slice(bool_ty, vals, eps, 0);
    ASSERT_TRUE(pkt.is_ok()) << pkt.error().to_string();
    auto decoded = pkt.value().data_as_bool();
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), std::vector<bool>{true});

    // Nonzero bytes decode as true, zero as false.
    auto raw = Packet::new_with_nonce(bool_ty, eps, "IDT", 1, 0, SharedSlice<uint8_t>::copy_from({0, 1}));
    ASSERT_TRUE(raw.is_ok());
    EXPECT_EQ(raw.value().data_as_bool().value(), (std::vector<bool>{false, true}));
}

// Display equals the derived Debug form for every variant, and formats
// without recursing.
TEST(ErrorDisplay, EveryErrorFormatsWithoutRecursing) {
    using E = TelemetryError;
    const std::pair<E, const char*> errors[] = {
        {E::GenericError(std::nullopt), "GenericError(None)"},
#if SEDSNET_FEATURE_STD
        {E::GenericError(SharedStr("test error")), "GenericError(Some(\"test error\"))"},
#endif
        {E::InvalidType(), "InvalidType"},
        {E::SizeMismatch(1, 4), "SizeMismatch { expected: 1, got: 4 }"},
        {E::SizeMismatchError(), "SizeMismatchError"},
        {E::EmptyEndpoints(), "EmptyEndpoints"},
        {E::TimestampInvalid(), "TimestampInvalid"},
        {E::MissingPayload(), "MissingPayload"},
        {E::HandlerError("handler failed"), "HandlerError(\"handler failed\")"},
        {E::BadArg(), "BadArg"},
        {E::PermissionDenied(), "PermissionDenied"},
        {E::Pack("pack failed"), "Pack(\"pack failed\")"},
        {E::Unpack("unpack failed"), "Unpack(\"unpack failed\")"},
        {E::Io("no discovered route"), "Io(\"no discovered route\")"},
        {E::InvalidUtf8(), "InvalidUtf8"},
        {E::TypeMismatch(1, 4), "TypeMismatch { expected: 1, got: 4 }"},
        {E::InvalidLinkId("missing side"), "InvalidLinkId(\"missing side\")"},
        {E::PacketTooLarge("queue limit"), "PacketTooLarge(\"queue limit\")"},
    };
    for (const auto& [error, debug] : errors) {
        EXPECT_EQ(error.to_string(), debug);
        EXPECT_EQ("send failed: " + error.to_string(), std::string("send failed: ") + debug);
    }
}

}  // namespace
