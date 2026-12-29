// Port of src/router/reliable_state.rs: end-to-end record allocation and the
// reliable local-admission lease.
#include <new>
#include "platform.hpp"

#include "router.hpp"
#include "router/test_hooks.hpp"

namespace sedsnet::router {

Result<std::unique_ptr<EndToEndReliableSent>> EndToEndReliableSent::try_box(EndToEndReliableSent self) {
    // Keeping the retained packet inline makes each map leaf large; small
    // independent records avoid that contiguous allocation on fragmented
    // embedded heaps. A failed record allocation remains retryable pressure.
    auto* raw = new (std::nothrow) EndToEndReliableSent(std::move(self));
    if (raw == nullptr) return Err(TelemetryError::Io("memory pressure"));
    return std::unique_ptr<EndToEndReliableSent>(raw);
}

Result<void> ReliableLocalAdmissionGuard::check_locked(const RouterInner& state) const {
#if SEDSNET_TEST_HOOKS && SEDSNET_FEATURE_STD
    LOCAL_ADMISSION_CHECKS += 1;
#endif
    auto it = state.reliable_return_routes.find(packet_id);
    if (it != state.reliable_return_routes.end() && it->second.local_admission_token == token &&
        !it->second.admission_cancelled) {
        return Ok();
    }
    return Err(TelemetryError::Io("side changed during rx"));
}

Result<void> ReliableLocalAdmissionGuard::check() const { return check_locked(router->state.lock().get()); }

Result<void> ReliableLocalAdmissionGuard::begin_commit(bool local_accepted) const {
    auto state = router->state.lock();
    SEDS_TRY(check_locked(state.get()));
    auto it = state->reliable_return_routes.find(packet_id);
    if (it == state->reliable_return_routes.end()) SEDSNET_PANIC("checked lease");  // expect("checked lease")
    it->second.admission_committing = true;
    it->second.local_admission_completed |= local_accepted;
    return Ok();
}

void ReliableLocalAdmissionGuard::end_commit() const {
    auto state = router->state.lock();
    auto it = state->reliable_return_routes.find(packet_id);
    if (it != state->reliable_return_routes.end() && it->second.local_admission_token == token) {
        it->second.admission_committing = false;
    }
}

ReliableLocalAdmissionGuard::~ReliableLocalAdmissionGuard() {
    if (router == nullptr) return;  // moved from
    auto state = router->state.lock();
    bool cancelled = false;
    auto it = state->reliable_return_routes.find(packet_id);
    if (it != state->reliable_return_routes.end() && it->second.local_admission_token == token) {
        it->second.local_admission_token = 0;
        it->second.admission_committing = false;
        cancelled = it->second.admission_cancelled;
    }
    if (cancelled) {
        state->reliable_return_routes.erase(packet_id);
        VecDeque<uint64_t>& order = state->reliable_return_route_order;
        size_t i = 0;
        while (i < order.len()) {
            if (order[i] == packet_id) {
                (void)order.remove(i);
            } else {
                i += 1;
            }
        }
    }
}

}  // namespace sedsnet::router
