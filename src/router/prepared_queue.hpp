// Port of the types of src/router/prepared_queue.rs (std only): caller-owned
// preparation of queued packets. Bodies are in router/prepared_queue.cpp
// (and the `impl RouterInner` accounting in
// router/prepared_queue/accounting.cpp).
#pragma once

#if SEDSNET_FEATURE_STD

#include <cstdint>
#include <optional>

#include "message_meta.hpp"
#include "packet.hpp"
#include "router/common.hpp"

namespace sedsnet::router {

/// `PrepareQueuedPacketFailure`.
struct PrepareQueuedPacketFailure {
    TelemetryError error = TelemetryError::BadArg();
    Packet packet;
};

/// `TryPendingTypeError`.
enum class TryPendingTypeError {
    CoreBusy,
};

/// `TryQueuedPacketError`.
enum class TryQueuedPacketError {
    CoreBusy,
    SchemaBusy,
    BlockedPendingReliableType,
    Capacity,
    StalePreparation,
    AlreadyAdmitted,
    OriginNotAllowed,
};

/// `PreparedQueuedPacket<'a>` (borrows `router`). Unadmitted packets remain
/// caller-owned, including after every refusal.
struct PreparedQueuedPacket {
    const Router* router = nullptr;
    std::optional<Packet> packet;
    MessageMeta meta;
    DataType ty;
    uint8_t priority = 0;
    size_t cost = 0;
    bool untracked_disposable = false;

    // ---- router/prepared_queue.rs ----
    std::optional<Packet> into_packet() &&;
};

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
