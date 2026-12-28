// PARTIAL PORT: src/router/side_transport.rs — only the public
// `SideTransportProfile` and `CompactTimestampOmissionPolicy` (needed by
// routing_config::SideOptions) are ported. Still missing: the router's
// per-side transport state (`SideTransportState`, template dictionaries,
// chunk receive, compact encode/decode paths) and every other item.
#pragma once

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
