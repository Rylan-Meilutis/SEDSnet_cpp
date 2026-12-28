// Port of src/side_transport/tx_progress.rs.
#include "side_transport/tx_progress.hpp"

#include <algorithm>

#include "crc32.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "side_transport/frame.hpp"
#include "side_transport/template.hpp"
#include "wire_format.hpp"

namespace sedsnet::side_transport {

namespace {
bool timed_out(const SideTxCursor& cursor, uint64_t now) {
    uint64_t age = now > cursor.last_progress_ms ? now - cursor.last_progress_ms : 0;
    return age > SIDE_TX_PROGRESS_TIMEOUT_MS;
}
}  // namespace

#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
void SideTxProgress::clear_latest_owner() {
    for (auto& slot : slots_)
        if (slot) slot->latest_owner = false;
}

bool SideTxProgress::has_live_latest_owner(uint64_t now) const {
    return std::any_of(slots_.begin(), slots_.end(),
                       [&](const auto& slot) { return slot && slot->latest_owner && !timed_out(*slot, now); });
}

bool SideTxProgress::has_available_slot(uint64_t now) const {
    return std::any_of(slots_.begin(), slots_.end(),
                       [&](const auto& slot) { return !slot || timed_out(*slot, now); });
}

size_t SideTxProgress::available_slots(uint64_t now) const {
    return static_cast<size_t>(std::count_if(slots_.begin(), slots_.end(),
                                             [&](const auto& slot) { return !slot || timed_out(*slot, now); }));
}

bool SideTxProgress::has_live_key(uint64_t key, uint64_t now) const {
    return std::any_of(slots_.begin(), slots_.end(),
                       [&](const auto& slot) { return slot && slot->key == key && !timed_out(*slot, now); });
}

bool SideTxProgress::is_idle() const {
    return std::all_of(slots_.begin(), slots_.end(), [](const auto& slot) { return !slot; });
}

bool SideTxProgress::blocks_latest() const {
    return std::any_of(slots_.begin(), slots_.end(), [](const auto& slot) { return slot && slot->history_dependent; });
}
#endif

Result<size_t> SideTxProgress::begin_classified(uint64_t key, uint64_t now, bool history_dependent,
                                                bool latest_owner) {
    for (auto& slot : slots_) {
        // Match the receiver's assembly timeout. After a genuine pause, the
        // peer requires a fresh transfer, rather than a missing suffix.
        if (slot && timed_out(*slot, now)) slot.reset();
    }
    for (auto& slot : slots_) {
        if (slot && slot->key == key) {
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            slot->history_dependent |= history_dependent;
            slot->latest_owner |= latest_owner;
#else
            (void)history_dependent;
            (void)latest_owner;
#endif
            return slot->next;
        }
    }
    for (auto& slot : slots_) {
        if (!slot) {
            SideTxCursor cursor;
#if SEDSNET_FEATURE_LATEST_VALUE_EGRESS
            cursor.history_dependent = history_dependent;
            cursor.latest_owner = latest_owner;
#endif
            cursor.key = key;
            cursor.next = 0;
            cursor.last_progress_ms = now;
            slot = cursor;
            return size_t{0};
        }
    }
    return Err(TelemetryError::Io("side chunk progress saturated"));
}

void SideTxProgress::finish_impl(uint64_t key, size_t next, uint64_t now, bool clear) {
    for (auto& slot : slots_) {
        if (slot && slot->key == key) {
            if (clear) {
                slot.reset();
            } else {
                if (next > slot->next) slot->last_progress_ms = now;
                slot->next = next;
            }
            return;
        }
    }
}

Result<std::tuple<size_t, size_t, size_t>> send_packet_chunks(
    const Packet& packet, size_t max_frame_bytes, std::span<const uint8_t> sender, size_t& next_chunk,
    DynFnMut<Result<void>(std::span<const uint8_t>)> send) {
    using Out = std::tuple<size_t, size_t, size_t>;
    if (max_frame_bytes <= SIDE_TRANSPORT_CHUNK_OVERHEAD) return Err(TelemetryError::BadArg());
    return wire_format::with_plain_packet_parts<Out>(
        packet, [&](std::span<const uint8_t> header, std::span<const uint8_t> payload) -> Result<Out> {
            crc32::Crc32 hasher;
            hasher.update(header);
            hasher.update(payload);
            uint32_t crc_value = hasher.finalize();
            std::array<uint8_t, 4> crc{};
            for (int i = 0; i < 4; ++i) crc[i] = static_cast<uint8_t>(crc_value >> (8 * i));
            std::array<std::span<const uint8_t>, 3> parts{header, payload, std::span<const uint8_t>(crc)};
            size_t len = header.size() + payload.size() + crc.size();
            SEDS_TRY_ASSIGN(auto layout, chunk_layout(len, max_frame_bytes));
            auto [budget, total_u16] = layout;
            size_t total = total_u16;
            uint64_t hash = packet::hash_bytes_u64(0x517CC1B727220A95ull, sender);
            for (const auto& part : parts) hash = packet::hash_bytes_u64(hash, part);
            auto transfer = chunk_transfer_id(hash);
            if (next_chunk > total) return Err(TelemetryError::BadArg());
            for (size_t index = next_chunk; index < total; ++index) {
                size_t start = index * budget;
                size_t end = std::min(start + budget, len);
                SideHeaderBytes chunk_header;
                chunk_header.push(SIDE_TRANSPORT_KIND_CHUNK);
                chunk_header.push(transfer[0]);
                chunk_header.push(transfer[1]);
                chunk_header.uleb128(chunk_position(static_cast<uint16_t>(index), total_u16));
                std::array<std::span<const uint8_t>, 4> slices{chunk_header.as_slice(), {}, {}, {}};
                size_t offset = 0;
                for (size_t i = 0; i < parts.size(); ++i) {
                    const auto& part = parts[i];
                    size_t low = std::min(start > offset ? start - offset : 0, part.size());
                    size_t high = std::min(end > offset ? end - offset : 0, part.size());
                    slices[i + 1] = part.subspan(low, high - low);
                    offset += part.size();
                }
                auto sat_add = [](size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; };
                SEDS_TRY(memory_admission::check(sat_add(max_frame_bytes, 256), sat_add(max_frame_bytes, 32)));
                auto chunk = frame_with_crc_from_parts(std::span<const std::span<const uint8_t>>(slices));
                SEDS_TRY(send(chunk.span()));
                next_chunk = index + 1;
            }
            return Out{len, len + chunk_wire_overhead(total_u16), total};
        });
}

}  // namespace sedsnet::side_transport
