// Port of src/c_api/p2p.rs: P2P service ports, messages and streams.
#include <cstdint>
#include "platform.hpp"
#include <span>
#include <string_view>

#include "sedsnet.h"
#include "../router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"

using sedsnet::Result;
using sedsnet::TelemetryError;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::utf8_arg;
using sedsnet::router::P2pMessage;
using sedsnet::router::P2pStreamEvent;
using sedsnet::router::P2pStreamEventKind;

namespace {

SedsResult bad_arg() { return as_result(status_from_err(TelemetryError::BadArg())); }

std::span<const uint8_t> payload_span(const uint8_t* payload, size_t payload_len) {
    return payload_len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(payload, payload_len);
}

}  // namespace

extern "C" SEDSNET_EXPORT SedsResult seds_router_bind_p2p_port(SedsRouter* r, uint16_t port, SedsP2pHandlerFn cb, void* user) {
    if (r == nullptr || cb == nullptr) {
        return bad_arg();
    }
    SedsP2pHandlerFn cb_fn = cb;
    return as_result(ok_or_status(r->inner->bind_p2p_port(port, [cb_fn, user](P2pMessage msg) -> Result<void> {
        SedsP2pMessageView view{};
        view.source_hostname = msg.source_hostname.data();
        view.source_hostname_len = msg.source_hostname.size();
        view.source_address = msg.source_address;
        view.source_port = msg.source_port;
        view.destination_port = msg.destination_port;
        view.payload = msg.payload.data();
        view.payload_len = msg.payload.size();
        const int32_t code = static_cast<int32_t>(cb_fn(&view, user));
        if (code == SEDS_OK_CODE) {
            return sedsnet::Ok();
        }
        return sedsnet::Err(TelemetryError::Io("p2p handler error"));
    })));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_p2p_port(SedsRouter* r, uint16_t port) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->clear_p2p_port(port);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_send_p2p_to_hostname(SedsRouter* r, const char* hostname, size_t hostname_len,
                                                       uint16_t dst_port, uint16_t src_port, const uint8_t* payload,
                                                       size_t payload_len) {
    if (r == nullptr || (hostname_len > 0 && hostname == nullptr) || (payload_len > 0 && payload == nullptr)) {
        return bad_arg();
    }
    auto name = utf8_arg(hostname, hostname_len);
    if (!name) {
        return bad_arg();
    }
    return as_result(
        ok_or_status(r->inner->send_p2p_to_hostname(*name, dst_port, src_port, payload_span(payload, payload_len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_send_p2p_to_address(SedsRouter* r, uint32_t address, uint16_t dst_port,
                                                      uint16_t src_port, const uint8_t* payload, size_t payload_len) {
    if (r == nullptr || (payload_len > 0 && payload == nullptr)) {
        return bad_arg();
    }
    return as_result(
        ok_or_status(r->inner->send_p2p_to_address(address, dst_port, src_port, payload_span(payload, payload_len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_bind_p2p_stream_port(SedsRouter* r, uint16_t port, SedsP2pStreamHandlerFn cb,
                                                       void* user) {
    if (r == nullptr || cb == nullptr) {
        return bad_arg();
    }
    SedsP2pStreamHandlerFn cb_fn = cb;
    return as_result(
        ok_or_status(r->inner->bind_p2p_stream_port(port, [cb_fn, user](P2pStreamEvent event) -> Result<void> {
            uint8_t kind = 0;
            switch (event.kind) {
                case P2pStreamEventKind::Accepted:
                    kind = 1;
                    break;
                case P2pStreamEventKind::Connected:
                    kind = 2;
                    break;
                case P2pStreamEventKind::Data:
                    kind = 3;
                    break;
                case P2pStreamEventKind::Closed:
                    kind = 4;
                    break;
                case P2pStreamEventKind::Reset:
                    kind = 5;
                    break;
            }
            SedsP2pStreamEventView view{};
            view.kind = kind;
            view.stream_id = event.stream_id;
            view.peer_stream_id = event.peer_stream_id;
            view.sequence = event.sequence;
            view.peer_hostname = event.peer_hostname.data();
            view.peer_hostname_len = event.peer_hostname.size();
            view.peer_address = event.peer_address;
            view.local_port = event.local_port;
            view.peer_port = event.peer_port;
            view.payload = event.payload.data();
            view.payload_len = event.payload.size();
            const int32_t code = static_cast<int32_t>(cb_fn(&view, user));
            if (code == SEDS_OK_CODE) {
                return sedsnet::Ok();
            }
            return sedsnet::Err(TelemetryError::Io("p2p stream handler error"));
        })));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_p2p_stream_port(SedsRouter* r, uint16_t port) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->clear_p2p_stream_port(port);
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_open_p2p_stream_to_hostname(SedsRouter* r, const char* hostname,
                                                              size_t hostname_len, uint16_t dst_port,
                                                              uint16_t src_port, uint32_t* out_stream_id) {
    if (r == nullptr || out_stream_id == nullptr || (hostname_len > 0 && hostname == nullptr)) {
        return bad_arg();
    }
    auto name = utf8_arg(hostname, hostname_len);
    if (!name) {
        return bad_arg();
    }
    auto res = r->inner->open_p2p_stream_to_hostname(*name, dst_port, src_port);
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    *out_stream_id = *res;
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_open_p2p_stream_to_address(SedsRouter* r, uint32_t address, uint16_t dst_port,
                                                             uint16_t src_port, uint32_t* out_stream_id) {
    if (r == nullptr || out_stream_id == nullptr) {
        return bad_arg();
    }
    auto res = r->inner->open_p2p_stream_to_address(address, dst_port, src_port);
    if (res.is_err()) {
        return as_result(status_from_err(res.error()));
    }
    *out_stream_id = *res;
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_send_p2p_stream(SedsRouter* r, uint32_t stream_id, const uint8_t* payload,
                                                  size_t payload_len) {
    if (r == nullptr || (payload_len > 0 && payload == nullptr)) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->send_p2p_stream(stream_id, payload_span(payload, payload_len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_close_p2p_stream(SedsRouter* r, uint32_t stream_id) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->close_p2p_stream(stream_id)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_reset_p2p_stream(SedsRouter* r, uint32_t stream_id) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->reset_p2p_stream(stream_id)));
}
