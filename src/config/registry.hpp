// Port of src/config/registry.rs and the locking part of
// src/config/registry_api.rs: hosted (std) schema registry storage.
#pragma once

#if SEDSNET_FEATURE_STD

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "config.hpp"
#include "config/shared.hpp"

namespace sedsnet::config {

/// `Registry`.
struct Registry {
    std::vector<std::pair<DataEndpoint, EndpointMeta>> endpoints;
    std::vector<std::pair<DataType, MessageMeta>> types;
    uint32_t next_endpoint_id = 0;
    uint32_t next_type_id = 0;

    /// `Registry::new`: built-ins, then the runtime JSON seeds.
    static Registry make();

    Result<void> register_endpoint_definition(const EndpointDefinition& def);
    Result<void> register_owned_endpoint(OwnedEndpointDefinition def);
    Result<void> register_type_definition(const DataTypeDefinition& def);
    Result<void> register_owned_type(OwnedDataTypeDefinition def);
    size_t schema_byte_cost() const;
    SchemaMergeDecision merge_endpoint_definition(OwnedEndpointDefinition def);
    SchemaMergeDecision merge_type_definition(OwnedDataTypeDefinition def);
};

/// `RegistryGuard`: holds the registry lock. Mutable access (`mut()`)
/// advances the schema generation, like upstream's `DerefMut`.
class RegistryGuard {
public:
    RegistryGuard(std::unique_lock<std::mutex> lk, Registry* reg) : lk_(std::move(lk)), reg_(reg) {}
    const Registry& operator*() const { return *reg_; }
    const Registry* operator->() const { return reg_; }
    /// `DerefMut`.
    Registry& mut() {
        shared::bump_schema_generation();
        return *reg_;
    }

private:
    std::unique_lock<std::mutex> lk_;
    Registry* reg_;
};

/// `registry().lock()`: initializes the registry on first use.
RegistryGuard registry_lock();

/// `REGISTRY.get()`: the registry if initialized (never initializes it).
/// Returns the registry mutex and storage.
struct RegistryCellView {
    std::mutex* mutex;
    Registry* registry;
};
std::optional<RegistryCellView> registry_if_initialized();

/// `PreparedSchemaGuard`: private prepared-publication validation that
/// never initializes or waits for the registry.
class PreparedSchemaGuard {
public:
    PreparedSchemaGuard(std::unique_lock<std::mutex> lk, const Registry* reg) : lk_(std::move(lk)), reg_(reg) {}
    size_t bytes_used_saturated() const;
    bool matches_managed_endpoint(const OwnedEndpointDefinition& expected) const;
    bool matches(DataType ty, const MessageMeta& expected) const;

private:
    std::unique_lock<std::mutex> lk_;
    const Registry* reg_;
};

/// `try_prepared_schema_guard`.
std::optional<PreparedSchemaGuard> try_prepared_schema_guard();
/// `ordinary_schema_guard`.
std::optional<PreparedSchemaGuard> ordinary_schema_guard();

// json.rs internals used by the registry.
Result<void> register_schema_json_reader_into(Registry& reg, std::span<const uint8_t> json, bool link_local_overlay,
                                              size_t max_schema_bytes);
Result<void> register_schema_json_file_into(Registry& reg, const std::string& path, bool link_local_overlay,
                                            size_t max_schema_bytes, size_t chunk_bytes);
Result<void> register_owned_schema_snapshot_into(Registry& reg, OwnedRuntimeSchemaSnapshot snapshot);

}  // namespace sedsnet::config

#endif  // SEDSNET_FEATURE_STD
