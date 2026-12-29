// Port of upstream tests/accepted_queue_delivery.rs.
//
// Accepted reliable commands keep one owner through route churn and callbacks.
// Each case uses a fresh process because the runtime schema is process-wide:
// upstream re-runs its own binary with `--exact <name>`; here each case is a
// threadsafe-style gtest death test, which re-executes this binary filtered
// to the current test, and the child must exit with status 0.
#include <gtest/gtest.h>

#if SEDSNET_FEATURE_STD

#include <cstdio>
#include <cstdlib>

#include "accepted_queue_handoff.hpp"
#include "accepted_queue_route_churn.hpp"
#include "accepted_queue_withdrawal.hpp"

namespace accepted_queue {

/// `isolated`: runs `run` in a fresh process; it fails unless that process
/// succeeds (its output is shown on failure).
template <class Run>
void isolated(Run run) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            run();
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

}  // namespace accepted_queue

TEST(AcceptedQueueDelivery, NoRoutePreservesAcceptedOrderedPublications) {
    accepted_queue::isolated([] { accepted_queue::route_churn::run(); });
}

TEST(AcceptedQueueDelivery, PostHandoffFailureHasOneReliableOwner) {
    accepted_queue::isolated([] { accepted_queue::handoff::run("after-send"); });
}

TEST(AcceptedQueueDelivery, UnorderedPostHandoffFailureHasOneReliableOwner) {
    accepted_queue::isolated([] { accepted_queue::handoff::run("unordered-after-send"); });
}

TEST(AcceptedQueueDelivery, ConcurrentPublicationsPreserveOrderWithoutStarvingOtherTypes) {
    accepted_queue::isolated([] { accepted_queue::handoff::run("concurrent"); });
}

TEST(AcceptedQueueDelivery, OrderedRouteWithdrawalRequiresARealDestinationAck) {
    accepted_queue::isolated([] { accepted_queue::withdrawal::run(sedsnet::ReliableMode::Ordered); });
}

TEST(AcceptedQueueDelivery, UnorderedRouteWithdrawalRequiresARealDestinationAck) {
    accepted_queue::isolated([] { accepted_queue::withdrawal::run(sedsnet::ReliableMode::Unordered); });
}

#endif  // SEDSNET_FEATURE_STD
