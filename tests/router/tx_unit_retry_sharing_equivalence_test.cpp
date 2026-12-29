// Port of upstream src/tests/unit_retry_sharing_equivalence.rs: the actual
// private unit retry compared with its unchanged former generic body.
#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "reliable_support.hpp"

// Upstream: `#[cfg(all(test, feature = "std"))]`.
#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::router;

using Attempts = Expected<size_t, std::pair<TelemetryError, size_t>>;

/// The former generic body (`F: Fn() -> TelemetryResult<T>` taken by value,
/// so the callable is dropped when it returns).
template <class F>
Attempts former(const Router& router, size_t times, F f) {
    times = routing_config::local_services(router.cfg.role) ? times : std::min<size_t>(times, 1);
    std::optional<std::pair<TelemetryError, size_t>> last_err;
    for (size_t attempt = 0; attempt < times; ++attempt) {
        Result<void> r = f();
        if (r.is_ok()) return Attempts::ok(attempt + 1);
        if (Router::is_transient_tx_error(r.error())) return Attempts::err({std::move(r).error(), attempt + 1});
        last_err = std::make_pair(std::move(r).error(), attempt + 1);
    }
    if (!last_err) std::abort();  // expect("times > 0")
    return Attempts::err(std::move(*last_err));
}

enum class Outcome { Success, Permanent, Busy };

Result<void> outcome(Outcome kind, const SharedStr& identity) {
    switch (kind) {
        case Outcome::Success:
            return Ok();
        case Outcome::Permanent:
            return TelemetryError::GenericError(identity);
        case Outcome::Busy:
            return TelemetryError::Io("side tx busy");
    }
    return Ok();
}

std::pair<std::string, size_t> result_facts(const Attempts& result, const SharedStr& identity) {
    if (result.is_ok()) return {"ok", result.value()};
    const auto& [e, n] = result.error();
    if (e.kind() == TelemetryError::Kind::GenericError && e.generic_text().has_value()) {
        EXPECT_TRUE(e.generic_text()->ptr_eq(identity));
        return {"permanent", n};
    }
    if (e.is(TelemetryError::Kind::Io, "side tx busy")) return {"busy", n};
    ADD_FAILURE() << "unexpected result " << e.to_string();
    return {"unexpected", n};
}

TEST(TxUnitRetrySharingEquivalence, UnitRetryAllAttemptPoliciesAndErrorOwnerMatchFormerGeneric) {
    for (auto role : {routing_config::RoutingRole::Router, routing_config::RoutingRole::Relay}) {
        RouterConfig cfg = RouterConfig::make({});
        cfg.role = role;
        auto router = Router::new_with_clock(cfg, make_fn_clock([] { return uint64_t{1000}; }));
        const std::vector<std::pair<size_t, std::vector<Outcome>>> cases = {
            {1, {Outcome::Success}},
            {4, std::vector<Outcome>(4, Outcome::Permanent)},
            {4, {Outcome::Permanent, Outcome::Success}},
            {4, {Outcome::Busy}},
            {4, {Outcome::Permanent, Outcome::Busy}},
            {1, {Outcome::Permanent}},
            {7, {Outcome::Success}},
        };
        for (const auto& [limit, script] : cases) {
            {
                const SharedStr identity("same immutable error owner");
                size_t old_calls = 0;
                size_t new_calls = 0;
                std::optional<Attempts> old_result = former(*router, limit, [&]() -> Result<void> {
                    const size_t n = old_calls++;
                    return outcome(script.at(n), identity);
                });
                std::optional<Attempts> new_result = router->retry_with_attempts(limit, [&]() -> Result<void> {
                    const size_t n = new_calls++;
                    return outcome(script.at(n), identity);
                });
                EXPECT_EQ(result_facts(*old_result, identity), result_facts(*new_result, identity));
                // Upstream moves both results into `result_facts`, dropping them.
                old_result.reset();
                new_result.reset();
                EXPECT_EQ(old_calls, new_calls);
                EXPECT_EQ(identity.use_count(), 1) << "no clone retained by retry helper";
            }
        }
    }
}

TEST(TxUnitRetrySharingEquivalenceDeathTest, ZeroAttemptsPreservesOriginalPanicWithoutCallback) {
    auto router = Router::new_with_clock(RouterConfig::make({}), make_fn_clock([] { return uint64_t{1000}; }));
    size_t calls = 0;
    // A callback that ran would end the child process with status 0, which
    // is not a death: both forms must die without calling it.
    EXPECT_DEATH(
        {
            (void)former(*router, 0, [&]() -> Result<void> {
                calls += 1;
                std::_Exit(0);
            });
        },
        "");
    EXPECT_DEATH(
        {
            (void)router->retry_with_attempts(0, [&]() -> Result<void> {
                calls += 1;
                std::_Exit(0);
            });
        },
        "");
    EXPECT_EQ(calls, 0u);
}

using Log = std::shared_ptr<std::pair<std::mutex, std::vector<std::string>>>;

void push(const Log& log, const char* what) {
    std::lock_guard<std::mutex> g(log->first);
    log->second.emplace_back(what);
}

/// `Capture`: logs "capture_drop" when dropped (a moved-from capture does
/// not, as Rust's move leaves nothing to drop).
struct Capture {
    Log log;
    explicit Capture(Log l) : log(std::move(l)) {}
    Capture(Capture&& other) noexcept : log(std::move(other.log)) { other.log = nullptr; }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    Capture& operator=(Capture&&) = delete;
    ~Capture() {
        if (log) push(log, "capture_drop");
    }
};

Result<void> tail_or_early(bool old, bool early, const Router& router, Log log, bool fail) {
    Capture capture(log);
    auto callback = [capture = std::move(capture), fail]() -> Result<void> {
        push(capture.log, "callback");
        if (fail) return TelemetryError::Io("side tx busy");
        return Ok();
    };
    // `former` takes the closure by value (moved, dropped inside it); the
    // new helper borrows it (dropped when this function returns).
    Attempts result = old ? former(router, 3, std::move(callback)) : router.retry_with_attempts(3, callback);
    if (early) {
        if (result.is_ok()) return Ok();
        return std::move(result).error().first;
    }
    if (result.is_ok()) return Ok();
    return std::move(result).error().first;
}

TEST(TxUnitRetrySharingEquivalence, OwnedCaptureDropAndTailEarlyReturnTimingMatchFormer) {
    auto router = Router::new_with_clock(RouterConfig::make({}), make_fn_clock([] { return uint64_t{1000}; }));
    for (bool early : {false, true}) {
        for (bool fail : {false, true}) {
            Log old_log = std::make_shared<Log::element_type>();
            Log new_log = std::make_shared<Log::element_type>();
            EXPECT_EQ(tail_or_early(true, early, *router, old_log, fail).is_err(), fail);
            push(old_log, "caller_after_return");
            EXPECT_EQ(tail_or_early(false, early, *router, new_log, fail).is_err(), fail);
            push(new_log, "caller_after_return");
            EXPECT_EQ(old_log->second, new_log->second);
            EXPECT_EQ(new_log->second, (std::vector<std::string>{"callback", "capture_drop", "caller_after_return"}));
        }
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
