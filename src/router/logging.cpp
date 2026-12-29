// Port of src/router/logging.rs.
#include "router.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../config.hpp"
#include "message_meta.hpp"

#if !SEDSNET_FEATURE_STD && !defined(__unix__) && !defined(__APPLE__) && !defined(_WIN32)
// `cfg(all(not(feature = "std"), target_os = "none"))`: bare-metal targets
// define none of the hosted-OS macros.
#define SEDSNET_TARGET_OS_NONE 1
extern "C" void seds_error_msg(const uint8_t* msg, size_t len);
#else
#define SEDSNET_TARGET_OS_NONE 0
#endif

#if SEDSNET_TEST_HOOKS
namespace sedsnet {
// `unreachable!()` `write_le` of the test-only `LeBytes` impls (logging.hpp).
template <>
inline void write_le<router::TestLeBytesBadWidth>(router::TestLeBytesBadWidth, uint8_t*) {
    std::abort();
}
template <>
inline void write_le<router::TestLeBytesHugeWidth>(router::TestLeBytesHugeWidth, uint8_t*) {
    std::abort();
}
}  // namespace sedsnet
#endif

namespace sedsnet::router {

template <class T>
sedsnet::SharedSlice<uint8_t> encode_slice_le(std::span<const T> data) {
    constexpr size_t width = LeBytes<T>::WIDTH;
    const size_t total = data.size() * width;
    std::vector<uint8_t> buf(total, 0);
    for (size_t i = 0; i < data.size(); ++i) {
        write_le<T>(data[i], buf.data() + i * width);
    }
    return sedsnet::SharedSlice<uint8_t>::from_vector(std::move(buf));
}

SharedBytes make_error_payload(std::string_view msg) {
    const MessageMeta meta = message_meta(DataType::TELEMETRY_ERROR);
    if (meta.element.is_static()) {
        const size_t max = get_needed_message_size(DataType::TELEMETRY_ERROR);
        const size_t n = std::min(max, msg.size());
        std::vector<uint8_t> buf(max, 0);
        if (n > 0) {
            std::memcpy(buf.data(), msg.data(), n);
        }
        return shared_bytes::convert<SharedBytes>(sedsnet::SharedSlice<uint8_t>::from_vector(std::move(buf)));
    }
    std::vector<uint8_t> bytes(msg.begin(), msg.end());
    return shared_bytes::convert<SharedBytes>(sedsnet::SharedSlice<uint8_t>::from_vector(std::move(bytes)));
}

template <class T>
Result<void> log_raw_with_origin(SharedStr sender, DataType ty, std::span<const T> data, uint64_t timestamp,
                                 DynFnMut<std::optional<wire_format::ReliableOrigin>()> origin,
                                 DynFnMut<Result<void>(Packet)> tx_function) {
    constexpr size_t width = LeBytes<T>::WIDTH;
    const MessageMeta meta = message_meta(ty);
    if (width != 0 && data.size() > SIZE_MAX / width) {
        return TelemetryError::PacketTooLarge("typed payload size overflow");
    }
    const size_t got = data.size() * width;
    if (width == 0) {
        return TelemetryError::BadArg();
    }

    if (meta.element.is_static()) {
        const size_t expected = data_type_size(meta.element.data_type()) * meta.element;
        if (got != expected) {
            return TelemetryError::SizeMismatch(expected, got);
        }
    }
    // Dynamic: checked_mul above already formed a whole number of typed
    // values. Packet construction still validates the actual schema encoding.

    constexpr size_t INLINE_ENCODE_BYTES =
        config::STACK_PAYLOAD_SIZE < UINT8_MAX ? config::STACK_PAYLOAD_SIZE : static_cast<size_t>(UINT8_MAX);
    config::StandardSmallPayload payload;
    if (got <= INLINE_ENCODE_BYTES) {
        // Bounded by the same configured inline capacity as Packet. Tiny
        // C/Rust publications need neither a temporary Vec nor a payload Arc.
        std::array<uint8_t, INLINE_ENCODE_BYTES> bytes{};
        for (size_t i = 0; i < data.size(); ++i) {
            write_le<T>(data[i], bytes.data() + i * width);
        }
        payload = config::StandardSmallPayload::make(std::span<const uint8_t>(bytes.data(), got));
    } else {
        payload = config::StandardSmallPayload::from_arc(encode_slice_le<T>(data));
    }
    SEDS_TRY_ASSIGN(Packet pkt, Packet::new_local(ty, meta.endpoints_owned(), std::move(sender), timestamp,
                                                  std::move(payload)));
    pkt.set_reliable_origin(origin());
    return tx_function(std::move(pkt));
}

#define SEDSNET_LOGGING_INSTANTIATE(T)                                                                             \
    template sedsnet::SharedSlice<uint8_t> encode_slice_le<T>(std::span<const T> data);                                    \
    template Result<void> log_raw_with_origin<T>(SharedStr sender, DataType ty, std::span<const T> data,           \
                                                 uint64_t timestamp,                                               \
                                                 DynFnMut<std::optional<wire_format::ReliableOrigin>()> origin,    \
                                                 DynFnMut<Result<void>(Packet)> tx_function);

SEDSNET_LOGGING_INSTANTIATE(uint8_t)
SEDSNET_LOGGING_INSTANTIATE(uint16_t)
SEDSNET_LOGGING_INSTANTIATE(uint32_t)
SEDSNET_LOGGING_INSTANTIATE(uint64_t)
SEDSNET_LOGGING_INSTANTIATE(u128)
SEDSNET_LOGGING_INSTANTIATE(int8_t)
SEDSNET_LOGGING_INSTANTIATE(int16_t)
SEDSNET_LOGGING_INSTANTIATE(int32_t)
SEDSNET_LOGGING_INSTANTIATE(int64_t)
SEDSNET_LOGGING_INSTANTIATE(i128)
SEDSNET_LOGGING_INSTANTIATE(float)
SEDSNET_LOGGING_INSTANTIATE(double)

#if SEDSNET_TEST_HOOKS
SEDSNET_LOGGING_INSTANTIATE(TestLeBytesBadWidth)
SEDSNET_LOGGING_INSTANTIATE(TestLeBytesHugeWidth)
#endif

#undef SEDSNET_LOGGING_INSTANTIATE

#if SEDSNET_FEATURE_STD
bool reliable_trace_enabled() {
    static const bool ENABLED = [] {
        const char* value = std::getenv("SEDSNET_TRACE_RELIABLE");
        return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0);
    }();
    return ENABLED;
}
#endif

void fallback_stdout(std::string_view msg) {
#if SEDSNET_FEATURE_STD
    std::fprintf(stderr, "%.*s\n", static_cast<int>(msg.size()), msg.data());
#elif SEDSNET_TARGET_OS_NONE
    // The length-delimited platform callback owns presentation. Forward the
    // existing message without allocating while reporting an error.
    seds_error_msg(reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
#else
    (void)msg;
#endif
}

}  // namespace sedsnet::router
