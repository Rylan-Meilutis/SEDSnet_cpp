// Port of upstream src/tests/discovery_bootstrap_causal.rs: private bounded
// source-level witness; no physical-radio fidelity claim.
//
// Upstream's optional JSON capture (`SEDSNET_BOOTSTRAP_AUDIT_DIR`, plus the
// `observe_ack_old` hook rx_item.rs calls under cfg(test)) is diagnostic
// output only and is not ported; the wire rows the assertions read are kept.
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

std::mutex& case_lock() {
    static std::mutex m;
    return m;
}
constexpr size_t LIMIT = 2048;

struct WireRow {
    size_t sender_index = 0;
    uint32_t type = 0;
    std::optional<uint64_t> id;
    std::optional<wire_format::ReliableHeader> reliable;
    bool dropped = false;
};

struct Fixture {
    std::unique_lock<std::mutex> case_guard;
    std::unique_ptr<CommonSchemaOnly> schema;
    std::vector<std::shared_ptr<Router>> nodes;
    std::shared_ptr<std::atomic<uint64_t>> clock = std::make_shared<std::atomic<uint64_t>>(10000);
    std::shared_ptr<std::mutex> rows_mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<WireRow>> rows = std::make_shared<std::vector<WireRow>>();
    std::vector<std::shared_ptr<std::pair<std::mutex, std::vector<uint64_t>>>> seen;
    std::shared_ptr<std::atomic<uint64_t>> lost = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> drop_third_until;
    DataEndpoint ep;
    DataType ty;
    uint16_t nonce = 0;

    Fixture(size_t count, uint64_t drop_until)
        : case_guard(case_lock()), drop_third_until(std::make_shared<std::atomic<uint64_t>>(drop_until)) {
        // Discovery catalogs carry the whole registry; keep it what it is alone.
        schema = std::make_unique<CommonSchemaOnly>();
        ep = config::register_endpoint("BOOTSTRAP_AUDIT_EP", false).value();
        ty = config::register_data_type_with_description(
                 "BOOTSTRAP_AUDIT_VALUE", "Private ordered default side witness",
                 MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
                 std::span<const DataEndpoint>(&ep, 1), ReliableMode::Ordered, 16)
                 .value();
        const char* names[] = {"audit-writer", "audit-peer", "audit-third"};
        for (size_t i = 0; i < count && i < 3; ++i) {
            auto got = std::make_shared<std::pair<std::mutex, std::vector<uint64_t>>>();
            seen.push_back(got);
            auto c = clock;
            RouterConfig cfg;
            if (nodes.empty()) {
                cfg = RouterConfig::make({});
            } else {
                cfg = RouterConfig::make({router::EndpointHandler::new_packet_handler(
                    ep, [got](const Packet& p) -> Result<void> {
                        std::lock_guard<std::mutex> lock(got->first);
                        got->second.push_back(p.packet_id());
                        return Ok();
                    })});
            }
            nodes.push_back(Router::new_with_clock(cfg.with_sender(names[i]),
                                                   router::make_fn_clock([c]() { return c->load(); })));
        }
        auto bus = std::make_shared<std::pair<std::mutex, std::vector<std::pair<std::weak_ptr<Router>, RouterSideId>>>>();
        for (size_t index = 0; index < nodes.size(); ++index) {
            auto log_mu = rows_mu;
            auto log = rows;
            auto loss = lost;
            auto until = drop_third_until;
            auto c = clock;
            RouterSideOptions opts;
            opts.reliable_enabled = true;
            opts.link_local_enabled = true;
            const RouterSideId side = nodes[index]->add_side_packed_with_options(
                "shared-default",
                [bus, log_mu, log, loss, until, c, index](std::span<const uint8_t> bytes) -> Result<void> {
                    SEDS_TRY_ASSIGN(const wire_format::TelemetryFrameInfo info, wire_format::peek_frame_info(bytes));
                    SEDS_TRY_ASSIGN(const Packet p, wire_format::unpack_packet(bytes));
                    const bool drop = index == 2 && c->load() < until->load() &&
                                      discovery::is_announcer_bootstrap_type(p.data_type());
                    if (bytes.size() > 2048) loss->fetch_add(1);
                    std::vector<std::pair<std::weak_ptr<Router>, RouterSideId>> destinations_snapshot;
                    {
                        std::lock_guard<std::mutex> lock(bus->first);
                        destinations_snapshot = bus->second;
                    }
                    if (!drop) {
                        for (size_t dest = 0; dest < destinations_snapshot.size(); ++dest) {
                            if (dest == index) continue;
                            auto& [weak, dest_side] = destinations_snapshot[dest];
                            Result<void> result = weak.lock()->rx_packed_from_side(bytes, dest_side);
                            if (result.is_err()) {
                                std::lock_guard<std::mutex> lock(*log_mu);
                                if (log->size() < LIMIT) {
                                    log->push_back(WireRow{index, p.data_type().as_u32(), std::nullopt, std::nullopt, false});
                                } else {
                                    loss->fetch_add(1);
                                }
                                return result;
                            }
                        }
                    }
                    std::lock_guard<std::mutex> lock(*log_mu);
                    if (log->size() < LIMIT) {
                        log->push_back(WireRow{index, p.data_type().as_u32(), p.packet_id(), info.reliable, drop});
                    } else {
                        loss->fetch_add(1);
                    }
                    return Ok();
                },
                opts);
            std::lock_guard<std::mutex> lock(bus->first);
            bus->second.emplace_back(nodes[index], side);
        }
        for (auto& node : nodes) EXPECT_TRUE(node->announce_discovery().is_ok());
        drain();
        for (uint8_t value : {1, 2, 3, 4, 3, 2, 1, 0, 1, 2}) {
            Packet p = packet(value);
            EXPECT_TRUE(nodes[0]->set_network_variable(std::move(p)).is_ok());
            drain();
        }
        for (auto& s : seen) {
            std::lock_guard<std::mutex> lock(s->first);
            s->second.clear();
        }
    }

    Packet packet(uint8_t value) {
        nonce += 1;
        const uint64_t now = clock->fetch_add(1) + 1;
        const uint8_t payload[] = {value};
        return Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), nodes[0]->sender_arc().view(), now,
                            sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(payload, 1)))
            .value()
            .with_nonce(nonce);
    }
    void drain() {
        for (int i = 0; i < 8; ++i) {
            for (auto& n : nodes) EXPECT_TRUE(n->process_all_queues().is_ok());
            clock->fetch_add(1);
        }
    }
    bool all_discovered() const {
        for (const auto& n : nodes) {
            auto st = n->state.lock();
            const router::DiscoverySideState* route = st->discovery_routes.find(0);
            if (route == nullptr || route->announcers.size() != nodes.size() - 1) return false;
        }
        return true;
    }
    std::vector<uint64_t> seen_ids(size_t i) const {
        std::lock_guard<std::mutex> lock(seen[i]->first);
        return seen[i]->second;
    }
};

TEST(RoutingDiscoveryBootstrap, DefaultThreeDiscoversAndDeliversHealthy) {
    Fixture f(3, 0);
    EXPECT_TRUE(f.all_discovered()) << "real default shared side never learned both independent announcers";
    std::vector<uint64_t> ids;
    for (uint8_t value : {3, 2, 1, 0}) {
        Packet p = f.packet(value);
        ids.push_back(p.packet_id());
        EXPECT_TRUE(f.nodes[0]->set_network_variable(std::move(p)).is_ok());
        f.drain();
    }
    for (size_t i = 1; i < f.seen.size(); ++i) EXPECT_EQ(f.seen_ids(i), ids);
    EXPECT_EQ(f.lost->load(), 0u);
}

TEST(RoutingDiscoveryBootstrap, PointToPointApplicationAndSchemaStaySequenced) {
    Fixture f(2, 0);
    EXPECT_TRUE(f.all_discovered());
    Packet p = f.packet(42);
    const uint64_t id = p.packet_id();
    EXPECT_TRUE(f.nodes[0]->tx(std::move(p)).is_ok());
    f.drain();
    EXPECT_EQ(f.seen_ids(1), std::vector<uint64_t>{id});
    std::lock_guard<std::mutex> lock(*f.rows_mu);
    bool schema_sequenced = false;
    bool app_sequenced = false;
    for (const WireRow& r : *f.rows) {
        if (!r.id) continue;
        const bool sequenced = r.reliable && r.reliable->seq > 0 && r.reliable->flags == 0;
        if (r.type == 10 && sequenced) schema_sequenced = true;
        if (*r.id == id && sequenced) app_sequenced = true;
    }
    EXPECT_TRUE(schema_sequenced);
    EXPECT_TRUE(app_sequenced);
}

TEST(RoutingDiscoveryBootstrap, ExactFourBootstrapTypesOnly) {
    ensure_common_test_schema();
    for (uint32_t id = 1; id <= 18; ++id) {
        if (auto ty = DataType::try_from_u32(id)) {
            EXPECT_EQ(discovery::is_announcer_bootstrap_type(*ty), id == 7 || id == 8 || id == 9 || id == 17)
                << "type" << id;
        }
    }
}

TEST(RoutingDiscoveryBootstrap, DefaultPeriodicRepairsInitialThirdBootstrapLoss) {
    Fixture f(3, UINT64_MAX);
    EXPECT_FALSE(f.all_discovered());
    f.drop_third_until->store(0);
    // Separate explicit repair scene; original discovery fixture remains 8
    // drain/10 warmups.
    for (int i = 0; i < 30; ++i) {
        f.clock->fetch_add(1000);
        f.drain();
    }
    EXPECT_TRUE(f.all_discovered());
    EXPECT_EQ(f.lost->load(), 0u);
}

}  // namespace
}  // namespace sedsnet::routing_test
