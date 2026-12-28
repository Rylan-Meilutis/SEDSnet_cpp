// Port of src/wire_format/envelope.rs: routing envelope decode and the
// schema-derived envelope memo.
#include <array>
#include <atomic>

#include "wire_format.hpp"

namespace sedsnet::wire_format {

namespace {

/// `envelope_memo`: schema-derived envelope parts keyed by the exact static
/// header bytes, valid for one schema generation.
namespace envelope_memo {
constexpr size_t KEY_BYTES = 40;
constexpr size_t SLOTS = 2;

struct Entry {
    uint32_t generation = 0;
    uint8_t len = 0;
    std::array<uint8_t, KEY_BYTES> key{};
    StaticEnvelope derived;
};

struct Memo {
    std::array<std::optional<Entry>, SLOTS> slots;
    size_t next = 0;

    std::optional<StaticEnvelope> lookup(std::span<const uint8_t> key, uint32_t generation) const {
        for (const auto& slot : slots) {
            if (slot && slot->generation == generation && slot->len == key.size() &&
                std::equal(key.begin(), key.end(), slot->key.begin())) {
                return slot->derived;
            }
        }
        return std::nullopt;
    }
    void store(std::span<const uint8_t> key, const StaticEnvelope& derived, uint32_t generation) {
        if (key.size() > KEY_BYTES) return;
        Entry entry;
        entry.generation = generation;
        entry.len = static_cast<uint8_t>(key.size());
        std::copy(key.begin(), key.end(), entry.key.begin());
        entry.derived = derived;
        slots[next] = std::move(entry);
        next = (next + 1) % SLOTS;
    }
};

#if SEDSNET_FEATURE_STD
thread_local Memo t_memo;
thread_local bool t_busy = false;

std::optional<StaticEnvelope> lookup(std::span<const uint8_t> key, uint32_t generation) {
    if (t_busy) return std::nullopt;
    return t_memo.lookup(key, generation);
}
void store(std::span<const uint8_t> key, const StaticEnvelope& derived, uint32_t generation) {
    if (t_busy) return;
    t_busy = true;
    t_memo.store(key, derived, generation);
    t_busy = false;
}
#else
// One shared memo behind a try-lock; a busy memo means a plain parse.
std::atomic<bool> g_busy{false};
Memo* g_memo = nullptr;

template <class F>
bool with(F&& f) {
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
        return false;
    }
    if (g_memo == nullptr) g_memo = new Memo();
    f(*g_memo);
    g_busy.store(false, std::memory_order_release);
    return true;
}
std::optional<StaticEnvelope> lookup(std::span<const uint8_t> key, uint32_t generation) {
    std::optional<StaticEnvelope> out;
    with([&](Memo& m) { out = m.lookup(key, generation); });
    return out;
}
void store(std::span<const uint8_t> key, const StaticEnvelope& derived, uint32_t generation) {
    with([&](Memo& m) { m.store(key, derived, generation); });
}
#endif
}  // namespace envelope_memo

std::optional<uint64_t> packet_id_with_payload_at(std::span<const uint8_t> buf, const RoutingFrameInfo& frame) {
    auto data = admitted_data(buf);
    if (data.is_err() || data.value().empty()) return std::nullopt;
    std::span<const uint8_t> d = data.value();
    if ((d[0] & FLAGS_SIZED_PAYLOAD) != 0) return std::nullopt;
    if (frame.payload_offset > d.size()) return std::nullopt;
    std::span<const uint8_t> payload = d.subspan(frame.payload_offset);
    return packet_identity_hash(frame.envelope, frame.nonce, payload.size(), payload);
}

}  // namespace

std::optional<StaticEnvelope> envelope_memo_lookup(std::span<const uint8_t> key, uint32_t generation) {
    return envelope_memo::lookup(key, generation);
}

EndpointList RoutingEnvelope::endpoints() const {
    EndpointList list;
    for_each_endpoint([&](DataEndpoint ep) { list.push(ep); });
    return list;
}

std::vector<uint64_t> RoutingEnvelope::target_senders() const {
    std::vector<uint64_t> out;
    size_t n = targets.size() / 8;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) out.push_back(read_le<uint64_t>(targets.data() + i * 8));
    return out;
}

TargetSenderSet RoutingEnvelope::target_sender_set() const { return TargetSenderSet::Encoded(targets); }

SharedSlice<DataEndpoint> RoutingEnvelope::owned_endpoints() const {
#if SEDSNET_FEATURE_STD
    if (!endpoint_list && schema_endpoints) {
        auto eps = schema_endpoints->span();
        bool sorted = true;
        for (size_t i = 1; i < eps.size(); ++i) {
            if (!(eps[i - 1] < eps[i])) {
                sorted = false;
                break;
            }
        }
        if (sorted) return *schema_endpoints;
    }
#endif
    EndpointList list = endpoints();
    return SharedSlice<DataEndpoint>::copy_from(list.as_slice());
}

TelemetryEnvelope RoutingEnvelope::into_owned() const {
    TelemetryEnvelope out;
    out.ty = ty;
    out.endpoints = owned_endpoints();
    out.sender = sender_name_for_address(source_address);
    out.source_address = source_address;
    out.timestamp_ms = timestamp_ms;
    out.time_epoch = time_epoch;
    out.wire_shape = wire_shape;
    if (!targets.empty()) {
        std::vector<uint64_t> hashes = target_senders();
        out.target_senders = SharedSlice<uint64_t>::from_vector(std::move(hashes));
    }
    return out;
}

Result<TelemetryEnvelope> peek_envelope(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(RoutingEnvelope env, peek_routing_envelope(buf));
    return env.into_owned();
}

Result<TelemetryEnvelope> peek_envelope_unchecked(std::span<const uint8_t> buf) {
    SEDS_TRY_ASSIGN(RoutingEnvelope env, peek_routing_envelope_unchecked(buf));
    return env.into_owned();
}

Result<StaticEnvelope> static_envelope(std::span<const uint8_t> data, const FrameHeader& header) {
    StaticEnvelope out;
    if (!header.endpoint_list) {
        auto meta = config::try_get_message_meta(DataType(header.ty));
        if (!meta) return Err(TelemetryError::InvalidType());
        if (meta->endpoints_ref().empty()) return Err(TelemetryError::EmptyEndpoints());
        out.schema_endpoints = meta->endpoints;
    }
    if (header.contract) {
        SEDS_TRY_ASSIGN(auto split, split_contract(*header.contract));
        out.wire_shape = split.first;
        size_t start = split.second.empty() ? 0 : static_cast<size_t>(split.second.data() - data.data());
        out.targets = {start, split.second.size()};
    }
    out.has_reliable_header = header.contract_declares_reliable();
    return out;
}

Result<std::pair<RoutingEnvelope, FrameHeader>> routing_parts(std::span<const uint8_t> data) {
    SEDS_TRY_ASSIGN(FrameHeader header, parse_frame_header(data));
    uint32_t generation = config::schema_generation();
    std::span<const uint8_t> key = data.first(header.static_end);
    StaticEnvelope derived;
    if (auto hit = envelope_memo::lookup(key, generation)) {
        derived = std::move(*hit);
    } else {
        SEDS_TRY_ASSIGN(derived, static_envelope(data, header));
        envelope_memo::store(key, derived, generation);
    }
    auto [start, len] = derived.targets;
    if (start > data.size() || len > data.size() - start) return Err(TelemetryError::Unpack("short buffer"));
    RoutingEnvelope envelope;
    envelope.ty = DataType(header.ty);
    envelope.endpoint_list = header.endpoint_list;
    envelope.schema_endpoints = std::move(derived.schema_endpoints);
    envelope.source_address = header.source_address;
    envelope.timestamp_ms = header.timestamp_ms;
    envelope.time_epoch = header.time_epoch;
    envelope.wire_shape = derived.wire_shape;
    envelope.is_reliable = (header.flags & FLAG_RELIABLE_HEADER_PRESENT) != 0;
    envelope.targets = data.subspan(start, len);
    envelope.has_reliable_header = derived.has_reliable_header;
    return std::make_pair(std::move(envelope), header);
}

std::optional<uint64_t> plain_packet_id(std::span<const uint8_t> buf, const RoutingFrameInfo& frame) {
    if (frame.envelope.is_reliable || frame.envelope.has_reliable_header) return std::nullopt;
    return packet_id_with_payload_at(buf, frame);
}

std::optional<uint64_t> framed_packet_id(std::span<const uint8_t> buf, const RoutingFrameInfo& frame) {
    if (frame.ack_only()) return std::nullopt;
    return packet_id_with_payload_at(buf, frame);
}

}  // namespace sedsnet::wire_format
