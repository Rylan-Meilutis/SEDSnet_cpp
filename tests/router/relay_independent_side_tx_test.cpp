// Port of upstream src/tests/independent_side_tx_relay.rs: a blocked
// transport does not block an independent relay side but serializes itself
// (a std-gated relay_legacy_contracts.rs submodule).
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>

#include "relay_legacy_support.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using namespace sedsnet::relay_test;

/// `mpsc::channel::<()>` with `recv_timeout`.
class Signal {
public:
    void send() {
        std::lock_guard<std::mutex> lk(m_);
        count_ += 1;
        cv_.notify_all();
    }
    bool recv_timeout(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(m_);
        if (!cv_.wait_for(lk, timeout, [&] { return count_ != 0; })) return false;
        count_ -= 1;
        return true;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t count_ = 0;
};

}  // namespace

TEST(RelayIndependentSideTx, BlockedTransportDoesNotBlockAnIndependentSideButSerializesItself) {
    // `struct Frozen`: a clock pinned at zero.
    auto r = std::make_shared<Relay>(router::make_fn_clock([] { return uint64_t{0}; }));
    auto entered = std::make_shared<Signal>();
    auto release = std::make_shared<Signal>();
    const auto a = r->add_side_packet("blocked Ethernet", [entered, release](const Packet&) -> Result<void> {
        entered->send();
        // `recv_timeout(3s).unwrap()`
        if (!release->recv_timeout(std::chrono::seconds(3))) std::abort();
        return Ok();
    });
    auto hits = std::make_shared<std::atomic<size_t>>(0);
    const auto b = r->add_side_packet("independent radio", [hits](const Packet&) -> Result<void> {
        hits->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    auto endpoint = config::register_endpoint("SIDE_GATE_relay_DEST", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto ty = config::register_data_type_with_description(
        "SIDE_GATE_relay_VALUE", "independent callback test",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps, ReliableMode::None, 16);
    ASSERT_TRUE(ty.is_ok());
    const uint8_t one[] = {1};
    auto packet = Packet::new_local(ty.value(), message_meta(ty.value()).endpoints_owned(), SharedStr("GS"), 1,
                                    config::StandardSmallPayload::make(one));
    ASSERT_TRUE(packet.is_ok());
    const RouterItem data = RouterItem::from_packet(packet.value());
    auto worker = std::async(std::launch::async, [r, a, data] { return send_reliable_to_side(*r, a, data, true); });
    ASSERT_TRUE(entered->recv_timeout(std::chrono::seconds(3)));
    EXPECT_TRUE(r->core.side_tx_active());
    EXPECT_TRUE(r->remove_side(a).is_err()) << "busy side must not be replaced mid-callback";
    auto other = send_reliable_to_side(*r, b, data, true);
    auto same = send_reliable_to_side(*r, a, data, true);
    EXPECT_TRUE(r->core.side_tx_active()) << "finishing B must not clear the still-active A callback";
    release->send();
    EXPECT_TRUE(worker.get().is_ok());
    EXPECT_TRUE(same.is_err()) << "callbacks on one side must never overlap";
    EXPECT_TRUE(other.is_ok()) << "unrelated side refused: " << (other.is_err() ? other.error().to_string() : "");
    EXPECT_EQ(hits->load(std::memory_order_relaxed), 1u);
    EXPECT_FALSE(r->core.side_tx_active());
    ASSERT_TRUE(r->remove_side(a).is_ok());
    const auto reused = r->add_side_packet("replacement", [hits](const Packet&) -> Result<void> {
        hits->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    });
    EXPECT_EQ(reused, a);
    ASSERT_TRUE(send_reliable_to_side(*r, reused, data, true).is_ok());
    EXPECT_EQ(hits->load(std::memory_order_relaxed), 2u);
}

#endif  // SEDSNET_FEATURE_STD
