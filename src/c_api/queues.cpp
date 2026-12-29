// Port of src/c_api/queues.rs: receive, transmit and queue processing entry
// points.
#include <cstdint>
#include "platform.hpp"
#include <optional>
#include <span>
#include <utility>

#include "sedsnet.h"
#include "../router.hpp"
#include "c_api/router_group_helpers.hpp"
#include "c_api/router_handle.hpp"

using sedsnet::TelemetryError;
using sedsnet::c_api::router_group::as_result;
using sedsnet::c_api::router_group::ok_or_status;
using sedsnet::c_api::router_group::SEDS_OK_CODE;
using sedsnet::c_api::router_group::status_from_err;
using sedsnet::c_api::router_group::view_to_packet;
using sedsnet::router::RouterSideId;

namespace {

SedsResult bad_arg() { return as_result(status_from_err(TelemetryError::BadArg())); }
SedsResult invalid_type() { return as_result(status_from_err(TelemetryError::InvalidType())); }

/// `slice::from_raw_parts(bytes, len)` after the caller's NULL checks (an
/// empty span for `len == 0`, whatever the pointer).
std::span<const uint8_t> byte_span(const uint8_t* bytes, size_t len) {
    return len == 0 ? std::span<const uint8_t>() : std::span<const uint8_t>(bytes, len);
}

}  // namespace

extern "C" SEDSNET_EXPORT SedsResult seds_router_receive_packed(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->rx_packed(byte_span(bytes, len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_receive(SedsRouter* r, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->rx(*pkt)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_transmit_message_queue(SedsRouter* r, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->tx_queue(std::move(*pkt))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_transmit_message(SedsRouter* r, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->tx(std::move(*pkt))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_transmit_packed_message_queue(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr) {
        return bad_arg();
    }
    auto data = sedsnet::SharedSlice<uint8_t>::copy_from(byte_span(bytes, len));
    return as_result(ok_or_status(r->inner->tx_packed_queue(std::move(data))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_transmit_packed_message(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr) {
        return bad_arg();
    }
    auto data = sedsnet::SharedSlice<uint8_t>::copy_from(byte_span(bytes, len));
    return as_result(ok_or_status(r->inner->tx_packed(std::move(data))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_tx_queue(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_tx_queue()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_rx_queue(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_rx_queue()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packed_packet_to_queue(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->rx_packed_queue(byte_span(bytes, len))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packet_to_queue(SedsRouter* r, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->rx_queue(std::move(*pkt))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_all_queues(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_all_queues()));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_queues(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->clear_queues();
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_rx_queue(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->clear_rx_queue();
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_clear_tx_queue(SedsRouter* r) {
    if (r == nullptr) {
        return bad_arg();
    }
    r->inner->clear_tx_queue();
    return as_result(SEDS_OK_CODE);
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_tx_queue_with_timeout(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_tx_queue_with_timeout(timeout_ms)));
}

/// Drain TX without generating periodic announcements; normal maintenance is
/// still required.
extern "C" SEDSNET_EXPORT SedsResult seds_router_dispatch_tx_queue_with_timeout(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->dispatch_tx_queue_with_timeout(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_rx_queue_with_timeout(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_rx_queue_with_timeout(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_process_all_queues_with_timeout(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->process_all_queues_with_timeout(timeout_ms)));
}

/// Drain queued work; the application must poll periodic maintenance
/// separately.
extern "C" SEDSNET_EXPORT SedsResult seds_router_drain_queues_with_timeout(SedsRouter* r, uint32_t timeout_ms) {
    if (r == nullptr) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->drain_queues_with_timeout(timeout_ms)));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_receive_packed_from_side(SedsRouter* r, uint32_t side_id, const uint8_t* bytes,
                                                           size_t len) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    return as_result(
        ok_or_status(r->inner->rx_packed_from_side(byte_span(bytes, len), static_cast<RouterSideId>(side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_receive_from_side(SedsRouter* r, uint32_t side_id, const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->rx_from_side(*pkt, static_cast<RouterSideId>(side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packed_packet_to_queue_from_side(SedsRouter* r, uint32_t side_id,
                                                                      const uint8_t* bytes, size_t len) {
    if (r == nullptr || (len > 0 && bytes == nullptr)) {
        return bad_arg();
    }
    return as_result(ok_or_status(
        r->inner->rx_packed_queue_from_side(byte_span(bytes, len), static_cast<RouterSideId>(side_id))));
}

extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packet_to_queue_from_side(SedsRouter* r, uint32_t side_id,
                                                               const SedsPacketView* view) {
    if (r == nullptr || view == nullptr) {
        return bad_arg();
    }
    auto pkt = view_to_packet(*view);
    if (!pkt) {
        return invalid_type();
    }
    return as_result(ok_or_status(r->inner->rx_queue_from_side(std::move(*pkt), static_cast<RouterSideId>(side_id))));
}

/// Interrupt-safe RX enqueue of a packed frame: never takes the router state
/// lock; the frame is handled by the next queue processing call. Returns a
/// permission-denied status when this router has no ISR queue.
extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packed_packet_to_queue_isr(SedsRouter* r, const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr || len == 0) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->rx_packed_queue_isr(std::span<const uint8_t>(bytes, len))));
}

/// `seds_router_rx_packed_packet_to_queue_isr` with an explicit ingress side.
extern "C" SEDSNET_EXPORT SedsResult seds_router_rx_packed_packet_to_queue_from_side_isr(SedsRouter* r, uint32_t side_id,
                                                                          const uint8_t* bytes, size_t len) {
    if (r == nullptr || bytes == nullptr || len == 0) {
        return bad_arg();
    }
    return as_result(ok_or_status(r->inner->rx_packed_queue_from_side_isr(std::span<const uint8_t>(bytes, len),
                                                                          static_cast<RouterSideId>(side_id))));
}
