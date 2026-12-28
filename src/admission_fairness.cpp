// Port of src/admission_fairness.rs.
#include "admission_fairness.hpp"

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION

#include "wire_format.hpp"

namespace sedsnet::admission_fairness {

std::optional<uint32_t> packet_owner(const Packet& packet, uint8_t priority) {
    auto meta = config::try_get_message_meta(packet.data_type());
    if (!meta) return std::nullopt;
    if (!eligible(packet.data_type(), priority, meta->reliable != ReliableMode::None,
                  !packet.wire_target_senders().empty())) {
        return std::nullopt;
    }
    return wire_format::source_address_for_sender(packet.sender());
}

std::optional<uint32_t> packed_owner(std::span<const uint8_t> bytes, uint8_t priority) {
    if (priority >= 200) return std::nullopt;
    // Queued items are classified once (see `queue::ItemTag`), usually right
    // after the receive path parsed the same header: use the envelope memo.
    auto frame = wire_format::peek_routing_frame_info_unchecked(bytes);
    if (frame.is_err()) return std::nullopt;
    const auto& envelope = frame->envelope;
    if (!eligible(envelope.ty, priority, envelope.is_reliable || frame->reliable.has_value(),
                  envelope.target_sender_count() != 0)) {
        return std::nullopt;
    }
    return envelope.source_address;
}

std::optional<std::pair<uint32_t, uint8_t>> incoming(std::span<const uint8_t> bytes) {
    auto ty = wire_format::scheduling_type(bytes);
    if (!ty) return std::nullopt;
    if (!config::try_get_message_meta(*ty)) return std::nullopt;
    const uint8_t priority = scheduler_priority(*ty);
    auto owner = packed_owner(bytes, priority);
    if (!owner) return std::nullopt;
    return std::make_pair(*owner, priority);
}

bool eligible(DataType ty, uint8_t priority, bool reliable, bool frozen) {
    // Unknown runtime fragments cannot allocate UNKNOWN_TYPE fallback metadata
    // while we are deciding which retained payload is safe to reclaim.
    return config::try_get_message_meta(ty).has_value() && priority < 200 && transport_priority(ty) < 200 &&
           ty != DataType::P2P_MESSAGE && !reliable && !frozen;
}

std::optional<size_t> Loads::record_slot(uint32_t sender, size_t bytes, size_t count) {
    size_t slot = 0;
    if (auto index = slot_of(sender)) {
        slot = *index;
    } else {
        if (len_ == peers_.size()) {
            overflow_ = true;
            return std::nullopt;
        }
        peers_[len_].sender = sender;
        len_ += 1;
        slot = len_ - 1;
    }
    Load& peer = peers_[slot];
    peer.bytes = peer.bytes > SIZE_MAX - bytes ? SIZE_MAX : peer.bytes + bytes;
    peer.count += count;
    return slot;
}

std::optional<size_t> Loads::slot_of(uint32_t sender) const {
    for (size_t i = 0; i < len_; ++i) {
        if (peers_[i].sender == sender) return i;
    }
    return std::nullopt;
}

std::optional<uint32_t> Loads::queue_victim(std::optional<uint32_t> incoming) const {
    if (overflow_) return std::nullopt;
    // `max_by_key` keeps the last of equal maxima.
    const Load* best = nullptr;
    for (size_t i = 0; i < len_; ++i) {
        const Load& peer = peers_[i];
        if (peer.count > 1 && (best == nullptr || peer.bytes >= best->bytes)) best = &peer;
    }
    if (best != nullptr) return best->sender;
    if (incoming && slot_of(*incoming)) return incoming;
    return std::nullopt;
}

std::optional<uint32_t> Loads::dominant_other(uint32_t incoming) const {
    // Beyond the bounded scratch catalog, refuse rather than guess which
    // peer owns the backlog. This is not a limit on network membership.
    if (overflow_) return std::nullopt;
    size_t incoming_bytes = 0;
    if (auto slot = slot_of(incoming)) incoming_bytes = peers_[*slot].bytes;
    const Load* best = nullptr;
    for (size_t i = 0; i < len_; ++i) {
        const Load& p = peers_[i];
        if (p.sender != incoming && p.count > 1 && p.bytes > incoming_bytes &&
            (best == nullptr || p.bytes >= best->bytes)) {
            best = &p;
        }
    }
    if (best == nullptr) return std::nullopt;
    return best->sender;
}

#if SEDSNET_QUEUE_FAIR_LANES
std::optional<size_t> queue_victim_tagged(std::pair<std::span<const queue::ItemTag>, std::span<const queue::ItemTag>> runs,
                                          queue::ItemTag incoming, std::optional<uint32_t>& selected) {
    auto items = [&](auto&& visit) {
        size_t index = 0;
        for (const auto& tag : runs.first) visit(index++, tag);
        for (const auto& tag : runs.second) visit(index++, tag);
    };
    return detail::victim_in(
        runs.first.size() + runs.second.size(), items, incoming, [](const queue::ItemTag& tag) { return tag.owner(); },
        [](const queue::ItemTag& tag) { return tag.priority(); }, [](const queue::ItemTag& tag) { return tag.stream(); },
        [](const queue::ItemTag& tag) { return tag.cost(); }, selected);
}
#endif

}  // namespace sedsnet::admission_fairness

#endif  // SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION
