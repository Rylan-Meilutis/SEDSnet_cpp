// File-local helpers of upstream src/tests/router_tests/discovery_tests.rs,
// shared by the routing_discovery_*_test.cpp ports. Everything is in an
// anonymous namespace: each test file gets its own copy.
#pragma once

#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "json_value.hpp"
#include "message_meta.hpp"
#include "routing_support.hpp"

namespace sedsnet::routing_test {
namespace {

using router::EndpointHandler;
using router::NetworkVariablePermissions;

/// `ensure_topology_test_schema`.
inline void ensure_topology_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto radio = DataEndpoint::try_named("RADIO");
        if (!radio) radio = config::register_endpoint_with_description("RADIO", "test radio endpoint", false).value();
        auto sd_card = DataEndpoint::try_named("SD_CARD");
        if (!sd_card) sd_card = config::register_endpoint_with_description("SD_CARD", "test sd endpoint", false).value();
        if (!DataType::try_named("GPS_DATA")) {
            const DataEndpoint eps[] = {*radio, *sd_card};
            if (config::register_data_type_with_description(
                    "GPS_DATA", "test gps data type",
                    MessageElement::Static(3, MessageDataType::Float32, MessageClass::Data), eps, ReliableMode::None, 1)
                    .is_err())
                std::abort();
        }
    });
}

/// `ensure_reliable_overlap_test_schema`.
inline DataType ensure_reliable_overlap_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto gs = DataEndpoint::try_named("GROUND_STATION");
        if (!gs) gs = config::register_endpoint_with_description("GROUND_STATION", "test ground station endpoint", false).value();
        auto actuator = DataEndpoint::try_named("ACTUATOR_BOARD");
        if (!actuator) actuator = config::register_endpoint_with_description("ACTUATOR_BOARD", "test actuator endpoint", false).value();
        if (!DataType::try_named("RELIABLE_COMMAND_TEST")) {
            const DataEndpoint eps[] = {*gs, *actuator};
            if (config::register_data_type_with_description(
                    "RELIABLE_COMMAND_TEST", "test reliable command type",
                    MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data), eps,
                    ReliableMode::Ordered, 1)
                    .is_err())
                std::abort();
        }
    });
    return DataType::named("RELIABLE_COMMAND_TEST");
}

/// `ensure_managed_variable_test_schema`.
inline DataType ensure_managed_variable_test_schema() {
    ensure_reliable_overlap_test_schema();
    const DataEndpoint actuator = DataEndpoint::named("ACTUATOR_BOARD");
    if (!DataType::try_named("MANAGED_VARIABLE_TEST")) {
        if (config::register_data_type_with_description(
                "MANAGED_VARIABLE_TEST", "non-hop-reliable managed variable used to verify end-to-end ACK routing",
                MessageElement::Static(1, MessageDataType::Float32, MessageClass::Data),
                std::span<const DataEndpoint>(&actuator, 1), ReliableMode::None, 1)
                .is_err())
            std::abort();
    }
    return DataType::named("MANAGED_VARIABLE_TEST");
}

/// `endpoint_by_name`.
inline std::optional<DataEndpoint> endpoint_by_name(std::string_view name) {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_ENDPOINT; ++i) {
        auto ep = DataEndpoint::try_from_u32(i);
        if (ep && ep->as_str().view() == name) return ep;
    }
    return std::nullopt;
}

/// `datatype_by_name`.
inline std::optional<DataType> datatype_by_name(std::string_view name) {
    for (uint32_t i = 0; i <= MAX_VALUE_DATA_TYPE; ++i) {
        auto ty = DataType::try_from_u32(i);
        if (ty && get_message_name(*ty).view() == name) return ty;
    }
    return std::nullopt;
}

/// `pump_routers`.
inline void pump_routers(std::initializer_list<const Router*> routers, size_t rounds) {
    for (size_t round = 0; round < rounds; ++round) {
        for (const Router* r : routers) ASSERT_TRUE(r->process_all_queues().is_ok());
    }
}

/// `EndpointHandler::new_packet_handler(ep, |_| Ok(()))`.
inline EndpointHandler noop_handler(DataEndpoint ep) {
    return EndpointHandler::new_packet_handler(ep, [](const Packet&) -> Result<void> { return Ok(); });
}

/// `RouterConfig::new(vec![...])`.
inline RouterConfig config_with(std::vector<EndpointHandler> handlers) { return RouterConfig::make(std::move(handlers)); }

/// `Packet::from_f32_slice(ty, values, endpoints, ts).unwrap()`.
inline Packet f32_packet(DataType ty, std::vector<float> values, std::vector<DataEndpoint> eps, uint64_t ts) {
    auto pkt = Packet::from_f32_slice(ty, values, eps, ts);
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `Arc::<[u8]>::from(bytes)`.
inline sedsnet::SharedSlice<uint8_t> shared(std::vector<uint8_t> bytes) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(bytes));
}
inline sedsnet::SharedSlice<uint8_t> shared(std::string_view text) {
    return sedsnet::SharedSlice<uint8_t>::copy_from(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

/// `f32` values as little-endian payload bytes.
inline sedsnet::SharedSlice<uint8_t> f32_le(std::initializer_list<float> values) {
    std::vector<uint8_t> out;
    for (float v : values) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(bits >> (8 * i)));
    }
    return shared(std::move(out));
}

/// `Packet::new(ty, eps, sender, ts, payload).unwrap()`.
inline Packet raw_packet(DataType ty, std::vector<DataEndpoint> eps, std::string_view sender, uint64_t ts,
                         sedsnet::SharedSlice<uint8_t> payload) {
    auto pkt = Packet::make(ty, eps, sender, ts, std::move(payload));
    if (pkt.is_err()) std::abort();
    return std::move(pkt).value();
}

/// `pkt.data_as_f32().unwrap()`.
inline std::vector<float> f32s(const Packet& pkt) { return pkt.data_as_f32().value(); }

/// A parsed `serde_json::Value` with field lookup.
struct Json {
    json::JsonValue v;

    static Json parse(const std::string& text) {
        Json out;
        json::JsonParser parser(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
        if (!parser.parse_content(out.v)) std::abort();
        return out;
    }
    const json::JsonValue* field(std::string_view key) const {
        for (const auto& [k, value] : v.object) {
            if (k == key) return &value;
        }
        return nullptr;
    }
    bool is_u64(std::string_view key) const {
        const auto* f = field(key);
        return f != nullptr && f->kind == json::JsonValue::Kind::U64;
    }
    uint64_t u64(std::string_view key) const {
        const auto* f = field(key);
        if (f == nullptr || f->kind != json::JsonValue::Kind::U64) std::abort();
        return f->u;
    }
    std::string str(std::string_view key) const {
        const auto* f = field(key);
        if (f == nullptr || f->kind != json::JsonValue::Kind::String) std::abort();
        return f->s;
    }
};

}  // namespace
}  // namespace sedsnet::routing_test
