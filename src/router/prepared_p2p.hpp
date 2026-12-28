// Port of the types of src/router/prepared_p2p.rs (std only): caller-owned
// preparation of P2P stream frames. Bodies are in router/prepared_p2p.cpp.
#pragma once

#if SEDSNET_FEATURE_STD

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

#include "message_meta.hpp"
#include "router/common.hpp"
#include "router/p2p_types.hpp"
#include "router/queue_items.hpp"

namespace sedsnet::router {

/// `P2pTarget<'a>`: `Hostname(&str)` or `Address(NodeAddress)`.
struct P2pTarget {
    std::variant<std::string_view, NodeAddress> v;
    static P2pTarget Hostname(std::string_view h) { return P2pTarget{decltype(v)(std::in_place_index<0>, h)}; }
    static P2pTarget Address(NodeAddress a) { return P2pTarget{decltype(v)(std::in_place_index<1>, a)}; }
};

/// `P2pStreamOperation<'a>`: `Data(&[u8])`, `Close` or `Reset`.
struct P2pStreamOperation {
    enum class Kind : uint8_t { Data, Close, Reset };
    Kind kind = Kind::Close;
    std::span<const uint8_t> data;
    static P2pStreamOperation Data(std::span<const uint8_t> d) { return P2pStreamOperation{Kind::Data, d}; }
    static P2pStreamOperation Close() { return P2pStreamOperation{Kind::Close, {}}; }
    static P2pStreamOperation Reset() { return P2pStreamOperation{Kind::Reset, {}}; }
};

/// `TryP2pError`.
enum class TryP2pError {
    Busy,
    Stale,
    Capacity,
    AlreadyAdmitted,
};

/// `P2pAdmission`.
struct P2pAdmission {
    P2pStreamId stream_id = 0;
    uint32_t sequence = 0;
    uint8_t frames_queued = 0;
    friend bool operator==(const P2pAdmission&, const P2pAdmission&) = default;
};

/// `Action`: `Open(Option<P2pStreamSession>)` or `Control { flags,
/// expected_sequence }`.
struct Action {
    struct Open {
        std::optional<P2pStreamSession> session;
    };
    struct Control {
        uint8_t flags = 0;
        uint32_t expected_sequence = 0;
    };
    std::variant<Open, Control> v;
};

/// Opaque caller-owned preparation (`PreparedP2p<'a>`; borrows `router`). No
/// protocol state is affected until successful admission.
struct PreparedP2p {
    const Router* router = nullptr;
    AddressBookEntry local;
    AddressBookEntry peer;
    MessageMeta meta;
    uint64_t revision = 0;
    P2pStreamId stream_id = 0;
    uint32_t sequence = 0;
    Action action;
    std::array<std::optional<RouterItem>, 2> frames{};
    std::array<size_t, 2> costs{};
    size_t count = 0;
    bool local_delivery = false;
    bool admitted = false;
    // Delay removed-session deallocation until caller drops outside its guard.
    std::optional<P2pStreamSession> retired;
};

}  // namespace sedsnet::router

#endif  // SEDSNET_FEATURE_STD
