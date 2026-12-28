// Port of the types of src/router/targeted_packet.rs: caller-owned packets
// with a frozen logical recipient contract. Bodies are in
// router/targeted_packet.cpp.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "packet.hpp"
#include "router/common.hpp"

namespace sedsnet::router {

/// Maximum recipient count accepted by `Router::prepare_targeted_packet`
/// (`MAX_PREPARED_TARGET_RECIPIENTS`).
inline constexpr size_t MAX_PREPARED_TARGET_RECIPIENTS = UINT16_MAX;

/// A retained logical hostname and its existing wire-target symbol
/// (`FrozenRecipient`).
class FrozenRecipient {
public:
    /// Not upstream: `SharedSlice<T>` storage default-constructs its elements
    /// before copying them in.
    FrozenRecipient() = default;
    FrozenRecipient(SharedStr hostname, uint64_t wire_target_symbol, std::optional<uint32_t> assigned_address,
                    std::optional<uint64_t> birth_ms, std::optional<uint64_t> owner_hash)
        : hostname_(std::move(hostname)),
          wire_target_symbol_(wire_target_symbol),
          assigned_address_(assigned_address),
          birth_ms_(birth_ms),
          owner_hash_(owner_hash) {}

    // ---- router/targeted_packet.rs ----
    std::string_view hostname() const;
    uint64_t wire_target_symbol() const;
    std::optional<uint32_t> assigned_address() const;
    std::optional<uint64_t> birth_ms() const;
    std::optional<uint64_t> owner_hash() const;

    friend bool operator==(const FrozenRecipient&, const FrozenRecipient&) = default;

private:
    SharedStr hostname_;
    uint64_t wire_target_symbol_ = 0;
    std::optional<uint32_t> assigned_address_;
    std::optional<uint64_t> birth_ms_;
    std::optional<uint64_t> owner_hash_;
};

/// Caller-owned, unadmitted packet with immutable logical recipient metadata
/// (`FrozenTargetPacket`).
class FrozenTargetPacket {
public:
    FrozenTargetPacket(Packet packet, SharedSlice<FrozenRecipient> recipients)
        : packet_(std::move(packet)), recipients_(std::move(recipients)) {}

    // ---- router/targeted_packet.rs ----
    const Packet& packet() const;
    std::span<const FrozenRecipient> recipients() const;
    std::pair<Packet, SharedSlice<FrozenRecipient>> into_parts() &&;
    Packet into_packet() &&;

private:
    Packet packet_;
    SharedSlice<FrozenRecipient> recipients_;
};

/// Preparation refusal (`PrepareTargetedPacketErrorKind`); every refusal
/// retains the original, unmodified packet.
enum class PrepareTargetedPacketErrorKind {
    /// Empty cohort or empty/noncanonical name (including numeric aliases).
    InvalidRecipients,
    /// The preparation-only recipient bound or allocation-size bound was exceeded.
    TooManyRecipients,
    /// A requested name or wire symbol was repeated.
    DuplicateRecipient,
    /// No retained address-book/topology evidence names this recipient.
    UnknownRecipient,
    /// Different retained names collide in the wire-target namespace.
    AmbiguousRecipient,
    /// Existing frozen contract differs; it is never replaced, widened or narrowed.
    ConflictingContract,
    /// Unknown schema, malformed payload/endpoints, or unavailable payload storage.
    InvalidPacket,
    /// Router role does not permit application-origin packets, or type is internal.
    OriginNotAllowed,
    /// A fallible temporary-vector reservation failed.
    Capacity,
};

/// Typed refusal retaining ownership of the exact original packet
/// (`PrepareTargetedPacketError`).
class PrepareTargetedPacketError {
public:
    PrepareTargetedPacketError(PrepareTargetedPacketErrorKind kind, Packet packet)
        : kind_(kind), packet_(std::move(packet)) {}

    // ---- router/targeted_packet.rs ----
    PrepareTargetedPacketErrorKind reason() const;
    Packet into_packet() &&;

private:
    PrepareTargetedPacketErrorKind kind_;
    Packet packet_;
};

}  // namespace sedsnet::router
