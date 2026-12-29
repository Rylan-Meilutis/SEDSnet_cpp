// Port of src/c_api/identity.rs: router identity, peer management and
// discovery requests that the Rust and Python APIs also expose.
#include "../c_api.hpp"
#include "platform.hpp"

#include <algorithm>
#include <limits>

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace sedsnet::c_api {

router::Expected<std::string_view, int32_t> str_arg(const char* ptr_in, size_t len) {
    using E = router::Expected<std::string_view, int32_t>;
    if (len == 0) return E::ok(std::string_view());
    if (ptr_in == nullptr) return E::err(status_from_err(TelemetryError::BadArg()));
    auto s = utf8_arg(ptr_in, len);
    if (!s) return E::err(status_from_err(TelemetryError::BadArg()));
    return E::ok(*s);
}

}  // namespace sedsnet::c_api

/// Copy the router's sender id (hostname). NULL/0 queries the size including the NUL.
extern "C" SEDSNET_EXPORT int32_t seds_router_sender_id(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    const SharedStr sender = r->inner->sender();
    return write_str_to_buf(sender.view(), buf, buf_len);
}

/// Copy the preferred discovery master (empty when topology-based election is in effect).
extern "C" SEDSNET_EXPORT int32_t seds_router_preferred_discovery_master(SedsRouter* r, char* buf, size_t buf_len) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    const std::optional<SharedStr> preferred = r->inner->preferred_discovery_master();
    return write_str_to_buf(preferred ? preferred->view() : std::string_view(), buf, buf_len);
}

/// Drop a peer now. Returns how many pending reliable frames it was retired
/// from, or a negative status.
extern "C" SEDSNET_EXPORT int32_t seds_router_forget_peer(SedsRouter* r, const char* hostname, size_t hostname_len) {
    if (r == nullptr || hostname_len == 0) return status_from_err(TelemetryError::BadArg());
    auto host = str_arg(hostname, hostname_len);
    if (host.is_err()) return host.error();
    auto res = r->inner->forget_peer(host.value());
    if (res.is_err()) return status_from_err(res.error());
    const size_t count = res.value();
    return static_cast<int32_t>(std::min<size_t>(count, static_cast<size_t>(std::numeric_limits<int32_t>::max())));
}

/// Broadcast a discovery topology request.
extern "C" SEDSNET_EXPORT SedsResult seds_router_request_topology(SedsRouter* r) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(r->inner->request_topology()));
}

/// Broadcast a discovery schema request.
extern "C" SEDSNET_EXPORT SedsResult seds_router_request_schema(SedsRouter* r) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(r->inner->request_schema()));
}

/// Copy the hostname known for `address`; SEDS_BAD_ARG when unknown.
extern "C" SEDSNET_EXPORT int32_t seds_router_resolve_address_hostname(SedsRouter* r, uint32_t address, char* buf, size_t buf_len) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    auto entry = r->inner->resolve_address(address);
    if (!entry) return status_from_err(TelemetryError::BadArg());
    return write_str_to_buf(entry->hostname.view(), buf, buf_len);
}

#if SEDSNET_C_API_HAS_RELAY
/// Copy the relay's sender id. Same buffer contract as `seds_router_sender_id`.
extern "C" SEDSNET_EXPORT int32_t seds_relay_sender_id(SedsRelay* r, char* buf, size_t buf_len) {
    if (r == nullptr) return status_from_err(TelemetryError::BadArg());
    const SharedStr sender = r->inner->sender();
    return write_str_to_buf(sender.view(), buf, buf_len);
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_rx_queue(SedsRelay* r) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    r->inner->clear_rx_queue();
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_relay_clear_tx_queue(SedsRelay* r) {
    if (r == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    r->inner->clear_tx_queue();
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}
#endif
