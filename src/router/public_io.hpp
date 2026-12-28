// Member-template bodies of src/router/public_io.rs (`Router::log_dispatch`,
// `log`, `log_queue`, `log_ts`, `log_queue_ts`), included at the end of
// router.hpp so every caller sees them. `log_raw_with_origin` is explicitly
// instantiated in router/logging.cpp for every `LeBytes` type.
#pragma once

#include "memory_admission.hpp"

namespace sedsnet::router {

// Keep one encoder/dispatch closure per representation, rather than four
// copies for direct/queued and implicit/explicit timestamp entry points.
// Queued producers never perform discovery work on their small stacks.
template <class T>
Result<void> Router::log_dispatch(DataType ty, std::span<const T> data, std::optional<uint64_t> timestamp,
                                  bool queued) const {
    SEDS_TRY(ensure_application_origin_allowed());
    if (!queued) {
        SEDS_TRY(memory_admission::allow_drain(poll_discovery()));
        queued = side_tx_active();
    }
    uint64_t stamp = 0;
    uint16_t epoch = 0;
    if (timestamp.has_value()) {
        stamp = *timestamp;
        epoch = packet_epoch();
    } else {
        std::tie(stamp, epoch) = packet_stamp();
    }
    // A logged packet is this router's own: only its type decides, so every
    // application packet gets the next origin here.
    auto origin = [&]() { return logged_origin(ty); };
    auto send = [&](Packet pkt) -> Result<void> {
        RouterTxItem item = RouterTxItem::Broadcast{RouterItem::from_packet(std::move(pkt).with_time_epoch(epoch))};
        if (queued) {
            return tx_queue_item(std::move(item));
        }
        return tx_item(std::move(item));
    };
    return log_raw_with_origin<T>(sender_arc(), ty, data, stamp, origin, send);
}

template <class T>
Result<void> Router::log(DataType ty, std::span<const T> data) const {
    return log_dispatch<T>(ty, data, std::nullopt, false);
}

template <class T>
Result<void> Router::log_queue(DataType ty, std::span<const T> data) const {
    return log_dispatch<T>(ty, data, std::nullopt, true);
}

template <class T>
Result<void> Router::log_ts(DataType ty, uint64_t timestamp, std::span<const T> data) const {
    return log_dispatch<T>(ty, data, timestamp, false);
}

template <class T>
Result<void> Router::log_queue_ts(DataType ty, uint64_t timestamp, std::span<const T> data) const {
    return log_dispatch<T>(ty, data, timestamp, true);
}

}  // namespace sedsnet::router
