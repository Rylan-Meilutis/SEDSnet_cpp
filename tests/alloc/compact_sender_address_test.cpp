// Port of upstream tests/compact_sender_address.rs.
//
// Public API contracts; generic test schema/names, no application board IDs.
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "alloc_reexec.hpp"
#include "alloc_support.hpp"
#include "config.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "wire_format.hpp"

// Upstream counts this thread's allocations while ALLOCS is Some.
namespace {
thread_local std::optional<size_t> ALLOCS;
}  // namespace

bool sedsnet_alloc_test::on_alloc(std::size_t, std::size_t) {
    if (ALLOCS) ++*ALLOCS;
    return true;
}
void sedsnet_alloc_test::on_dealloc(std::size_t, std::size_t) {}

#if SEDSNET_FEATURE_STD
namespace {

using namespace sedsnet;
using sedsnet::packet::sender_address_u32;
using wire_format::pack_packet;
using wire_format::peek_envelope;
using wire_format::unpack_packet;

std::vector<uint8_t> to_vec(std::span<const uint8_t> b) { return std::vector<uint8_t>(b.begin(), b.end()); }

void register_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        DataEndpoint target(180);
        if (config::register_endpoint_id(target, "SENDER_API_TEST_TARGET", false).is_err()) std::abort();
        const DataEndpoint eps[] = {target};
        if (config::register_data_type_id(DataType(180), "SENDER_API_TEST_VALUE",
                                          MessageElement::Static(8, MessageDataType::UInt8, MessageClass::Data), eps,
                                          ReliableMode::None, 0)
                .is_err())
            std::abort();
    });
}

Packet packet(std::string_view sender) {
    register_schema();
    const DataEndpoint eps[] = {DataEndpoint(180)};
    auto r = Packet::new_with_nonce(DataType(180), eps, sender, 200, 9,
                                    SharedSlice<uint8_t>::copy_from({1, 2, 3, 4, 5, 6, 7, 8}));
    if (r.is_err()) std::abort();
    return std::move(r).value();
}

TEST(CompactSenderAddress, PublicFunctionPreservesLiteralAndNumericAliasContract) {
    // Fixed pre-existing function outputs, not a second hash implementation.
    const std::pair<const char*, uint32_t> cases[] = {
        {"sender-api-alpha", 980'322'278u},
        {"sender-api-beta", 2'508'323'153u},
        {"", 1'266'620'901u},
        {"sensor-\xc2\xb5", 3'321'715'545u},
        {"@addr:0", 0u},
        {"@addr:17", 17u},
        {"@addr:00017", 17u},
        {"@addr:+17", 17u},
        {"@addr:4294967295", UINT32_MAX},
    };
    for (const auto& [name, expected] : cases) EXPECT_EQ(sender_address_u32(name), expected) << name;
}

TEST(CompactSenderAddress, PublicIdentityMatchesActualCanonicalHeaderAndAliasPacketId) {
    Packet named = packet("sender-api-wire-contract");
    uint32_t compact = sender_address_u32(named.sender());
    Packet numeric = packet("@addr:" + std::to_string(compact));
    auto named_wire = pack_packet(named);
    auto numeric_wire = pack_packet(numeric);
    EXPECT_EQ(peek_envelope(named_wire).value().source_address, compact);
    EXPECT_EQ(numeric.packet_id(), named.packet_id());
    EXPECT_EQ(to_vec(numeric_wire), to_vec(named_wire));
    for (const char* malformed : {"@addr:", "@addr:-1", "@addr:4294967296", "@addr: 17", "@addr:17 ", "@ADDR:17"}) {
        auto wire = pack_packet(packet(malformed));
        EXPECT_EQ(peek_envelope(wire).value().source_address, sender_address_u32(malformed)) << malformed;
        EXPECT_NE(sender_address_u32(malformed), 0u) << malformed;
    }
}

TEST(CompactSenderAddress, CompactWireIdentityIsNotAssignedNodeAddressOrRouteDiscovery) {
    using router::Router;
    using router::RouterConfig;
    const std::string_view name = "sender-api-assigned-namespace";
    auto router = Router::new_with_clock(RouterConfig().with_hostname(name).with_static_address(101),
                                         router::make_fn_clock([] { return uint64_t{1}; }));
    auto before = router->address_book();
    bool queued_before = router->has_queued_work();
    uint32_t compact = sender_address_u32(name);
    EXPECT_EQ(router->current_address(), 101u);
    EXPECT_NE(compact, 101u);
    EXPECT_EQ(peek_envelope(pack_packet(packet(name))).value().source_address, compact);
    EXPECT_TRUE(router->address_book() == before);
    EXPECT_EQ(router->has_queued_work(), queued_before);
}

TEST(CompactSenderAddress, PureIdentityAllocatesNothingForNamesAliasesAndMalformedText) {
    const std::string_view names[] = {
        "sender-api-no-allocation", "@addr:17", "@addr:-1", "sensor-\xc2\xb5", "",
    };
    ALLOCS = 0;
    volatile uint32_t combined = 0;  // std::hint::black_box
    for (int i = 0; i < 1000; ++i) {
        for (auto name : names) {
            std::string_view volatile_name = name;
            combined = combined ^ sender_address_u32(volatile_name);
        }
    }
    (void)combined;
    size_t count = *ALLOCS;
    ALLOCS.reset();
    EXPECT_EQ(count, 0u);
}

TEST(CompactSenderAddress, HelperDoesNotPopulateWireCacheButActualPackDoes) {
    constexpr std::string_view NAME = "sender-api-pure-cache-causal";
    constexpr const char* PRODUCER = "SEDS_SENDER_API_CACHE_PRODUCER";
    if (const char* path = std::getenv(PRODUCER)) {
        // A separate actual SDK process creates canonical bytes; this parent
        // never packs NAME until the final explicit positive control below.
        auto wire = pack_packet(packet(NAME));
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(wire.data()), static_cast<std::streamsize>(wire.size()));
        ASSERT_TRUE(out.good());
        return;
    }
    // Schema metadata only: do not pack NAME or populate the wire-name cache.
    register_schema();
    const auto path = std::filesystem::temp_directory_path() /
                      ("sender-api-wire-" + std::to_string(static_cast<long>(getpid())) + ".bin");
    ASSERT_FALSE(std::filesystem::exists(path));
    auto child = sedsnet_alloc_test::run_self("CompactSenderAddress.HelperDoesNotPopulateWireCacheButActualPackDoes",
                                              PRODUCER, path.string());
    ASSERT_TRUE(child.success) << "separate canonical pack producer failed: " << child.output;
    EXPECT_NE(child.output.find("[  PASSED  ] 1 test"), std::string::npos) << child.output;
    std::vector<uint8_t> wire;
    {
        std::ifstream in(path, std::ios::binary);
        wire.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    ASSERT_TRUE(std::filesystem::remove(path));
    uint32_t actual_source = peek_envelope(wire).value().source_address;
    std::string unresolved = "@addr:" + std::to_string(actual_source);
    EXPECT_EQ(unpack_packet(wire).value().sender(), unresolved);
    EXPECT_EQ(sender_address_u32(NAME), actual_source);
    EXPECT_EQ(unpack_packet(wire).value().sender(), unresolved) << "pure helper must not learn a sender name";
    auto packed = pack_packet(packet(NAME));
    EXPECT_EQ(to_vec(packed), wire);
    EXPECT_EQ(unpack_packet(wire).value().sender(), NAME) << "packing is the actual cache-populating positive control";
}

}  // namespace
#endif
