// Port of src/side_transport/assembly.rs.
#include "small_map.hpp"
#include "side_transport/assembly.hpp"

#include <array>
#include <cstring>

#include "wire_format.hpp"

namespace sedsnet::side_transport {

bool SideChunkAssembly::schema_progress_for(uint32_t address, uint64_t now) const {
    uint64_t age = now > last_seen_ms ? now - last_seen_ms : 0;
    if (age > 2000) return false;
    if (received.empty() || !received.front()) return false;
    return wire_format::chunked_schema_source(received.front()->span()) == std::optional<uint32_t>(address);
}

std::optional<std::pair<uint32_t, uint64_t>> SideChunkAssembly::oldest(
    const OrdMap<uint32_t, SideChunkAssembly>& chunks, std::optional<uint32_t> keep) {
    std::optional<uint32_t> victim;
    uint64_t time = UINT64_MAX;
    // Ordered iteration already breaks equal-time ties by transfer ID.
    for (const auto& [id, assembly] : chunks) {
        if (keep != std::optional<uint32_t>(id) && (!victim || assembly.last_seen_ms < time)) {
            victim = id;
            time = assembly.last_seen_ms;
        }
    }
    if (!victim) return std::nullopt;
    return std::make_pair(*victim, time);
}

size_t SideChunkAssembly::descriptor_bytes(uint16_t total) { return sat_mul(size_t(total), DESCRIPTOR_SLOT_BYTES); }

size_t SideChunkAssembly::byte_cost() const {
    size_t payload = 0;
    for (const auto& p : received)
        if (p) payload += p->size();
    return sat_add(sat_add(payload, sat_mul(received_len(), FRAGMENT_OVERHEAD)),
                   sat_mul(received.capacity(), DESCRIPTOR_SLOT_BYTES));
}

std::optional<SideChunkAssembly> SideChunkAssembly::remove(OrdMap<uint32_t, SideChunkAssembly>& chunks,
                                                           size_t& buffered, uint32_t id) {
    auto it = chunks.find(id);
    if (it == chunks.end()) return std::nullopt;
    SideChunkAssembly value = std::move(it->second);
    chunks.erase(it);
    size_t cost = value.byte_cost();
    buffered = buffered > cost ? buffered - cost : 0;
    return value;
}

uint32_t SideChunkAssembly::expire(OrdMap<uint32_t, SideChunkAssembly>& chunks, size_t& buffered, uint64_t now) {
    uint32_t reclaimed = 0;
    for (;;) {
        std::optional<uint32_t> found;
        for (const auto& [id, assembly] : chunks) {
            uint64_t age = now > assembly.last_seen_ms ? now - assembly.last_seen_ms : 0;
            if (age > 2000) {
                found = id;
                break;
            }
        }
        if (!found) break;
        remove(chunks, buffered, *found);
        if (reclaimed != UINT32_MAX) reclaimed += 1;
    }
    return reclaimed;
}

Result<size_t> SideChunkAssembly::make_room(OrdMap<uint32_t, SideChunkAssembly>& chunks, size_t& buffered,
                                            uint32_t transfer_id, uint16_t index, uint16_t total, size_t payload_len,
                                            size_t budget) {
    auto existing = chunks.find(transfer_id);
    size_t descriptor_cost =
        (existing == chunks.end() || existing->second.received.empty()) ? descriptor_bytes(total) : 0;
    size_t cost = sat_add(sat_add(payload_len, FRAGMENT_OVERHEAD), descriptor_cost);
    if (size_t(total) > budget / 64 || cost > budget) {
        remove(chunks, buffered, transfer_id);
        return Err(TelemetryError::PacketTooLarge("side chunk receive budget"));
    }
    existing = chunks.find(transfer_id);
    if (existing != chunks.end() && existing->second.contains_index(index)) return size_t{0};
    while (sat_add(buffered, cost) > budget) {
        auto victim = oldest(chunks, transfer_id);
        if (!victim) {
            remove(chunks, buffered, transfer_id);
            return Err(TelemetryError::PacketTooLarge("side chunk receive budget"));
        }
        remove(chunks, buffered, victim->first);
    }
    return cost;
}

Result<std::vector<uint8_t>> SideChunkAssembly::assemble() && {
    if (received_len() != size_t(total)) return Err(TelemetryError::Unpack("side chunk gap"));
    size_t len = 0;
    for (const auto& chunk : received) {
        if (!chunk) continue;
        if (len > SIZE_MAX - chunk->size()) return Err(TelemetryError::PacketTooLarge("side chunk size overflow"));
        len += chunk->size();
    }
    // Prefer one allocation when the full scratch fits. Under pressure, grow
    // in at most eight exact steps instead, releasing consumed fragment
    // storage as we copy. Each allocation still passes the original
    // headroom/contiguous guard.
    bool eager;
    {
        auto admitted = memory_admission::check(sat_add(len, 512), sat_add(len, 32));
        if (admitted.is_ok()) {
            eager = true;
        } else if (admitted.error().is(TelemetryError::Kind::Io, "memory pressure")) {
            eager = false;
        } else {
            return Err(admitted.error());
        }
    }
    size_t step = len / 8 + (len % 8 != 0 ? 1 : 0);
    if (step < 128) step = 128;
    std::vector<uint8_t> out;
    if (eager) out.reserve(len);
    std::vector<std::optional<SharedSlice<uint8_t>>> fragments = std::move(received);
    received.clear();
    received_count = 0;
    std::array<uint8_t, 256> scratch{};
    auto append = [&](std::span<const uint8_t> bytes) -> Result<void> {
        size_t end = sat_add(out.size(), bytes.size());
        if (end > out.capacity()) {
            size_t target = sat_mul(end / step + (end % step != 0 ? 1 : 0), step);
            if (target > len) target = len;
            size_t headroom = sat_add(target, 128);
            if (headroom < 1024) headroom = 1024;
            SEDS_TRY(memory_admission::check(headroom, sat_add(target, 32)));
            out.reserve(target);
        }
        out.insert(out.end(), bytes.begin(), bytes.end());
        return Ok();
    };
    size_t i = 0;
    while (i < fragments.size()) {
        if (!fragments[i]) return Err(TelemetryError::Unpack("side chunk gap"));
        SharedSlice<uint8_t> chunk = std::move(*fragments[i]);
        fragments[i].reset();
        ++i;
        if (chunk.size() <= scratch.size()) {
            size_t used = chunk.size();
            if (used) std::memcpy(scratch.data(), chunk.data(), used);
            chunk = SharedSlice<uint8_t>();
            // Release up to two small payload allocations before growing the
            // output, rather than holding them beside both buffers.
            if (i < fragments.size() && fragments[i] && fragments[i]->size() <= scratch.size() - used) {
                SharedSlice<uint8_t> next = std::move(*fragments[i]);
                fragments[i].reset();
                ++i;
                if (!next.empty()) std::memcpy(scratch.data() + used, next.data(), next.size());
                used += next.size();
            }
            SEDS_TRY(append(std::span<const uint8_t>(scratch.data(), used)));
        } else {
            SEDS_TRY(append(chunk.span()));
        }
    }
    return out;
}

}  // namespace sedsnet::side_transport
