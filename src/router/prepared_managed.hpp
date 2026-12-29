// Port of the types of src/router/prepared_managed.rs (std only): caller-
// owned preparation of managed-variable batches. Bodies are in
// router/prepared_managed.cpp.
#pragma once

#if SEDSNET_FEATURE_STD

#include "small_map.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "../config.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "router/common.hpp"

namespace sedsnet::router {

struct ManagedVariableCacheEntry;

/// `ManagedBatchPreparationLimits`.
struct ManagedBatchPreparationLimits {
    size_t max_batch_packets = 0;
    size_t max_snapshot_types = 0;
    size_t max_snapshot_entries = 0;
    size_t max_original_payload_bytes = 0;
    size_t max_snapshot_logical_bytes = 0;
};

/// `TryManagedBatchError`.
enum class TryManagedBatchError {
    CoreBusy,
    SchemaBusy,
    BlockedPendingReliableType,
    Capacity,
    RegistrationChanged,
    CacheSnapshotChanged,
    SchemaChanged,
    OriginalValueObsolete,
    AlreadyAdmitted,
    WrongRouter,
    OriginNotAllowed,
    EpochExhausted,
    EmptyBatch,
    DuplicateType,
    PreparationLimit,
    InvalidPacket,
};

/// `PrepareManagedBatchFailure`.
struct PrepareManagedBatchFailure {
    TryManagedBatchError error = TryManagedBatchError::InvalidPacket;
    std::vector<Packet> originals;
};

/// `ManagedBatchAccepted`.
struct ManagedBatchAccepted {
    size_t queued_packets = 0;
    friend bool operator==(const ManagedBatchAccepted&, const ManagedBatchAccepted&) = default;
};

/// `ManagedItem`.
struct ManagedItem {
    std::optional<Packet> packet;
    MessageMeta meta;
    std::vector<config::OwnedEndpointDefinition> endpoints;
    uint32_t sender_address = 0;
    size_t cost = 0;
    uint8_t priority = 0;
    bool untracked_disposable = false;
};

/// `PreparedManagedBatch<'a>`: borrows `router`.
struct PreparedManagedBatch {
    const Router* router = nullptr;
    std::vector<ManagedItem> items;
    std::vector<size_t> costs;
    size_t total_cost = 0;
    ManagedBatchPreparationLimits limits;
    uint64_t age_anchor_ms = 0;
    uint64_t registration_epoch = 0;
    uint64_t cache_epoch = 0;
    // After success these hold OLD live maps, never dropped during commit.
    OrdSet<uint32_t> replacement_types;
    OrdMap<uint32_t, Box<ManagedVariableCacheEntry>> replacement_latest;
    bool adds_registration = false;
    bool admitted = false;

    // ---- router/prepared_managed.rs ----
    std::optional<std::vector<Packet>> into_packets() &&;
};

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
