// Port of upstream tests/managed_admission.rs.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "config.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// `#![cfg(feature = "std")]` upstream.
#if SEDSNET_FEATURE_STD
namespace sedsnet::managed_admission_test {
namespace {

using router::NetworkVariablePermissions;
using router::Router;
using router::RouterConfig;

template <class T>
T must(Result<T> r) {
    if (r.is_err()) {
        ADD_FAILURE() << r.error().to_string();
        std::abort();
    }
    return std::move(r).value();
}

bool bounded_control_only(size_t additional, size_t largest, uint32_t kind) {
    return (kind == memory_admission::WORK_SMALL_PROTECTED && additional >= 2048 && additional <= 2432 &&
            largest <= 160) ||
           (kind == memory_admission::WORK_GENERAL && additional <= 512 && largest <= 160);
}

struct Reset {
    ~Reset() { memory_admission::set_probe_v2(nullptr); }
};

Result<void> ignore_bytes(std::span<const uint8_t>) { return Ok(); }

// A separate test process owns the global allocator probe.
TEST(ManagedAdmission, LowSchemaPriorityManagedControlRetainsBoundedReservedAdmission) {
    std::array<DataEndpoint, 3> endpoints{};
    const char* names[] = {"FLIGHT", "STORAGE", "GROUND"};
    for (size_t i = 0; i < endpoints.size(); ++i) endpoints[i] = must(config::register_endpoint(names[i], false));
    const DataType ty = must(config::register_data_type_with_description(
        "MANAGED_LOW_PRIORITY_ADMISSION", "", MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data),
        endpoints, ReliableMode::Ordered, 16));
    auto router = Router::make(RouterConfig::make({}).with_sender("GATEWAY"));
    ASSERT_TRUE(router->enable_network_variable(ty, NetworkVariablePermissions::READ_ONLY).is_ok());
    auto effects = std::make_shared<std::atomic<size_t>>(0);
    auto applied = effects;
    ASSERT_TRUE(router
                    ->on_network_variable_update(ty,
                                                 [applied](const Packet&) -> Result<void> {
                                                     applied->fetch_add(1, std::memory_order_relaxed);
                                                     return Ok();
                                                 })
                    .is_ok());
    const auto side = router->add_side_packed("uart", ignore_bytes);
    const auto wire = wire_format::pack_packet(
        must(Packet::make(ty, endpoints, "GS", 1, SharedSlice<uint8_t>::copy_from(std::initializer_list<uint8_t>{1}))));
    // Allocate queue backing before the pressure event, as in the warmed gateway.
    ASSERT_TRUE(router->rx_packed_queue_from_side(wire, side).is_ok());
    router->clear_queues();
    auto ordinary = Router::make(RouterConfig::make({}).with_sender("ORDINARY"));
    const auto ordinary_side = ordinary->add_side_packed("uart", ignore_bytes);
    ASSERT_TRUE(ordinary->rx_packed_queue_from_side(wire, ordinary_side).is_ok());
    ordinary->clear_queues();
    Reset reset;
    memory_admission::set_probe_v2(&bounded_control_only);
    auto admitted = router->rx_packed_queue_from_side(wire, side);
    ASSERT_TRUE(admitted.is_ok())
        << "managed controls retain their complete bounded estimate but use reserved headroom: "
        << admitted.error().to_string();
    EXPECT_TRUE(ordinary->rx_packed_queue_from_side(wire, ordinary_side).is_err())
        << "a low-priority type without a registered managed role cannot borrow the control reserve";
    auto service = router->drain_queues_with_timeout(0);
    EXPECT_EQ(effects->load(std::memory_order_relaxed), 1u)
        << "protected receive must remain protected through full payload decode and application: "
        << (service.is_ok() ? std::string("Ok(())") : service.error().to_string());
    ASSERT_TRUE(service.is_ok()) << service.error().to_string();
    std::vector<uint8_t> corrupt(wire.begin(), wire.end());
    corrupt.back() ^= 1;
    EXPECT_TRUE(router->rx_packed_queue_from_side(corrupt, side).is_err())
        << "reserved admission does not bypass CRC validation";
}

}  // namespace
}  // namespace sedsnet::managed_admission_test
#endif
