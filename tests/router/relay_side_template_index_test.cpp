// Port of upstream src/tests/side_template_index.rs as included by
// relay_legacy_contracts.rs (`mod side_template_index_tests`, #[cfg(test)]).
// The fixture only exercises SideTransportState; upstream runs it once per
// including module, so the relay instance is ported as its own suite.
#include <gtest/gtest.h>

#include <cstdint>

#include "relay_legacy_support.hpp"

namespace {

using namespace sedsnet;
using router::SideTransportState;
using side_transport::SideHeaderTemplate;

/// `template`.
SideHeaderTemplate make_template(uint64_t hash) {
    static const uint8_t header[] = {1, 2};
    return side_transport::SideHeaderTemplateView{hash, 0, header}.into_owned();
}

}  // namespace

TEST(RelaySideTemplateIndex, ReceiveEvictionMatchesTransmitterHashOrderNotWireId) {
    SideTransportState tx;
    SideTransportState rx;
    for (auto [hash, id] : {std::pair<uint64_t, uint32_t>{100, 1}, {1, 2}, {50, 3}}) {
        const auto header = make_template(hash);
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

TEST(RelaySideTemplateIndex, ReplacingTemplateIdsAndHashAliasesKeepsIndicesAndTimestampsConsistent) {
    SideTransportState rx;
    rx.insert_rx_template(1, make_template(100), 2);
    rx.insert_rx_template(2, make_template(50), 2);
    rx.rx_last_timestamps.insert_or_assign(1, 123);
    EXPECT_FALSE(rx.insert_rx_template(1, make_template(75), 2));
    EXPECT_FALSE(rx.rx_templates.contains(100));
    EXPECT_FALSE(rx.rx_last_timestamps.contains(1));
    rx.rx_last_timestamps.insert_or_assign(1, 456);
    EXPECT_FALSE(rx.insert_rx_template(3, make_template(75), 2));
    EXPECT_EQ(rx.rx_template_count(), 2u);
    EXPECT_FALSE(rx.rx_templates_by_id.contains(1));
    EXPECT_FALSE(rx.rx_last_timestamps.contains(1));
    auto it = rx.rx_templates.find(75);
    ASSERT_NE(it, rx.rx_templates.end());
    EXPECT_EQ(it->second, 3u);
    EXPECT_TRUE(rx.rx_templates_by_id.contains(2));
}
