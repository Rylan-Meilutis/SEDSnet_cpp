// Port of upstream src/tests/topology_scratch_sharing_equivalence.rs: exact
// former estimator oracle, with complete peer lookup chronology.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "discovery.hpp"
#include "test_support.hpp"

#if SEDSNET_FEATURE_STD

using namespace sedsnet;
using namespace sedsnet::discovery;

namespace {

size_t sadd(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }
size_t smul(size_t a, size_t b) { return (b != 0 && a > SIZE_MAX / b) ? SIZE_MAX : a * b; }
/// `checked_next_power_of_two().unwrap_or(usize::MAX)`.
size_t grow(size_t bytes) {
    if (bytes <= 1) return 1;
    size_t p = 1;
    while (p < bytes) {
        if (p > SIZE_MAX / 2) return SIZE_MAX;
        p <<= 1;
    }
    return p;
}

template <class T>
bool contains(std::span<const T> v, const T& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}
bool contains_str(std::span<const std::string> v, std::string_view x) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& s) { return s == x; });
}

/// `core::iter::from_fn` over `peer_at` with a saturating index (not fused).
struct FormerPeers {
    const TopologyScratchPeerAt* at;
    size_t index = 0;
    std::optional<TopologyScratchPeer> next() {
        std::optional<TopologyScratchPeer> peer = (*at)(index);
        index = sadd(index, 1);
        return peer;
    }
};

/// The former `former_views`: `peers.flat_map(..)`, i.e. Rust's `FlatMap`
/// (its outer iterator fused) over a once-or-boards inner iterator.
struct FormerViews {
    FormerPeers peers;
    bool outer_done = false;
    std::optional<TopologyScratchPeer> front;
    bool front_single = false;
    size_t board = 0;

    explicit FormerViews(const TopologyScratchPeerAt* at) : peers{at} {}

    std::optional<TopologyScratchView> next() {
        for (;;) {
            if (front) {
                if (front_single) {
                    front_single = false;
                    return TopologyScratchView{front->name, front->endpoints, front->sources, {}, true};
                }
                if (board < front->boards.size()) {
                    const TopologyBoardNode& b = front->boards[board++];
                    return TopologyScratchView{b.sender_id, b.reachable_endpoints, b.reachable_timesync_sources,
                                               b.connections, b.sender_id == front->name};
                }
                front.reset();
            }
            if (outer_done) return std::nullopt;
            std::optional<TopologyScratchPeer> peer = peers.next();
            if (!peer) {
                outer_done = true;
                return std::nullopt;
            }
            front = peer;
            front_single = peer->boards.empty();
            board = 0;
        }
    }
};

/// `former_views(..).take(limit).filter(|v| v.name == name)` then `any(pred)`.
template <class P>
bool former_prior_any(const TopologyScratchPeerAt* at, size_t limit, std::string_view name, P pred) {
    FormerViews views(at);
    for (size_t k = 0; k < limit; ++k) {
        std::optional<TopologyScratchView> old = views.next();
        if (!old) return false;
        if (old->name == name && pred(*old)) return true;
    }
    return false;
}

/// The former `former_topology_snapshot_scratch_impl`.
std::pair<size_t, size_t> former_topology_snapshot_scratch_impl(std::string_view sender, size_t local_endpoints,
                                                                size_t variables, size_t graph_copies,
                                                                bool include_wire, const TopologyScratchPeerAt& peer_at) {
    const size_t node_size = detail::TOPOLOGY_BOARD_NODE_BYTES;
    const size_t string_size = detail::RUST_STRING_BYTES;
    size_t nodes = 1;
    size_t graph = sadd(sadd(sadd(node_size, smul(sender.size(), 2)), smul(sadd(local_endpoints, 1), 4)), string_size);
    size_t wire = sadd(sadd(24, smul(sender.size(), 2)), smul(sadd(local_endpoints, 1), 4));
    {
        FormerPeers peers{&peer_at};
        for (size_t index = 0;; ++index) {
            std::optional<TopologyScratchPeer> peer = peers.next();
            if (!peer) break;
            if (peer->name == sender) continue;
            FormerPeers prior{&peer_at};
            bool seen = false;
            for (size_t k = 0; k < index && !seen; ++k) {
                std::optional<TopologyScratchPeer> old = prior.next();
                if (!old) break;
                seen = old->name == peer->name;
            }
            if (!seen) {
                graph = sadd(sadd(graph, string_size), peer->name.size());
                wire = sadd(sadd(wire, 4), peer->name.size());
            }
        }
    }
    FormerViews cursor(&peer_at);
    for (size_t index = 0;; ++index) {
        std::optional<TopologyScratchView> node = cursor.next();
        if (!node) break;
        const std::string_view name = node->name;
        auto prior_any = [&](auto pred) { return former_prior_any(&peer_at, index, name, pred); };
        if (name != sender && !prior_any([](const TopologyScratchView&) { return true; })) {
            nodes = sadd(nodes, 1);
            graph = sadd(sadd(graph, node_size), name.size());
            wire = sadd(sadd(wire, 20), name.size());
        }
        for (const DataEndpoint& endpoint : node->endpoints) {
            if (!prior_any([&](const TopologyScratchView& old) { return contains(old.endpoints, endpoint); })) {
                graph = sadd(graph, 4);
                wire = sadd(wire, 4);
            }
        }
        for (const std::string& source : node->sources) {
            if (!prior_any([&](const TopologyScratchView& old) { return contains_str(old.sources, source); })) {
                graph = sadd(sadd(graph, string_size), source.size());
                wire = sadd(sadd(wire, 4), source.size());
            }
        }
        for (const std::string& connection : node->connections) {
            if (connection != name && !prior_any([&](const TopologyScratchView& old) {
                    return contains_str(old.connections, connection) || (old.backlink && connection == sender);
                })) {
                graph = sadd(sadd(graph, string_size), connection.size());
                wire = sadd(sadd(wire, 4), connection.size());
            }
        }
        if (node->backlink && name != sender && !contains_str(node->connections, sender) &&
            !prior_any([&](const TopologyScratchView& old) { return old.backlink || contains_str(old.connections, sender); })) {
            graph = sadd(sadd(graph, string_size), sender.size());
            wire = sadd(sadd(wire, 4), sender.size());
        }
    }
    const size_t largest = std::max({size_t{1024}, smul(grow(nodes), node_size), include_wire ? grow(wire) : size_t{0}});
    const size_t additional = sadd(sadd(2048, smul(graph, graph_copies)), smul(variables, 32));
    return {additional, largest};
}

using ViewFacts = std::optional<std::tuple<std::string, uintptr_t, uintptr_t, uintptr_t, uintptr_t, bool>>;

ViewFacts view_facts(const std::optional<TopologyScratchView>& view) {
    if (!view) return std::nullopt;
    return std::make_tuple(std::string(view->name), reinterpret_cast<uintptr_t>(view->name.data()),
                           reinterpret_cast<uintptr_t>(view->endpoints.data()),
                           reinterpret_cast<uintptr_t>(view->sources.data()),
                           reinterpret_cast<uintptr_t>(view->connections.data()), view->backlink);
}

template <class It>
std::vector<ViewFacts> take_facts(It it, size_t n) {
    std::vector<ViewFacts> out;
    for (size_t i = 0; i < n; ++i) {
        auto v = it.next();
        if (!v) break;
        out.push_back(view_facts(v));
    }
    return out;
}

TEST(TopologyScratchSharingEquivalence, LazyViewsClonePartialAndNonfusedOuterEndKeepExactLedger) {
    const std::vector<DataEndpoint> ep = {DataEndpoint(2), DataEndpoint(3)};
    const std::vector<std::string> sources = {"S"};
    const std::vector<TopologyBoardNode> boards = {
        TopologyBoardNode{"P", ep, sources, {"GS"}},
        TopologyBoardNode{"OTHER", {}, {}, {}},
    };
    for (bool gap : {false, true}) {
        std::vector<size_t> old_log;
        std::vector<size_t> new_log;
        auto peer = [&](size_t i) -> std::optional<TopologyScratchPeer> {
            switch (i) {
                case 0:
                    return TopologyScratchPeer{"P", ep, sources, boards};
                case 1:
                    if (!gap) return TopologyScratchPeer{"FALLBACK", ep, sources, {}};
                    return std::nullopt;
                case 2:
                    return TopologyScratchPeer{"AFTER", ep, sources, boards};
                default:
                    return std::nullopt;
            }
        };
        auto old_fn = [&](size_t i) {
            old_log.push_back(i);
            return peer(i);
        };
        auto new_fn = [&](size_t i) {
            new_log.push_back(i);
            return peer(i);
        };
        const TopologyScratchPeerAt old_at(old_fn);
        const TopologyScratchPeerAt new_at(new_fn);
        FormerViews old(&old_at);
        TopologyScratchViews fresh(&new_at);
        for (int round = 0; round < 9; ++round) {
            // Clone/take 0 must not invoke the callback; partial clones preserve
            // the current board without looking up that peer again.
            EXPECT_EQ(take_facts(old, 0).size(), take_facts(fresh, 0).size());
            EXPECT_EQ(take_facts(old, 2), take_facts(fresh, 2));
            EXPECT_EQ(old_log, new_log);
            EXPECT_EQ(view_facts(old.next()), view_facts(fresh.next()));
            EXPECT_EQ(old_log, new_log);
        }
        if (gap) {
            EXPECT_EQ(std::count(old_log.begin(), old_log.end(), size_t{2}), 0) << "FlatMap fuses after first missing peer";
        }
    }
}

struct OwnedPeer {
    std::string name;
    std::vector<DataEndpoint> endpoints;
    std::vector<std::string> sources;
    std::vector<TopologyBoardNode> boards;
};

std::vector<OwnedPeer> generated(uint64_t seed) {
    uint64_t state = seed + 1;
    auto rng = [&] {
        state = state * 6364136223846793005ull + 1;
        return state;
    };
    std::vector<OwnedPeer> out;
    for (uint64_t i = 0; i < seed % 7; ++i) {
        OwnedPeer p;
        p.name = "P" + std::to_string(rng() % 3);
        for (uint64_t n = rng() % 4; n > 0; --n) p.endpoints.push_back(DataEndpoint(static_cast<uint32_t>(rng() % 5)));
        for (uint64_t n = rng() % 4; n > 0; --n) p.sources.push_back("S" + std::to_string(rng() % 3));
        for (uint64_t n = rng() % 4; n > 0; --n) {
            TopologyBoardNode b;
            b.sender_id = rng() % 4 == 0 ? std::string("GS") : "P" + std::to_string(rng() % 3);
            for (uint64_t k = rng() % 4; k > 0; --k)
                b.reachable_endpoints.push_back(DataEndpoint(static_cast<uint32_t>(rng() % 5)));
            for (uint64_t k = rng() % 4; k > 0; --k) b.reachable_timesync_sources.push_back("S" + std::to_string(rng() % 3));
            for (uint64_t k = rng() % 4; k > 0; --k)
                b.connections.push_back(rng() % 3 == 0 ? std::string("GS") : "P" + std::to_string(rng() % 3));
            p.boards.push_back(std::move(b));
        }
        out.push_back(std::move(p));
    }
    return out;
}

std::optional<TopologyScratchPeer> borrow_peer(const std::vector<OwnedPeer>& peers, size_t i) {
    if (i >= peers.size()) return std::nullopt;
    const OwnedPeer& p = peers[i];
    return TopologyScratchPeer{p.name, p.endpoints, p.sources, p.boards};
}

TEST(TopologyScratchSharingEquivalence, ActualEstimatorMatchesFormerResultsAndEveryLookupAcrossBoundedRandomCatalogs) {
    struct Case {
        size_t local, variables, copies;
        bool wire;
    };
    for (uint64_t seed = 0; seed < 48; ++seed) {
        const auto peers = generated(seed);
        for (const Case& c : {Case{0, 0, 0, false}, Case{4, 3, 2, true}, Case{SIZE_MAX, SIZE_MAX, SIZE_MAX, true},
                              Case{SIZE_MAX - 1, 0, 4, false}}) {
            std::vector<size_t> old_log;
            std::vector<size_t> new_log;
            auto old_fn = [&](size_t i) {
                old_log.push_back(i);
                return borrow_peer(peers, i);
            };
            auto new_fn = [&](size_t i) {
                new_log.push_back(i);
                return borrow_peer(peers, i);
            };
            const auto old = former_topology_snapshot_scratch_impl("GS", c.local, c.variables, c.copies, c.wire,
                                                                   TopologyScratchPeerAt(old_fn));
            const auto fresh = topology_snapshot_scratch("GS", c.local, c.variables, c.copies, c.wire,
                                                         TopologyScratchPeerAt(new_fn));
            EXPECT_EQ(old, fresh) << "seed=" << seed << ",local=" << c.local << ",copies=" << c.copies
                                  << ",wire=" << c.wire;
            EXPECT_EQ(old_log, new_log) << "lookup order seed=" << seed;
        }
    }
}

TEST(TopologyScratchSharingEquivalence, TypedPriorQueriesKeepSameShortCircuitAndProviderLedger) {
    const auto peers = generated(47);
    const std::string_view name = "P1";
    const DataEndpoint endpoint(2);
    const std::string source = "S1";
    const std::string connection = "GS";
    for (size_t limit : {size_t{0}, size_t{1}, size_t{2}, size_t{4}, size_t{8}, SIZE_MAX}) {
        for (int query = 0; query < 5; ++query) {
            std::vector<size_t> a_log;
            std::vector<size_t> b_log;
            auto a_fn = [&](size_t i) {
                a_log.push_back(i);
                return borrow_peer(peers, i);
            };
            auto b_fn = [&](size_t i) {
                b_log.push_back(i);
                return borrow_peer(peers, i);
            };
            const TopologyScratchPeerAt a_at(a_fn);
            const TopologyScratchPeerAt b_at(b_fn);
            bool a = false;
            switch (query) {
                case 0:
                    a = former_prior_any(&a_at, limit, name, [](const TopologyScratchView&) { return true; });
                    break;
                case 1:
                    a = former_prior_any(&a_at, limit, name,
                                         [&](const TopologyScratchView& v) { return contains(v.endpoints, endpoint); });
                    break;
                case 2:
                    a = former_prior_any(&a_at, limit, name,
                                         [&](const TopologyScratchView& v) { return contains_str(v.sources, source); });
                    break;
                case 3:
                    a = former_prior_any(&a_at, limit, name, [&](const TopologyScratchView& v) {
                        return contains_str(v.connections, connection) || (v.backlink && connection == "GS");
                    });
                    break;
                default:
                    a = former_prior_any(&a_at, limit, name, [&](const TopologyScratchView& v) {
                        return v.backlink || contains_str(v.connections, "GS");
                    });
                    break;
            }
            ScratchPriorQuery q;
            switch (query) {
                case 0:
                    q = ScratchPriorQuery::Any();
                    break;
                case 1:
                    q = ScratchPriorQuery::Endpoint(endpoint);
                    break;
                case 2:
                    q = ScratchPriorQuery::Source(source);
                    break;
                case 3:
                    q = ScratchPriorQuery::Connection(connection, "GS");
                    break;
                default:
                    q = ScratchPriorQuery::Backlink("GS");
                    break;
            }
            const bool b = prior_scratch_view_matches(TopologyScratchViews(&b_at), limit, name, q);
            EXPECT_EQ(a, b) << "limit=" << limit << " query=" << query;
            EXPECT_EQ(a_log, b_log) << "limit=" << limit << " query=" << query;
        }
    }
}

struct ProviderLog {
    std::mutex m;
    std::vector<std::string> entries;
    void push(const char* s) {
        std::lock_guard<std::mutex> lk(m);
        entries.emplace_back(s);
    }
    std::vector<std::string> snapshot() {
        std::lock_guard<std::mutex> lk(m);
        return entries;
    }
};

/// `ProviderGuard`: logs each lookup, and "provider_drop" when dropped.
/// Moving disarms the source (Rust's destructive move).
struct ProviderGuard {
    std::shared_ptr<ProviderLog> log;
    explicit ProviderGuard(std::shared_ptr<ProviderLog> l) : log(std::move(l)) {}
    ProviderGuard(ProviderGuard&& o) noexcept : log(std::move(o.log)) {}
    ProviderGuard(const ProviderGuard&) = delete;
    ~ProviderGuard() {
        if (log) log->push("provider_drop");
    }
    std::optional<TopologyScratchPeer> observe(size_t index) const {
        log->push("lookup");
        if (index == 0) return TopologyScratchPeer{"P", {}, {}, {}};
        return std::nullopt;
    }
};

std::vector<std::string> observe(bool old) {
    auto log = std::make_shared<ProviderLog>();
    auto make_provider = [](std::shared_ptr<ProviderLog> l) {
        return [guard = ProviderGuard(std::move(l))](size_t i) { return guard.observe(i); };
    };
    using Provider = decltype(make_provider(log));
    std::optional<Provider> provider;
    provider.emplace(make_provider(log));
    {
        const TopologyScratchPeerAt at(*provider);
        if (old) {
            FormerViews cursor(&at);
            cursor.next();
            FormerViews copy = cursor;
            (void)copy;
        } else {
            TopologyScratchViews cursor(&at);
            cursor.next();
            TopologyScratchViews copy = cursor;
            (void)copy;
        }
    }
    log->push("cursors_gone");
    provider.reset();
    return log->snapshot();
}

TEST(TopologyScratchSharingEquivalence, CursorClonesNeverOwnOrEarlyDropTheBorrowedProvider) {
    EXPECT_EQ(observe(true), observe(false));
    EXPECT_EQ(observe(false), (std::vector<std::string>{"lookup", "cursors_gone", "provider_drop"}));
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
