// Port of src/side_transport/assembly.rs: receive-side chunk reassembly
// slots.
#pragma once

#include "small_map.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "error.hpp"
#include "memory_admission.hpp"
#include "shared_bytes.hpp"
#include "side_transport.hpp"

namespace sedsnet::side_transport {

/// `SideChunkAssembly`.
///
/// Byte accounting charges each descriptor slot `size_of::<Option<Arc<[u8]>>>()`
/// as upstream does on this target (two pointer widths), not the size of the
/// C++ `std::optional<SharedSlice<uint8_t>>`, so receive budgets admit and evict
/// exactly what a Rust node of the same pointer width would.
struct SideChunkAssembly {
    /// Upstream `size_of::<Option<Arc<[u8]>>>()`: a fat pointer (16 / 8,
    /// measured on aarch64-apple-darwin / thumbv7em-none-eabihf).
    static constexpr size_t DESCRIPTOR_SLOT_BYTES = 2 * sizeof(void*);
    /// Arc/allocator bookkeeping and padding, excluding the separately
    /// charged descriptor vector.
    static constexpr size_t FRAGMENT_OVERHEAD = 48;

    uint64_t last_seen_ms = 0;
    uint16_t total = 0;
    // One bounded descriptor allocation replaces repeated B-tree node growth.
    std::vector<std::optional<SharedSlice<uint8_t>>> received;
    uint16_t received_count = 0;

    /// `schema_progress_for`: unique admitted fragments already own the
    /// bounded progress clock.
    bool schema_progress_for(uint32_t address, uint64_t now) const;

    /// `oldest`: the least recently seen transfer other than `keep`.
    static std::optional<std::pair<uint32_t, uint64_t>> oldest(const OrdMap<uint32_t, SideChunkAssembly>& chunks,
                                                               std::optional<uint32_t> keep);
    /// `descriptor_bytes`.
    static size_t descriptor_bytes(uint16_t total);
    /// `received_len`.
    size_t received_len() const { return received_count; }
    /// `contains_index`.
    bool contains_index(uint16_t index) const {
        return index < received.size() && received[index].has_value();
    }
    /// `byte_cost`: includes allocated descriptors even before the last
    /// fragment arrives.
    size_t byte_cost() const;

    /// `insert_with`: `make() -> SharedSlice<uint8_t>` runs only for a new fragment.
    template <class Make>
    Result<size_t> insert_with(uint16_t index, uint64_t now_ms, Make&& make) {
        if (index >= total) return Err(TelemetryError::Unpack("invalid side chunk index"));
        if (!received.empty() && received.size() != size_t(total))
            return Err(TelemetryError::Unpack("side chunk total changed"));
        if (contains_index(index)) return size_t{0};
        size_t descriptor_cost = 0;
        if (received.empty()) {
            descriptor_cost = descriptor_bytes(total);
            SEDS_TRY(memory_admission::check(sat_add(descriptor_cost, 128), sat_add(descriptor_cost, 32)));
            received.reserve(total);
            received.resize(total);
        }
        SharedSlice<uint8_t> bytes = make();
        size_t cost = sat_add(sat_add(bytes.size(), FRAGMENT_OVERHEAD), descriptor_cost);
        received[index] = std::move(bytes);
        received_count += 1;
        // Only newly retained data extends assembly lifetime.
        last_seen_ms = now_ms;
        return cost;
    }

    /// `remove`.
    static std::optional<SideChunkAssembly> remove(OrdMap<uint32_t, SideChunkAssembly>& chunks, size_t& buffered,
                                                   uint32_t id);
    /// `expire`: drop transfers idle for more than 2000 ms; returns how many.
    static uint32_t expire(OrdMap<uint32_t, SideChunkAssembly>& chunks, size_t& buffered, uint64_t now);
    /// `make_room`: the cost of admitting a fragment, evicting the oldest
    /// other transfers as needed.
    static Result<size_t> make_room(OrdMap<uint32_t, SideChunkAssembly>& chunks, size_t& buffered,
                                    uint32_t transfer_id, uint16_t index, uint16_t total, size_t payload_len,
                                    size_t budget);

    /// `assemble` (consumes the fragments).
    Result<std::vector<uint8_t>> assemble() &&;

    friend bool operator==(const SideChunkAssembly&, const SideChunkAssembly&) = default;

    static size_t sat_add(size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; }
    static size_t sat_mul(size_t a, size_t b) { return (b != 0 && a > SIZE_MAX / b) ? SIZE_MAX : a * b; }
};

}  // namespace sedsnet::side_transport
