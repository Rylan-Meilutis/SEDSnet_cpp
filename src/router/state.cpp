// Port of src/router/state.rs: managed-variable cache provenance and the
// `QueueBudget` view of `RouterInner` used by payload-codec reservations.
#include "router.hpp"

namespace sedsnet::router {

std::pair<bool, Box<Packet>> ManagedVariableCacheEntry::own_after(const Packet& incoming, bool local) const {
    if (packet.packet_id() == incoming.packet_id()) {
        return {packet_is_own, own};
    }
    if (local) return {true, Box<Packet>()};
    if (packet_is_own) return {false, Box<Packet>(packet)};
    return {false, own};
}

size_t& RouterInner::codec_reserved() { return codec_reserved_bytes; }

size_t RouterInner::codec_used() const { return shared_queue_bytes_used(); }

size_t RouterInner::codec_limit() const { return memory.max_queue_budget; }

}  // namespace sedsnet::router
