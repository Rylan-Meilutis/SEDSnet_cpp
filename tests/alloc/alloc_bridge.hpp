// The `Bridge` (Router or Relay) and capture helpers that upstream's
// tests/discovery_cache_pressure.rs, tests/topology_recovery_headroom.rs and
// tests/discovery_clone_workspace.rs each define identically.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace sedsnet_alloc_test {

/// `enum Bridge { Router(Box<Router>), Relay(Box<Relay>) }`.
struct Bridge {
    std::shared_ptr<sedsnet::router::Router> router;
    std::unique_ptr<sedsnet::relay::Relay> relay;

    sedsnet::Result<void> receive(const sedsnet::Packet& p, size_t side) const {
        return router ? router->rx_from_side(p, side) : relay->rx_from_side(side, p);
    }
    sedsnet::Result<void> receive_packed(std::span<const uint8_t> wire, size_t side) const {
        return router ? router->rx_packed_from_side(wire, side) : relay->rx_packed_from_side(side, wire);
    }
    sedsnet::Result<void> drain() const {
        return router ? router->drain_queues_with_timeout(0) : relay->drain_queues_with_timeout(0);
    }
    sedsnet::discovery::TopologySnapshot topology() const {
        return router ? router->export_topology() : relay->export_topology();
    }
};

/// The remote receiver's capture buffers (`Mutex<(usize, Vec<Vec<u8>>)>`),
/// preallocated before metering so the physical callback only copies bytes.
struct Captures {
    std::mutex mu;
    size_t count = 0;
    std::vector<std::vector<uint8_t>> buffers;
    bool overflow = false;

    Captures() {
        buffers.resize(64);
        for (auto& b : buffers) b.reserve(65536);
    }
};

/// The packed side handler that copies each frame into the next buffer.
inline sedsnet::ArcFn<sedsnet::Result<void>(std::span<const uint8_t>)> capture_output(std::shared_ptr<Captures> sink) {
    return sedsnet::ArcFn<sedsnet::Result<void>(std::span<const uint8_t>)>(
        [sink](std::span<const uint8_t> bytes) -> sedsnet::Result<void> {
            std::lock_guard<std::mutex> lock(sink->mu);
            auto& buffer = sink->buffers.at(sink->count);
            if (bytes.size() > buffer.capacity()) sink->overflow = true;  // upstream asserts
            buffer.clear();
            buffer.insert(buffer.end(), bytes.begin(), bytes.end());
            sink->count += 1;
            return sedsnet::Ok();
        });
}

/// `captured_names`: sender IDs of every captured topology frame.
inline std::vector<std::string> captured_names(Captures& captures) {
    std::lock_guard<std::mutex> lock(captures.mu);
    std::vector<std::string> out;
    for (size_t i = 0; i < captures.count; ++i) {
        auto packet = sedsnet::wire_format::unpack_packet(captures.buffers[i]);
        if (packet.is_err()) std::abort();
        if (packet.value().data_type() == sedsnet::DataType::DISCOVERY_TOPOLOGY) {
            auto nodes = sedsnet::discovery::decode_discovery_topology(packet.value());
            if (nodes.is_err()) std::abort();
            for (auto& node : nodes.value()) out.push_back(node.sender_id);
        }
    }
    return out;
}

inline bool contains_name(const std::vector<std::string>& names, const std::string& name) {
    for (const auto& n : names) {
        if (n == name) return true;
    }
    return false;
}

inline std::string join_names(const std::vector<std::string>& names) {
    std::string out = "[";
    for (size_t i = 0; i < names.size(); ++i) out += (i ? ", " : "") + names[i];
    return out + "]";
}

}  // namespace sedsnet_alloc_test
