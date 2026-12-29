// Port of upstream tests/runtime_schema_process.rs. Upstream's
// tests/test_runtime_schema_process.py runs the roles across isolated
// hosted and embedded binaries; run directly, the test re-executes itself
// once per role, each with its own process-wide registry.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "process_support.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace runtime_schema_process {

using namespace sedsnet;

static std::vector<uint8_t> read_all(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.good()) << path;
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static void write_all(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(out.good()) << path;
}

TEST(RuntimeSchemaProcess, DISABLED_IsolatedSchemaNode) {
    // #[ignore = "run by test_runtime_schema_process.py across isolated std/embedded binaries"]
    // Full release gates also run ignored tests directly. Without external
    // fixtures, exercise the same binary in three independent registries.
    // The Python driver additionally crosses hosted and embedded profiles.
    if (process_support::env("SEDSNET_PROCESS_SCHEMA_DIR") == nullptr &&
        process_support::env("SEDSNET_PROCESS_SCHEMA_ROLE") == nullptr) {
        const std::string directory = process_support::make_temp_dir("sedsnet-schema-process");
        ASSERT_FALSE(directory.empty());
        for (const char* role : {"a", "b", "receive"}) {
            auto output = process_support::run_self(
                process_support::current_test_filter(),
                {{"SEDSNET_PROCESS_SCHEMA_DIR", directory}, {"SEDSNET_PROCESS_SCHEMA_ROLE", role}}, true);
            ASSERT_TRUE(output.success) << "role " << role << ": " << output.output;
        }
        std::filesystem::remove_all(directory);
        return;
    }
    const char* dir_env = process_support::env("SEDSNET_PROCESS_SCHEMA_DIR");
    const char* role_env = process_support::env("SEDSNET_PROCESS_SCHEMA_ROLE");
    ASSERT_NE(dir_env, nullptr);
    ASSERT_NE(role_env, nullptr);
    const std::filesystem::path directory(dir_env);
    const std::string role(role_env);
    if (const char* name = process_support::env("SEDSNET_EXPECT_BUNDLED_ENDPOINT")) {
        EXPECT_EQ(DataEndpoint::try_named(name), std::optional<DataEndpoint>(DataEndpoint::identity(name)));
    }
    const DataEndpoint a = DataEndpoint::identity("PROCESS_SCHEMA_A");
    const DataEndpoint b = DataEndpoint::identity("PROCESS_SCHEMA_B");
    const DataType ty = DataType::identity("PROCESS_SCHEMA_FLOW");
    const MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    if (role == "a" || role == "b") {
        const char* name = role == "a" ? "PROCESS_SCHEMA_A" : "PROCESS_SCHEMA_B";
        const std::vector<DataEndpoint> endpoints = {role == "a" ? a : b};
        const uint8_t priority = role == "a" ? 10 : 20;
        ASSERT_TRUE(config::register_endpoint(name, false).is_ok());
        ASSERT_TRUE(
            config::register_data_type("PROCESS_SCHEMA_FLOW", element, endpoints, ReliableMode::None, priority).is_ok());
        auto snapshot = discovery::build_discovery_schema(role, 0);
        ASSERT_TRUE(snapshot.is_ok());
        write_all(directory / (role + ".schema"), wire_format::pack_packet(snapshot.value()).span());
        if (role == "a") {
            EXPECT_FALSE(config::endpoint_exists(b));
            const float v[] = {7.5f};
            const DataEndpoint b_eps[] = {b};
            auto packet = Packet::from_f32_slice(ty, v, b_eps, 123);
            ASSERT_TRUE(packet.is_ok());
            write_all(directory / "data.packet", wire_format::pack_packet(packet.value()).span());
            const uint64_t id = packet.value().packet_id();
            uint8_t le[8];
            for (int i = 0; i < 8; ++i) le[i] = static_cast<uint8_t>(id >> (8 * i));
            write_all(directory / "data.receipt", le);
        }
        return;
    }
    ASSERT_EQ(role, "receive");
    EXPECT_FALSE(config::data_type_exists(ty));
    auto receive_schema = [&](const std::string& name) {
        const auto wire = read_all(directory / (name + ".schema"));
        auto unpacked = wire_format::unpack_packet(wire);
        ASSERT_TRUE(unpacked.is_ok());
        auto snapshot = discovery::decode_discovery_schema(unpacked.value());
        ASSERT_TRUE(snapshot.is_ok());
        ASSERT_TRUE(config::merge_owned_schema_snapshot_with_budget(snapshot.value(), 65536).is_ok());
    };
    ASSERT_NO_FATAL_FAILURE(receive_schema("a"));
    EXPECT_FALSE(config::endpoint_exists(b));
    const auto bytes = read_all(directory / "data.packet");
    const auto receipt = read_all(directory / "data.receipt");
    ASSERT_EQ(receipt.size(), 8u);  // try_into::<[u8; 8]>().unwrap()
    uint64_t expected = 0;
    for (int i = 0; i < 8; ++i) expected |= static_cast<uint64_t>(receipt[i]) << (8 * i);
    auto before = wire_format::unpack_packet(bytes);
    ASSERT_TRUE(before.is_ok());
    ASSERT_EQ(before.value().endpoints().size(), 1u);
    EXPECT_EQ(before.value().endpoints()[0], b);
    EXPECT_EQ(before.value().packet_id(), expected);
    ASSERT_NO_FATAL_FAILURE(receive_schema("b"));
    auto definition = config::data_type_definition(ty);
    ASSERT_TRUE(definition.has_value());
    EXPECT_EQ(definition->priority, 20);
    const auto& eps = definition->endpoints;
    EXPECT_TRUE(std::find(eps.begin(), eps.end(), a) != eps.end() && std::find(eps.begin(), eps.end(), b) != eps.end());
    EXPECT_EQ(eps.size(), 2u);
    auto after = wire_format::unpack_packet(bytes);
    ASSERT_TRUE(after.is_ok());
    EXPECT_EQ(after.value().packet_id(), expected);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto router = router::Router::new_with_clock(
        router::RouterConfig::make({router::EndpointHandler::new_packet_handler(
            b,
            [count](const Packet& packet) -> Result<void> {
                auto values = packet.data_as_f32();
                EXPECT_TRUE(values.is_ok());
                if (values.is_ok()) EXPECT_EQ(values.value(), std::vector<float>{7.5f});
                count->fetch_add(1, std::memory_order_relaxed);
                return Ok();
            })}),
        router::make_fn_clock([] { return uint64_t{0}; }));
    auto side = router->add_side_packed("peer", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_TRUE(router->rx_packed_from_side(bytes, side).is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 1u);
}

}  // namespace runtime_schema_process
