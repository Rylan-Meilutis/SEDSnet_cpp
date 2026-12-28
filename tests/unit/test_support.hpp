// Shared helpers for the unit tests (upstream src/tests/mod.rs helpers).
#pragma once

#include <cstdint>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "config.hpp"

namespace sedsnet::test {

/// tests/unit/data (upstream tests/fixtures copies used by the unit tests).
inline std::string data_path(const std::string& name) {
    return std::string(SEDSNET_TEST_FIXTURES) + "/../unit/data/" + name;
}
/// tests/fixtures (unmodified upstream fixtures).
inline std::string fixture_path(const std::string& name) { return std::string(SEDSNET_TEST_FIXTURES) + "/" + name; }
/// Repository root files (telemetry_config.test.json, ...).
inline std::string root_path(const std::string& name) { return std::string(SEDSNET_TEST_FIXTURES) + "/../../" + name; }

inline std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

inline std::vector<uint8_t> unhex(const std::string& text) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < text.size(); i += 2) out.push_back(static_cast<uint8_t>(std::stoul(text.substr(i, 2), nullptr, 16)));
    return out;
}

inline std::string hex(std::span<const uint8_t> bytes) {
    static const char* d = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) {
        out.push_back(d[b >> 4]);
        out.push_back(d[b & 15]);
    }
    return out;
}

/// Upstream `ensure_common_test_schema`: registers tests/fixtures/legacy-test-schema.json
/// (endpoints SD_CARD=100, RADIO=101; GPS_DATA, BATTERY_STATUS, ...) once.
inline void ensure_common_test_schema() {
    static std::once_flag once;
    std::call_once(once, [] {
        auto fixture = config::schema_snapshot_from_json_str(read_file(data_path("legacy-test-schema.json")));
        if (fixture.is_err()) std::abort();
        for (const auto& ep : fixture.value().endpoints) {
            if (!DataEndpoint::try_named(ep.name)) {
                if (config::register_endpoint_id_with_description(ep.id, ep.name, ep.description, ep.link_local_only)
                        .is_err())
                    std::abort();
            }
        }
        for (const auto& ty : fixture.value().types) {
            if (!DataType::try_named(ty.name)) {
                if (config::register_data_type_id_with_description_and_e2e_encryption(
                        ty.id, ty.name, ty.description, ty.element, ty.endpoints, ty.reliable, ty.priority,
                        ty.e2e_encryption)
                        .is_err())
                    std::abort();
            }
        }
    });
}

#if SEDSNET_FEATURE_STD
/// Upstream `seed_test_schema` (cfg(test)): telemetry_config.test.json plus the
/// IPC overlay as link-local.
inline void seed_test_schema() {
    config::seed_test_schema(read_file(root_path("telemetry_config.test.json")),
                             read_file(root_path("telemetry_config.ipc.test.json")));
}
#endif

}  // namespace sedsnet::test
