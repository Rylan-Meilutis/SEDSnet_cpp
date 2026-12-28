// Port of src/router/side_transport.rs: the per-side transport and template
// state (`SideTransportState`). The profile types are header-only.
#include "router.hpp"

namespace sedsnet::router {

std::optional<side_transport::SideChunkAssembly> SideTransportState::take_chunk(uint32_t id, bool reclaimed) {
    auto value = side_transport::SideChunkAssembly::remove(rx_chunks, rx_chunk_bytes, id);
    if (!value) return std::nullopt;
    if (reclaimed) {
        rx_chunk_reclaims = rx_chunk_reclaims == UINT32_MAX ? UINT32_MAX : rx_chunk_reclaims + 1;
    }
    return value;
}

#if SEDSNET_TEST_HOOKS
void SideTransportState::refresh_rx_chunk_bytes() {
    size_t total = 0;
    for (const auto& [id, chunk] : rx_chunks) {
        (void)id;
        total += chunk.byte_cost();
    }
    rx_chunk_bytes = total;
}
#endif

void SideTransportState::refresh_transmit_header_templates() {
    // Refresh on the wire, not by forgetting the eviction history. RX
    // retains its dictionary; clearing only TX makes bounded caches evict
    // different entries after the next insertion/capacity negotiation.
    for (auto& [id, uses] : tx_compact_uses) {
        (void)id;
        uses = UINT8_MAX;
    }
    // Local topology changes do not invalidate dictionaries received from
    // peers. Dropping RX state here loses already-in-flight compact ACKs.
}

size_t SideTransportState::tx_template_count() const { return tx_template_ids.size(); }

size_t SideTransportState::rx_template_count() const { return rx_templates_by_id.size(); }

size_t SideTransportState::trim_tx_templates_to(size_t limit) {
    size_t removed = 0;
    while (tx_template_ids.size() > limit) {
        auto first = tx_template_ids.begin();
        if (first == tx_template_ids.end()) break;
        const uint64_t old_hash = first->first;
        const uint32_t old_id = first->second;
        tx_template_ids.erase(first);
        tx_last_timestamps.erase(old_id);
        tx_compact_uses.erase(old_id);
        tx_templates.erase(old_hash);
        removed += 1;
    }
    return removed;
}

bool SideTransportState::insert_tx_template(side_transport::SideHeaderTemplate tmpl, uint32_t template_id,
                                            size_t max_templates) {
    if (max_templates == 0) return false;
    const bool evicted =
        tx_template_ids.find(tmpl.hash) == tx_template_ids.end() && trim_tx_templates_to(sat_sub(max_templates, 1)) > 0;
    const uint64_t hash = tmpl.hash;
    tx_template_ids.insert_or_assign(hash, template_id);
    tx_templates.insert_or_assign(hash, std::move(tmpl));
    tx_compact_uses.insert_or_assign(template_id, uint8_t{0});
    return evicted;
}

bool SideTransportState::insert_rx_template(uint32_t template_id, side_transport::SideHeaderTemplate tmpl,
                                            size_t max_templates) {
    if (max_templates == 0) return false;
    // Keep one owned header. The hash index needs only its wire ID, not
    // another copy of the header and its shared-buffer owners.
    if (auto it = rx_templates.find(tmpl.hash); it != rx_templates.end() && it->second != template_id) {
        const uint32_t old_id = it->second;
        rx_templates_by_id.erase(old_id);
        rx_last_timestamps.erase(old_id);
        rx_templates.erase(tmpl.hash);
    }
    if (auto it = rx_templates_by_id.find(template_id); it != rx_templates_by_id.end() && it->second.hash != tmpl.hash) {
        rx_templates.erase(it->second.hash);
        rx_last_timestamps.erase(template_id);
    }
    bool evicted = false;
    if (rx_templates_by_id.size() >= max_templates && rx_templates_by_id.find(template_id) == rx_templates_by_id.end() &&
        !rx_templates.empty()) {
        // Match TX's deterministic lowest-hash eviction on both routers
        // and relays; lowest wire ID can select a different live header.
        auto first = rx_templates.begin();
        const uint64_t old_hash = first->first;
        const uint32_t old_id = first->second;
        rx_templates.erase(old_hash);
        rx_templates_by_id.erase(old_id);
        rx_last_timestamps.erase(old_id);
        evicted = true;
    }
    const uint64_t hash = tmpl.hash;
    rx_templates.insert_or_assign(hash, template_id);
    rx_templates_by_id.insert_or_assign(template_id, std::move(tmpl));
    return evicted;
}

}  // namespace sedsnet::router
