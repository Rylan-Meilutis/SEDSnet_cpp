// Port of upstream tests/payload_codec_process.rs. Upstream's
// tests/test_payload_codec_process.py runs the produce role from a hosted
// build and the receive role from a minimal no-std build; run directly,
// the test re-executes itself for both roles.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "config.hpp"
#include "packet.hpp"
#include "process_support.hpp"
#include "router.hpp"
#include "wire_format.hpp"

namespace payload_codec_process {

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

TEST(PayloadCodecProcess, DISABLED_IsolatedRouterCodecNode) {
    // #[ignore = "orchestrated across independently compiled codec profiles"]
    using router::Router;
    using router::RouterConfig;
    using router::RouterSideOptions;
    if (process_support::env("CODEC_PROCESS_ROLE") == nullptr) {
        const std::string directory = process_support::make_temp_dir("sedsnet-codec");
        ASSERT_FALSE(directory.empty());
        for (const char* role : {"produce", "receive"}) {
            auto result = process_support::run_self(process_support::current_test_filter(),
                                                    {{"CODEC_PROCESS_ROLE", role}, {"CODEC_PROCESS_DIR", directory}},
                                                    true);
            ASSERT_TRUE(result.success) << result.output;
        }
        std::filesystem::remove_all(directory);
        return;
    }
    const char* dir_env = process_support::env("CODEC_PROCESS_DIR");
    ASSERT_NE(dir_env, nullptr);
    const std::filesystem::path directory(dir_env);
    auto endpoint = config::register_endpoint("ISOLATED_CODEC_DATA", false);
    ASSERT_TRUE(endpoint.is_ok());
    const DataEndpoint eps[] = {endpoint.value()};
    auto registered = config::register_data_type(
        "ISOLATED_CODEC_BYTES", MessageElement::Dynamic(MessageDataType::Binary, MessageClass::Data), eps,
        ReliableMode::None, 10);
    ASSERT_TRUE(registered.is_ok());
    const DataType ty = registered.value();
    const std::vector<uint8_t> expected(4096, 'A');
    if (std::string(process_support::env("CODEC_PROCESS_ROLE")) == "produce") {
        auto lock = std::make_shared<std::mutex>();
        auto captured = std::make_shared<std::vector<uint8_t>>();
        auto node = Router::new_with_clock(RouterConfig::make({}).with_sender("HOST"),
                                           router::make_fn_clock([] { return uint64_t{100}; }));
        auto side = node->add_side_packed_with_options(
            "unknown-or-legacy",
            [lock, captured, ty](std::span<const uint8_t> frame) -> Result<void> {
                SEDS_TRY_ASSIGN(auto info, wire_format::peek_frame_info(frame));
                if (info.envelope.ty == ty) {
                    std::lock_guard<std::mutex> g(*lock);
                    captured->assign(frame.begin(), frame.end());
                }
                return Ok();
            },
            RouterSideOptions{});
        ASSERT_TRUE(node->set_route(std::nullopt, side, true).is_ok());
        auto packet = Packet::make(ty, eps, "HOST", 123, SharedSlice<uint8_t>::copy_from(expected));
        ASSERT_TRUE(packet.is_ok());
        const uint64_t receipt = packet.value().packet_id();
        ASSERT_TRUE(node->tx(packet.value()).is_ok());
        std::lock_guard<std::mutex> g(*lock);
        ASSERT_FALSE(captured->empty()) << "router did not emit ordinary data";
        write_all(directory / "data.packet", *captured);
        uint8_t receipt_le[8];
        for (int i = 0; i < 8; ++i) receipt_le[i] = static_cast<uint8_t>(receipt >> (8 * i));
        write_all(directory / "receipt", receipt_le);
    } else {
        const auto frame = read_all(directory / "data.packet");
        auto packet = wire_format::unpack_packet(frame);
        ASSERT_TRUE(packet.is_ok());
        auto payload = packet.value().payload();
        EXPECT_TRUE(std::equal(payload.begin(), payload.end(), expected.begin(), expected.end()));
        EXPECT_EQ(packet.value().data_type(), ty);
        const auto receipt_bytes = read_all(directory / "receipt");
        ASSERT_EQ(receipt_bytes.size(), 8u);  // try_into::<[u8; 8]>().unwrap()
        uint64_t receipt = 0;
        for (int i = 0; i < 8; ++i) receipt |= static_cast<uint64_t>(receipt_bytes[i]) << (8 * i);
        EXPECT_EQ(packet.value().packet_id(), receipt) << "transcoding must preserve delivery identity";
    }
}

}  // namespace payload_codec_process
