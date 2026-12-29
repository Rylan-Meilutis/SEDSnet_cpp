// Port of upstream tests/relay_wire_compatibility.rs: public-API
// compatibility with the last standalone Relay implementation. The fixture is
// tests/fixtures/relay-wire-c324.json (copied unmodified from upstream).
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "json_value.hpp"
#include "message_meta.hpp"
#include "packet.hpp"
#include "relay.hpp"
#include "router.hpp"
#include "test_support.hpp"
#include "wire_format.hpp"

#if SEDSNET_FEATURE_STD

namespace {

using namespace sedsnet;
using relay::Relay;
using relay::RelayConfig;
using relay::RelaySideOptions;
using Bytes = std::vector<uint8_t>;

const DataEndpoint EP{50};
const DataType TY{99};

RelaySideOptions options(std::string_view name) {
    if (name == "default") return RelaySideOptions{};
    if (name == "frame110_templates_false") {
        RelaySideOptions o{};
        o.max_frame_bytes = 110;
        o.header_template_enabled = false;
        return o;
    }
    if (name == "frame400_templates_false") {
        RelaySideOptions o{};
        o.max_frame_bytes = 400;
        o.header_template_enabled = false;
        return o;
    }
    if (name == "template") return RelaySideOptions{}.with_template_transport().with_point_to_point();
    if (name == "small_packet110") return RelaySideOptions{}.with_small_packet_transport(110).with_point_to_point();
    ADD_FAILURE() << "unrecognized frozen legacy fixture";
    std::abort();
}

std::unique_ptr<Relay> node(std::string_view sender) {
    return std::make_unique<Relay>(RelayConfig::make().with_sender(sender),
                                   router::make_fn_clock([] { return uint64_t{0}; }));
}

std::vector<Bytes> normalize_link_identifiers(const std::vector<Bytes>& frames) {
    std::vector<Bytes> out;
    for (const auto& frame : frames) {
        Bytes wire = frame;
        const uint8_t kind = wire[0];
        if ((kind & 0x60) != 0x60) {
            out.push_back(std::move(wire));
            continue;
        }
        if (kind == 0x61) {
            // Chunk: transfer ids are content hashes of the sender's frame.
            EXPECT_GE(wire.size(), 8u);
            wire[1] = 0;
            wire[2] = 0;
        } else if (kind == 0x60 || (kind >= 0x70 && kind <= 0x73)) {
            // FULL and COMPACT: template ids are local dictionary keys.
            // Version-independent byte identity is proved after COMPLETE
            // CRC-checked decoding.
            const size_t start = 1;
            size_t end = start;
            for (;;) {
                const uint8_t byte = wire[end];
                end += 1;
                if ((byte & 128) == 0) break;
                EXPECT_LT(end - start, 5u);
            }
            wire.erase(wire.begin() + static_cast<std::ptrdiff_t>(start), wire.begin() + static_cast<std::ptrdiff_t>(end));
            wire.insert(wire.begin() + static_cast<std::ptrdiff_t>(start), uint8_t{1});
        } else {
            ADD_FAILURE() << "unexpected frozen fixture frame kind";
            std::abort();
        }
        const size_t end = wire.size();
        for (size_t i = end - 4; i < end; ++i) wire[i] = 0;
        out.push_back(std::move(wire));
    }
    return out;
}

relay::PacketHandlerFn canonical_sink(std::shared_ptr<std::pair<std::mutex, std::vector<Bytes>>> out) {
    return [out](const Packet& packet) -> Result<void> {
        if (packet.data_type() == TY) {
            auto packed = wire_format::pack_packet(packet);
            std::lock_guard<std::mutex> g(out->first);
            out->second.emplace_back(packed.span().begin(), packed.span().end());
        }
        return Ok();
    };
}

std::vector<Bytes> receive(std::string_view name, const std::vector<Bytes>& frames) {
    auto receiver = node("NEW_RECEIVER");
    const auto input = receiver->add_side_packed_with_options(
        "wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options(name));
    auto canonical = std::make_shared<std::pair<std::mutex, std::vector<Bytes>>>();
    receiver->add_side_packet("sink", canonical_sink(canonical));
    receiver->clear_queues();
    for (const auto& frame : frames) {
        EXPECT_TRUE(receiver->rx_packed_from_side(input, frame).is_ok());
        EXPECT_TRUE(receiver->drain_queues_with_timeout(0).is_ok());
    }
    std::lock_guard<std::mutex> g(canonical->first);
    return canonical->second;
}

// ---- small JSON helpers over sedsnet::json ----

const json::JsonValue* field(const json::JsonValue& obj, std::string_view key) {
    for (const auto& [k, v] : obj.object) {
        if (k == key) return &v;
    }
    return nullptr;
}

const json::JsonValue& at(const json::JsonValue& obj, std::string_view key) {
    const auto* v = field(obj, key);
    if (v == nullptr) {
        ADD_FAILURE() << "missing JSON key " << key;
        std::abort();
    }
    return *v;
}

Bytes bytes_from(const json::JsonValue& array) {
    Bytes out;
    for (const auto& b : array.array) out.push_back(static_cast<uint8_t>(b.u));
    return out;
}

std::vector<Bytes> frames_from(const json::JsonValue& array) {
    std::vector<Bytes> out;
    for (const auto& f : array.array) out.push_back(bytes_from(f));
    return out;
}

json::JsonValue parse_json(std::string_view text) {
    json::JsonParser parser(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    json::JsonValue v;
    if (!parser.parse_content(v)) {
        ADD_FAILURE() << "JSON parse failed";
        std::abort();
    }
    return v;
}

bool json_eq_u64(const json::JsonValue& v, uint64_t expected) {
    return (v.kind == json::JsonValue::Kind::U64 && v.u == expected) ||
           (v.kind == json::JsonValue::Kind::I64 && v.i >= 0 && static_cast<uint64_t>(v.i) == expected);
}

std::string bytes_json(const Bytes& b) {
    std::string s = "[";
    for (size_t i = 0; i < b.size(); ++i) {
        if (i) s += ",";
        s += std::to_string(b[i]);
    }
    return s + "]";
}

std::string frames_json(const std::vector<Bytes>& frames) {
    std::string s = "[";
    for (size_t i = 0; i < frames.size(); ++i) {
        if (i) s += ",";
        s += bytes_json(frames[i]);
    }
    return s + "]";
}

void assert_public_replay_statistics_partition_one_shared_queue() {
    const DataType ty{900001};
    if (!DataType::try_from_u32(ty.as_u32())) {
        const DataEndpoint eps[] = {EP};
        ASSERT_TRUE(config::register_data_type_id_with_description(
                        ty, "INTEROP_RELIABLE_SAMPLE", "public replay diagnostic contract",
                        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), eps,
                        ReliableMode::Ordered, 37)
                        .is_ok());
    }
    auto clock = std::make_shared<std::atomic<uint64_t>>(0);
    Relay relay(RelayConfig::make().with_sender("REPLAY_BRIDGE"),
                router::make_fn_clock([clock] { return clock->load(std::memory_order_relaxed); }));
    const auto input = relay.add_side_packet("source", [](const Packet&) -> Result<void> { return Ok(); });
    auto ready = std::make_shared<std::atomic<bool>>(true);
    RelaySideOptions reliable{};
    reliable.reliable_enabled = true;
    relay.add_side_packed_with_options(
        "wire",
        [ready](std::span<const uint8_t>) -> Result<void> {
            if (ready->load(std::memory_order_relaxed)) return Ok();
            return Err(TelemetryError::Io("side tx busy"));
        },
        reliable);
    relay.clear_queues();
    const DataEndpoint eps[] = {EP};
    auto pkt = Packet::make(ty, eps, "PUBLISHER", 1000, sedsnet::SharedSlice<uint8_t>::copy_from({uint8_t{7}}));
    ASSERT_TRUE(pkt.is_ok());
    ASSERT_TRUE(relay.rx_from_side(input, std::move(pkt).value()).is_ok());
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    ready->store(false, std::memory_order_relaxed);
    clock->store(config::runtime_reliable_retransmit_ms() + 1, std::memory_order_relaxed);
    ASSERT_TRUE(relay.drain_queues_with_timeout(0).is_ok());
    const auto stats = relay.export_runtime_stats();
    EXPECT_EQ(stats.queues.replay_len, 1u) << "refused hop replay remains owned";
    EXPECT_EQ(stats.queues.tx_len, 0u) << "a shared replay marker is not an original publication";
    EXPECT_GT(stats.queues.replay_bytes, 0u);
    const auto memory = parse_json(relay.export_memory_layout_json());
    EXPECT_TRUE(json_eq_u64(at(memory, "replay_queue_len"), 1));
    EXPECT_TRUE(json_eq_u64(at(memory, "tx_queue_len"), 0));
    EXPECT_TRUE(json_eq_u64(at(memory, "tx_queue_bytes_used"), 0));
    EXPECT_TRUE(json_eq_u64(at(memory, "replay_queue_bytes_used"), stats.queues.replay_bytes));
}

TEST(P2pRelayWireCompatibility, PublicRelayPreservesLegacyWireAndCanonicalIdentity) {
    // Upstream registers these once per test binary; tests/unit registers the
    // same ids in its own binary, so tolerate an existing registration.
    if (!DataEndpoint::try_from_u32(EP.as_u32())) {
        ASSERT_TRUE(config::register_endpoint_id_with_description(EP, "LEGACY_INTEROP_SINK",
                                                                  "explicit application fixture", false)
                        .is_ok());
    }
    if (!DataType::try_from_u32(TY.as_u32())) {
        const DataEndpoint eps[] = {EP};
        ASSERT_TRUE(config::register_data_type_id_with_description(
                        TY, "LEGACY_INTEROP_SAMPLES", "explicit application fixture",
                        MessageElement::Static(256, MessageDataType::UInt8, MessageClass::Data), eps,
                        ReliableMode::None, 37)
                        .is_ok());
    }
    const auto fixture = parse_json(test::read_file(test::fixture_path("relay-wire-c324.json")));
    std::string new_transmissions = "[";
    bool first_transmission = true;
    for (const auto& scenario : at(fixture, "scenarios").array) {
        const std::string name = at(scenario, "name").s;
        std::vector<Bytes> expected;
        for (const auto& p : at(scenario, "canonical_packets").array) expected.push_back(bytes_from(at(p, "wirebytes")));
        // Frames a SEDSnet 7 transmitter produced for these packets
        // (regenerate with SEDSNET_RELAY_INTEROP_REGENERATE=1 and
        // SEDSNET_RELAY_INTEROP_OUTPUT=<path> after an intended wire change).
        const std::vector<Bytes> old_frames = frames_from(at(scenario, "old_tx_frames"));
        const bool regenerate = std::getenv("SEDSNET_RELAY_INTEROP_REGENERATE") != nullptr;
        auto receiver = node("NEW_RECEIVER");
        const auto input = receiver->add_side_packed_with_options(
            "wire", [](std::span<const uint8_t>) -> Result<void> { return Ok(); }, options(name));
        auto canonical = std::make_shared<std::pair<std::mutex, std::vector<Bytes>>>();
        receiver->add_side_packet("sink", canonical_sink(canonical));
        receiver->clear_queues();
        if (!regenerate) {
            for (const auto& bytes : old_frames) {
                ASSERT_TRUE(receiver->rx_packed_from_side(input, bytes).is_ok());
                ASSERT_TRUE(receiver->drain_queues_with_timeout(0).is_ok());
            }
            std::lock_guard<std::mutex> g(canonical->first);
            EXPECT_EQ(canonical->second, expected)
                << "recorded TX -> RX " << name << ": exact canonical bytes/identity/timestamp";
        }
        auto transmitter = node("NEW_BRIDGE");
        const auto source = transmitter->add_side_packet("source", [](const Packet&) -> Result<void> { return Ok(); });
        auto frames = std::make_shared<std::pair<std::mutex, std::vector<Bytes>>>();
        transmitter->add_side_packed_with_options(
            "wire",
            [frames](std::span<const uint8_t> bytes) -> Result<void> {
                std::lock_guard<std::mutex> g(frames->first);
                frames->second.emplace_back(bytes.begin(), bytes.end());
                return Ok();
            },
            options(name));
        transmitter->clear_queues();
        for (const auto& bytes : expected) {
            auto packet = wire_format::unpack_packet(bytes);
            ASSERT_TRUE(packet.is_ok());
            ASSERT_TRUE(transmitter->rx_from_side(source, std::move(packet).value()).is_ok());
            ASSERT_TRUE(transmitter->drain_queues_with_timeout(0).is_ok());
        }
        std::vector<Bytes> sent;
        {
            std::lock_guard<std::mutex> g(frames->first);
            sent = frames->second;
        }
        EXPECT_EQ(receive(name, sent), expected)
            << "new TX -> complete receiver " << name << ": canonical byte identity and CRC";
        if (!regenerate) {
            EXPECT_EQ(normalize_link_identifiers(sent), normalize_link_identifiers(old_frames))
                << name << ": recorded/new wire shapes differ beyond internal link identifiers";
        }
        if (!first_transmission) new_transmissions += ",";
        first_transmission = false;
        new_transmissions += "{\"name\":\"" + name + "\",\"frames\":" + frames_json(sent) +
                             ",\"expected_canonical_packets\":" + frames_json(expected) + "}";
    }
    new_transmissions += "]";
    assert_public_replay_statistics_partition_one_shared_queue();
    // Upstream writes `serde_json::to_vec_pretty`; this writes the same
    // values compactly (regeneration output only, never compared).
    if (const char* path = std::getenv("SEDSNET_RELAY_INTEROP_OUTPUT")) {
        if (std::FILE* f = std::fopen(path, "wb")) {
            std::fwrite(new_transmissions.data(), 1, new_transmissions.size(), f);
            std::fclose(f);
        }
    }
}

}  // namespace

#endif  // SEDSNET_FEATURE_STD
