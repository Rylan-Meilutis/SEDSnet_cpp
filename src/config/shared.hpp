// Port of the registry-internal (`pub(super)`) items of src/config/shared.rs:
// generation tracking, byte costs, merge policy and fingerprints.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "config.hpp"
#include "config/wire_codes.hpp"

namespace sedsnet::config::shared {

/// `bump_schema_generation`.
void bump_schema_generation();

uint64_t hash_u8(uint64_t h, uint8_t v);
uint64_t hash_u32(uint64_t h, uint32_t v);
uint64_t hash_bytes(uint64_t h, std::span<const uint8_t> bytes);
inline uint64_t hash_bytes(uint64_t h, std::string_view text) {
    return hash_bytes(h, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}
uint64_t endpoint_fingerprint(const OwnedEndpointDefinition& def);
uint64_t type_fingerprint(const OwnedDataTypeDefinition& def);
uint64_t hash_message_element(uint64_t h, const MessageElement& element);

bool is_internal_endpoint(DataEndpoint ep);
bool is_internal_data_type(DataType ty);

/// `size_of::<(DataEndpoint, EndpointMeta)>()` upstream: 48 on
/// aarch64-apple-darwin, 24 on thumbv7em-none-eabihf and
/// arm-linux-androideabi (measured with rustc 1.99.1 on upstream 6b8f12a; std and embedded agree).
inline constexpr size_t ENDPOINT_META_PAIR_BYTES = sizeof(void*) == 8 ? 48 : 24;
/// `size_of::<(DataType, MessageMeta)>()` upstream (80 / 40, measured likewise).
inline constexpr size_t TYPE_META_PAIR_BYTES = sizeof(void*) == 8 ? 80 : 40;

size_t endpoint_schema_byte_cost(size_t name_len, size_t description_len);
size_t type_schema_byte_cost(size_t name_len, size_t description_len, size_t endpoint_count);

bool endpoint_def_equivalent(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b);
bool type_def_equivalent(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b);
bool endpoint_identity_conflicts(DataEndpoint a, std::string_view a_name, DataEndpoint b, std::string_view b_name);
OwnedEndpointDefinition merge_endpoint_metadata(const OwnedEndpointDefinition& a, const OwnedEndpointDefinition& b);
OwnedDataTypeDefinition merge_type_metadata(const OwnedDataTypeDefinition& a, const OwnedDataTypeDefinition& b);
Result<void> validate_schema_identities(const OwnedRuntimeSchemaSnapshot& snapshot, bool allow_identical_wire_repeats);

/// `schema_never_batches`.
bool schema_never_batches(MessageClass cls, std::string_view name, uint8_t priority);

}  // namespace sedsnet::config::shared
