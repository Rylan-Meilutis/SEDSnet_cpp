// Port of src/message_meta.rs.
#include "message_meta.hpp"

#include <array>
#include <atomic>

#include "config.hpp"

namespace sedsnet {

const char* debug_name(MessageDataType v) {
    static constexpr const char* kNames[] = {"Float64", "Float32", "UInt8", "UInt16", "UInt32", "UInt64",
                                             "UInt128", "Int8",    "Int16", "Int32",  "Int64",  "Int128",
                                             "Bool",    "String",  "Binary", "NoData"};
    return kNames[static_cast<size_t>(v)];
}

const char* debug_name(MessageClass v) {
    switch (v) {
        case MessageClass::Data: return "Data";
        case MessageClass::Error: return "Error";
        case MessageClass::Warning: return "Warning";
    }
    return "Data";
}

const char* debug_name(ReliableMode v) {
    switch (v) {
        case ReliableMode::None: return "None";
        case ReliableMode::Ordered: return "Ordered";
        case ReliableMode::Unordered: return "Unordered";
    }
    return "None";
}

const char* debug_name(E2eEncryptionPolicy v) {
    switch (v) {
        case E2eEncryptionPolicy::PreferOff: return "PreferOff";
        case E2eEncryptionPolicy::PreferOn: return "PreferOn";
        case E2eEncryptionPolicy::RequireOn: return "RequireOn";
    }
    return "PreferOff";
}

std::string MessageElement::debug_string() const {
    if (is_static()) {
        return "Static(" + std::to_string(count) + ", " + debug_name(data_type_) + ", " + debug_name(class_) + ")";
    }
    return std::string("Dynamic(") + debug_name(data_type_) + ", " + debug_name(class_) + ")";
}

SharedStr DataEndpoint::as_str() const { return get_endpoint_meta(*this).name; }
SharedStr DataEndpoint::description() const { return get_endpoint_meta(*this).description; }
bool DataEndpoint::is_link_local_only() const { return get_endpoint_meta(*this).link_local_only; }
SharedStr DataType::as_str() const { return get_message_meta(*this).name; }
SharedStr DataType::description() const { return get_message_meta(*this).description; }

MessageMeta message_meta(DataType ty) { return get_message_meta(ty); }

bool is_reliable_type(DataType ty) { return reliable_mode(ty) != ReliableMode::None; }

ReliableMode reliable_mode(DataType ty) { return config::message_delivery_meta(ty).first; }

uint8_t message_priority(DataType ty) { return config::message_delivery_meta(ty).second; }

namespace {
/// `URGENT_TYPES`: type id + 1 of the application's urgent types.
std::array<std::atomic<uint32_t>, 8> URGENT_TYPES{};
}  // namespace

bool set_type_scheduling_class(DataType ty, int8_t cls) {
    uint32_t key = ty.value + 1u;  // wrapping_add
    if (cls >= 0) {
        bool changed = false;
        for (auto& slot : URGENT_TYPES) {
            uint32_t expected = key;
            changed |= slot.compare_exchange_strong(expected, 0, std::memory_order_acq_rel, std::memory_order_acquire);
        }
        if (changed) config::note_derived_schema_change();
        return true;
    }
    if (type_is_urgent(ty)) return true;
    bool added = false;
    for (auto& slot : URGENT_TYPES) {
        uint32_t expected = 0;
        if (slot.compare_exchange_strong(expected, key, std::memory_order_acq_rel, std::memory_order_acquire)) {
            added = true;
            break;
        }
    }
    if (added) config::note_derived_schema_change();
    return added;
}

bool type_is_urgent(DataType ty) {
    uint32_t key = ty.value + 1u;
    for (const auto& slot : URGENT_TYPES) {
        if (slot.load(std::memory_order_relaxed) == key) return true;
    }
    return false;
}

uint8_t transport_priority(DataType ty) {
    switch (ty.value) {
        case 1:  // ReliableAck
        case 3:  // ReliablePartialAck
        case 2:  // ReliablePacketRequest
            return 255;
        case 7:   // DiscoveryAnnounce
        case 8:   // DiscoveryTimeSyncSources
        case 9:   // DiscoveryTopology
        case 11:  // DiscoveryTopologyRequest
        case 15:  // DiscoveryLeave
        case 16:  // DiscoveryLinkCapabilities
        case 17:  // DiscoveryAddress
            return 255;
        case 10:  // DiscoverySchema
        case 12:  // DiscoverySchemaRequest
        case 13:  // ManagedVariableRequest
        case 14:  // ManagedVariableValue
        case 4:   // TimeSyncAnnounce
        case 5:   // TimeSyncRequest
        case 6:   // TimeSyncResponse
            return NETWORK_CONTROL_PRIORITY;
        default: break;
    }
    if (type_is_urgent(ty)) return 255;
    uint8_t p = message_priority(ty);
    return p < 253 ? p : 253;
}

bool small_frozen_control(DataType ty, size_t owners, std::optional<MessageElement> shape) {
    if (owners < 1 || owners > 3) return false;
    auto meta = config::try_get_message_meta(ty);
    if (!meta) return false;
    auto small_u8 = [](const MessageElement& e) {
        return e.is_static() && e.count <= 16 && e.data_type() == MessageDataType::UInt8;
    };
    return small_u8(meta->element) && (!shape.has_value() || small_u8(*shape));
}

E2eEncryptionPolicy message_e2e_encryption_policy(DataType ty) { return config::message_e2e_policy(ty); }

size_t get_needed_message_size(DataType ty) {
    MessageElement element = get_message_meta(ty).element;
    return data_type_size(element.data_type()) * element;
}

MessageClass get_info_type(DataType ty) { return get_message_meta(ty).element.message_type(); }

MessageDataType get_data_type(DataType ty) { return get_message_meta(ty).element.data_type(); }

SharedStr get_message_name(DataType ty) { return get_message_meta(ty).name; }

SharedSlice<DataEndpoint> endpoints_from_datatype(DataType ty) { return get_message_meta(ty).endpoints; }

size_t data_type_size(MessageDataType dt) {
    switch (dt) {
        case MessageDataType::Float64: return 8;
        case MessageDataType::Float32: return 4;
        case MessageDataType::UInt8: return 1;
        case MessageDataType::UInt16: return 2;
        case MessageDataType::UInt32: return 4;
        case MessageDataType::UInt64: return 8;
        case MessageDataType::UInt128: return 16;
        case MessageDataType::Int8: return 1;
        case MessageDataType::Int16: return 2;
        case MessageDataType::Int32: return 4;
        case MessageDataType::Int64: return 8;
        case MessageDataType::Int128: return 16;
        case MessageDataType::Bool: return 1;
        case MessageDataType::String: return config::runtime_static_string_length();
        case MessageDataType::Binary: return config::runtime_static_hex_length();
        case MessageDataType::NoData: return 0;
    }
    return 0;
}

}  // namespace sedsnet
