// Port of src/c_api/router.rs: router lifecycle, identity and addressing.
#include "c_api/router.hpp"
#include "platform.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "sedsnet.h"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"
#include "../router.hpp"

using sedsnet::DataEndpoint;
using sedsnet::Result;
using sedsnet::TelemetryError;
using sedsnet::c_api::with_packet_view;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::CNowMs;
using sedsnet::c_api::router_group::FfiClock;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::utf8_arg;
using sedsnet::router::Router;
using sedsnet::router::RouterConfig;
using sedsnet::router::RouterE2eEncryptionMode;

namespace {

std::optional<RouterE2eEncryptionMode> router_e2e_mode_from_code(uint8_t code) {
    switch (code) {
        case 0:
            return RouterE2eEncryptionMode::Disabled;
        case 1:
            return RouterE2eEncryptionMode::RequiredOnly;
        case 2:
            return RouterE2eEncryptionMode::Preferred;
        case 3:
            return RouterE2eEncryptionMode::ForceAll;
        default:
            return std::nullopt;
    }
}

struct SedsRouterNewOptions {
    CNowMs now_ms_cb;
    void* user;
    const SedsLocalEndpointDesc* handlers;
    size_t n_handlers;
    RouterE2eEncryptionMode e2e_mode;
    uint32_t e2e_key_id;
    sedsnet::config::RuntimeMemoryConfig memory;
};

SedsRouter* seds_router_new_impl(SedsRouterNewOptions opts) {
    using sedsnet::router::EndpointHandler;
    // Build handler vector
    std::vector<EndpointHandler> v;
    if (opts.n_handlers > 0 && opts.handlers != nullptr) {
        v.reserve(sedsnet::router::sat_mul(opts.n_handlers, 2));
        for (size_t i = 0; i < opts.n_handlers; ++i) {
            const SedsLocalEndpointDesc& desc = opts.handlers[i];
            const DataEndpoint endpoint(desc.endpoint);
            if (sedsnet::router::endpoint_is_router_internal(endpoint)) {
                return nullptr;
            }

            // Common user ctx for either callback kind
            void* user = desc.user;

            // If a PACKET handler is provided, register it
            if (SedsEndpointHandlerFn cb_fn = desc.packet_handler) {
                v.push_back(EndpointHandler::new_packet_handler(
                    endpoint, [cb_fn, user](const sedsnet::Packet& pkt) -> Result<void> {
                        const int32_t code = with_packet_view(
                            pkt, [&](const SedsPacketView& view) { return static_cast<int32_t>(cb_fn(&view, user)); });
                        if (code == SEDS_OK_CODE) {
                            return sedsnet::Ok();
                        }
                        return sedsnet::Err(TelemetryError::Io("handler error"));
                    }));
            }

            // If a PACKED handler is provided, register it
            if (SedsPackedHandlerFn cb_fn = desc.packed_handler) {
                v.push_back(EndpointHandler::new_packed_handler(
                    endpoint, [cb_fn, user](std::span<const uint8_t> bytes) -> Result<void> {
                        const int32_t code = static_cast<int32_t>(cb_fn(bytes.data(), bytes.size(), user));
                        if (code == SEDS_OK_CODE) {
                            return sedsnet::Ok();
                        }
                        return sedsnet::Err(TelemetryError::Io("handler error"));
                    }));
            }
        }
    }

    RouterConfig cfg0 =
        RouterConfig::make(std::move(v)).with_e2e_encryption(opts.e2e_mode).with_e2e_key_id(opts.e2e_key_id);
    auto with_memory = cfg0.with_memory_config(opts.memory);
    if (with_memory.is_err()) {
        return nullptr;
    }
    RouterConfig cfg = std::move(with_memory).value();
#if SEDSNET_FEATURE_TIMESYNC
    cfg = cfg.with_timesync(sedsnet::timesync::TimeSyncConfig{});
#endif

#if SEDSNET_FEATURE_STD
    std::shared_ptr<Router> router;
    if (opts.now_ms_cb != nullptr) {
        router = Router::new_with_clock(std::move(cfg), std::make_unique<FfiClock>(opts.now_ms_cb, opts.user));
    } else {
        router = Router::make(std::move(cfg));
    }
#else
    std::shared_ptr<Router> router =
        Router::new_with_clock(std::move(cfg), std::make_unique<FfiClock>(opts.now_ms_cb, opts.user));
#endif

    return new SedsRouter{std::move(router)};
}

}  // namespace

/// Router constructor (no TX callback; sides are added separately).
extern "C" SEDSNET_EXPORT SedsRouter* seds_router_new(SedsNowMsFn now_ms_cb, void* user, const SedsLocalEndpointDesc* handlers,
                                       size_t n_handlers) {
    return seds_router_new_impl(SedsRouterNewOptions{
        now_ms_cb,
        user,
        handlers,
        n_handlers,
        RouterConfig::default_e2e_encryption_mode(),
        0,
        sedsnet::config::RuntimeMemoryConfig{},
    });
}

extern "C" SEDSNET_EXPORT SedsRouter* seds_router_new_ex(SedsNowMsFn now_ms_cb, void* user, const SedsLocalEndpointDesc* handlers,
                                          size_t n_handlers, uint8_t e2e_mode, uint32_t e2e_key_id) {
    auto mode = router_e2e_mode_from_code(e2e_mode);
    if (!mode) {
        return nullptr;
    }
    return seds_router_new_impl(SedsRouterNewOptions{
        now_ms_cb,
        user,
        handlers,
        n_handlers,
        *mode,
        e2e_key_id,
        sedsnet::config::RuntimeMemoryConfig{},
    });
}

extern "C" SEDSNET_EXPORT SedsRouter* seds_router_new_with_memory(SedsNowMsFn now_ms_cb, void* user,
                                                   const SedsLocalEndpointDesc* handlers, size_t n_handlers,
                                                   uint8_t e2e_mode, uint32_t e2e_key_id,
                                                   const SedsRuntimeMemoryConfig* memory) {
    auto mode = router_e2e_mode_from_code(e2e_mode);
    if (!mode) {
        return nullptr;
    }
    auto mem = sedsnet::c_api::router_group::runtime_memory_from_ffi(memory);
    if (mem.is_err()) {
        return nullptr;
    }
    return seds_router_new_impl(SedsRouterNewOptions{
        now_ms_cb,
        user,
        handlers,
        n_handlers,
        *mode,
        e2e_key_id,
        std::move(mem).value(),
    });
}

extern "C" SEDSNET_EXPORT void seds_router_free(SedsRouter* r) {
    if (r == nullptr) {
        return;
    }
    {
        const Router& router = *r->inner;
        (void)router.announce_leave();
        (void)router.process_tx_queue();
    }
    delete r;
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_set_sender_id(SedsRouter* r, const char* sender, size_t sender_len) {
    if (r == nullptr || (sender_len > 0 && sender == nullptr)) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto sender_id = utf8_arg(sender, sender_len);
    if (!sender_id) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    r->inner->set_sender(*sender_id);
    return as_result(SEDS_OK_CODE);
}

/// Prefer a named discovery master, independently of time-sync leadership.
/// Passing a zero-length hostname restores topology-based election.
extern "C" SEDSNET_EXPORT SedsResult seds_router_set_preferred_discovery_master(SedsRouter* r, const char* hostname,
                                                                size_t hostname_len) {
    if (r == nullptr || (hostname_len > 0 && hostname == nullptr)) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    std::optional<std::string_view> name;
    if (hostname_len != 0) {
        name = utf8_arg(hostname, hostname_len);
        if (!name) {
            return as_result(status_from_err(TelemetryError::BadArg()));
        }
    }
    r->inner->set_preferred_discovery_master(name);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_current_address(SedsRouter* r, uint32_t* out_address) {
    if (r == nullptr || out_address == nullptr) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    *out_address = r->inner->current_address();
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_configure_address(SedsRouter* r, uint8_t address_mode, uint32_t requested_address) {
    using sedsnet::router::AddressAssignmentMode;
    if (r == nullptr) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    const uint32_t address = requested_address == 0 ? 1 : requested_address;
    AddressAssignmentMode mode;
    switch (address_mode) {
        case 0:
            mode = AddressAssignmentMode::Dynamic();
            break;
        case 1:
            mode = AddressAssignmentMode::Requested(address);
            break;
        case 2:
            mode = AddressAssignmentMode::Static(address);
            break;
        default:
            return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto res = r->inner->set_address_assignment(mode);
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    return as_result(SEDS_OK_CODE);
}

/// Match a counted UTF-8 sender identity to a fixed station name (see
/// `Router::sender_matches_station`). Returns false for null/empty/invalid
/// inputs and compact collisions. Does not allocate.
extern "C" SEDSNET_EXPORT bool seds_router_sender_matches_station(const SedsRouter* r, const char* sender, size_t sender_len,
                                                   const char* station, size_t station_len) {
    constexpr size_t ISIZE_MAX = static_cast<size_t>(PTRDIFF_MAX);
    if (r == nullptr || sender == nullptr || station == nullptr || sender_len == 0 || station_len == 0 ||
        sender_len > ISIZE_MAX || station_len > ISIZE_MAX) {
        return false;
    }
    auto s = utf8_arg(sender, sender_len);
    auto st = utf8_arg(station, station_len);
    if (!s || !st) {
        return false;
    }
    return r->inner->sender_matches_station(*s, *st);
}

/// Match a counted UTF-8 sender identity to a literal expected hostname.
/// Returns false for null/empty/invalid inputs or unknown/ambiguous aliases.
extern "C" SEDSNET_EXPORT bool seds_router_sender_matches_hostname(const SedsRouter* r, const char* sender, size_t sender_len,
                                                    const char* expected_hostname, size_t hostname_len) {
    constexpr size_t ISIZE_MAX = static_cast<size_t>(PTRDIFF_MAX);
    if (r == nullptr || sender == nullptr || expected_hostname == nullptr || sender_len == 0 || hostname_len == 0 ||
        sender_len > ISIZE_MAX || hostname_len > ISIZE_MAX) {
        return false;
    }
    auto s = utf8_arg(sender, sender_len);
    auto h = utf8_arg(expected_hostname, hostname_len);
    if (!s || !h) {
        return false;
    }
    return r->inner->sender_matches_hostname(*s, *h);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_resolve_hostname_address(SedsRouter* r, const char* hostname, size_t hostname_len,
                                                           uint32_t* out_address) {
    if (r == nullptr || out_address == nullptr || (hostname_len > 0 && hostname == nullptr)) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto name = utf8_arg(hostname, hostname_len);
    if (!name) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    auto entry = r->inner->resolve_hostname(*name);
    if (!entry) {
        return as_result(status_from_err(TelemetryError::BadArg()));
    }
    *out_address = entry->address;
    return as_result(SEDS_OK_CODE);
}
