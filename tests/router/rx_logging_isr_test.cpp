// Router receive-path helpers: `encode_slice_le` (upstream
// src/tests/tests_more.rs `encode_slice_le_u16_and_f64`), the TelemetryError
// payload sizing of router/logging.rs `make_error_payload`, and the ISR RX
// queue try-lock of router/isr_queue.rs.
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <vector>

#include "router.hpp"
#include "../unit/test_support.hpp"

namespace sedsnet::router {
namespace {

template <class T, size_t N>
std::vector<uint8_t> le_bytes(const std::array<T, N>& values) {
    std::vector<uint8_t> out;
    for (T v : values) {
        uint8_t raw[sizeof(T)];
        std::memcpy(raw, &v, sizeof(T));  // little-endian host (all supported test hosts)
        out.insert(out.end(), raw, raw + sizeof(T));
    }
    return out;
}

TEST(RxLogging, EncodeSliceLeU16AndF64) {
    const std::array<uint16_t, 2> vals16{0x0102, 0xA1B2};
    const auto got16 = encode_slice_le<uint16_t>(vals16);
    EXPECT_EQ(std::vector<uint8_t>(got16.span().begin(), got16.span().end()), le_bytes(vals16));
    const std::array<double, 2> vals64{1.5, -2.25};
    const auto got64 = encode_slice_le<double>(vals64);
    EXPECT_EQ(std::vector<uint8_t>(got64.span().begin(), got64.span().end()), le_bytes(vals64));
}

TEST(RxLogging, ErrorPayloadFollowsTelemetryErrorSchemaSizing) {
    const MessageMeta meta = message_meta(DataType::TELEMETRY_ERROR);
    const std::string long_text(4096, 'x');
    const SharedBytes payload = make_error_payload(long_text);
    const std::span<const uint8_t> bytes = static_cast<std::span<const uint8_t>>(payload);
    if (meta.element.is_static()) {
        EXPECT_EQ(bytes.size(), get_needed_message_size(DataType::TELEMETRY_ERROR));
    } else {
        EXPECT_EQ(bytes.size(), long_text.size());
    }
    const SharedBytes short_payload = make_error_payload("boom");
    const std::span<const uint8_t> short_bytes = static_cast<std::span<const uint8_t>>(short_payload);
    ASSERT_GE(short_bytes.size(), 4u);
    EXPECT_EQ(std::memcmp(short_bytes.data(), "boom", 4), 0);
}

TEST(RxLogging, LogRawRejectsStaticSizeMismatch) {
    test::ensure_common_test_schema();
    const DataType ty = DataType::named("GPS_DATA");
    const MessageMeta meta = message_meta(ty);
    ASSERT_TRUE(meta.element.is_static());
    const std::vector<float> too_many(meta.element.into() + 1, 0.0f);
    bool sent = false;
    auto origin = []() -> std::optional<wire_format::ReliableOrigin> { return std::nullopt; };
    auto tx = [&](Packet) -> Result<void> {
        sent = true;
        return Ok();
    };
    auto result = log_raw_with_origin<float>(SharedStr("logger"), ty, too_many, 1, origin, tx);
    ASSERT_TRUE(result.is_err());
    EXPECT_TRUE(result.error().is(TelemetryError::Kind::SizeMismatch));
    EXPECT_FALSE(sent);
}

TEST(RxIsrQueue, TryLockIsExclusiveAndPopOfEmptyQueueIsNone) {
    IsrRxQueue queue(4096, 256, 2.0);
    {
        auto guard = queue.try_lock();
        ASSERT_TRUE(guard.is_ok());
        auto busy = queue.try_lock();
        ASSERT_TRUE(busy.is_err());
        EXPECT_TRUE(busy.error().is(TelemetryError::Kind::Io, "rx queue busy"));
        EXPECT_FALSE(queue.snapshot().has_value());
        EXPECT_TRUE(queue.pop_front().is_err());
    }
    auto popped = queue.pop_front();
    ASSERT_TRUE(popped.is_ok());
    EXPECT_FALSE(popped->has_value());
    auto snap = queue.snapshot();
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->first, 0u);
    EXPECT_EQ(snap->second, 0u);
}

TEST(RxIsrQueue, PushIsPrioritizedAndClearEmpties) {
    test::ensure_common_test_schema();
    IsrRxQueue queue(64 * 1024, 1024, 2.0);
    const uint8_t low_bytes[3] = {1, 2, 3};
    const uint8_t high_bytes[3] = {4, 5, 6};
    RouterRxItem low{std::nullopt, RouterItem::from_packed(shared_bytes::convert<SharedBytes>(
                                       sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(low_bytes, 3)))),
                     1};
    RouterRxItem high{std::nullopt, RouterItem::from_packed(shared_bytes::convert<SharedBytes>(
                                        sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(high_bytes, 3)))),
                      200};
    ASSERT_TRUE(queue.push_back_prioritized(low).is_ok());
    ASSERT_TRUE(queue.push_back_prioritized(high).is_ok());
    auto snap = queue.snapshot();
    ASSERT_TRUE(snap.has_value());
    EXPECT_EQ(snap->first, 2u);
    EXPECT_EQ(snap->second, low.byte_cost() + high.byte_cost());
    auto first = queue.pop_front();
    ASSERT_TRUE(first.is_ok() && first->has_value());
    EXPECT_EQ((*first)->priority, 200);
    ASSERT_TRUE(queue.clear().is_ok());
    auto after = queue.snapshot();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->first, 0u);
}

}  // namespace
}  // namespace sedsnet::router
