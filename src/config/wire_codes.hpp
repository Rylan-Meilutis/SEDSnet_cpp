// Port of src/config/wire_codes.rs: compact numeric codes used when schema
// metadata crosses the wire.
#pragma once

#include <cstdint>
#include <optional>

#include "message_meta.hpp"

namespace sedsnet::config {

inline uint8_t message_data_type_code(MessageDataType dt) { return static_cast<uint8_t>(dt); }

inline std::optional<MessageDataType> message_data_type_from_code(uint8_t code) {
    if (code <= 15) return static_cast<MessageDataType>(code);
    return std::nullopt;
}

inline uint8_t message_class_code(MessageClass cls) { return static_cast<uint8_t>(cls); }

inline std::optional<MessageClass> message_class_from_code(uint8_t code) {
    if (code <= 2) return static_cast<MessageClass>(code);
    return std::nullopt;
}

inline uint8_t reliable_code(ReliableMode mode) { return static_cast<uint8_t>(mode); }

inline std::optional<ReliableMode> reliable_from_code(uint8_t code) {
    if (code <= 2) return static_cast<ReliableMode>(code);
    return std::nullopt;
}

inline uint8_t e2e_encryption_policy_code(E2eEncryptionPolicy policy) { return static_cast<uint8_t>(policy); }

inline std::optional<E2eEncryptionPolicy> e2e_encryption_policy_from_code(uint8_t code) {
    if (code <= 2) return static_cast<E2eEncryptionPolicy>(code);
    return std::nullopt;
}

}  // namespace sedsnet::config
