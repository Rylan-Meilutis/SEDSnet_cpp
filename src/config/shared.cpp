// Port of src/config/shared.rs (and `sort_owned_schema` from src/config.rs).
#include "config/shared.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <tuple>

#include "config/embedded_store.hpp"
#include "config/registry.hpp"

namespace sedsnet::config {

namespace {
std::atomic<uint32_t> SCHEMA_GENERATION{0};

#if SEDSNET_FEATURE_STD
// `delivery_meta_cache`: per-thread, per-generation cache of the scheduling
// fields of a type.
struct DeliveryMeta {
    ReliableMode reliable;
    uint8_t priority;
    E2eEncryptionPolicy e2e_encryption;
    bool never_batch;
};

struct Slot {
    uint32_t id = 0;
    uint32_t generation = 0;
    std::optional<DeliveryMeta> meta;
};

constexpr size_t SLOTS = 16;
thread_local Slot CACHE[SLOTS];

DeliveryMeta delivery_meta_get(DataType data_type) {
    uint32_t generation = schema_generation();
    size_t index = static_cast<size_t>(data_type.value) % SLOTS;
    const Slot& slot = CACHE[index];
    if (slot.meta && slot.id == data_type.value && slot.generation == generation) return *slot.meta;
    DeliveryMeta meta{ReliableMode::None, 0, E2eEncryptionPolicy::PreferOff, false};
    {
        auto reg = registry_lock();
        for (const auto& [id, m] : reg->types) {
            if (id == data_type) {
                meta = DeliveryMeta{m.reliable, m.priority, m.e2e_encryption,
                                    shared::schema_never_batches(m.element.message_type(), m.name.view(), m.priority)};
                break;
            }
        }
    }
    CACHE[index] = Slot{data_type.value, generation, meta};
    return meta;
}
#endif

bool endpoint_placeholder(DataEndpoint id, std::string_view name) {
    constexpr std::string_view prefix = "ENDPOINT_";
    if (name.substr(0, prefix.size()) != prefix) return false;
    std::string_view suffix = name.substr(prefix.size());
    // Rust `str::parse::<u32>`: optional leading '+', then decimal digits.
    if (!suffix.empty() && suffix[0] == '+') suffix.remove_prefix(1);
    if (suffix.empty()) return false;
    uint32_t value = 0;
    auto res = std::from_chars(suffix.data(), suffix.data() + suffix.size(), value, 10);
    if (res.ec != std::errc() || res.ptr != suffix.data() + suffix.size()) return false;
    return value == id.value;
}

uint64_t hash_usize(uint64_t h, size_t v) {
    uint8_t bytes[8];
    uint64_t x = static_cast<uint64_t>(v);
    for (int i = 0; i < 8; ++i) bytes[i] = static_cast<uint8_t>(x >> (8 * i));
    return shared::hash_bytes(h, std::span<const uint8_t>(bytes, 8));
}

}  // namespace

uint32_t schema_generation() { return SCHEMA_GENERATION.load(std::memory_order_acquire); }

void note_derived_schema_change() { shared::bump_schema_generation(); }

std::pair<ReliableMode, uint8_t> message_delivery_meta(DataType data_type) {
#if SEDSNET_FEATURE_STD
    DeliveryMeta meta = delivery_meta_get(data_type);
    return {meta.reliable, meta.priority};
#else
    if (const DataTypeDefinition* def = embedded::embedded_type_definition(data_type)) {
        return {def->reliable, def->priority};
    }
    return {ReliableMode::None, 0};
#endif
}

#if SEDSNET_FEATURE_BATCH_DELTA
bool message_never_batches(DataType data_type) {
#if SEDSNET_FEATURE_STD
    return delivery_meta_get(data_type).never_batch;
#else
    const DataTypeDefinition* def = embedded::embedded_type_definition(data_type);
    return def != nullptr && shared::schema_never_batches(def->element.message_type(), def->name, def->priority);
#endif
}
#endif

E2eEncryptionPolicy message_e2e_policy(DataType data_type) {
#if SEDSNET_FEATURE_STD
    return delivery_meta_get(data_type).e2e_encryption;
#else
    return get_message_meta(data_type).e2e_encryption;
#endif
}

size_t owned_schema_byte_cost(const OwnedRuntimeSchemaSnapshot& snapshot) {
    size_t ep_total = 0;
    for (const auto& def : snapshot.endpoints) {
        ep_total += shared::endpoint_schema_byte_cost(def.name.size(), def.description.size());
    }
    size_t ty_total = 0;
    for (const auto& def : snapshot.types) {
        ty_total += shared::type_schema_byte_cost(def.name.size(), def.description.size(), def.endpoints.size());
    }
    return tuning_detail::saturating_add(ep_total, ty_total);
}

void sort_owned_schema(OwnedRuntimeSchemaSnapshot& snapshot) {
    for (size_t index = 1; index < snapshot.endpoints.size(); ++index) {
        size_t cursor = index;
        while (cursor > 0 && snapshot.endpoints[cursor - 1].id.value > snapshot.endpoints[cursor].id.value) {
            std::swap(snapshot.endpoints[cursor - 1], snapshot.endpoints[cursor]);
            --cursor;
        }
    }
    for (size_t index = 1; index < snapshot.types.size(); ++index) {
        size_t cursor = index;
        while (cursor > 0 && snapshot.types[cursor - 1].id.value > snapshot.types[cursor].id.value) {
            std::swap(snapshot.types[cursor - 1], snapshot.types[cursor]);
            --cursor;
        }
    }
}

namespace shared {

void bump_schema_generation() { SCHEMA_GENERATION.fetch_add(1, std::memory_order_acq_rel); }

bool schema_never_batches(MessageClass cls, std::string_view name, uint8_t priority) {
    constexpr std::string_view suffix = "_COMMAND";
    bool ends_with_command = name.size() >= suffix.size() && name.substr(name.size() - suffix.size()) == suffix;
    return cls == MessageClass::Error || name == "ABORT" || priority >= COMMAND_SCHEMA_PRIORITY ||
           name == "COMMAND" || ends_with_command;
}

uint64_t hash_u8(uint64_t h, uint8_t v) { return hash_bytes(h, std::span<const uint8_t>(&v, 1)); }

uint64_t hash_u32(uint64_t h, uint32_t v) {
    uint8_t bytes[4] = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v >> 16),
                        static_cast<uint8_t>(v >> 24)};
    return hash_bytes(h, std::span<const uint8_t>(bytes, 4));
}

uint64_t hash_bytes(uint64_t h, std::span<const uint8_t> bytes) {
    constexpr uint64_t PRIME = 0x00000100000001B3ull;
    for (uint8_t b : bytes) {
        h ^= static_cast<uint64_t>(b);
        h *= PRIME;
    }
    return h;
}

uint64_t endpoint_fingerprint(const OwnedEndpointDefinition& def) {
    uint64_t h = 0x4550444546000001ull;
    h = hash_u32(h, def.id.value);
    h = hash_bytes(h, std::string_view(def.name));
    return hash_u8(h, def.link_local_only ? 1 : 0);
}

uint64_t type_fingerprint(const OwnedDataTypeDefinition& def) {
    uint64_t h = 0x5459444546000001ull;
    h = hash_u32(h, def.id.value);
    h = hash_bytes(h, std::string_view(def.name));
    h = hash_message_element(h, def.element);
    h = hash_u8(h, reliable_code(def.reliable));
    h = hash_u8(h, def.priority);
    h = hash_u8(h, e2e_encryption_policy_code(def.e2e_encryption));
    for (const auto& ep : def.endpoints) h = hash_u32(h, ep.value);
    return h;
}

uint64_t hash_message_element(uint64_t h, const MessageElement& element) {
    if (element.is_static()) {
        h = hash_u8(h, 0);
        h = hash_usize(h, element.count);
        h = hash_u8(h, message_data_type_code(element.data_type()));
        return hash_u8(h, message_class_code(element.message_type()));
    }
    h = hash_u8(h, 1);
    h = hash_u8(h, message_data_type_code(element.data_type()));
    return hash_u8(h, message_class_code(element.message_type()));
}

bool is_internal_endpoint(DataEndpoint ep) {
    return ep == DataEndpoint::TELEMETRY_ERROR || ep == DataEndpoint::TIME_SYNC || ep == DataEndpoint::DISCOVERY;
}

bool is_internal_data_type(DataType ty) { return ty.value <= DataType::P2P_MESSAGE.value; }

size_t endpoint_schema_byte_cost(size_t name_len, size_t description_len) {
    return tuning_detail::saturating_add(tuning_detail::saturating_add(ENDPOINT_META_PAIR_BYTES, name_len),
                                         description_len);
}

size_t type_schema_byte_cost(size_t name_len, size_t description_len, size_t endpoint_count) {
    return tuning_detail::saturating_add(
        tuning_detail::saturating_add(tuning_detail::saturating_add(TYPE_META_PAIR_BYTES, name_len), description_len),
        tuning_detail::saturating_mul(endpoint_count, sizeof(DataEndpoint)));
}

bool endpoint_def_equivalent(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b) {
    return a.id == b.id && a.name == b.name &&
           (a.description == b.description || a.description.empty() || b.description.empty()) &&
           a.link_local_only == b.link_local_only;
}

bool type_def_equivalent(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b) {
    return a.id == b.id && a.name == b.name &&
           (a.description == b.description || a.description.empty() || b.description.empty()) &&
           a.element == b.element && a.endpoints == b.endpoints && a.reliable == b.reliable &&
           a.priority == b.priority && a.e2e_encryption == b.e2e_encryption;
}

namespace {
OwnedEndpointDefinition endpoint_winner(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b) {
    auto a_key = std::make_tuple(endpoint_fingerprint(a), a.id.value, std::string_view(a.name));
    auto b_key = std::make_tuple(endpoint_fingerprint(b), b.id.value, std::string_view(b.name));
    return a_key <= b_key ? a : b;
}
OwnedDataTypeDefinition type_winner(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b) {
    auto a_key = std::make_tuple(type_fingerprint(a), a.id.value, std::string_view(a.name));
    auto b_key = std::make_tuple(type_fingerprint(b), b.id.value, std::string_view(b.name));
    return a_key <= b_key ? a : b;
}
}  // namespace

bool endpoint_identity_conflicts(DataEndpoint a, std::string_view a_name, DataEndpoint b, std::string_view b_name) {
    if (a == b) {
        return a_name != b_name && !endpoint_placeholder(a, a_name) && !endpoint_placeholder(b, b_name);
    }
    return a_name == b_name;
}

OwnedEndpointDefinition merge_endpoint_metadata(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b) {
    if (is_internal_endpoint(a.id)) return a;
    if (a.id == b.id && a.name != b.name) {
        if (endpoint_placeholder(a.id, a.name) && !endpoint_placeholder(b.id, b.name)) return b;
        if (endpoint_placeholder(b.id, b.name) && !endpoint_placeholder(a.id, a.name)) return a;
    }
    if (a.id != b.id || a.name != b.name) return endpoint_winner(a, b);
    OwnedEndpointDefinition merged = a;
    merged.link_local_only = merged.link_local_only || b.link_local_only;
    return merged;
}

OwnedDataTypeDefinition merge_type_metadata(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b) {
    if (is_internal_data_type(a.id)) return a;
    if (a.id != b.id || a.name != b.name || a.element != b.element || a.reliable != b.reliable ||
        a.e2e_encryption != b.e2e_encryption) {
        return type_winner(a, b);
    }
    OwnedDataTypeDefinition merged = a;
    for (const auto& endpoint : b.endpoints) {
        if (std::find(merged.endpoints.begin(), merged.endpoints.end(), endpoint) == merged.endpoints.end()) {
            merged.endpoints.push_back(endpoint);
        }
    }
    for (size_t index = 1; index < merged.endpoints.size(); ++index) {
        size_t cursor = index;
        while (cursor > 0 && merged.endpoints[cursor - 1] > merged.endpoints[cursor]) {
            std::swap(merged.endpoints[cursor - 1], merged.endpoints[cursor]);
            --cursor;
        }
    }
    merged.endpoints.erase(std::unique(merged.endpoints.begin(), merged.endpoints.end()), merged.endpoints.end());
    merged.priority = std::max(merged.priority, b.priority);
    return merged;
}

Result<void> validate_schema_identities(const OwnedRuntimeSchemaSnapshot& snapshot, bool allow_identical_wire_repeats) {
    for (size_t index = 0; index < snapshot.endpoints.size(); ++index) {
        const auto& def = snapshot.endpoints[index];
        if (schema_identity::resolve_endpoint(def.name, def.id.value).is_err()) return Err(TelemetryError::BadArg());
        for (size_t j = 0; j < index; ++j) {
            const auto& other = snapshot.endpoints[j];
            if ((other.id == def.id || other.name == def.name) && (!allow_identical_wire_repeats || !(other == def))) {
                return Err(TelemetryError::BadArg());
            }
        }
    }
    for (size_t index = 0; index < snapshot.types.size(); ++index) {
        const auto& def = snapshot.types[index];
        if (schema_identity::resolve_type(def.name, def.id.value).is_err()) return Err(TelemetryError::BadArg());
        for (size_t j = 0; j < index; ++j) {
            const auto& other = snapshot.types[j];
            if ((other.id == def.id || other.name == def.name) && (!allow_identical_wire_repeats || !(other == def))) {
                return Err(TelemetryError::BadArg());
            }
        }
    }
    return Ok();
}

}  // namespace shared

}  // namespace sedsnet::config
