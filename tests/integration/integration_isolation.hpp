// Process isolation for integration tests that inspect process-global
// state. Upstream builds each tests/*.rs file as its own process; the C++
// port links them into one executable, so these tests re-run themselves in
// a fresh child process (gtest's "threadsafe" death-test style re-executes
// the binary with only the current test selected).
#pragma once

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>

namespace sedsnet::integration_test {

/// Set SEDSNET_TEST_NO_ISOLATION=1 to run the body in-process instead, for
/// debugging: a death test reports only the child's exit status, not its
/// assertion messages.
template <class Body>
void run_isolated(Body body) {
    if (std::getenv("SEDSNET_TEST_NO_ISOLATION") != nullptr) {
        body();
        return;
    }
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            body();
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}

}  // namespace sedsnet::integration_test
