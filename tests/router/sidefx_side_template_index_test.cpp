// Port of upstream src/tests/side_template_index.rs.
//
// Upstream includes this file twice, once from src/router.rs and once from
// src/tests/relay_legacy_contracts.rs ("apply the same cache contract
// independently to router and relay state"). Both copies run against the
// one shared `SideTransportState` of the routing engine (the relay is a
// facade over `Router`), so a single port covers both.
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "router.hpp"
#include "side_transport/template.hpp"

namespace sedsnet::router {
namespace {

side_transport::SideHeaderTemplate tmpl(uint64_t hash) {
    static const uint8_t header[] = {1, 2};
    return side_transport::SideHeaderTemplateView{hash, 0, header}.into_owned();
}

TEST(SidefxSideTemplateIndex, ReceiveEvictionMatchesTransmitterHashOrderNotWireId) {
    SideTransportState tx;
    SideTransportState rx;
    const std::pair<uint64_t, uint32_t> entries[] = {{100, 1}, {1, 2}, {50, 3}};
    for (const auto& [hash, id] : entries) {
        const auto header = tmpl(hash);
        tx.insert_tx_template(header, id, 2);
        rx.insert_rx_template(id, header, 2);
    }
    EXPECT_EQ(rx.rx_template_count(), 2u);
    EXPECT_TRUE(rx.rx_templates_by_id.contains(1));
    EXPECT_FALSE(rx.rx_templates_by_id.contains(2));
    EXPECT_TRUE(rx.rx_templates_by_id.contains(3));
    for (const auto& [hash, id] : tx.tx_template_ids) {
        auto it = rx.rx_templates.find(hash);
        ASSERT_NE(it, rx.rx_templates.end());
        EXPECT_EQ(it->second, id);
    }
    // The secondary index stores four bytes per value, not a second header.
    ASSERT_FALSE(rx.rx_templates.empty());
    EXPECT_EQ(sizeof(rx.rx_templates.begin()->second), 4u);
}

TEST(SidefxSideTemplateIndex, ReplacingTemplateIdsAndHashAliasesKeepsIndicesAndTimestampsConsistent) {
    SideTransportState rx;
    rx.insert_rx_template(1, tmpl(100), 2);
    rx.insert_rx_template(2, tmpl(50), 2);
    rx.rx_last_timestamps.insert_or_assign(1, 123);
    EXPECT_FALSE(rx.insert_rx_template(1, tmpl(75), 2));
    EXPECT_FALSE(rx.rx_templates.contains(100));
    EXPECT_FALSE(rx.rx_last_timestamps.contains(1));
    rx.rx_last_timestamps.insert_or_assign(1, 456);
    EXPECT_FALSE(rx.insert_rx_template(3, tmpl(75), 2));
    EXPECT_EQ(rx.rx_template_count(), 2u);
    EXPECT_FALSE(rx.rx_templates_by_id.contains(1));
    EXPECT_FALSE(rx.rx_last_timestamps.contains(1));
    auto it = rx.rx_templates.find(75);
    ASSERT_NE(it, rx.rx_templates.end());
    EXPECT_EQ(it->second, 3u);
    EXPECT_TRUE(rx.rx_templates_by_id.contains(2));
}

}  // namespace
}  // namespace sedsnet::router
