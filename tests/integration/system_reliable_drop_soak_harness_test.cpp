// Port of upstream tests/rust-system-test/reliable_drop_tests/soak_harness.rs:
// the soak link policy and compact side-transport soak harness (the
// harness itself is in system_reliable_drop_soak_harness.hpp).
#include "system_reliable_drop_soak_harness.hpp"

#if SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC

namespace sedsnet::system_reliable_drop {
namespace {

TEST(SystemReliableDropSoakHarness, TemplateEnabledOrderedStreamUsesSelfDescribingHeaders) {
    ensure_common_test_schema();
    exercise_compact_side_transport_in_soak(new_now());
}

}  // namespace
}  // namespace sedsnet::system_reliable_drop

#endif  // SEDSNET_FEATURE_STD && SEDSNET_FEATURE_TIMESYNC
