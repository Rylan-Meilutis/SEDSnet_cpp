// Port of src/c_api/runtime.rs: clock adapters, string/error formatting and
// process-wide runtime settings.
#include "../c_api.hpp"
#include "platform.hpp"

#include <atomic>

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

using CNowUs = uint64_t (*)();

/// Optional microsecond clock for C routers (`seds_set_clock_us`): same
/// epoch as the router's millisecond callback, for sub-millisecond time sync
/// stamps. Null when unset.
std::atomic<CNowUs> CLOCK_US{nullptr};

/// `packet_to_string`: Err is the status to return.
router::Expected<std::string, int32_t> packet_to_string(const SedsPacketView* pkt) {
    using E = router::Expected<std::string, int32_t>;
    if (pkt == nullptr) return E::err(status_from_err(TelemetryError::BadArg()));
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return E::err(status_from_err(TelemetryError::BadArg()));
    return E::ok(tpkt->as_string());
}

/// `error_code_to_string`.
const char* error_code_to_string(int32_t error_code) {
    if (auto code = telemetry_error_code::try_from_i32(error_code)) return telemetry_error_code::as_str(*code);
    if (error_code == static_cast<int32_t>(SedsResultCode::SedsOk)) return "SEDS OK";
    if (error_code == static_cast<int32_t>(SedsResultCode::SedsErr)) return "SEDS ERROR";
    return "Unknown error";
}

}  // namespace

namespace sedsnet::c_api {

std::optional<uint64_t> clock_us() {
    CNowUs f = CLOCK_US.load(std::memory_order_acquire);
    if (f == nullptr) return std::nullopt;
    return f();
}

uint64_t FfiClock::now_ms() const {
    if (auto us = clock_us()) return *us / 1'000;
    if (cb != nullptr) return cb(reinterpret_cast<void*>(user_addr));
    return 0;
}

uint64_t FfiClock::now_ns() const {
    if (auto us = clock_us()) return router::sat_mul_u64(*us, 1'000);
    return router::sat_mul_u64(now_ms(), 1'000'000);
}

}  // namespace sedsnet::c_api

/// Mixes board entropy into the boot epoch of every router created afterwards.
extern "C" SEDSNET_EXPORT void seds_set_boot_entropy(uint32_t entropy) { router::set_boot_entropy(entropy); }

/// Gives routers created afterwards exactly `epoch` as their boot epoch (0: draw one).
extern "C" SEDSNET_EXPORT void seds_set_boot_epoch(uint16_t epoch) { router::set_boot_epoch(epoch); }

/// Installs a microsecond clock for every C-created router; NULL removes it.
extern "C" SEDSNET_EXPORT void seds_set_clock_us(uint64_t (*now_us)(void)) { CLOCK_US.store(now_us, std::memory_order_release); }

extern "C" SEDSNET_EXPORT int32_t seds_pkt_header_string_len(const SedsPacketView* pkt) {
    if (pkt == nullptr) return status_from_err(TelemetryError::BadArg());
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return status_from_err(TelemetryError::BadArg());
    return static_cast<int32_t>(tpkt->header_string().size() + 1);
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_to_string_len(const SedsPacketView* pkt) {
    auto result = packet_to_string(pkt);
    if (result.is_err()) return result.error();
    return static_cast<int32_t>(result.value().size() + 1);
}

extern "C" SEDSNET_EXPORT int32_t seds_error_to_string_len(int32_t error_code) {
    return static_cast<int32_t>(std::string_view(error_code_to_string(error_code)).size() + 1);
}

extern "C" SEDSNET_EXPORT SedsResult seds_pkt_header_string(const SedsPacketView* pkt, char* buf, size_t buf_len) {
    if (pkt == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(write_str_to_buf(tpkt->header_string(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT SedsResult seds_pkt_to_string(const SedsPacketView* pkt, char* buf, size_t buf_len) {
    auto result = packet_to_string(pkt);
    if (result.is_err()) return as_seds_result(result.error());
    return as_seds_result(write_str_to_buf(result.value(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT SedsResult seds_error_to_string(int32_t error_code, char* buf, size_t buf_len) {
    return as_seds_result(write_str_to_buf(error_code_to_string(error_code), buf, buf_len));
}

extern "C" SEDSNET_EXPORT SedsResult seds_runtime_device_identifier(char* buf, size_t buf_len) {
    return as_seds_result(write_str_to_buf(config::runtime_device_identifier(), buf, buf_len));
}

extern "C" SEDSNET_EXPORT SedsResult seds_set_runtime_device_identifier(const char* sender, size_t sender_len) {
    if (sender_len == 0 || sender == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto sender_id = utf8_arg(sender, sender_len);
    if (!sender_id) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(config::set_runtime_device_identifier(*sender_id)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_get_runtime_tuning_config(SedsRuntimeTuningConfig* out) {
    if (out == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    *out = tuning_to_ffi(config::runtime_tuning_config());
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_set_runtime_tuning_config(const SedsRuntimeTuningConfig* cfg) {
    if (cfg == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const SedsRuntimeTuningConfig copy = *cfg;
    return as_seds_result(ok_or_status(config::set_runtime_tuning_config(tuning_from_ffi(copy))));
}
