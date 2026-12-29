// Golden discovery bytes and decoder verdicts generated from upstream Rust
// (tests/unit/data/discovery_fec_golden_generator.rs): every message
// builder's payload and frame, and every decoder's accept/reject (with the
// same error) on truncated, bit-flipped and extended payloads. Also the
// `discovery` line of tests/fixtures/cross_binding_vectors.txt.
#include <gtest/gtest.h>

#include <map>
#include <sstream>

#include "discovery.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

using namespace sedsnet;
using namespace sedsnet::discovery;

namespace {

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t pos = s.find(sep, start);
        if (pos == std::string::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

std::vector<std::string> golden_lines(const std::string& name) {
    std::vector<std::string> out;
    std::istringstream in(test::read_file(test::data_path(name)));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

std::string fnv(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char b : s) {
        h ^= b;
        h *= 0x100000001b3ULL;
    }
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

template <class T, class F>
std::string join(const std::vector<T>& v, const char* sep, F f) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += f(v[i]);
    }
    return out;
}
std::string eps(const std::vector<DataEndpoint>& v) {
    return join(v, ",", [](DataEndpoint e) { return std::to_string(e.value); });
}
std::string tys(const std::vector<DataType>& v) {
    return join(v, ",", [](DataType e) { return std::to_string(e.value); });
}
template <class S>
std::string strs(const std::vector<S>& v) {
    return join(v, "|", [](const S& s) { return std::string(s); });
}
std::string caps(const LinkCapabilities& c) {
    return std::to_string(c.version) + "," + std::to_string(c.flags) + "," + std::to_string(c.profile) + "," +
           std::to_string(c.max_frame_bytes) + "," + std::to_string(c.compact_header_target_bytes) + "," +
           std::to_string(c.max_side_transport_templates);
}
std::string addr_fields(std::string_view host, uint32_t a, uint32_t req, uint8_t mode, uint8_t state, uint64_t birth,
                        uint64_t owner, const std::string& e, const std::string& t, const std::string& s,
                        const LinkCapabilities& c) {
    return std::string(host) + ";" + std::to_string(a) + ";" + std::to_string(req) + ";" + std::to_string(mode) + ";" +
           std::to_string(state) + ";" + std::to_string(birth) + ";" + std::to_string(owner) + ";" + e + ";" + t +
           ";" + s + ";" + caps(c);
}
std::string addr(const AddressAdvertisement& a) {
    return addr_fields(a.hostname, a.address, a.requested_address, a.mode, a.state, a.birth_ms, a.owner_hash,
                       eps(a.reachable_endpoints), tys(a.reachable_network_variables),
                       strs(a.reachable_timesync_sources), a.link_capabilities);
}
std::string boards(const std::vector<TopologyBoardNode>& b) {
    return join(b, "/", [](const TopologyBoardNode& n) {
        return n.sender_id + ":" + eps(n.reachable_endpoints) + ":" + strs(n.reachable_timesync_sources) + ":" +
               strs(n.connections);
    });
}
std::string element(const MessageElement& e) {
    std::string dt = std::to_string(config::message_data_type_code(e.data_type()));
    std::string cls = std::to_string(config::message_class_code(e.message_type()));
    if (e.is_static()) return "S" + std::to_string(e.count) + "," + dt + "," + cls;
    return "D" + dt + "," + cls;
}
std::string schema(const config::OwnedRuntimeSchemaSnapshot& s) {
    std::string out;
    for (const auto& e : s.endpoints) {
        out += "E" + std::to_string(e.id.value) + "," + (e.link_local_only ? "1" : "0") + "," + e.name + "," +
               e.description + ";";
    }
    for (const auto& t : s.types) {
        out += "T" + std::to_string(t.id.value) + "," + t.name + "," + t.description + "," + element(t.element) + "," +
               std::to_string(config::reliable_code(t.reliable)) + "," + std::to_string(t.priority) + "," +
               std::to_string(config::e2e_encryption_policy_code(t.e2e_encryption)) + "," + eps(t.endpoints) + ";";
    }
    return out;
}
const char* b(bool v) { return v ? "true" : "false"; }

template <class T, class F>
std::string res(const Result<T>& r, F f) {
    if (r.is_ok()) return "O:" + fnv(f(r.value()));
    return "E:" + r.error().to_string();
}

Result<Packet> mk(DataType ty, const std::vector<uint8_t>& p) {
    const DataEndpoint e[] = {DataEndpoint::DISCOVERY};
    return Packet::make(ty, e, "GS", 0, SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(p)));
}

std::vector<std::pair<std::string, std::vector<uint8_t>>> mutations(std::span<const uint8_t> payload) {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> out;
    std::vector<uint8_t> base(payload.begin(), payload.end());
    out.emplace_back("base", base);
    for (size_t n = 0; n < base.size(); ++n) out.emplace_back("t" + std::to_string(n), std::vector<uint8_t>(base.begin(), base.begin() + n));
    for (size_t i = 0; i < base.size(); ++i) {
        for (int bit : {0, 3, 7}) {
            auto p = base;
            p[i] ^= static_cast<uint8_t>(1u << bit);
            out.emplace_back("f" + std::to_string(i) + "." + std::to_string(bit), p);
        }
    }
    auto p = base;
    p.push_back(0);
    out.emplace_back("x", p);
    return out;
}

LinkCapabilities sample_caps() {
    return LinkCapabilities{1, LINK_CAPABILITY_CHUNKING | LINK_CAPABILITY_FEC | LINK_CAPABILITY_FEC_DECODE,
                            LINK_PROFILE_TEMPLATE, 255, 40, 8};
}
AddressAdvertisement sample_address() {
    AddressAdvertisement a;
    a.hostname = "flight-computer";
    a.address = 0x0A000002;
    a.requested_address = 0x0A000002;
    a.mode = ADDRESS_MODE_REQUESTED;
    a.state = ADDRESS_STATE_APPROVED;
    a.birth_ms = 123456789;
    a.owner_hash = 0xDEADBEEF01234567ULL;
    a.reachable_endpoints = {DataEndpoint(4001), DataEndpoint::DISCOVERY, DataEndpoint(77), DataEndpoint(4001)};
    a.reachable_network_variables = {DataType(5005), DataType(42), DataType(5005)};
    a.reachable_timesync_sources = {"gps", "", "atomic", "gps"};
    a.link_capabilities = sample_caps();
    return a;
}
std::vector<TopologyBoardNode> sample_boards() {
    return {
        {"VB", {DataEndpoint(401), DataEndpoint::TIME_SYNC, DataEndpoint(400)}, {"UTC", "GPS"}, {"GS", "VB", "AB"}},
        {"AB", {DataEndpoint(400)}, {"UTC"}, {"GS"}},
        {"GS", {}, {}, {"AB", "VB"}},
    };
}
std::vector<TopologyBoardNode> canonical_boards() {
    auto v = sample_boards();
    normalize_topology_boards(v);
    return v;
}
config::OwnedRuntimeSchemaSnapshot sample_owned_schema() {
    config::OwnedRuntimeSchemaSnapshot s;
    s.endpoints.push_back({DataEndpoint(0x71000001), "GOLD_SINK", "golden sink", false});
    s.endpoints.push_back({DataEndpoint(0x71000002), "GOLD_IPC", "", true});
    config::OwnedDataTypeDefinition a;
    a.id = DataType(0x72000001);
    a.name = "GOLD_F32";
    a.description = "three floats";
    a.element = MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data);
    a.endpoints = {DataEndpoint(0x71000001)};
    a.reliable = ReliableMode::Ordered;
    a.priority = 7;
    a.e2e_encryption = E2eEncryptionPolicy::PreferOn;
    config::OwnedDataTypeDefinition c;
    c.id = DataType(0x72000002);
    c.name = "GOLD_STR";
    c.element = MessageElement::Dynamic(MessageDataType::String, MessageClass::Warning);
    c.endpoints = {DataEndpoint(0x71000001), DataEndpoint(0x71000002)};
    c.reliable = ReliableMode::None;
    c.priority = 200;
    c.e2e_encryption = E2eEncryptionPolicy::RequireOn;
    s.types = {a, c};
    return s;
}
const DataEndpoint STATIC_EPS[] = {DataEndpoint(0x71000001), DataEndpoint(0x71000002)};
config::RuntimeSchemaSnapshot static_schema() {
    config::RuntimeSchemaSnapshot s;
    s.endpoints.push_back({DataEndpoint(0x71000001), "GOLD_SINK", "golden sink", true});
    config::DataTypeDefinition t;
    t.id = DataType(0x72000003);
    t.name = "GOLD_U16";
    t.description = "pair";
    t.element = MessageElement::Static(2, MessageDataType::UInt16, MessageClass::Error);
    t.endpoints = STATIC_EPS;
    t.reliable = ReliableMode::Unordered;
    t.priority = 3;
    t.e2e_encryption = E2eEncryptionPolicy::PreferOff;
    s.types.push_back(t);
    return s;
}

constexpr uint64_t TS = 1700000000123ULL;
#if SEDSNET_FEATURE_STD
constexpr bool STD_BUILD = true;
#else
constexpr bool STD_BUILD = false;
#endif

std::vector<std::pair<std::string, Packet>> built_messages() {
    std::vector<std::pair<std::string, Packet>> v;
    auto add = [&](const char* name, Result<Packet> p) {
        EXPECT_TRUE(p.is_ok()) << name << ": " << (p.is_err() ? p.error().to_string() : "");
        if (p.is_ok()) v.emplace_back(name, p.value());
    };
    const DataEndpoint ann[] = {DataEndpoint(77), DataEndpoint::DISCOVERY, DataEndpoint(4001), DataEndpoint(77)};
    add("announce", build_discovery_announce("GS", TS, ann));
    add("announce_empty", build_discovery_announce("GS", TS, {}));
    const std::string_view srcs[] = {"gps", "atomic", "gps", ""};
    add("timesync_sources", build_discovery_timesync_sources("GS", TS, srcs));
    add("topology_request", build_discovery_topology_request("GS", TS));
    add("schema_request", build_discovery_schema_request("GS", TS));
    const uint32_t targets[] = {0x0A000002, 7, 0xFFFFFFFF};
    add("scoped_schema_request", build_scoped_discovery_schema_request("GS", TS, targets));
    add("leave", build_discovery_leave("GS", TS));
    add("link_capabilities", build_discovery_link_capabilities("GS", TS, sample_caps()));
    add("address", build_discovery_address("flight-computer", TS, sample_address()));
    add("managed_variable_request", build_managed_variable_request("GS", TS, DataType(5005)));
    add("topology", build_discovery_topology("GS", TS, sample_boards()));
    add("topology_canonical", build_discovery_topology("GS", TS, canonical_boards()));
    auto cb = canonical_boards();
    const std::string removed[] = {"ZZ", "OLD", "ZZ"};
    add("topology_delta",
        build_discovery_topology_delta("GS", TS, std::span<const TopologyBoardNode>(cb).subspan(1), removed));
    auto sb = sample_boards();
    add("topology_delta_noncanonical",
        build_discovery_topology_delta("GS", TS, std::span<const TopologyBoardNode>(sb).first(2), {}));
    add("schema_owned", build_discovery_schema_from_owned_snapshot("GS", TS, sample_owned_schema()));
    add("schema_static", build_discovery_schema_from_snapshot("GS", TS, static_schema()));
    return v;
}

std::string decode_line(const std::string& name, const std::vector<uint8_t>& p,
                        const std::vector<TopologyBoardNode>& retained) {
    if (name == "announce" || name == "announce_empty") return res(decode_discovery_payload(p), eps);
    if (name == "timesync_sources") {
        return res(decode_discovery_timesync_sources_payload(p), [](const auto& v) { return strs(v); });
    }
    if (name == "scoped_schema_request" || name == "schema_request") {
        auto t = schema_request_targets(p);
        return t ? "O:" + test::hex(*t) : "N";
    }
    if (name == "link_capabilities" || name == "topology_request" || name == "leave") {
        auto pk = mk(DataType::DISCOVERY_LINK_CAPABILITIES, p);
        if (pk.is_err()) return "P:" + pk.error().to_string();
        return res(decode_discovery_link_capabilities(pk.value()), caps);
    }
    if (name == "address") {
        auto v = decode_address_view(p);
        std::string view = v.is_ok() ? "O:" + fnv(addr_fields(v->hostname, v->address, v->requested_address, v->mode,
                                                                v->state, v->birth_ms, v->owner_hash,
                                                                eps(v->endpoints().to_vec()), tys(v->variables().to_vec()),
                                                                strs(v->sources().to_vec()), v->link_capabilities))
                                     : "E:" + v.error().to_string();
        auto pk = mk(DataType::DISCOVERY_ADDRESS, p);
        std::string d = pk.is_err() ? "P:" + pk.error().to_string() : res(decode_discovery_address(pk.value()), addr);
        return view + " " + d;
    }
    if (name == "managed_variable_request") {
        auto pk = mk(DataType::MANAGED_VARIABLE_REQUEST, p);
        if (pk.is_err()) return "P:" + pk.error().to_string();
        return res(decode_managed_variable_request(pk.value()), [](DataType t) { return std::to_string(t.value); });
    }
    if (name.rfind("topology", 0) == 0) {
        std::string full = res(decode_discovery_topology_payload(p), boards);
        auto pk = mk(DataType::DISCOVERY_TOPOLOGY, p);
        std::string upd;
        if (pk.is_err()) {
            upd = "P:" + pk.error().to_string();
        } else {
            upd = res(decode_discovery_topology_update(pk.value()), [&](const DiscoveryTopologyUpdate& u) {
                auto r = retained;
                bool changed = apply_topology_update(r, u);
                return std::string(b(u.incremental)) + "#" + boards(u.boards) + "#" + strs(u.removed) + "#" +
                       b(changed) + "#" + boards(r);
            });
        }
        auto m = topology_payload_matches_retained(p, retained);
        return full + " " + upd + " " + (m ? b(*m) : "N") + " " + b(topology_payload_is_incremental(p));
    }
    if (name.rfind("schema", 0) == 0) {
        std::string d = res(decode_discovery_schema_payload(p), schema);
        Result<std::pair<bool, config::OwnedRuntimeSchemaSnapshot>> scanned = [&]()
            -> Result<std::pair<bool, config::OwnedRuntimeSchemaSnapshot>> {
            SEDS_TRY_ASSIGN(bool known, discovery_schema_payload_is_fully_known(p));
            SEDS_TRY_ASSIGN(auto changed, decode_schema_changes(p));
            return std::make_pair(known, std::move(changed));
        }();
        std::string c = res(scanned, [](const auto& kv) { return std::string(b(kv.first)) + "#" + schema(kv.second); });
        return d + " " + c;
    }
    return "?";
}

/// Checks DEC / DECH lines for the named cases against `decode`.
template <class Decode>
void check_decoder_lines(const std::vector<std::string>& lines,
                         const std::map<std::string, std::vector<uint8_t>>& payloads, Decode decode,
                         bool (*wanted)(const std::string&), size_t& checked) {
    std::map<std::string, std::vector<std::string>> flips;
    std::map<std::string, std::map<std::string, std::string>> direct;
    for (const auto& [name, payload] : payloads) {
        if (!wanted(name)) continue;
        for (auto& [m, p] : mutations(payload)) {
            std::string line = decode(name, p);
            if (m[0] == 'f') {
                flips[name].push_back(line);
            } else {
                direct[name][m] = line;
            }
        }
    }
    for (const auto& line : lines) {
        auto f = split(line, ' ');
        if (f[0] == "DEC" && wanted(f[1])) {
            std::string expected = line.substr(f[0].size() + f[1].size() + f[2].size() + 3);
            EXPECT_EQ(direct[f[1]][f[2]], expected) << f[1] << " " << f[2];
            ++checked;
        } else if (f[0] == "DECH" && wanted(f[1])) {
            const auto& got = flips[f[1]];
            EXPECT_EQ(std::to_string(got.size()), f[2]) << f[1];
            std::string joined;
            for (size_t i = 0; i < got.size(); ++i) joined += (i ? "\n" : "") + got[i];
            EXPECT_EQ(fnv(joined), f[3]) << f[1] << " bit-flip verdicts differ";
            ++checked;
        }
    }
}

bool is_schema_case(const std::string& name) { return name.rfind("schema", 0) == 0 && name.find("request") == std::string::npos; }

}  // namespace

TEST(DiscoveryGolden, EveryMessageMatchesUpstreamBytes) {
    auto built = built_messages();
    std::map<std::string, Packet> by_name(built.begin(), built.end());
    size_t checked = 0;
    for (const auto& line : golden_lines("discovery_golden.txt")) {
        auto f = split(line, ' ');
        if (f[0] != "MSG") continue;
#if !SEDSNET_FEATURE_STD
        if (f[1] == "schema_static") continue;  // std encodes descriptions; see the embedded golden
#endif
        ASSERT_TRUE(by_name.count(f[1])) << f[1];
        const Packet& pkt = by_name.at(f[1]);
        EXPECT_EQ(std::to_string(pkt.data_type().value), f[2]) << f[1];
        EXPECT_EQ(test::hex(pkt.payload()), f[3]) << f[1];
        EXPECT_EQ(test::hex(wire_format::pack_packet(pkt.with_nonce(7)).span()), f[4]) << f[1];
        ++checked;
    }
    EXPECT_EQ(checked, built.size() - (STD_BUILD ? 0 : 1));
}

TEST(DiscoveryGolden, GraphHelpersMatchUpstream) {
    auto prev = canonical_boards();
    auto cur = prev;
    cur[0].connections.push_back("ZZ");
    cur.erase(cur.begin() + 1);
    cur.push_back({"NEW", {DataEndpoint(9)}, {}, {}});
    normalize_topology_boards(cur);
    auto [db, dr] = topology_delta(prev, cur);
    auto links = topology_links_from_boards(sample_boards());
    auto [se, ss] = summarize_topology_boards(sample_boards());
    std::map<std::string, std::string> expect;
    for (const auto& line : golden_lines("discovery_golden.txt")) {
        auto pos = line.find(' ');
        expect[line.substr(0, pos)] = line.substr(pos + 1);
    }
    EXPECT_EQ(expect["DELTA"], fnv(boards(db)) + " " + fnv(strs(dr)));
    EXPECT_EQ(expect["LINKS"], join(links, ",", [](const TopologyLink& l) { return l.source + "-" + l.target; }));
    EXPECT_EQ(expect["SUMMARY"], eps(se) + " " + strs(ss));
    EXPECT_EQ(expect["ELECT"], elect_discovery_master("GS", sample_boards()) + " " + elect_discovery_master("ZZZ", {}));
}

TEST(DiscoveryGolden, DecodersAcceptAndRejectLikeUpstream) {
    std::map<std::string, std::vector<uint8_t>> payloads;
    for (const auto& [name, pkt] : built_messages()) payloads[name].assign(pkt.payload().begin(), pkt.payload().end());
    auto retained = canonical_boards();
    size_t checked = 0;
    check_decoder_lines(
        golden_lines("discovery_golden.txt"), payloads,
        [&](const std::string& name, const std::vector<uint8_t>& p) { return decode_line(name, p, retained); },
#if SEDSNET_FEATURE_STD
        [](const std::string&) { return true; },
#else
        // Embedded schema decoding differs (version 3 only, descriptions
        // skipped): checked against the embedded golden below.
        [](const std::string& name) { return !is_schema_case(name); },
#endif
        checked);
    EXPECT_GT(checked, 600u);
}

TEST(DiscoveryGolden, SchemaDecoderMatchesUpstreamEmbeddedBuild) {
#if SEDSNET_FEATURE_STD
    GTEST_SKIP() << "embedded schema decoding";
#else
    auto lines = golden_lines("discovery_golden_embedded.txt");
    auto built = built_messages();
    std::map<std::string, std::vector<uint8_t>> payloads;
    for (const auto& [name, pkt] : built) {
        if (is_schema_case(name)) payloads[name].assign(pkt.payload().begin(), pkt.payload().end());
    }
    size_t msgs = 0;
    for (const auto& line : lines) {
        auto f = split(line, ' ');
        if (f[0] != "MSG") continue;
        EXPECT_EQ(test::hex(payloads[f[1]]), f[3]) << f[1];
        ++msgs;
    }
    EXPECT_EQ(msgs, 2u);
    size_t checked = 0;
    check_decoder_lines(
        lines, payloads,
        [](const std::string&, const std::vector<uint8_t>& p) { return res(decode_discovery_schema_payload(p), schema); },
        [](const std::string& name) { return is_schema_case(name); }, checked);
    EXPECT_GT(checked, 100u);
#endif
}

TEST(DiscoveryGolden, CrossBindingDiscoveryLineRebuildsByteForByte) {
    std::istringstream in(test::read_file(test::fixture_path("cross_binding_vectors.txt")));
    std::string line;
    size_t frames = 0;
    while (std::getline(in, line)) {
        if (line.rfind("discovery ", 0) != 0) continue;
        auto f = split(line, ' ');
        std::string host = f[1];
        for (const auto& hexframe : split(f[2], ',')) {
            auto frame = test::unhex(hexframe);
            auto pkt = wire_format::unpack_packet(frame);
            ASSERT_TRUE(pkt.is_ok()) << pkt.error().to_string();
            EXPECT_EQ(packet::sender_address_u32(pkt->sender()), packet::sender_address_u32(host));
            Result<Packet> rebuilt = Err(TelemetryError::InvalidType());
            if (pkt->data_type() == DataType::DISCOVERY_ADDRESS) {
                auto ad = decode_discovery_address(pkt.value());
                ASSERT_TRUE(ad.is_ok()) << ad.error().to_string();
                EXPECT_EQ(ad->hostname, host);
                rebuilt = build_discovery_address(host, pkt->timestamp(), ad.value());
            } else if (pkt->data_type() == DataType::DISCOVERY_LINK_CAPABILITIES) {
                auto caps = decode_discovery_link_capabilities(pkt.value());
                ASSERT_TRUE(caps.is_ok()) << caps.error().to_string();
                rebuilt = build_discovery_link_capabilities(host, pkt->timestamp(), caps.value());
            } else if (pkt->data_type() == DataType::DISCOVERY_TOPOLOGY) {
                auto boards = decode_discovery_topology(pkt.value());
                ASSERT_TRUE(boards.is_ok()) << boards.error().to_string();
                rebuilt = build_discovery_topology(host, pkt->timestamp(), boards.value());
            } else if (pkt->data_type() == DataType::DISCOVERY_ANNOUNCE) {
                auto e = decode_discovery_announce(pkt.value());
                ASSERT_TRUE(e.is_ok());
                rebuilt = build_discovery_announce(host, pkt->timestamp(), e.value());
            } else if (pkt->data_type() == DataType::DISCOVERY_TIMESYNC_SOURCES) {
                auto s = decode_discovery_timesync_sources(pkt.value());
                ASSERT_TRUE(s.is_ok());
                rebuilt = build_discovery_timesync_sources(host, pkt->timestamp(), s.value());
            }
            ASSERT_TRUE(rebuilt.is_ok()) << "type " << pkt->data_type().value;
            EXPECT_EQ(test::hex(rebuilt->payload()), test::hex(pkt->payload()));
            Packet again = rebuilt.value().with_nonce(pkt->nonce());
            again.set_reliable_origin(pkt->reliable_origin());
            if (pkt->time_epoch_stated()) again.set_time_epoch(pkt->time_epoch());
            EXPECT_EQ(test::hex(wire_format::pack_packet(again).span()), hexframe);
            ++frames;
        }
    }
    EXPECT_EQ(frames, 2u);
}
