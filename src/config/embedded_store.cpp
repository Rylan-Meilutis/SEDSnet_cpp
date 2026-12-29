// Port of src/config/embedded_store.rs: no_std runtime overlay.
#include "config/embedded_store.hpp"

#if !SEDSNET_FEATURE_STD

#include <algorithm>
#include <cstring>
#include <memory>

#include "config/shared.hpp"
#include "config/wire_codes.hpp"
#include "memory_admission.hpp"

namespace sedsnet::config::embedded {

std::atomic<EmbeddedEndpointNode*> EMBEDDED_ENDPOINT_HEAD{nullptr};
std::atomic<EmbeddedTypeNode*> EMBEDDED_TYPE_HEAD{nullptr};
std::atomic<size_t> EMBEDDED_SCHEMA_OWNED_BYTES{0};

namespace {

// `embedded_type_cache`: resolved definitions cached per schema generation,
// behind a try-lock (a busy cache falls back to the uncached lookup).
namespace type_cache {
constexpr size_t SLOTS = 8;
struct Slot {
    uint32_t generation = 0;
    const DataTypeDefinition* definition = nullptr;
};
std::atomic<bool> busy{false};
// Allocated on first use, as upstream's `Vec` of slots is (a failed
// allocation leaves the cache disabled); no static RAM beyond the pointer.
Slot* slots = nullptr;

template <class F>
bool with(F&& f) {
    bool expected = false;
    if (!busy.compare_exchange_strong(expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
        return false;
    }
    if (slots == nullptr) slots = new (std::nothrow) Slot[SLOTS]();
    const bool ran = slots != nullptr;
    if (ran) f(slots);
    busy.store(false, std::memory_order_release);
    return ran;
}

const DataTypeDefinition* lookup(DataType id, uint32_t generation) {
    const DataTypeDefinition* hit = nullptr;
    with([&](Slot* s) {
        const Slot& slot = s[id.value % SLOTS];
        if (slot.definition != nullptr && slot.generation == generation && slot.definition->id == id) {
            hit = slot.definition;
        }
    });
    return hit;
}

void store(DataType id, uint32_t generation, const DataTypeDefinition* definition) {
    with([&](Slot* s) { s[id.value % SLOTS] = Slot{generation, definition}; });
}
}  // namespace type_cache

const DataTypeDefinition* embedded_overlay_type(DataType id) {
    EmbeddedTypeNode* node = EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire);
    while (node != nullptr) {
        if (node->def.id == id && type_visible_at(node->def, EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire))) {
            return &node->def;
        }
        node = node->next;
    }
    return nullptr;
}

// `compiled_type_definition`: the flash definition of `id`, if visible.
// (Upstream also memoizes the flash lookup in four atomic slots; the result
// is identical either way.)
const DataTypeDefinition* compiled_type_definition(DataType id) {
    const DataTypeDefinition* found = nullptr;
    auto builtins = builtin_types();
    if (id.value < builtins.size()) {
        found = &builtins[id.value];
    } else {
        auto schema = schema_types();
        auto it = std::lower_bound(schema.begin(), schema.end(), id.value,
                                   [](const DataTypeDefinition& d, uint32_t v) { return d.id.value < v; });
        if (it != schema.end() && it->id.value == id.value) found = &*it;
    }
    if (found != nullptr && type_visible_at(*found, EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire))) {
        return found;
    }
    return nullptr;
}

// `Box::leak` equivalents: learned definitions live until reboot.
std::string_view leak_str(const std::string& s) {
    if (s.empty()) return std::string_view();
    char* mem = new char[s.size()];
    std::memcpy(mem, s.data(), s.size());
    return std::string_view(mem, s.size());
}

std::span<const DataEndpoint> leak_endpoints(const std::vector<DataEndpoint>& v) {
    if (v.empty()) return {};
    DataEndpoint* mem = new DataEndpoint[v.size()];
    std::copy(v.begin(), v.end(), mem);
    return std::span<const DataEndpoint>(mem, v.size());
}

EndpointDefinition materialize_embedded_endpoint(const OwnedEndpointDefinition& def) {
    return EndpointDefinition{def.id, leak_str(def.name), leak_str(def.description), def.link_local_only};
}

DataTypeDefinition materialize_embedded_type(const OwnedDataTypeDefinition& def) {
    return DataTypeDefinition{def.id,           leak_str(def.name), leak_str(def.description), def.element,
                              leak_endpoints(def.endpoints), def.reliable, def.priority, def.e2e_encryption};
}

}  // namespace

std::optional<EndpointDefinition> embedded_overlay_endpoint(DataEndpoint id) {
    EmbeddedEndpointNode* node = EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire);
    while (node != nullptr) {
        if (node->def.id == id &&
            endpoint_visible_at(node->def, EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire))) {
            return node->def;
        }
        node = node->next;
    }
    return std::nullopt;
}

const DataTypeDefinition* embedded_type_definition(DataType id) {
    uint32_t generation = schema_generation();
    if (const DataTypeDefinition* hit = type_cache::lookup(id, generation)) return hit;
    const DataTypeDefinition* found = embedded_overlay_type(id);
    if (found == nullptr) found = compiled_type_definition(id);
    if (found != nullptr) type_cache::store(id, generation, found);
    return found;
}

std::optional<EndpointDefinition> embedded_overlay_endpoint_by_name(std::string_view name) {
    EmbeddedEndpointNode* node = EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire);
    while (node != nullptr) {
        if (node->def.name == name &&
            endpoint_visible_at(node->def, EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire))) {
            return node->def;
        }
        node = node->next;
    }
    return std::nullopt;
}

std::optional<DataTypeDefinition> embedded_overlay_type_by_name(std::string_view name) {
    EmbeddedTypeNode* node = EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire);
    while (node != nullptr) {
        if (node->def.name == name && type_visible_at(node->def, EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire))) {
            return node->def;
        }
        node = node->next;
    }
    return std::nullopt;
}

bool embedded_endpoint_name_exists(std::string_view name) { return DataEndpoint::try_named(name).has_value(); }

bool embedded_type_name_exists(std::string_view name) { return DataType::try_named(name).has_value(); }

bool endpoint_visible_at(const EndpointDefinition& def, EmbeddedEndpointNode* head) {
    while (head != nullptr) {
        if (head->def.id == def.id || head->def.name == def.name) return head->def == def;
        head = head->next;
    }
    return true;
}

bool type_visible_at(const DataTypeDefinition& def, EmbeddedTypeNode* head) {
    while (head != nullptr) {
        if (head->def.id == def.id || head->def.name == def.name) return head->def == def;
        head = head->next;
    }
    return true;
}

OwnedEndpointDefinition own_embedded_endpoint(const EndpointDefinition& def) {
    return OwnedEndpointDefinition{def.id, std::string(def.name), std::string(def.description), def.link_local_only};
}

OwnedDataTypeDefinition own_embedded_type(const DataTypeDefinition& def) {
    OwnedDataTypeDefinition out;
    out.id = def.id;
    out.name = std::string(def.name);
    out.description = std::string(def.description);
    out.element = def.element;
    out.endpoints.assign(def.endpoints.begin(), def.endpoints.end());
    out.reliable = def.reliable;
    out.priority = def.priority;
    out.e2e_encryption = def.e2e_encryption;
    return out;
}

OwnedRuntimeSchemaSnapshot effective_embedded_schema() {
    EmbeddedEndpointNode* endpoint_head = EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire);
    EmbeddedTypeNode* type_head = EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire);
    OwnedRuntimeSchemaSnapshot out;
    for (const auto& def : embedded_static_endpoints()) {
        if (endpoint_visible_at(def, endpoint_head)) out.endpoints.push_back(own_embedded_endpoint(def));
    }
    for (EmbeddedEndpointNode* node = endpoint_head; node != nullptr; node = node->next) {
        if (endpoint_visible_at(node->def, endpoint_head)) out.endpoints.push_back(own_embedded_endpoint(node->def));
    }
    for (const auto& def : embedded_static_data_types()) {
        if (type_visible_at(def, type_head)) out.types.push_back(own_embedded_type(def));
    }
    for (EmbeddedTypeNode* node = type_head; node != nullptr; node = node->next) {
        if (type_visible_at(node->def, type_head)) out.types.push_back(own_embedded_type(node->def));
    }
    return out;
}

size_t embedded_endpoint_allocation_cost(const OwnedEndpointDefinition& def) {
    return tuning_detail::saturating_add(
        tuning_detail::saturating_add(EMBEDDED_ENDPOINT_NODE_BYTES, def.name.size()), def.description.size());
}

size_t embedded_type_allocation_cost(const OwnedDataTypeDefinition& def) {
    using tuning_detail::saturating_add;
    return saturating_add(saturating_add(saturating_add(EMBEDDED_TYPE_NODE_BYTES, def.name.size()),
                                         def.description.size()),
                          tuning_detail::saturating_mul(def.endpoints.size(), sizeof(DataEndpoint)));
}

std::optional<EndpointDefinition> compiled_endpoint_definition(DataEndpoint id) {
    std::optional<EndpointDefinition> found;
    for (const auto& def : builtin_endpoints()) {
        if (def.id == id) {
            found = def;
            break;
        }
    }
    if (!found) {
        auto schema = schema_endpoints();
        auto it = std::lower_bound(schema.begin(), schema.end(), id.value,
                                   [](const EndpointDefinition& d, uint32_t v) { return d.id.value < v; });
        if (it != schema.end() && it->id.value == id.value) found = *it;
    }
    if (found && endpoint_visible_at(*found, EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire))) return found;
    return std::nullopt;
}

void push_embedded_endpoint(OwnedEndpointDefinition def) {
    auto* node = new EmbeddedEndpointNode{materialize_embedded_endpoint(def),
                                          EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_relaxed)};
    EMBEDDED_ENDPOINT_HEAD.store(node, std::memory_order_release);
    // After publication: a reader that sees the new generation sees the node.
    shared::bump_schema_generation();
}

void push_embedded_type(OwnedDataTypeDefinition def) {
    auto* node =
        new EmbeddedTypeNode{materialize_embedded_type(def), EMBEDDED_TYPE_HEAD.load(std::memory_order_relaxed)};
    EMBEDDED_TYPE_HEAD.store(node, std::memory_order_release);
    shared::bump_schema_generation();
}

}  // namespace sedsnet::config::embedded

namespace sedsnet::config {

Result<SharedSlice<uint8_t>> encode_embedded_schema_payload() {
    using namespace embedded;
    EmbeddedEndpointNode* endpoint_head = EMBEDDED_ENDPOINT_HEAD.load(std::memory_order_acquire);
    EmbeddedTypeNode* type_head = EMBEDDED_TYPE_HEAD.load(std::memory_order_acquire);
    auto for_endpoints = [&](auto&& visit) {
        for (auto list : {&builtin_endpoints, &schema_endpoints}) {
            for (const auto& def : (*list)()) {
                if (endpoint_visible_at(def, endpoint_head)) visit(def);
            }
        }
        for (EmbeddedEndpointNode* node = endpoint_head; node != nullptr; node = node->next) {
            if (endpoint_visible_at(node->def, endpoint_head)) visit(node->def);
        }
    };
    auto for_types = [&](auto&& visit) {
        for (auto list : {&builtin_types, &schema_types}) {
            for (const auto& def : (*list)()) {
                if (type_visible_at(def, type_head)) visit(def);
            }
        }
        for (EmbeddedTypeNode* node = type_head; node != nullptr; node = node->next) {
            if (type_visible_at(node->def, type_head)) visit(node->def);
        }
    };
    uint32_t endpoint_count = 0;
    for_endpoints([&](const EndpointDefinition&) { endpoint_count += 1; });
    uint32_t type_count = 0;
    for_types([&](const DataTypeDefinition&) { type_count += 1; });

    // Upstream's `SchemaWriter`: one pass counts (no buffer), a second
    // writes straight into the single shared allocation of that length.
    struct SchemaWriter {
        uint8_t* bytes = nullptr;
        size_t len = 0;
        void push(uint8_t v) {
            if (bytes != nullptr) bytes[len] = v;
            len += 1;
        }
        void push_u32(uint32_t v) {
            for (int i = 0; i < 4; ++i) push(static_cast<uint8_t>(v >> (8 * i)));
        }
        void push_string(std::string_view s) {
            push_u32(static_cast<uint32_t>(s.size()));
            for (char c : s) push(static_cast<uint8_t>(c));
        }
    };
    auto encode = [&](SchemaWriter& payload) {
        payload.push_u32(3);
        payload.push_u32(endpoint_count);
        for_endpoints([&](const EndpointDefinition& def) {
            payload.push_u32(def.id.value);
            payload.push(def.link_local_only ? 1 : 0);
            payload.push_string(def.name);
            payload.push_string("");
        });
        payload.push_u32(type_count);
        for_types([&](const DataTypeDefinition& def) {
            payload.push_u32(def.id.value);
            payload.push_string(def.name);
            payload.push_string("");
            if (def.element.is_static()) {
                payload.push(0);
                payload.push_u32(static_cast<uint32_t>(def.element.count));
            } else {
                payload.push(1);
                payload.push_u32(0);
            }
            payload.push(message_data_type_code(def.element.data_type()));
            payload.push(message_class_code(def.element.message_type()));
            payload.push(reliable_code(def.reliable));
            payload.push(def.priority);
            payload.push(e2e_encryption_policy_code(def.e2e_encryption));
            payload.push_u32(static_cast<uint32_t>(def.endpoints.size()));
            for (const auto& ep : def.endpoints) payload.push_u32(ep.value);
        });
    };
    SchemaWriter count;
    encode(count);
    SEDS_TRY(memory_admission::check(tuning_detail::saturating_add(count.len, 512),
                                     tuning_detail::saturating_add(count.len, 32)));
    return SharedSlice<uint8_t>::build(count.len, [&](uint8_t* bytes) {
        SchemaWriter writer{bytes, 0};
        encode(writer);
        // assert_eq!(writer.len, count.len): both passes visit the same
        // definitions (the heads were loaded once above).
    });
}

}  // namespace sedsnet::config

#endif  // !SEDSNET_FEATURE_STD
