// Tests for router/side_stats.rs, router/stats.rs and router/memory_stats.rs.
// `bytes_per_second_matches_the_128_bit_formula` is upstream's inline
// `side_stats::rate_tests`; the memory-layout checks pin the exact text of
// `Router::export_memory_layout_json` (field order and integer formatting),
// which the C API exports byte for byte.
#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "router.hpp"

namespace sedsnet::router {
namespace {

TEST(SidefxStats, bytes_per_second_matches_the_128_bit_formula) {
    auto reference = [](uint64_t bytes, uint64_t ms) -> uint64_t {
        const unsigned __int128 q = static_cast<unsigned __int128>(bytes) * 1000 / ms;
        return q > UINT64_MAX ? UINT64_MAX : static_cast<uint64_t>(q);
    };
    const uint64_t limit = UINT64_MAX / 1000;
    for (uint64_t bytes : {uint64_t{0}, uint64_t{1}, uint64_t{999}, uint64_t{1'000'000}, limit - 1, limit, limit + 1,
                           UINT64_MAX}) {
        for (uint64_t ms : {uint64_t{1}, uint64_t{2}, uint64_t{3}, uint64_t{999}, uint64_t{1000}, uint64_t{1001},
                            UINT64_MAX}) {
            EXPECT_EQ(bytes_per_second(bytes, ms), reference(bytes, ms)) << bytes << " " << ms;
        }
    }
}

/// The keys of a flat JSON object, in order.
std::vector<std::string> json_keys(const std::string& json) {
    std::vector<std::string> keys;
    size_t pos = 0;
    while ((pos = json.find('"', pos)) != std::string::npos) {
        const size_t end = json.find('"', pos + 1);
        if (end == std::string::npos) break;
        if (end + 1 < json.size() && json[end + 1] == ':') keys.push_back(json.substr(pos + 1, end - pos - 1));
        pos = end + 1;
    }
    return keys;
}

const std::vector<std::string> kMemoryLayoutKeys = {
    "kind",
    "shared_queue_bytes_used", "shared_queue_bytes_allocated",
    "rx_queue_bytes_used", "rx_queue_bytes_allocated", "rx_queue_len",
    "isr_rx_queue_bytes_used", "isr_rx_queue_bytes_allocated", "isr_rx_queue_len",
    "tx_queue_bytes_used", "tx_queue_bytes_allocated", "tx_queue_len",
    "replay_queue_bytes_used", "replay_queue_bytes_allocated", "replay_queue_len",
    "recent_rx_bytes_used", "recent_rx_bytes_allocated", "recent_rx_len",
    "reliable_rx_buffer_bytes_used", "reliable_rx_buffer_bytes_allocated", "reliable_rx_buffer_len",
    "discovery_bytes_used", "discovery_bytes_allocated",
    "schema_bytes_used", "schema_bytes_allocated",
    "network_variable_cache_bytes_used", "network_variable_cache_bytes_allocated", "network_variable_cache_len",
};

TEST(SidefxStats, memory_layout_json_matches_upstream_field_order) {
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), make_fn_clock([] { return uint64_t{0}; }));
    const std::string json = router->export_memory_layout_json();
    EXPECT_EQ(json_keys(json), kMemoryLayoutKeys);
    EXPECT_EQ(json.rfind("{\"kind\":\"router\",\"shared_queue_bytes_used\":", 0), 0u) << json;
    EXPECT_EQ(json.back(), '}');
    // No whitespace anywhere: upstream writes the object with `format_args!`.
    EXPECT_EQ(json.find(' '), std::string::npos) << json;
    // The allocated fields that report the shared budget all carry the same
    // integer, as upstream (`memory.max_queue_budget`).
    const auto counters = router->memory_counters();
    const std::string budget = std::to_string(counters[1]);
    for (const char* key : {"shared_queue_bytes_allocated", "isr_rx_queue_bytes_allocated", "replay_queue_bytes_allocated",
                            "reliable_rx_buffer_bytes_allocated", "discovery_bytes_allocated", "schema_bytes_allocated",
                            "network_variable_cache_bytes_allocated"}) {
        const std::string needle = std::string("\"") + key + "\":" + budget;
        const bool found = json.find(needle + ",") != std::string::npos || json.find(needle + "}") != std::string::npos;
        EXPECT_TRUE(found) << key << " in " << json;
    }
}

TEST(SidefxStats, relay_memory_layout_json_reports_its_kind) {
    auto relay = Router::new_with_clock(RouterConfig::relay().with_sender("RELAY"), make_fn_clock([] { return uint64_t{0}; }));
    const std::string json = relay->export_memory_layout_json();
    EXPECT_EQ(json_keys(json), kMemoryLayoutKeys);
    EXPECT_EQ(json.rfind("{\"kind\":\"relay\",", 0), 0u) << json;
}

TEST(SidefxStats, counters_start_with_their_version_word) {
    auto router = Router::new_with_clock(RouterConfig::make({}).with_sender("GS"), make_fn_clock([] { return uint64_t{0x1'0000'0002}; }));
    const auto queue = router->queue_counters();
    EXPECT_EQ(queue[0], 1u);
    EXPECT_EQ(queue[1], 0u);
    EXPECT_EQ(queue[2], 0u);
    // The monotonic clock words.
    EXPECT_EQ(queue[14], 2u);
    EXPECT_EQ(queue[15], 1u);
    const auto memory = router->memory_counters();
    EXPECT_EQ(memory[0], 1u);
    EXPECT_FALSE(router->has_queued_work());
    EXPECT_FALSE(router->client_stats("NOBODY").has_value());
    EXPECT_TRUE(router->export_reliable_pending_stats().empty());
    std::array<diagnostics::ReliablePendingRow, 2> rows{};
    rows[1].packet_id = 7;
    EXPECT_EQ(router->copy_reliable_pending_stats(0, rows), 0u);
    EXPECT_EQ(rows[1], diagnostics::ReliablePendingRow{});
}

}  // namespace
}  // namespace sedsnet::router
