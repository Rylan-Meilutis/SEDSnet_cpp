// Port of upstream tests/memory_pressure.rs (the crate root): shared
// helpers of the memory-pressure submodules.
#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
#include <cstring>

namespace memory_pressure {

std::mutex& test_lock() {
    static std::mutex lock;
    return lock;
}

std::atomic<bool> ALLOW{true};

bool probe(size_t, size_t) { return ALLOW.load(memory_order_relaxed); }

Reset::~Reset() {
    memory_admission::set_probe(nullptr);
    ALLOW.store(true, memory_order_relaxed);
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    packet_store::set_default_store(nullptr);
#endif
}

std::unique_ptr<router::Clock> atomic_clock(std::shared_ptr<std::atomic<uint64_t>> clock) {
    return router::make_fn_clock([clock]() { return clock->load(memory_order_relaxed); });
}

std::unique_ptr<router::Clock> zero_clock() {
    return router::make_fn_clock([]() { return uint64_t{0}; });
}

DataEndpoint endpoint(const std::string& name) {
    return unwrap(config::register_endpoint_with_description(name, "", false));
}

DataType data_type(const std::string& name, MessageElement element, std::span<const DataEndpoint> endpoints,
                   ReliableMode reliable, uint8_t priority) {
    return unwrap(config::register_data_type_with_description(name, "", element, endpoints, reliable, priority));
}

MessageElement static_data(size_t count, MessageDataType ty) {
    return MessageElement::Static(count, ty, MessageClass::Data);
}

MessageElement dynamic_data(MessageDataType ty) { return MessageElement::Dynamic(ty, MessageClass::Data); }

SharedSlice<uint8_t> filled(uint8_t value, size_t n) {
    std::vector<uint8_t> bytes(n, value);
    return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes));
}

SharedSlice<uint8_t> f32_bytes(float value) {
    uint8_t bytes[4];
    std::memcpy(bytes, &value, 4);
    return SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes, 4));
}

discovery::TopologyBoardNode board_node(std::string sender_id, std::vector<DataEndpoint> reachable_endpoints,
                                        std::vector<std::string> connections) {
    return discovery::TopologyBoardNode{std::move(sender_id), std::move(reachable_endpoints), {},
                                        std::move(connections)};
}

size_t per_packet_field_len(const Packet& packet) {
    auto uleb = [](uint64_t v) {
        size_t n = 1;
        while (v >= 0x80) {
            v >>= 7;
            ++n;
        }
        return n;
    };
    // The origin field of application types (SEDSnet 10): epoch, then the
    // sequence when stamped.
    const uint32_t ty = packet.data_type().as_u32();
    size_t origin = 0;
    if (ty == 0 || ty > 18) origin = packet.origin().has_value() ? 4 : 2;
    return uleb(packet.timestamp()) + (packet.nonce() != 0 ? uleb(uint64_t{packet.nonce()}) : 0) + origin;
}

std::vector<uint8_t> cached_inline_test_wire(const Packet& packet, std::optional<std::pair<uint8_t, uint8_t>> shape) {
    const auto packed = wire_format::pack_packet(packet);
    std::vector<uint8_t> wire(packed.span().begin(), packed.span().end());
    if (shape) {
        const auto [primitive, count] = *shape;
        EXPECT_EQ(wire[0] & 0x17, 0) << "fixture expects plain best-effort input";
        wire[0] |= 4;
        // The contract ends the static header, before the timestamp.
        const size_t start = wire.size() - 4 - packet.payload().size() - per_packet_field_len(packet);
        const uint8_t contract[] = {3, 2, static_cast<uint8_t>(64 | primitive), count};
        wire.insert(wire.begin() + static_cast<std::ptrdiff_t>(start), std::begin(contract), std::end(contract));
        const size_t crc_offset = wire.size() - 4;
        const uint32_t crc = crc32::crc32_software(std::span<const uint8_t>(wire.data(), crc_offset));
        for (size_t i = 0; i < 4; ++i) wire[crc_offset + i] = static_cast<uint8_t>(crc >> (8 * i));
    }
    return wire;
}

std::atomic<size_t> CACHED_ACCEPTS{0};

bool fragmented_cached_probe(size_t additional, size_t largest, uint32_t work) {
    const bool accepted =
        work == memory_admission::WORK_CACHED_TRANSIT && additional <= 1280 && largest <= 256;
    if (accepted) CACHED_ACCEPTS.fetch_add(1, memory_order_relaxed);
    return accepted;
}

void cached_relay_endpoint_count(size_t endpoint_count, bool inline_contract, bool wrapped) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const std::string suffix = std::to_string(endpoint_count) + "_" + (inline_contract ? "true" : "false") + "_" +
                               (wrapped ? "true" : "false");
    const DataEndpoint ep = endpoint("RELAY_CACHED_SINK_" + suffix);
    const DataEndpoint ep2 = endpoint("RELAY_CACHED_SD_" + suffix);
    const DataEndpoint ep3 = endpoint("RELAY_CACHED_HEARTBEAT_" + suffix);
    const DataEndpoint all[] = {ep, ep2, ep3};
    const std::span<const DataEndpoint> endpoints(all, endpoint_count);
    const DataType ty = data_type("RELAY_CACHED_DATA_" + suffix, static_data(1, MessageDataType::Float32), endpoints,
                                  ReliableMode::None, 0);
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    Relay relay(atomic_clock(clock));
    RelaySideOptions opts = RelaySideOptions{}.with_small_packet_transport(64).with_point_to_point();
    opts.max_side_transport_templates = 1;
    const auto ingress = relay.add_side_packed_with_options(
        "can", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, opts);
    auto sent = std::make_shared<std::atomic<size_t>>(0);
    const auto egress = relay.add_side_packed_with_options(
        "uart",
        [sent](std::span<const uint8_t>) -> Result<void> {
            sent->fetch_add(1, memory_order_relaxed);
            return Ok();
        },
        opts);
    unwrap(relay.rx_from_side(
        egress, unwrap(discovery::build_discovery_topology("GS", 0, std::vector{board_node("GS", {ep})}))));
    unwrap(relay.drain_queues_with_timeout(0));
    auto packet = [&](uint64_t timestamp) {
        return unwrap(Packet::make(ty, endpoints, "RELAY_SOURCE", timestamp, f32_bytes(static_cast<float>(timestamp))));
    };
    auto wire = [&](uint64_t timestamp) {
        return cached_inline_test_wire(packet(timestamp),
                                       inline_contract ? std::optional(std::pair<uint8_t, uint8_t>(1, 1)) : std::nullopt);
    };
    unwrap(relay.rx_packed_from_side(ingress, wire(0)));
    unwrap(relay.drain_queues_with_timeout(0));
    unwrap(relay.rx_from_side(ingress, unwrap(discovery::build_discovery_announce("RELAY_SOURCE", 0, {}))));
    unwrap(relay.drain_queues_with_timeout(0));
    // A different warm type evicts the one-entry optional TX dictionary.
    // Only cached bounded work is admitted below; it must forward canonical
    // bytes rather than allocate a replacement compression template.
    const DataType churn_ty = data_type("RELAY_CACHED_CHURN_" + suffix, static_data(1, MessageDataType::Float32),
                                        endpoints, ReliableMode::None, 0);
    const float zero[] = {0.0f};
    const Packet churn = unwrap(Packet::from_f32_slice(churn_ty, zero, endpoints, 0));
    unwrap(relay.rx_packed_from_side(ingress, wire_format::pack_packet(churn).span()));
    unwrap(relay.drain_queues_with_timeout(0));
    EXPECT_EQ((wire(0)[0] & 4) != 0, inline_contract);
    const auto mismatched = cached_inline_test_wire(packet(90), std::pair<uint8_t, uint8_t>(2, 4));
    std::vector<std::vector<uint8_t>> compact_frames;
    if (wrapped) {
        auto [full, unused] = compact_status_frames(packet(0));
        (void)unused;
        unwrap(relay.rx_packed_from_side(ingress, full));
        unwrap(relay.drain_queues_with_timeout(0));
        for (uint64_t ts = 1; ts <= 32; ++ts) compact_frames.push_back(compact_status_frames(packet(ts)).second);
    }
    const size_t before = sent->load(memory_order_relaxed);
    memory_admission::set_probe_v2(wrapped ? compact_cached_probe : fragmented_cached_probe);
    for (uint64_t timestamp = 1; timestamp <= 32; ++timestamp) {
        std::vector<uint8_t> canonical;
        std::span<const uint8_t> input;
        if (wrapped) {
            input = compact_frames[timestamp - 1];
        } else {
            canonical = wire(timestamp);
            input = canonical;
        }
        unwrap(relay.rx_packed_from_side(ingress, input));
        unwrap(relay.drain_queues_with_timeout(0));
    }
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
    EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(ingress, mismatched)));
    const Packet unknown =
        unwrap(Packet::make(ty, endpoints, "UNDISCOVERED_RELAY_SOURCE", 99, f32_bytes(0.0f)));
    EXPECT_TRUE(is_memory_pressure(relay.rx_packed_from_side(ingress, wire_format::pack_packet(unknown).span())));
    unwrap(relay.rx_packed_from_side(ingress, wire(100)));
    clock->store(200'000, memory_order_relaxed);
    EXPECT_TRUE(is_memory_pressure(relay.drain_queues_with_timeout(0)));
    EXPECT_EQ(sent->load(memory_order_relaxed) - before, 32u);
}

std::pair<std::vector<uint8_t>, std::vector<uint8_t>> compact_status_frames(const Packet& packet) {
    auto frames = std::make_shared<std::mutex>();
    auto out = std::make_shared<std::vector<std::vector<uint8_t>>>();
    auto sender = Router::new_with_clock(RouterConfig{}, zero_clock());
    sender->add_side_packed_with_options(
        "wire",
        [frames, out](std::span<const uint8_t> bytes) -> Result<void> {
            const std::lock_guard<std::mutex> guard(*frames);
            out->emplace_back(bytes.begin(), bytes.end());
            return Ok();
        },
        RouterSideOptions{}.with_small_packet_transport(128).with_point_to_point());
    const Packet bootstrap = unwrap(Packet::make(packet.data_type(), packet.endpoints(), packet.sender(), 0,
                                                 bytes_of(packet.payload())));
    unwrap(sender->tx(bootstrap));
    unwrap(sender->tx(packet));
    const std::lock_guard<std::mutex> guard(*frames);
    EXPECT_EQ(out->size(), 2u);
    std::vector<uint8_t> compact = std::move(out->back());
    out->pop_back();
    std::vector<uint8_t> full = std::move(out->back());
    out->pop_back();
    EXPECT_EQ(full[0], 0x60) << "expected FULL template frame";
    EXPECT_EQ(compact[0] & 0xFC, 0x70) << "expected compact status frame";
    return {std::move(full), std::move(compact)};
}

bool compact_cached_probe(size_t additional, size_t largest, uint32_t work) {
    return (work == memory_admission::WORK_GENERAL && additional > 512 && additional <= 1024 && largest <= 256) ||
           fragmented_cached_probe(additional, largest, work);
}

std::vector<discovery::TopologyBoardNode> large_snapshot_graph() {
    std::vector<discovery::TopologyBoardNode> nodes;
    for (int i = 0; i < 16; ++i) {
        std::string name = "NODE_";
        if (i < 10) name += "0";
        name += std::to_string(i) + "_";
        for (int r = 0; r < 12; ++r) name += "long_name";
        nodes.push_back(board_node(std::move(name), {}, {"GB"}));
    }
    return nodes;
}

}  // namespace memory_pressure
#endif
