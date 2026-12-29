// Port of upstream tests/runtime_schema_process.rs.
//
// Upstream's `isolated_schema_node` is `#[ignore]` (run by
// test_runtime_schema_process.py across isolated std/embedded binaries).
// Without external fixtures it re-executes its own binary once per role,
// each child process having an independent schema registry; this port
// re-executes the test binary the same way.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "config.hpp"
#include "discovery.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

#if defined(__unix__) || defined(__APPLE__)

namespace {

using namespace sedsnet;
using namespace sedsnet::config;
using packet::Packet;
using Bytes = std::vector<uint8_t>;

std::string current_exe() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    path.resize(std::strlen(path.c_str()));
    return path;
#else
    return std::filesystem::read_symlink("/proc/self/exe").string();
#endif
}

std::optional<std::string> env(const char* name) {
    const char* v = std::getenv(name);
    if (v == nullptr) return std::nullopt;
    return std::string(v);
}

void write_file(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(out.good()) << path;
}

Bytes read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.good()) << path;
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool contains(const std::vector<DataEndpoint>& v, DataEndpoint e) {
    return std::find(v.begin(), v.end(), e) != v.end();
}

TEST(RuntimeSchemaProcess, DISABLED_IsolatedSchemaNode) {
    // Full release gates also run ignored tests directly. Without external
    // fixtures, exercise the same binary in three independent registries.
    if (!env("SEDSNET_PROCESS_SCHEMA_DIR") && !env("SEDSNET_PROCESS_SCHEMA_ROLE")) {
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        const auto directory = std::filesystem::temp_directory_path() /
                               ("sedsnet-schema-process-" + std::to_string(getpid()) + "-" + std::to_string(nanos));
        ASSERT_TRUE(std::filesystem::create_directory(directory));
        const std::string exe = current_exe();
        ASSERT_FALSE(exe.empty());
        for (const char* role : {"a", "b", "receive"}) {
            pid_t pid = fork();
            ASSERT_GE(pid, 0);
            if (pid == 0) {
                setenv("SEDSNET_PROCESS_SCHEMA_DIR", directory.c_str(), 1);
                setenv("SEDSNET_PROCESS_SCHEMA_ROLE", role, 1);
                execl(exe.c_str(), exe.c_str(), "--gtest_also_run_disabled_tests",
                      "--gtest_filter=RuntimeSchemaProcess.DISABLED_IsolatedSchemaNode", static_cast<char*>(nullptr));
                _exit(127);
            }
            int status = 0;
            ASSERT_EQ(waitpid(pid, &status, 0), pid);
            ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "role " << role;
        }
        std::filesystem::remove_all(directory);
        return;
    }
    const std::filesystem::path directory(*env("SEDSNET_PROCESS_SCHEMA_DIR"));
    const std::string role = *env("SEDSNET_PROCESS_SCHEMA_ROLE");
    if (auto name = env("SEDSNET_EXPECT_BUNDLED_ENDPOINT")) {
        EXPECT_EQ(DataEndpoint::try_named(*name), std::optional<DataEndpoint>(DataEndpoint::identity(*name)));
    }
    const DataEndpoint a = DataEndpoint::identity("PROCESS_SCHEMA_A");
    const DataEndpoint b = DataEndpoint::identity("PROCESS_SCHEMA_B");
    const DataType ty = DataType::identity("PROCESS_SCHEMA_FLOW");
    const MessageElement element = MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data);
    if (role == "a" || role == "b") {
        const char* name = role == "a" ? "PROCESS_SCHEMA_A" : "PROCESS_SCHEMA_B";
        const std::vector<DataEndpoint> endpoints = {role == "a" ? a : b};
        const uint8_t priority = role == "a" ? 10 : 20;
        ASSERT_TRUE(register_endpoint(name, false).is_ok());
        ASSERT_TRUE(register_data_type("PROCESS_SCHEMA_FLOW", element, endpoints, ReliableMode::None, priority).is_ok());
        auto snapshot = discovery::build_discovery_schema(role, 0);
        ASSERT_TRUE(snapshot.is_ok());
        write_file(directory / (role + ".schema"), wire_format::pack_packet(snapshot.value()).span());
        if (role == "a") {
            EXPECT_FALSE(endpoint_exists(b));
            const float v[] = {7.5f};
            const DataEndpoint b_eps[] = {b};
            auto packet = Packet::from_f32_slice(ty, v, b_eps, 123);
            ASSERT_TRUE(packet.is_ok());
            write_file(directory / "data.packet", wire_format::pack_packet(packet.value()).span());
            uint8_t receipt[8];
            write_le<uint64_t>(packet.value().packet_id(), receipt);
            write_file(directory / "data.receipt", receipt);
        }
        return;
    }
    ASSERT_EQ(role, "receive");
    EXPECT_FALSE(data_type_exists(ty));
    auto receive_schema = [&](const char* name) {
        const Bytes wire = read_file(directory / (std::string(name) + ".schema"));
        auto packet = wire_format::unpack_packet(wire);
        ASSERT_TRUE(packet.is_ok());
        auto snapshot = discovery::decode_discovery_schema(packet.value());
        ASSERT_TRUE(snapshot.is_ok());
        ASSERT_TRUE(merge_owned_schema_snapshot_with_budget(std::move(snapshot).value(), 65536).is_ok());
    };
    receive_schema("a");
    EXPECT_FALSE(endpoint_exists(b));
    const Bytes bytes = read_file(directory / "data.packet");
    const Bytes receipt = read_file(directory / "data.receipt");
    ASSERT_EQ(receipt.size(), 8u);
    const uint64_t expected = read_le<uint64_t>(receipt.data());
    auto before = wire_format::unpack_packet(bytes);
    ASSERT_TRUE(before.is_ok());
    ASSERT_EQ(before.value().endpoints().size(), 1u);
    EXPECT_EQ(before.value().endpoints()[0], b);
    EXPECT_EQ(before.value().packet_id(), expected);
    receive_schema("b");
    auto definition = data_type_definition(ty);
    ASSERT_TRUE(definition.has_value());
    EXPECT_EQ(definition->priority, 20);
    EXPECT_TRUE(contains(definition->endpoints, a) && contains(definition->endpoints, b));
    EXPECT_EQ(definition->endpoints.size(), 2u);
    EXPECT_EQ(wire_format::unpack_packet(bytes).value().packet_id(), expected);
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto delivered = count;
    std::vector<router::EndpointHandler> handlers;
    handlers.push_back(router::EndpointHandler::new_packet_handler(b, [delivered](const Packet& packet) -> Result<void> {
        EXPECT_EQ(packet.data_as_f32().value(), std::vector<float>{7.5f});
        delivered->fetch_add(1, std::memory_order_relaxed);
        return Ok();
    }));
    auto router = router::Router::new_with_clock(router::RouterConfig::make(std::move(handlers)),
                                                 router::make_fn_clock([]() -> uint64_t { return 0; }));
    auto side = router->add_side_packed("peer", [](std::span<const uint8_t>) -> Result<void> { return Ok(); });
    ASSERT_TRUE(router->rx_packed_from_side(bytes, side).is_ok());
    EXPECT_EQ(count->load(std::memory_order_relaxed), 1u);
}

}  // namespace

#endif  // unix
