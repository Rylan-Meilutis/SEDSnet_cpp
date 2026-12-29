// Port of upstream tests/memory_pressure/topology_recovery.rs:
// topology-request recovery without schema scratch.
#include <algorithm>

#include "memory_pressure_support.hpp"

#if SEDSNET_FEATURE_STD
namespace memory_pressure {
namespace {

Result<void> ok_side(std::span<const uint8_t>) { return Ok(); }

bool topology_only_headroom(size_t additional, size_t largest) { return additional <= 7000 && largest <= 1024; }
bool election_headroom(size_t additional, size_t largest) { return additional <= 9000 && largest <= 2048; }

/// `Arc<Mutex<Vec<String>>>`.
struct Names {
    std::mutex lock;
    std::vector<std::string> names;
    Result<void> extend_from(const Packet& packet) {
        SEDS_TRY_ASSIGN(std::vector<discovery::TopologyBoardNode> boards, discovery::decode_discovery_topology(packet));
        const std::lock_guard<std::mutex> guard(lock);
        for (auto& board : boards) names.push_back(std::move(board.sender_id));
        return Ok();
    }
    void clear() {
        const std::lock_guard<std::mutex> guard(lock);
        names.clear();
    }
    void expect_contains(std::initializer_list<const char*> wanted) {
        const std::lock_guard<std::mutex> guard(lock);
        for (const char* name : wanted) {
            std::string got;
            for (const auto& item : names) got += item + ",";
            EXPECT_NE(std::find(names.begin(), names.end(), name), names.end()) << "missing " << name << ": " << got;
        }
    }
};

/// The 12-node graph of the requester's other network.
std::vector<discovery::TopologyBoardNode> near_graph(DataEndpoint ep) {
    std::vector<discovery::TopologyBoardNode> nodes;
    for (int index = 0; index < 12; ++index) nodes.push_back(board_node("AV_" + std::to_string(index), {ep}, {"GS"}));
    return nodes;
}

void check_topology_request_views(bool preferred, bool overlapping) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint(overlapping ? "TOPOLOGY_UNION_RECOVERY_SINK"
                                     : preferred ? "TOPOLOGY_RECOVERY_SINK"
                                                 : "TOPOLOGY_ELECTION_RECOVERY_SINK");
    RouterConfig cfg = RouterConfig{}.with_sender("GB");
    if (preferred) cfg = cfg.with_preferred_discovery_master("GS");
    auto router = Router::new_with_clock(cfg, zero_clock());
    const auto ingress = router->add_side_packed("can", ok_side);
    auto names = std::make_shared<Names>();
    const auto egress = router->add_side_packet("uart", [names](const Packet& packet) -> Result<void> {
        if (packet.data_type() == DataType::DISCOVERY_TOPOLOGY) return names->extend_from(packet);
        return Ok();
    });
    for (const char* name : {"AB", "DAQ", "VB"}) {
        std::vector<discovery::TopologyBoardNode> boards;
        const std::vector<const char*> members =
            overlapping ? std::vector<const char*>{"AB", "DAQ", "VB"} : std::vector<const char*>{name};
        for (const char* member : members) boards.push_back(board_node(member, {ep}, {"GB"}));
        unwrap(router->rx_from_side(unwrap(discovery::build_discovery_topology(name, 0, boards)), ingress));
    }
    // The requester advertises its other network. None of those nodes belong
    // in the split-horizon response, or in its working-memory estimate.
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_topology("GS", 0, near_graph(ep))), egress));
    unwrap(router->drain_queues_with_timeout(0));
    names->clear();
    memory_admission::set_probe(preferred ? topology_only_headroom : election_headroom);
    // A restarted GS has no graph/dictionary. Its empty request must not
    // require an 8 KiB schema decode before the retained topology is returned.
    unwrap(router->rx_from_side(unwrap(discovery::build_discovery_topology_request("GS", 1)), egress));
    unwrap(router->drain_queues_with_timeout(0));
    names->expect_contains({"AB", "DAQ", "GB", "VB"});
}

void check_topology_request_recovery(bool preferred) { check_topology_request_views(preferred, false); }

TEST(MemoryPressureTopologyRecovery, TopologyRequestRecoversNamedBaselineWithoutSchemaScratch) {
    check_topology_request_recovery(true);
}

TEST(MemoryPressureTopologyRecovery, TopologyRecoveryWithoutPreferredMasterUsesPhasePeak) {
    check_topology_request_recovery(false);
}

TEST(MemoryPressureTopologyRecovery, TopologyRecoveryWithOverlappingPeerViewsUsesUniqueUnion) {
    check_topology_request_views(true, true);
}

TEST(MemoryPressureTopologyRecovery, RelayTopologyRequestRecoversNamedBaselineWithoutSchemaScratch) {
    MEMORY_PRESSURE_LOCK();
    Reset reset;
    const DataEndpoint ep = endpoint("RELAY_TOPOLOGY_RECOVERY_SINK");
    Relay relay(relay::RelayConfig{}.with_sender("GB"), zero_clock());
    const auto ingress = relay.add_side_packed("can", ok_side);
    auto names = std::make_shared<Names>();
    const auto egress = relay.add_side_packed("uart", [names](std::span<const uint8_t> bytes) -> Result<void> {
        SEDS_TRY_ASSIGN(Packet packet, wire_format::unpack_packet(bytes));
        if (packet.data_type() == DataType::DISCOVERY_TOPOLOGY) return names->extend_from(packet);
        return Ok();
    });
    for (const char* name : {"AB", "DAQ", "VB"}) {
        unwrap(relay.rx_from_side(
            ingress, unwrap(discovery::build_discovery_topology(name, 0, std::vector{board_node(name, {ep}, {"GB"})}))));
    }
    // The requester advertises its other network. None of those nodes belong
    // in the split-horizon response, or in its working-memory estimate.
    unwrap(relay.rx_from_side(egress, unwrap(discovery::build_discovery_topology("GS", 0, near_graph(ep)))));
    unwrap(relay.drain_queues_with_timeout(0));
    names->clear();
    memory_admission::set_probe(topology_only_headroom);
    unwrap(relay.rx_from_side(egress, unwrap(discovery::build_discovery_topology_request("GS", 1))));
    unwrap(relay.drain_queues_with_timeout(0));
    names->expect_contains({"AB", "DAQ", "GB", "VB"});
}

TEST(MemoryPressureTopologyRecovery, NamedIdLookupDoesNotCloneSchemaDefinitions) {
    MEMORY_PRESSURE_LOCK();
    const DataEndpoint ep =
        unwrap(config::register_endpoint_with_description("ID_LOOKUP_SINK", "A retained endpoint description", false));
    const DataType ty = unwrap(config::register_data_type_with_description(
        "ID_LOOKUP_VALUE", "A retained type description", static_data(1, MessageDataType::Float32), std::span(&ep, 1),
        ReliableMode::None, 0));
    ALLOCATION_COUNT = 0;
    for (int i = 0; i < 1000; ++i) {
        EXPECT_EQ(DataEndpoint::try_named("ID_LOOKUP_SINK"), std::optional(ep));
        EXPECT_EQ(DataType::try_named("ID_LOOKUP_VALUE"), std::optional(ty));
        EXPECT_EQ(DataType::try_named("ID_LOOKUP_MISSING"), std::nullopt);
    }
    const size_t allocations = take(ALLOCATION_COUNT);
    EXPECT_EQ(allocations, 0u) << "ID-only lookup copied names, descriptions or endpoint arrays";
}

}  // namespace
}  // namespace memory_pressure
#endif
