// Port of src/router/side_transport.rs: side transport profiles and the
// per-side transport/template state.
//
// `SideTransportProfile` and `CompactTimestampOmissionPolicy` are complete
// here (routing_config::SideOptions needs them, so this header is also
// included on its own by routing_config.hpp). `SideTransportState` is
// declared below the `SEDSNET_ROUTER_TYPES` guard: router.hpp defines that
// macro before including the router type headers. Its methods are
// implemented in router/side_transport.cpp.
//
// Two include guards instead of `#pragma once`: routing_config.hpp pulls in
// the profile types before router.hpp defines `SEDSNET_ROUTER_TYPES`, and
// router.hpp then includes this header again for `SideTransportState`.
#ifndef SEDSNET_ROUTER_SIDE_TRANSPORT_PROFILES
#define SEDSNET_ROUTER_SIDE_TRANSPORT_PROFILES

#include "small_map.hpp"
#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "config/ids.hpp"
#include "discovery.hpp"
#include "shared_bytes.hpp"

namespace sedsnet::router {

/// `SideTransportProfile`.
enum class SideTransportProfile {
    Canonical,
    Template,
    Ipv6Like,
    Ipv4Like,
};

/// `SideTransportProfile::as_str`.
constexpr const char* side_transport_profile_as_str(SideTransportProfile p) {
    switch (p) {
        case SideTransportProfile::Canonical:
            return "canonical";
        case SideTransportProfile::Template:
            return "template";
        case SideTransportProfile::Ipv6Like:
            return "ipv6_like";
        case SideTransportProfile::Ipv4Like:
            return "ipv4_like";
    }
    return "canonical";
}

/// `SideTransportProfile::discovery_code`.
constexpr uint8_t side_transport_profile_discovery_code(SideTransportProfile p) {
    switch (p) {
        case SideTransportProfile::Canonical:
            return discovery::LINK_PROFILE_CANONICAL;
        case SideTransportProfile::Template:
            return discovery::LINK_PROFILE_TEMPLATE;
        case SideTransportProfile::Ipv6Like:
            return discovery::LINK_PROFILE_IPV6_LIKE;
        case SideTransportProfile::Ipv4Like:
            return discovery::LINK_PROFILE_IPV4_LIKE;
    }
    return discovery::LINK_PROFILE_CANONICAL;
}

/// `CompactTimestampOmissionPolicy`.
class CompactTimestampOmissionPolicy {
public:
    /// `none`.
    static CompactTimestampOmissionPolicy none() { return CompactTimestampOmissionPolicy(); }
    /// `all`.
    static CompactTimestampOmissionPolicy all() {
        CompactTimestampOmissionPolicy p;
        p.all_ = true;
        return p;
    }
    /// `with_data_type`.
    CompactTimestampOmissionPolicy with_data_type(DataType ty) const {
        CompactTimestampOmissionPolicy p = *this;
        p.insert(ty);
        return p;
    }
    /// `insert`: keeps the type list sorted.
    void insert(DataType ty) {
        if (contains(ty)) return;
        std::vector<DataType> types;
        if (types_) types.assign(types_->begin(), types_->end());
        types.insert(std::lower_bound(types.begin(), types.end(), ty), ty);
        types_ = SharedSlice<DataType>::from_vector(std::move(types));
    }
    /// `contains`.
    bool contains(DataType ty) const {
        return all_ || (types_ && std::binary_search(types_->begin(), types_->end(), ty));
    }
    /// `is_empty`.
    bool is_empty() const { return !all_ && !types_; }

    friend bool operator==(const CompactTimestampOmissionPolicy&, const CompactTimestampOmissionPolicy&) = default;

private:
    bool all_ = false;
    std::optional<SharedSlice<DataType>> types_;
};

}  // namespace sedsnet::router

#endif  // SEDSNET_ROUTER_SIDE_TRANSPORT_PROFILES

#ifdef SEDSNET_ROUTER_TYPES
#ifndef SEDSNET_ROUTER_SIDE_TRANSPORT_STATE
#define SEDSNET_ROUTER_SIDE_TRANSPORT_STATE

#include <map>
#include <memory>

#include "lock.hpp"
#include "payload_codec.hpp"
#include "router/common.hpp"
#include "side_transport/assembly.hpp"
#include "side_transport/template.hpp"
#include "side_transport/tx_progress.hpp"

namespace sedsnet::router {

/// `SideTransportState` (`#[derive(Clone, Debug, Default)]`).
struct SideTransportState {
#if SEDSNET_FEATURE_STD
    /// `Arc<ReentryGate>`; `Default` allocates a fresh gate.
    std::shared_ptr<lock::ReentryGate> tx_callback_gate = std::make_shared<lock::ReentryGate>();
#endif
    Box<side_transport::SideTxProgress> tx_chunk_progress;
    payload_codec::Ledger payload_codec;
    uint64_t payload_codec_choice = 0;
    OrdMap<uint64_t, uint32_t> tx_template_ids;
    OrdMap<uint64_t, side_transport::SideHeaderTemplate> tx_templates;
    /// Base timestamp of each transmit template.
    OrdMap<uint32_t, uint64_t> tx_last_timestamps;
    /// Generation last used for each template id (kept across eviction, so a
    /// reused id always starts a new generation).
    OrdMap<uint32_t, uint8_t> tx_template_gens;
    OrdMap<uint32_t, uint8_t> tx_compact_uses;
    OrdMap<uint64_t, uint32_t> rx_templates;
    OrdMap<uint32_t, side_transport::SideHeaderTemplate> rx_templates_by_id;
    /// Base timestamp and generation of each receive template
    /// (`side_transport::pack_template_base`).
    OrdMap<uint32_t, uint64_t> rx_last_timestamps;
    OrdMap<uint32_t, side_transport::SideChunkAssembly> rx_chunks;
    uint32_t rx_chunk_reclaims = 0;
    size_t rx_chunk_bytes = 0;

    // ---- router/side_transport.rs ----
    std::optional<side_transport::SideChunkAssembly> take_chunk(uint32_t id, bool reclaimed);
#if SEDSNET_TEST_HOOKS
    /// `#[cfg(test)] refresh_rx_chunk_bytes`: seed fixtures that construct
    /// raw maps directly.
    void refresh_rx_chunk_bytes();
#endif
    void refresh_transmit_header_templates();
    size_t tx_template_count() const;
    size_t rx_template_count() const;
    size_t trim_tx_templates_to(size_t limit);
    bool insert_tx_template(side_transport::SideHeaderTemplate tmpl, uint32_t template_id, size_t max_templates);
    bool insert_rx_template(uint32_t template_id, side_transport::SideHeaderTemplate tmpl, size_t max_templates);
};

}  // namespace sedsnet::router

#endif  // SEDSNET_ROUTER_SIDE_TRANSPORT_STATE
#endif  // SEDSNET_ROUTER_TYPES
