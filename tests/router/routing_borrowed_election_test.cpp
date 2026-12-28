// Port of upstream src/tests/borrowed_election.rs: preserve discovery-master
// election semantics while borrowing graph names.
#include <map>

#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using discovery::TopologyBoardNode;

std::string reference_election(const std::string& local_sender, const std::vector<TopologyBoardNode>& boards) {
    std::map<std::string, std::vector<std::string>> nodes;
    for (const auto& board : boards) {
        nodes[board.sender_id];
        for (const auto& peer : board.connections) {
            nodes[peer].push_back(board.sender_id);
            nodes[board.sender_id].push_back(peer);
        }
    }
    nodes[local_sender];
    for (auto& [name, peers] : nodes) {
        (void)name;
        std::sort(peers.begin(), peers.end());
        peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
    }

    std::string best_sender = local_sender;
    size_t best_unreachable = SIZE_MAX;
    size_t best_max_hops = SIZE_MAX;
    size_t best_total_hops = SIZE_MAX;

    for (const auto& [sender, unused] : nodes) {
        (void)unused;
        std::vector<std::string> frontier{sender};
        std::map<std::string, size_t> seen;
        seen[sender] = 0;
        size_t idx = 0;
        while (idx < frontier.size()) {
            const std::string cur = frontier[idx];
            idx += 1;
            const size_t cur_dist = seen[cur];
            auto it = nodes.find(cur);
            if (it != nodes.end()) {
                for (const auto& peer : it->second) {
                    if (seen.find(peer) == seen.end()) {
                        seen[peer] = cur_dist + 1;
                        frontier.push_back(peer);
                    }
                }
            }
        }
        const size_t unreachable = nodes.size() > seen.size() ? nodes.size() - seen.size() : 0;
        size_t max_hops = 0;
        size_t total_hops = 0;
        for (const auto& [n, d] : seen) {
            (void)n;
            max_hops = std::max(max_hops, d);
            total_hops += d;
        }
        const bool better =
            unreachable < best_unreachable || (unreachable == best_unreachable && max_hops < best_max_hops) ||
            (unreachable == best_unreachable && max_hops == best_max_hops && total_hops < best_total_hops) ||
            (unreachable == best_unreachable && max_hops == best_max_hops && total_hops == best_total_hops &&
             sender < best_sender);
        if (better) {
            best_sender = sender;
            best_unreachable = unreachable;
            best_max_hops = max_hops;
            best_total_hops = total_hops;
        }
    }
    return best_sender;
}

TEST(RoutingBorrowedElection, BorrowedElectionMatchesOwnedReferenceForPartialAndMixedGraphs) {
    for (uint32_t seed = 0; seed < 80; ++seed) {
        const size_t width = 1 + seed % 10;
        std::vector<std::string> names;
        for (size_t i = 0; i < width + 3; ++i) {
            if (i % 3 == 0) {
                names.push_back("node_" + std::to_string(i) + "_\xCE\xB1");
            } else {
                names.push_back("node_" + std::to_string(i));
            }
        }
        uint32_t random = seed + 1;
        std::vector<TopologyBoardNode> boards;
        for (size_t i = 0; i < width; ++i) {
            random = random * 1664525u + 1013904223u;
            std::vector<std::string> connections;
            const uint32_t n = random % 7;
            for (uint32_t k = 0; k < n; ++k) {
                random = random * 1664525u + 1013904223u;
                connections.push_back(names[random % names.size()]);
            }
            if (seed % 4 == 0) connections.push_back(names[i]);
            if (!connections.empty()) connections.push_back(connections.front());
            TopologyBoardNode board;
            board.sender_id = names[i];
            board.connections = std::move(connections);
            boards.push_back(std::move(board));
        }
        if (seed % 3 == 0) boards.push_back(boards[0]);
        if (seed % 2 == 0) std::reverse(boards.begin(), boards.end());
        const auto before = boards;
        for (const std::string& local : {names[0], std::string("LOCAL_ONLY"), std::string("")}) {
            EXPECT_EQ(discovery::elect_discovery_master(local, boards), reference_election(local, boards))
                << "election changed for seed " << seed << ", local " << local;
        }
        EXPECT_EQ(boards, before) << "election changed its borrowed input";
    }
    EXPECT_EQ(discovery::elect_discovery_master("LOCAL", std::span<const TopologyBoardNode>()), "LOCAL");
}

}  // namespace
}  // namespace sedsnet::routing_test
