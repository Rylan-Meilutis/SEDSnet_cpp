// Port of src/message_meta.rs: element counts, data types, sizes and
// scheduling classes. Items live in the crate root (`sedsnet::`) as upstream
// re-exports them there.
#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "config/ids.hpp"
#include "shared_slice.hpp"

namespace sedsnet {

/// `MessageDataType` (variant order is observable: derived `Ord`, wire codes).
enum class MessageDataType : uint8_t {
    Float64,
    Float32,
    UInt8,
    UInt16,
    UInt32,
    UInt64,
    UInt128,
    Int8,
    Int16,
    Int32,
    Int64,
    Int128,
    Bool,
    String,
    Binary,
    NoData,
};

/// `MessageClass`.
enum class MessageClass : uint8_t {
    Data,
    Error,
    Warning,
};

/// `ReliableMode` (serde name of `None` is "Off").
enum class ReliableMode : uint8_t {
    None,
    Ordered,
    Unordered,
};

/// `E2eEncryptionPolicy`.
enum class E2eEncryptionPolicy : uint8_t {
    PreferOff,
    PreferOn,
    RequireOn,
};

/// Debug names of the enums above (the derived `Debug` forms).
const char* debug_name(MessageDataType v);
const char* debug_name(MessageClass v);
const char* debug_name(ReliableMode v);
const char* debug_name(E2eEncryptionPolicy v);

/// `MessageElement`: `Static(count, data_type, class)` or
/// `Dynamic(data_type, class)`.
struct MessageElement {
    enum class Kind : uint8_t { Static, Dynamic };

    Kind kind = Kind::Dynamic;
    size_t count = 0;  // Static only (0 for Dynamic)
    MessageDataType data_type_ = MessageDataType::Binary;
    MessageClass class_ = MessageClass::Data;

    static constexpr MessageElement Static(size_t count, MessageDataType dt, MessageClass cls) {
        return MessageElement{Kind::Static, count, dt, cls};
    }
    static constexpr MessageElement Dynamic(MessageDataType dt, MessageClass cls) {
        return MessageElement{Kind::Dynamic, 0, dt, cls};
    }

    constexpr bool is_static() const { return kind == Kind::Static; }
    constexpr bool is_dynamic() const { return kind == Kind::Dynamic; }
    /// `data_type`.
    constexpr MessageDataType data_type() const { return data_type_; }
    /// `message_type`.
    constexpr MessageClass message_type() const { return class_; }
    /// `into()`: `Static(n)` -> n, `Dynamic` -> 0.
    constexpr size_t into() const { return kind == Kind::Static ? count : 0; }

    /// Derived `Debug` form, e.g. `Static(3, Float32, Data)`.
    std::string debug_string() const;

    friend constexpr bool operator==(const MessageElement& a, const MessageElement& b) {
        if (a.kind != b.kind) return false;
        if (a.kind == Kind::Static && a.count != b.count) return false;
        return a.data_type_ == b.data_type_ && a.class_ == b.class_;
    }
    /// Derived `Ord`: Static < Dynamic, then fields in order.
    friend constexpr std::strong_ordering operator<=>(const MessageElement& a, const MessageElement& b) {
        if (a.kind != b.kind) return a.kind <=> b.kind;
        if (a.kind == Kind::Static) {
            if (auto c = a.count <=> b.count; c != 0) return c;
        }
        if (auto c = a.data_type_ <=> b.data_type_; c != 0) return c;
        return a.class_ <=> b.class_;
    }
};

/// `EndpointMeta`.
struct EndpointMeta {
    SharedStr name;
    SharedStr description;
    bool link_local_only = false;

    std::string_view name_ref() const { return name.view(); }
    std::string_view description_ref() const { return description.view(); }
    /// `as_str`.
    SharedStr as_str() const { return name; }
    bool is_link_local_only() const { return link_local_only; }

    friend bool operator==(const EndpointMeta& a, const EndpointMeta& b) {
        return a.name == b.name && a.description == b.description && a.link_local_only == b.link_local_only;
    }
};

/// `MessageMeta`.
struct MessageMeta {
    SharedStr name;
    SharedStr description;
    MessageElement element;
    SharedSlice<DataEndpoint> endpoints;
    ReliableMode reliable = ReliableMode::None;
    uint8_t priority = 0;
    E2eEncryptionPolicy e2e_encryption = E2eEncryptionPolicy::PreferOff;

    SharedSlice<DataEndpoint> endpoints_owned() const { return endpoints; }
    std::string_view name_ref() const { return name.view(); }
    std::string_view description_ref() const { return description.view(); }
    std::span<const DataEndpoint> endpoints_ref() const { return endpoints.span(); }

    friend bool operator==(const MessageMeta& a, const MessageMeta& b) {
        return a.name == b.name && a.description == b.description && a.element == b.element &&
               a.endpoints == b.endpoints && a.reliable == b.reliable && a.priority == b.priority &&
               a.e2e_encryption == b.e2e_encryption;
    }
};

/// `message_meta`.
MessageMeta message_meta(DataType ty);
/// `is_reliable_type`.
bool is_reliable_type(DataType ty);
/// `reliable_mode`.
ReliableMode reliable_mode(DataType ty);
/// `message_priority`.
uint8_t message_priority(DataType ty);
/// `set_type_scheduling_class`.
bool set_type_scheduling_class(DataType ty, int8_t cls);
/// `type_is_urgent`.
bool type_is_urgent(DataType ty);
/// `NETWORK_CONTROL_PRIORITY`.
inline constexpr uint8_t NETWORK_CONTROL_PRIORITY = 254;
/// `transport_priority`.
uint8_t transport_priority(DataType ty);
/// `small_frozen_control`.
bool small_frozen_control(DataType ty, size_t owners, std::optional<MessageElement> shape);
/// `scheduler_priority`.
inline uint8_t scheduler_priority(DataType ty) { return transport_priority(ty); }
/// `message_e2e_encryption_policy`.
E2eEncryptionPolicy message_e2e_encryption_policy(DataType ty);
/// `get_needed_message_size`.
size_t get_needed_message_size(DataType ty);
/// `get_info_type`.
MessageClass get_info_type(DataType ty);
/// `get_data_type`.
MessageDataType get_data_type(DataType ty);
/// `get_message_name`.
SharedStr get_message_name(DataType ty);
/// `endpoints_from_datatype`.
SharedSlice<DataEndpoint> endpoints_from_datatype(DataType ty);
/// `data_type_size`.
size_t data_type_size(MessageDataType dt);

/// `usize * MessageElement` / `MessageElement * usize`.
inline size_t operator*(size_t lhs, const MessageElement& rhs) { return lhs * rhs.into(); }
inline size_t operator*(const MessageElement& lhs, size_t rhs) { return lhs.into() * rhs; }

}  // namespace sedsnet
