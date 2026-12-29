// Port of src/router/p2p.rs: P2P message and stream encoding, decoding and
// dispatch.
#include "small_map.hpp"
#include <cstdlib>
#include "platform.hpp"

#include "router.hpp"

namespace sedsnet::router {

namespace {

using side_transport::read_uleb128_local;
using side_transport::write_uleb128_local;

// `st.local_services.as_ref().expect("local services enabled")`.
LocalServicesState& services_of(RouterInner& st) {
    if (!st.local_services) SEDSNET_PANIC("local services enabled");  // expect("local services enabled")
    return *st.local_services;
}

template <class T>
std::vector<T> handlers_for(const OrdMap<P2pPort, std::vector<T>>& map, P2pPort port) {
    auto it = map.find(port);
    return it == map.end() ? std::vector<T>{} : it->second;
}

}  // namespace

/// P2P message (format version 2):
/// `tag | ULEB dst port | ULEB src port | src address u32 LE |
/// ULEB hostname length | hostname | body`. The body runs to the end of the
/// packet payload. `stream_section` (from `encode_p2p_stream_payload`) makes
/// it a stream frame: its flags byte joins the tag and its fields follow the
/// hostname.
Result<SharedBytes> Router::encode_p2p_message(std::string_view src_hostname, NodeAddress src_address,
                                                P2pPort src_port, P2pPort dst_port,
                                                std::span<const uint8_t> payload, bool stream_section) {
    uint8_t tag = P2P_MESSAGE_TAG;
    std::span<const uint8_t> body = payload;
    if (stream_section) {
        if (payload.empty()) return Err(TelemetryError::Pack("p2p stream frame empty"));
        const uint8_t flags = payload[0];
        if ((flags & static_cast<uint8_t>(~P2P_STREAM_FLAGS_MASK)) != 0) {
            return Err(TelemetryError::Pack("p2p stream flags"));
        }
        tag = static_cast<uint8_t>(P2P_MESSAGE_TAG | P2P_MESSAGE_STREAM | flags);
        body = payload.subspan(1);
    }
    std::vector<uint8_t> out;
    out.reserve(sat_add(sat_add(14, src_hostname.size()), body.size()));
    out.push_back(tag);
    write_uleb128_local(uint64_t{dst_port}, out);
    write_uleb128_local(uint64_t{src_port}, out);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(src_address >> (8 * i)));
    write_uleb128_local(static_cast<uint64_t>(src_hostname.size()), out);
    out.insert(out.end(), src_hostname.begin(), src_hostname.end());
    out.insert(out.end(), body.begin(), body.end());
    return shared_bytes::convert<SharedBytes>(std::move(out));
}

#if SEDSNET_TEST_HOOKS
/// A plain (non-stream) P2P message (`#[cfg(test)]` upstream).
Result<SharedBytes> Router::encode_p2p_payload(std::string_view src_hostname, NodeAddress src_address,
                                                P2pPort src_port, P2pPort dst_port,
                                                std::span<const uint8_t> payload) {
    return encode_p2p_message(src_hostname, src_address, src_port, dst_port, payload, false);
}
#endif

#if (SEDSNET_TEST || SEDSNET_FEATURE_STD)
/// A P2P stream frame carrying `section` from `encode_p2p_stream_payload`.
Result<SharedBytes> Router::encode_p2p_stream_message(std::string_view src_hostname, NodeAddress src_address,
                                                       P2pPort src_port, P2pPort dst_port,
                                                       std::span<const uint8_t> section) {
    return encode_p2p_message(src_hostname, src_address, src_port, dst_port, section, true);
}
#endif

Result<P2pDecoded> Router::decode_p2p_payload(std::span<const uint8_t> payload) {
    const TelemetryError SHORT = TelemetryError::Unpack("p2p frame short");
    if (payload.empty()) return Err(SHORT);
    const uint8_t tag = payload[0];
    if ((tag & P2P_MESSAGE_VERSION_MASK) != P2P_MESSAGE_TAG) {
        return Err(TelemetryError::Unpack("p2p frame version"));
    }
    std::optional<uint8_t> stream_flags;
    if ((tag & P2P_MESSAGE_STREAM) != 0) {
        stream_flags = static_cast<uint8_t>(tag & P2P_STREAM_FLAGS_MASK);
    } else if ((tag & P2P_STREAM_FLAGS_MASK) != 0) {
        return Err(TelemetryError::Unpack("p2p frame version"));
    }
    size_t off = 1;
    auto port = [&](size_t& o) -> Result<P2pPort> {
        auto v = read_uleb128_local(payload, o);
        if (v.is_err()) return Err(SHORT);
        if (v.value() > UINT16_MAX) return Err(TelemetryError::Unpack("p2p port"));
        return static_cast<P2pPort>(v.value());
    };
    SEDS_TRY_ASSIGN(const P2pPort destination_port, port(off));
    SEDS_TRY_ASSIGN(const P2pPort source_port, port(off));
    if (off > payload.size() || payload.size() - off < 4) return Err(SHORT);
    const NodeAddress source_address = static_cast<uint32_t>(payload[off]) |
                                       (static_cast<uint32_t>(payload[off + 1]) << 8) |
                                       (static_cast<uint32_t>(payload[off + 2]) << 16) |
                                       (static_cast<uint32_t>(payload[off + 3]) << 24);
    off += 4;
    auto host_len_raw = read_uleb128_local(payload, off);
    if (host_len_raw.is_err()) return Err(SHORT);
    if (host_len_raw.value() > SIZE_MAX) return Err(TelemetryError::Unpack("p2p frame length"));
    const size_t host_len = static_cast<size_t>(host_len_raw.value());
    if (host_len > SIZE_MAX - off || off + host_len > payload.size()) {
        return Err(TelemetryError::Unpack("p2p frame length"));
    }
    const size_t host_end = off + host_len;
    const auto host = payload.subspan(off, host_len);
    if (!packet::detail::utf8_valid(host)) return Err(TelemetryError::Unpack("p2p hostname utf8"));
    P2pDecoded out;
    out.source_hostname = std::string_view(reinterpret_cast<const char*>(host.data()), host.size());
    out.source_address = source_address;
    out.source_port = source_port;
    out.destination_port = destination_port;
    out.stream_flags = stream_flags;
    out.payload = payload.subspan(host_end);
    return out;
}

/// The stream section a P2P stream frame carries:
/// `flags | ULEB src stream id | ULEB dst stream id | ULEB sequence | body`.
/// `encode_p2p_stream_message` moves `flags` into the message tag; the body
/// runs to the end of the packet payload.
Result<SharedBytes> Router::encode_p2p_stream_payload(uint8_t flags, P2pStreamId source_stream_id,
                                                       P2pStreamId destination_stream_id, uint32_t sequence,
                                                       std::span<const uint8_t> payload) {
    if ((flags & static_cast<uint8_t>(~P2P_STREAM_FLAGS_MASK)) != 0) {
        return Err(TelemetryError::Pack("p2p stream flags"));
    }
    std::vector<uint8_t> out;
    out.reserve(sat_add(16, payload.size()));
    out.push_back(flags);
    write_uleb128_local(uint64_t{source_stream_id}, out);
    write_uleb128_local(uint64_t{destination_stream_id}, out);
    write_uleb128_local(uint64_t{sequence}, out);
    out.insert(out.end(), payload.begin(), payload.end());
    return shared_bytes::convert<SharedBytes>(std::move(out));
}

Result<std::optional<P2pStreamDecoded>> Router::decode_p2p_stream_payload(const P2pDecoded& message) {
    if (!message.stream_flags.has_value()) return std::optional<P2pStreamDecoded>{};
    const uint8_t flags = *message.stream_flags;
    const auto payload = message.payload;
    size_t off = 0;
    auto field = [&]() -> Result<uint32_t> {
        auto v = read_uleb128_local(payload, off);
        if (v.is_err()) return Err(TelemetryError::Unpack("p2p stream frame short"));
        if (v.value() > UINT32_MAX) return Err(TelemetryError::Unpack("p2p stream frame field"));
        return static_cast<uint32_t>(v.value());
    };
    SEDS_TRY_ASSIGN(const uint32_t source_stream_id, field());
    SEDS_TRY_ASSIGN(const uint32_t destination_stream_id, field());
    SEDS_TRY_ASSIGN(const uint32_t sequence, field());
    P2pStreamDecoded out;
    out.flags = flags;
    out.source_stream_id = source_stream_id;
    out.destination_stream_id = destination_stream_id;
    out.sequence = sequence;
    out.payload = payload.subspan(off);
    return std::optional<P2pStreamDecoded>(out);
}

P2pStreamId Router::allocate_p2p_stream_id_locked(RouterInner& st) {
#if SEDSNET_FEATURE_STD
    st.invalidate_prepared_p2p();
#endif
    for (uint32_t i = 0; i < UINT32_MAX; ++i) {
        LocalServicesState& services = services_of(st);
        const P2pStreamId id = std::max<P2pStreamId>(services.next_p2p_stream_id, 1);
        services.next_p2p_stream_id = std::max<P2pStreamId>(services.next_p2p_stream_id + 1, 1);
        if (services.p2p_stream_sessions.count(id) == 0) return id;
    }
    return 0;
}

Result<void> Router::dispatch_p2p_packet(const Packet& pkt) const {
    if (pkt.data_type() != DataType::P2P_MESSAGE) return Ok();
    SEDS_TRY_ASSIGN(const P2pDecoded decoded, decode_p2p_payload(pkt.payload()));
    SEDS_TRY_ASSIGN(const std::optional<P2pStreamDecoded> stream, decode_p2p_stream_payload(decoded));
    if (stream.has_value()) {
        // Routing attribution consistency only, never authentication. A
        // compact alias must resolve through the existing unique matcher.
        if (!sender_matches_hostname(pkt.sender(), decoded.source_hostname)) return Ok();
        return dispatch_p2p_stream_frame(decoded, *stream);
    }
    std::vector<P2pPortHandler> handlers;
    {
        auto st = state.lock();
        handlers = handlers_for(services_of(*st).p2p_port_handlers, decoded.destination_port);
    }
    for (const auto& handler : handlers) {
        SEDS_TRY(handler.handler(P2pMessage{decoded.source_hostname, decoded.source_address, decoded.source_port,
                                            decoded.destination_port, decoded.payload}));
    }
    return Ok();
}

// Caller owns core. Missing assigned-address metadata is provisional only
// when the retained, collision-aware topology positively identifies it.
std::optional<bool> Router::p2p_target_address_bound_locked(const RouterInner& st, const AddressBookEntry& peer) {
    auto it = st.address_book.find(peer.hostname.view());
    if (it != st.address_book.end()) {
        if (*it->second == peer) return true;
        return std::nullopt;
    }
    const NodeAddress compact = packet::sender_address_u32(peer.hostname.view());
    if (peer.address == compact && hostname_for_address_borrowed_locked(st, compact) == peer.hostname.view()) {
        return false;
    }
    return std::nullopt;
}

bool Router::p2p_session_tuple_matches(const RouterInner& st, const P2pStreamSession& session,
                                       const P2pDecoded& message) {
    bool address_matches = false;
    if (session.peer_address_bound) {
        address_matches = session.peer_address == message.source_address;
    } else {
        // A newly learned assigned address constrains even the first
        // handshake. Address zero remains an ordinary declared address.
        auto it = st.address_book.find(session.peer_hostname.view());
        address_matches = it == st.address_book.end() || it->second->address == message.source_address;
    }
    return session.peer_hostname.view() == message.source_hostname && address_matches &&
           session.peer_port == message.source_port && session.local_port == message.destination_port;
}

Result<void> Router::dispatch_p2p_stream_frame(const P2pDecoded& msg, const P2pStreamDecoded& frame) const {
    std::vector<PendingP2pStreamEvent> events;
    struct Reply {
        AddressBookEntry dst;
        P2pPort dst_port;
        P2pPort src_port;
        SharedBytes payload;
    };
    std::optional<Reply> reply;
    {
        auto st = state.lock();
        auto find_session = [&]() -> std::optional<P2pStreamId> {
            for (const auto& [id, session] : services_of(*st).p2p_stream_sessions) {
                if (session.peer_stream_id == frame.source_stream_id &&
                    session.local_port == msg.destination_port && session.peer_port == msg.source_port &&
                    session.peer_address == msg.source_address &&
                    session.peer_hostname.view() == msg.source_hostname) {
                    return id;
                }
            }
            return std::nullopt;
        };
        if ((frame.flags & P2P_STREAM_SYN) != 0 && (frame.flags & P2P_STREAM_ACK) == 0) {
            SharedStr peer_hostname(msg.source_hostname);
            const std::optional<P2pStreamId> existing_id = find_session();
            P2pStreamId local_id = 0;
            if (existing_id.has_value()) {
                local_id = *existing_id;
            } else {
                local_id = allocate_p2p_stream_id_locked(*st);
                if (local_id == 0) return Err(TelemetryError::Io("p2p stream id exhausted"));
                services_of(*st).p2p_stream_sessions.insert_or_assign(
                    local_id, P2pStreamSession{peer_hostname, msg.source_address, msg.destination_port,
                                               msg.source_port, frame.source_stream_id, 1, true, true});
                auto handlers = handlers_for(services_of(*st).p2p_stream_handlers, msg.destination_port);
                events.push_back(PendingP2pStreamEvent{std::move(handlers), P2pStreamEventKind::Accepted, local_id,
                                                       frame.source_stream_id, peer_hostname, msg.source_address,
                                                       msg.destination_port, msg.source_port});
            }
            // `unwrap_or` evaluates its default eagerly (two clock reads).
            AddressBookEntry fallback;
            fallback.hostname = peer_hostname;
            fallback.address = msg.source_address;
            fallback.requested_address = msg.source_address;
            fallback.mode = AddressAssignmentMode::Dynamic();
            fallback.birth_ms = clock->now_ms();
            fallback.owner_hash = sender_hash(msg.source_hostname);
            fallback.last_seen_ms = clock->now_ms();
            auto known = st->address_book.find(msg.source_hostname);
            AddressBookEntry dst = known != st->address_book.end() ? *known->second : std::move(fallback);
            SEDS_TRY_ASSIGN(SharedBytes payload,
                            encode_p2p_stream_payload(P2P_STREAM_SYN | P2P_STREAM_ACK, local_id,
                                                      frame.source_stream_id, 0, {}));
            reply = Reply{std::move(dst), msg.source_port, msg.destination_port, std::move(payload)};
        } else if ((frame.flags & P2P_STREAM_SYN) != 0 && (frame.flags & P2P_STREAM_ACK) != 0) {
            bool bound = false;
            if (frame.source_stream_id != 0) {
                const auto& sessions = services_of(*st).p2p_stream_sessions;
                auto it = sessions.find(frame.destination_stream_id);
                bound = it != sessions.end() && p2p_session_tuple_matches(*st, it->second, msg) &&
                        (it->second.peer_stream_id == 0 || it->second.peer_stream_id == frame.source_stream_id);
            }
            if (!bound) return Ok();
#if SEDSNET_FEATURE_STD
            st->invalidate_prepared_p2p();
#endif
            auto& sessions = services_of(*st).p2p_stream_sessions;
            auto it = sessions.find(frame.destination_stream_id);
            if (it != sessions.end()) {
                P2pStreamSession& session = it->second;
                session.peer_address = msg.source_address;
                session.peer_address_bound = true;
                session.peer_stream_id = frame.source_stream_id;
                session.connected = true;
                SharedStr peer_hostname = session.peer_hostname;
                const NodeAddress peer_address = session.peer_address;
                const P2pPort local_port = session.local_port;
                const P2pPort peer_port = session.peer_port;
                auto handlers = handlers_for(services_of(*st).p2p_stream_handlers, local_port);
                events.push_back(PendingP2pStreamEvent{std::move(handlers), P2pStreamEventKind::Connected,
                                                       frame.destination_stream_id, frame.source_stream_id,
                                                       std::move(peer_hostname), peer_address, local_port,
                                                       peer_port});
            }
        } else if ((frame.flags & (P2P_STREAM_FIN | P2P_STREAM_RST | P2P_STREAM_DATA)) != 0) {
            P2pStreamEventKind kind = P2pStreamEventKind::Data;
            if ((frame.flags & P2P_STREAM_RST) != 0) {
                kind = P2pStreamEventKind::Reset;
            } else if ((frame.flags & P2P_STREAM_FIN) != 0) {
                kind = P2pStreamEventKind::Closed;
            }
            std::optional<P2pStreamId> session_id;
            if (frame.destination_stream_id != 0) {
                session_id = frame.destination_stream_id;
            } else {
                session_id = find_session();
            }
            if (session_id.has_value()) {
                {
                    const auto& sessions = services_of(*st).p2p_stream_sessions;
                    auto it = sessions.find(*session_id);
                    const bool bound =
                        it != sessions.end() && p2p_session_tuple_matches(*st, it->second, msg) &&
                        (it->second.peer_stream_id == 0 || it->second.peer_stream_id == frame.source_stream_id);
                    if (!bound) return Ok();
                }
                // A peer-ID0 session may receive legitimate early DATA or
                // control from its bound tuple; never learn/rebind from it.
#if SEDSNET_FEATURE_STD
                st->invalidate_prepared_p2p();
#endif
                const auto& services = services_of(*st);
                auto it = services.p2p_stream_sessions.find(*session_id);
                if (it == services.p2p_stream_sessions.end()) SEDSNET_PANIC("validated session");  // expect("validated session")
                const P2pStreamSession& session = it->second;
                auto handlers = handlers_for(services.p2p_stream_handlers, session.local_port);
                events.push_back(PendingP2pStreamEvent{
                    std::move(handlers), kind, *session_id, frame.source_stream_id, session.peer_hostname,
                    session.peer_address_bound ? session.peer_address : msg.source_address, session.local_port,
                    session.peer_port});
                if (kind == P2pStreamEventKind::Closed || kind == P2pStreamEventKind::Reset) {
                    services_of(*st).p2p_stream_sessions.erase(*session_id);
                }
            }
        }
    }
    if (reply.has_value()) {
        SEDS_TRY(send_p2p_stream_to_entry(std::move(reply->dst), reply->dst_port, reply->src_port,
                                          reply->payload.span()));
    }
    for (const auto& pending : events) {
        for (const auto& handler : pending.handlers) {
            SEDS_TRY(handler.handler(P2pStreamEvent{pending.kind, pending.stream_id, pending.peer_stream_id,
                                                    frame.sequence, pending.peer_hostname.view(),
                                                    pending.peer_address, pending.local_port, pending.peer_port,
                                                    frame.payload}));
        }
    }
    return Ok();
}

}  // namespace sedsnet::router
