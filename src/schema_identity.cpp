// Port of src/schema_identity.rs.
#include "schema_identity.hpp"

namespace sedsnet::schema_identity {

namespace {

ResolveResult resolve(std::string_view name, std::optional<uint32_t> explicit_id, uint32_t def, bool protocol_name,
                      bool endpoint) {
    if (name.empty()) return ResolveResult{0, "schema name must not be empty"};
    uint32_t id = explicit_id.value_or(def);
    bool protocol_id = endpoint ? (id >= 200 && id <= 202) : (id <= 18);
    if ((protocol_name && id != def) || (protocol_id && (!protocol_name || id != def))) {
        return ResolveResult{0, "schema ID conflicts with a reserved SEDSNET protocol identity"};
    }
    return ResolveResult{id, nullptr};
}

}  // namespace

ResolveResult resolve_endpoint(std::string_view name, std::optional<uint32_t> explicit_id) {
    uint32_t def = endpoint_id(name);
    return resolve(name, explicit_id, def, def >= 200 && def <= 202, true);
}

ResolveResult resolve_type(std::string_view name, std::optional<uint32_t> explicit_id) {
    uint32_t def = type_id(name);
    return resolve(name, explicit_id, def, def <= 18, false);
}

}  // namespace sedsnet::schema_identity
