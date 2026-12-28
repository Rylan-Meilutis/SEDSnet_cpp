// Items of upstream src/c_api/router.rs used by other C API files.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "sedsnet.h"
#include "../packet.hpp"

namespace sedsnet::c_api {

/// Small stack buffer size for endpoint lists in callbacks (`STACK_EPS`).
// TODO(capi-merge): use shared constant STACK_EPS (types.rs).
inline constexpr size_t ROUTER_STACK_EPS = 16;

/// `with_packet_view`: builds a `SedsPacketView` borrowing `pkt` and calls
/// `callback(const SedsPacketView&)`, keeping the endpoint storage (stack, or
/// a heap fallback above 16 endpoints) alive for the whole callback.
template <class F>
decltype(auto) with_packet_view(const Packet& pkt, F&& callback) {
    std::array<uint32_t, ROUTER_STACK_EPS> stack_eps{};
    std::vector<uint32_t> owned_vec;
    const auto eps = pkt.endpoints();
    const uint32_t* endpoints_ptr;
    size_t num_endpoints;
    if (eps.size() <= ROUTER_STACK_EPS) {
        for (size_t i = 0; i < eps.size(); ++i) {
            stack_eps[i] = eps[i].as_u32();
        }
        endpoints_ptr = stack_eps.data();
        num_endpoints = eps.size();
    } else {
        owned_vec.reserve(eps.size());
        for (const auto& e : eps) {
            owned_vec.push_back(e.as_u32());
        }
        endpoints_ptr = owned_vec.data();
        num_endpoints = owned_vec.size();
    }

    const auto sender = pkt.sender();
    const auto payload = pkt.payload();
    SedsPacketView view{};
    view.ty = pkt.data_type().as_u32();
    view.data_size = pkt.data_size();
    view.sender = sender.data();
    view.sender_len = sender.size();
    view.endpoints = endpoints_ptr;
    view.num_endpoints = num_endpoints;
    view.timestamp = pkt.timestamp();
    view.payload = payload.data();
    view.payload_len = payload.size();
    view.time_epoch = pkt.time_epoch();

    return callback(static_cast<const SedsPacketView&>(view));
}

}  // namespace sedsnet::c_api
