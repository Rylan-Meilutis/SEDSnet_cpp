// Port of src/config/registry_api.rs: hosted registry locking,
// registration and snapshot merge entry points.
#include "config/registry.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_STD

#include <algorithm>
#include <cstdlib>
#include <new>
#include <string>

namespace sedsnet::config {

namespace {

struct RegistryCell {
    std::mutex mutex;
    std::once_flag once;
    std::atomic<Registry*> registry{nullptr};
};

// Never destroyed on purpose: like a Rust `static`, it outlives every
// thread. Constructed in static storage rather than on the heap, so the
// first registry query allocates nothing (as Rust's const-initialized
// static; upstream's tests/memory_pressure.rs counts allocations there).
RegistryCell& cell() {
    alignas(RegistryCell) static unsigned char storage[sizeof(RegistryCell)];
    static RegistryCell* c = ::new (static_cast<void*>(storage)) RegistryCell();
    return *c;
}

Registry& registry_get_or_init() {
    RegistryCell& c = cell();
    std::call_once(c.once, [&c]() { c.registry.store(new Registry(Registry::make()), std::memory_order_release); });
    return *c.registry.load(std::memory_order_acquire);
}

OwnedDataTypeDefinition owned_type(DataType id, std::string_view name, std::string_view description,
                                   MessageElement element, std::span<const DataEndpoint> endpoints,
                                   ReliableMode reliable, uint8_t priority, E2eEncryptionPolicy e2e) {
    OwnedDataTypeDefinition def;
    def.id = id;
    def.name = std::string(name);
    def.description = std::string(description);
    def.element = element;
    def.endpoints.assign(endpoints.begin(), endpoints.end());
    def.reliable = reliable;
    def.priority = priority;
    def.e2e_encryption = e2e;
    return def;
}

template <class T, class Key>
void dedup_by_key(std::vector<T>& v, Key key) {
    auto last = std::unique(v.begin(), v.end(), [&](const T& a, const T& b) { return key(a) == key(b); });
    v.erase(last, v.end());
}

SchemaMergeReport merge_owned_schema_snapshot_locked(Registry& reg, OwnedRuntimeSchemaSnapshot snapshot) {
    sort_owned_schema(snapshot);
    dedup_by_key(snapshot.endpoints, [](const OwnedEndpointDefinition& d) { return d.id.value; });
    dedup_by_key(snapshot.types, [](const OwnedDataTypeDefinition& d) { return d.id.value; });
    SchemaMergeReport report;
    for (auto& endpoint : snapshot.endpoints) {
        switch (reg.merge_endpoint_definition(std::move(endpoint))) {
            case SchemaMergeDecision::Added: report.endpoints_added += 1; break;
            case SchemaMergeDecision::ReplacedLocal: report.endpoints_replaced += 1; break;
            case SchemaMergeDecision::KeptLocal: report.endpoints_kept += 1; break;
            case SchemaMergeDecision::Unchanged: break;
        }
    }
    for (auto& ty : snapshot.types) {
        switch (reg.merge_type_definition(std::move(ty))) {
            case SchemaMergeDecision::Added: report.types_added += 1; break;
            case SchemaMergeDecision::ReplacedLocal: report.types_replaced += 1; break;
            case SchemaMergeDecision::KeptLocal: report.types_kept += 1; break;
            case SchemaMergeDecision::Unchanged: break;
        }
    }
    return report;
}

}  // namespace

RegistryGuard registry_lock() {
    Registry& reg = registry_get_or_init();
    return RegistryGuard(std::unique_lock<std::mutex>(cell().mutex), &reg);
}

std::optional<RegistryCellView> registry_if_initialized() {
    RegistryCell& c = cell();
    Registry* reg = c.registry.load(std::memory_order_acquire);
    if (reg == nullptr) return std::nullopt;
    return RegistryCellView{&c.mutex, reg};
}

size_t PreparedSchemaGuard::bytes_used_saturated() const {
    size_t total = 0;
    for (const auto& [id, meta] : reg_->endpoints) {
        total = tuning_detail::saturating_add(
            total, shared::endpoint_schema_byte_cost(meta.name.len(), meta.description.len()));
    }
    for (const auto& [id, meta] : reg_->types) {
        total = tuning_detail::saturating_add(
            total, shared::type_schema_byte_cost(meta.name.len(), meta.description.len(), meta.endpoints.len()));
    }
    return total;
}

bool PreparedSchemaGuard::matches_managed_endpoint(const OwnedEndpointDefinition& expected) const {
    for (const auto& [id, meta] : reg_->endpoints) {
        if (id == expected.id && meta.name == std::string_view(expected.name) &&
            meta.description == std::string_view(expected.description) &&
            meta.link_local_only == expected.link_local_only) {
            return true;
        }
    }
    return false;
}

bool PreparedSchemaGuard::matches(DataType ty, const MessageMeta& expected) const {
    for (const auto& [id, meta] : reg_->types) {
        if (id == ty) return meta == expected;
    }
    return false;
}

std::optional<PreparedSchemaGuard> try_prepared_schema_guard() {
    auto view = registry_if_initialized();
    if (!view) return std::nullopt;
    std::unique_lock<std::mutex> lk(*view->mutex, std::try_to_lock);
    if (!lk.owns_lock()) return std::nullopt;
    return PreparedSchemaGuard(std::move(lk), view->registry);
}

std::optional<PreparedSchemaGuard> ordinary_schema_guard() {
    auto view = registry_if_initialized();
    if (!view) return std::nullopt;
    return PreparedSchemaGuard(std::unique_lock<std::mutex>(*view->mutex), view->registry);
}

Result<DataEndpoint> register_endpoint(std::string_view name, bool link_local_only) {
    return register_endpoint_with_description(name, "", link_local_only);
}

Result<DataEndpoint> register_endpoint_with_description(std::string_view name, std::string_view description,
                                                        bool link_local_only) {
    auto reg = registry_lock();
    DataEndpoint id(schema_identity::endpoint_id(name));
    SEDS_TRY(reg.mut().register_owned_endpoint(
        OwnedEndpointDefinition{id, std::string(name), std::string(description), link_local_only}));
    return id;
}

Result<DataEndpoint> register_endpoint_id(DataEndpoint id, std::string_view name, bool link_local_only) {
    return register_endpoint_id_with_description(id, name, "", link_local_only);
}

Result<DataEndpoint> register_endpoint_id_with_description(DataEndpoint id, std::string_view name,
                                                           std::string_view description, bool link_local_only) {
    auto reg = registry_lock();
    SEDS_TRY(reg.mut().register_owned_endpoint(
        OwnedEndpointDefinition{id, std::string(name), std::string(description), link_local_only}));
    return id;
}

Result<DataEndpoint> ensure_endpoint_id(DataEndpoint id, bool link_local_only) {
    if (endpoint_exists(id)) return id;
    return register_endpoint_id(id, "ENDPOINT_" + std::to_string(id.value), link_local_only);
}

Result<void> register_endpoint_definition(const EndpointDefinition& def) {
    auto reg = registry_lock();
    return reg.mut().register_endpoint_definition(def);
}

Result<DataType> register_data_type(std::string_view name, MessageElement element,
                                    std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                    uint8_t priority) {
    return register_data_type_with_description(name, "", element, endpoints, reliable, priority);
}

Result<DataType> register_data_type_with_description(std::string_view name, std::string_view description,
                                                     MessageElement element, std::span<const DataEndpoint> endpoints,
                                                     ReliableMode reliable, uint8_t priority) {
    return register_data_type_with_description_and_e2e_encryption(name, description, element, endpoints, reliable,
                                                                  priority, E2eEncryptionPolicy::PreferOff);
}

Result<DataType> register_data_type_with_description_and_e2e_encryption(
    std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption) {
    auto reg = registry_lock();
    DataType id(schema_identity::type_id(name));
    SEDS_TRY(reg.mut().register_owned_type(
        owned_type(id, name, description, element, endpoints, reliable, priority, e2e_encryption)));
    return id;
}

Result<void> register_data_type_definition(const DataTypeDefinition& def) {
    auto reg = registry_lock();
    return reg.mut().register_type_definition(def);
}

Result<void> set_data_type_e2e_encryption_policy(DataType ty, E2eEncryptionPolicy policy) {
    auto reg = registry_lock();
    Registry& r = reg.mut();
    for (auto& [id, meta] : r.types) {
        if (id == ty) {
            meta.e2e_encryption = policy;
            return Ok();
        }
    }
    return Err(TelemetryError::InvalidType());
}

Result<DataType> register_data_type_id(DataType id, std::string_view name, MessageElement element,
                                       std::span<const DataEndpoint> endpoints, ReliableMode reliable,
                                       uint8_t priority) {
    return register_data_type_id_with_description(id, name, "", element, endpoints, reliable, priority);
}

Result<DataType> register_data_type_id_with_description(DataType id, std::string_view name,
                                                        std::string_view description, MessageElement element,
                                                        std::span<const DataEndpoint> endpoints,
                                                        ReliableMode reliable, uint8_t priority) {
    return register_data_type_id_with_description_and_e2e_encryption(id, name, description, element, endpoints,
                                                                     reliable, priority,
                                                                     E2eEncryptionPolicy::PreferOff);
}

Result<DataType> register_data_type_id_with_description_and_e2e_encryption(
    DataType id, std::string_view name, std::string_view description, MessageElement element,
    std::span<const DataEndpoint> endpoints, ReliableMode reliable, uint8_t priority,
    E2eEncryptionPolicy e2e_encryption) {
    auto reg = registry_lock();
    SEDS_TRY(reg.mut().register_owned_type(
        owned_type(id, name, description, element, endpoints, reliable, priority, e2e_encryption)));
    return id;
}

SchemaMergeReport merge_schema_snapshot(const RuntimeSchemaSnapshot& snapshot) {
    OwnedRuntimeSchemaSnapshot owned;
    for (const auto& def : snapshot.endpoints) {
        owned.endpoints.push_back(
            OwnedEndpointDefinition{def.id, std::string(def.name), std::string(def.description), def.link_local_only});
    }
    for (const auto& def : snapshot.types) {
        owned.types.push_back(owned_type(def.id, def.name, def.description, def.element, def.endpoints, def.reliable,
                                         def.priority, def.e2e_encryption));
    }
    return merge_owned_schema_snapshot(std::move(owned));
}

SchemaMergeReport merge_owned_schema_snapshot(OwnedRuntimeSchemaSnapshot snapshot) {
    auto r = merge_owned_schema_snapshot_with_budget(std::move(snapshot), SIZE_MAX);
    if (r.is_err()) SEDSNET_PANIC("unbounded schema merge should not fail budget");  // "unbounded schema merge should not fail budget"
    return r.value();
}

Result<SchemaMergeReport> merge_owned_schema_snapshot_with_budget(OwnedRuntimeSchemaSnapshot snapshot,
                                                                  size_t max_schema_bytes) {
    SEDS_TRY(shared::validate_schema_identities(snapshot, true));
    sort_owned_schema(snapshot);
    dedup_by_key(snapshot.endpoints, [](const OwnedEndpointDefinition& d) { return d.id.value; });
    dedup_by_key(snapshot.types, [](const OwnedDataTypeDefinition& d) { return d.id.value; });
    {
        auto reg = registry_lock();
        if (tuning_detail::saturating_add(reg->schema_byte_cost(), owned_schema_byte_cost(snapshot)) >
            max_schema_bytes) {
            return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
        }
    }
    auto reg = registry_lock();
    bool conflict = false;
    for (const auto& def : snapshot.endpoints) {
        for (const auto& [id, meta] : reg->endpoints) {
            if (shared::endpoint_identity_conflicts(id, meta.name.view(), def.id, def.name)) conflict = true;
        }
    }
    for (const auto& def : snapshot.types) {
        for (const auto& [id, meta] : reg->types) {
            if ((id == def.id || meta.name == std::string_view(def.name)) &&
                (id != def.id || meta.name != std::string_view(def.name))) {
                conflict = true;
            }
        }
    }
    if (conflict) return Err(TelemetryError::BadArg());
    Registry preview = *reg;
    SchemaMergeReport report = merge_owned_schema_snapshot_locked(preview, std::move(snapshot));
    if (preview.schema_byte_cost() > max_schema_bytes) {
        return Err(TelemetryError::PacketTooLarge("Schema exceeds maximum shared queue budget"));
    }
    reg.mut() = std::move(preview);
    return report;
}

}  // namespace sedsnet::config

#endif  // SEDSNET_FEATURE_STD
