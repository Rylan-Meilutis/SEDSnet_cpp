// Port of upstream src/tests/router_cold_cycle_trace/held_callbacks.rs.
//
// Held endpoint cancellation and commit reservations.
#include <gtest/gtest.h>

#include <future>
#include <stdexcept>
#include <thread>

#include "tx_cold_cycle_support.hpp"

namespace {

using namespace sedsnet;
using namespace sedsnet::router;
using namespace sedsnet::test::cold_cycle;
using namespace std::chrono_literals;

void held_endpoint_cancellation(bool replace) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_CANCEL_ENDPOINT", false));
    DataType ty = register_u8_type("GENERIC_CANCEL_VALUE", ep, ReliableMode::Ordered, 16);
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [entered, release](const Packet&) -> Result<void> {
        entered->send();
        release->recv();
        return Ok();
    }));
    RouterConfig config = RouterConfig::make(std::move(handlers)).with_sender("cancel-reader");
    std::shared_ptr<Router> node = Router::new_with_clock(config, make_fn_clock([] { return uint64_t{99}; }));
    Wire old_wire = new_wire();
    const RouterSideId side = node->add_side_packed_with_options(
        "old",
        [old_wire](std::span<const uint8_t> bytes) -> Result<void> {
            old_wire->push(bytes);
            return Ok();
        },
        RouterSideOptions{}.with_small_packet_transport(192));
    Packet packet = make_packet(ty, ep, "cancel-writer", 99, one_byte(1), 51);
    const uint64_t id = packet.packet_id();
    const uint64_t self_hash = Router::sender_hash(node->sender().view());
    RouterItem data = unwrap(
        node->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), std::span(&self_hash, 1)));
    const std::vector<uint8_t> wire = item_wire(data);
    std::shared_ptr<Router> worker = node;
    auto join = std::async(std::launch::async, [worker, wire, side] { return worker->rx_packed_from_side(wire, side); });
    ASSERT_TRUE(entered->recv_timeout(2s));
    Wire new_wire_buf = new_wire();
    auto completed = std::make_shared<std::atomic<bool>>(false);
    if (replace) {
        unwrap(node->remove_side(side));
        std::weak_ptr<Router> weak = node;
        const RouterSideId new_side = node->add_side_packed_with_options(
            "replacement",
            [new_wire_buf, weak, completed, id](std::span<const uint8_t> bytes) -> Result<void> {
                bool done;
                {
                    auto st = weak.lock()->state.lock();
                    auto it = st->reliable_return_routes.find(id);
                    done = it != st->reliable_return_routes.end() && it->second.delivery_completed;
                }
                completed->store(done, std::memory_order_relaxed);
                new_wire_buf->push(bytes);
                return Ok();
            },
            RouterSideOptions{}.with_small_packet_transport(192));
        EXPECT_EQ(new_side, side);
    } else {
        unwrap(node->set_side_ingress_enabled(side, false));
    }
    release->send();
    Result<void> result = join.get();
    EXPECT_TRUE(result.is_err());
    auto receipts = [&](const Wire& w) {
        auto frames = w->snapshot();
        return std::count_if(frames.begin(), frames.end(), [&](const auto& b) { return is_ack_for(b, id); });
    };
    // A deferred stale receipt would be just as wrong as an immediate one.
    unwrap(node->dispatch_tx_queue_with_timeout(0));
    unwrap(node->process_rx_queue());
    unwrap(node->dispatch_tx_queue_with_timeout(0));
    const auto escaped = receipts(old_wire) + receipts(new_wire_buf);
    std::cerr << "HELD_ENDPOINT_CANCEL replace=" << replace << " escaped_receipts=" << escaped
              << " completion_observed=" << completed->load(std::memory_order_relaxed)
              << " result=" << (result.is_ok() ? "Ok" : result.error().to_string()) << "\n";
    EXPECT_EQ(escaped, 0) << "cancelled endpoint admission cannot emit a final receipt";
    EXPECT_FALSE(completed->load(std::memory_order_relaxed));
    EXPECT_EQ(node->state.lock()->reliable_return_routes.count(id), 0u);
}

TEST(TxColdCycleHeldCallbacks, CycleHeldEndpointRemoveReaddCannotAckAfterCancellation) {
    held_endpoint_cancellation(true);
}

TEST(TxColdCycleHeldCallbacks, CycleHeldEndpointIngressDisableCannotAckAfterCancellation) {
    held_endpoint_cancellation(false);
}

TEST(TxColdCycleHeldCallbacks, CycleUnreliablePackedFastPathNeverChecksAdmissionOrCreatesTokens) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_UNRELIABLE_ENDPOINT", false));
    DataType ty = unwrap(config::register_data_type_with_description(
        "GENERIC_UNRELIABLE_VALUE", "", MessageElement::Dynamic(MessageDataType::UInt8, MessageClass::Data),
        std::span<const DataEndpoint>(&ep, 1), ReliableMode::None, 16));
    auto received = std::make_shared<std::atomic<uint64_t>>(0);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [received](const Packet&) -> Result<void> {
        received->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    std::shared_ptr<Router> node = Router::make(RouterConfig::make(std::move(handlers)).with_sender("fast-reader"));
    const RouterSideId side =
        node->add_side_packed("input", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    const size_t before = LOCAL_ADMISSION_CHECKS;
    for (uint64_t i = 0; i < 100; ++i) {
        Packet packet = make_packet(ty, ep, "fast-writer", i,
                                    sedsnet::SharedSlice<uint8_t>::from_vector(
                                        std::vector<uint8_t>(1024, static_cast<uint8_t>(i))),
                                    static_cast<uint16_t>(i));
        auto bytes = wire_format::pack_packet(packet);
        unwrap(node->rx_packed_from_side(bytes.span(), side));
    }
    EXPECT_EQ(received->load(std::memory_order_relaxed), 100u);
    EXPECT_EQ(LOCAL_ADMISSION_CHECKS, before);
    auto state = node->state.lock();
    EXPECT_EQ(state->local_admission_sequence, 0u);
    EXPECT_TRUE(state->reliable_return_routes.empty());
}

void held_commit_transport(uint8_t outcome) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_COMMIT_ENDPOINT", false));
    DataType ty = register_u8_type("GENERIC_COMMIT_VALUE", ep, ReliableMode::Ordered, 16);
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); }));
    std::shared_ptr<Router> node = Router::new_with_clock(
        RouterConfig::make(std::move(handlers)).with_sender("commit-reader"), make_fn_clock([] { return uint64_t{99}; }));
    unwrap(node->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY));
    const RouterSideId parent = node->add_side_packed_with_options(
        "parent", [](std::span<const uint8_t>) -> Result<void> { return Ok(); },
        RouterSideOptions{}.with_small_packet_transport(192));
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    const RouterSideId child = node->add_side_packed_with_options(
        "child",
        [ty, entered, release, outcome](std::span<const uint8_t> bytes) -> Result<void> {
            if (envelope_is(bytes, ty)) {
                entered->send();
                release->recv();
                switch (outcome) {
                    case 1:
                        return Err(TelemetryError::Io("side tx busy"));
                    case 2:
                        // panic!("expected transport unwind")
                        throw std::runtime_error("expected transport unwind");
                    default:
                        break;
                }
            }
            return Ok();
        },
        RouterSideOptions{}.with_small_packet_transport(192));
    const RouterSideId unrelated =
        node->add_side_packed("unrelated", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    discovery::AddressAdvertisement ad;
    ad.hostname = "commit-child";
    ad.address = 0x777;
    ad.requested_address = 0x777;
    ad.mode = 2;
    ad.state = 1;
    ad.birth_ms = 1;
    ad.owner_hash = 0x777;
    ad.reachable_endpoints = {ep};
    ad.reachable_network_variables = {ty};
    ad.reachable_timesync_sources = {};
    ad.link_capabilities = RouterSideOptions{}.with_small_packet_transport(192).link_capabilities();
    unwrap(node->rx_from_side(unwrap(discovery::build_discovery_address("commit-child", 1, ad)), child));
    Packet packet = make_packet(ty, ep, "commit-writer", 99, one_byte(1), 52);
    const uint64_t id = packet.packet_id();
    const uint64_t targets[2] = {Router::sender_hash(node->sender().view()), Router::sender_hash("commit-child")};
    RouterItem data =
        unwrap(node->attach_wire_contract_to_item(RouterItem::from_packet(std::move(packet)), std::span(targets)));
    const std::vector<uint8_t> wire = item_wire(data);
    std::shared_ptr<Router> worker = node;
    auto join =
        std::async(std::launch::async, [worker, wire, parent] { return worker->rx_packed_from_side(wire, parent); });
    ASSERT_TRUE(entered->recv_timeout(2s));
    {
        auto state = node->state.lock();
        const auto& route = state->reliable_return_routes.at(id);
        EXPECT_TRUE(route.admission_committing);
        EXPECT_NE(route.local_admission_token, 0u);
    }
    EXPECT_TRUE(node->remove_side(parent).is_err());
    EXPECT_TRUE(node->set_side_ingress_enabled(parent, false).is_err());
    EXPECT_TRUE(node->set_side_egress_enabled(parent, false).is_err());
    unwrap(node->remove_side(unrelated));
    // A different priority200 logical Stop is accepted while the first transport
    // callback is held; the commit lease is not a Router mutex/global RX gate.
    DataEndpoint stop_ep = unwrap(config::register_endpoint("GENERIC_COMMIT_STOP_ENDPOINT", false));
    DataType stop_ty = register_u8_type("GENERIC_COMMIT_STOP", stop_ep, ReliableMode::Ordered, 200);
    unwrap(node->enable_network_variable(stop_ty, NetworkVariablePermissions::READ_ONLY));
    auto stops = std::make_shared<std::atomic<uint64_t>>(0);
    unwrap(node->on_network_variable_update(stop_ty, [stops](const Packet&) -> Result<void> {
        stops->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    Packet stop = make_packet(stop_ty, stop_ep, "stop-writer", 99, one_byte(1), 53);
    unwrap(node->rx_from_side(stop, parent));
    unwrap(node->process_rx_queue());
    EXPECT_EQ(stops->load(std::memory_order_relaxed), 1u);
    release->send();
    // `join()`: Err when the worker unwound.
    bool panicked = false;
    std::optional<Result<void>> result;
    try {
        result.emplace(join.get());
    } catch (const std::exception&) {
        panicked = true;
    }
    if (outcome == 2) {
        EXPECT_TRUE(panicked);
    } else {
        ASSERT_FALSE(panicked);
        std::cerr << "COMMIT_TRANSPORT outcome=" << unsigned(outcome)
                  << " result=" << (result->is_ok() ? "Ok" : result->error().to_string()) << "\n";
    }
    {
        auto state = node->state.lock();
        for (const auto& [rid, route] : state->reliable_return_routes) {
            EXPECT_TRUE(route.local_admission_token == 0 && !route.admission_committing) << "route " << rid;
        }
    }
    unwrap(node->set_side_ingress_enabled(parent, false));
    unwrap(node->set_side_egress_enabled(parent, false));
    unwrap(node->remove_side(parent));
}

TEST(TxColdCycleHeldCallbacks, CycleCommitReservationReleasesAfterSuccess) { held_commit_transport(0); }

TEST(TxColdCycleHeldCallbacks, CycleCommitReservationReleasesAfterTransportRefusal) { held_commit_transport(1); }

TEST(TxColdCycleHeldCallbacks, CycleCommitReservationReleasesAfterUnwind) { held_commit_transport(2); }

TEST(TxColdCycleHeldCallbacks, CycleCommitReservationReleasesAfterAckBudgetRefusal) {
    DataEndpoint ep = unwrap(config::register_endpoint("GENERIC_ACK_REFUSAL_ENDPOINT", false));
    DataType ty = register_u8_type("GENERIC_ACK_REFUSAL_VALUE", ep, ReliableMode::Ordered, 16);
    struct WeakSlot {
        std::mutex m;
        std::weak_ptr<Router> weak;
    };
    auto slot = std::make_shared<WeakSlot>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [slot](const Packet&) -> Result<void> {
        std::shared_ptr<Router> node;
        {
            std::lock_guard<std::mutex> g(slot->m);
            node = slot->weak.lock();
        }
        auto state = node->state.lock();
        state->memory.max_queue_budget = state->shared_queue_bytes_used();
        return Ok();
    }));
    std::shared_ptr<Router> node =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("ack-refusal-reader"),
                               make_fn_clock([] { return uint64_t{99}; }));
    {
        std::lock_guard<std::mutex> g(slot->m);
        slot->weak = node;
    }
    const RouterSideId side =
        node->add_side_packed("parent", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    Packet packet = make_packet(ty, ep, "ack-refusal-writer", 99, one_byte(1), 54);
    const uint64_t id = packet.packet_id();
    EXPECT_TRUE(node->rx_from_side(packet, side).is_err());
    {
        auto state = node->state.lock();
        const auto& route = state->reliable_return_routes.at(id);
        EXPECT_EQ(route.local_admission_token, 0u);
        EXPECT_FALSE(route.admission_committing);
        EXPECT_FALSE(route.delivery_completed);
        EXPECT_TRUE(state->transmit_queue.is_empty());
    }
    unwrap(node->set_side_ingress_enabled(side, false));
    unwrap(node->set_side_egress_enabled(side, false));
    unwrap(node->remove_side(side));
}

}  // namespace
