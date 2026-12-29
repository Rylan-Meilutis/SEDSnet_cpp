// Port of src/router/p2p_types.rs: P2P message/stream, address-assignment and
// E2E mode types. Complete (header-only).
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "router/common.hpp"
#include "router/rust_sizes.hpp"

namespace sedsnet::router {

/// Router-level E2E cryptography behavior (`RouterE2eEncryptionMode`).
enum class RouterE2eEncryptionMode {
    /// Do not use E2E cryptography. Data types marked `RequireOn` are rejected.
    Disabled,
    /// Use E2E cryptography only for data types that require it.
    RequiredOnly,
    /// Use E2E cryptography for required and preferred data types.
    Preferred,
    /// Require E2E cryptography for every non-control data type.
    ForceAll,
};

using NodeAddress = uint32_t;
using P2pPort = uint16_t;
using P2pStreamId = uint32_t;

/// First byte of a P2P message: format version 2 in bits 6..7. Bit 5 marks a
/// stream frame, whose flags occupy bits 0..4.
inline constexpr uint8_t P2P_MESSAGE_TAG = 0x80;
inline constexpr uint8_t P2P_MESSAGE_VERSION_MASK = 0xC0;
inline constexpr uint8_t P2P_MESSAGE_STREAM = 0x20;
inline constexpr uint8_t P2P_STREAM_FLAGS_MASK = 0x1F;
inline constexpr uint8_t P2P_STREAM_SYN = 0x01;
inline constexpr uint8_t P2P_STREAM_ACK = 0x02;
inline constexpr uint8_t P2P_STREAM_FIN = 0x04;
inline constexpr uint8_t P2P_STREAM_RST = 0x08;
inline constexpr uint8_t P2P_STREAM_DATA = 0x10;

/// `AddressAssignmentMode`: `Dynamic`, `Requested(NodeAddress)` or
/// `Static(NodeAddress)`.
struct AddressAssignmentMode {
    enum class Kind : uint8_t { Dynamic, Requested, Static };
    Kind kind = Kind::Dynamic;
    /// The payload of `Requested`/`Static` (0 for `Dynamic`).
    NodeAddress address = 0;

    static constexpr AddressAssignmentMode Dynamic() { return AddressAssignmentMode{Kind::Dynamic, 0}; }
    static constexpr AddressAssignmentMode Requested(NodeAddress a) { return AddressAssignmentMode{Kind::Requested, a}; }
    static constexpr AddressAssignmentMode Static(NodeAddress a) { return AddressAssignmentMode{Kind::Static, a}; }

    /// `mode_code`.
    constexpr uint8_t mode_code() const {
        switch (kind) {
            case Kind::Dynamic:
                return 0;
            case Kind::Requested:
                return 1;
            case Kind::Static:
                return 2;
        }
        return 0;
    }
    /// `requested_address`.
    constexpr NodeAddress requested_address() const { return kind == Kind::Dynamic ? 0 : address; }

    friend constexpr bool operator==(const AddressAssignmentMode& a, const AddressAssignmentMode& b) {
        return a.kind == b.kind && (a.kind == Kind::Dynamic || a.address == b.address);
    }
};

/// `AddressChangeReason`.
enum class AddressChangeReason {
    Configured,
    DynamicConflict,
    RequestedConflict,
    StaticConflict,
    HostnameConflict,
};

/// `AddressChange`.
struct AddressChange {
    SharedStr old_hostname;
    SharedStr new_hostname;
    NodeAddress old_address = 0;
    NodeAddress new_address = 0;
    AddressChangeReason reason = AddressChangeReason::Configured;

    friend bool operator==(const AddressChange&, const AddressChange&) = default;
};

/// `AddressBookEntry`.
struct AddressBookEntry {
    /// Rust `size_of::<AddressBookEntry>()`, charged by `peer_record`.
    static constexpr size_t RUST_SIZE = rust_size::ADDRESS_BOOK_ENTRY;
    SharedStr hostname;
    NodeAddress address = 0;
    NodeAddress requested_address = 0;
    AddressAssignmentMode mode;
    uint64_t birth_ms = 0;
    uint64_t owner_hash = 0;
    uint64_t last_seen_ms = 0;

    friend bool operator==(const AddressBookEntry&, const AddressBookEntry&) = default;
};

/// `PreparedAddressRecords`.
struct PreparedAddressRecords {
    std::unique_ptr<AddressBookEntry> peer;
    std::unique_ptr<AddressBookEntry> local;
};

/// `P2pMessage<'a>`: borrowed views, valid for the handler call.
struct P2pMessage {
    std::string_view source_hostname;
    NodeAddress source_address = 0;
    P2pPort source_port = 0;
    P2pPort destination_port = 0;
    std::span<const uint8_t> payload;
};

/// `P2pStreamEventKind`.
enum class P2pStreamEventKind {
    Accepted,
    Connected,
    Data,
    Closed,
    Reset,
};

/// `P2pStreamEvent<'a>`: borrowed views, valid for the handler call.
struct P2pStreamEvent {
    P2pStreamEventKind kind = P2pStreamEventKind::Accepted;
    P2pStreamId stream_id = 0;
    P2pStreamId peer_stream_id = 0;
    uint32_t sequence = 0;
    std::string_view peer_hostname;
    NodeAddress peer_address = 0;
    P2pPort local_port = 0;
    P2pPort peer_port = 0;
    std::span<const uint8_t> payload;
};

/// `P2pDecoded<'a>`.
struct P2pDecoded {
    std::string_view source_hostname;
    NodeAddress source_address = 0;
    P2pPort source_port = 0;
    P2pPort destination_port = 0;
    /// Stream flags when the message is a stream frame.
    std::optional<uint8_t> stream_flags;
    std::span<const uint8_t> payload;
};

/// `P2pStreamDecoded<'a>`.
struct P2pStreamDecoded {
    uint8_t flags = 0;
    P2pStreamId source_stream_id = 0;
    P2pStreamId destination_stream_id = 0;
    uint32_t sequence = 0;
    std::span<const uint8_t> payload;
};

/// `AddressChangeHandler` (`Arc<dyn Fn(AddressChange) -> TelemetryResult<()>>`).
struct AddressChangeHandler {
    ArcFn<Result<void>(AddressChange)> handler;
};

/// `P2pPortHandler`.
struct P2pPortHandler {
    ArcFn<Result<void>(P2pMessage)> handler;
};

/// `P2pStreamHandler`.
struct P2pStreamHandler {
    ArcFn<Result<void>(P2pStreamEvent)> handler;
};

/// `P2pStreamSession`. Upstream statically asserts that adding
/// `peer_address_bound` did not grow the Rust layout (padding absorbs it);
/// `rust_size::P2P_STREAM_SESSION` is that size.
struct P2pStreamSession {
    SharedStr peer_hostname;
    NodeAddress peer_address = 0;
    P2pPort local_port = 0;
    P2pPort peer_port = 0;
    P2pStreamId peer_stream_id = 0;
    uint32_t next_sequence = 0;
    bool connected = false;
    // A topology compact routing identity is not an assigned source address.
    bool peer_address_bound = false;
};

/// `PendingP2pStreamEvent`.
struct PendingP2pStreamEvent {
    std::vector<P2pStreamHandler> handlers;
    P2pStreamEventKind kind = P2pStreamEventKind::Accepted;
    P2pStreamId stream_id = 0;
    P2pStreamId peer_stream_id = 0;
    SharedStr peer_hostname;
    NodeAddress peer_address = 0;
    P2pPort local_port = 0;
    P2pPort peer_port = 0;
};

}  // namespace sedsnet::router
