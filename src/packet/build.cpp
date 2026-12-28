// Port of src/packet/build.rs: packet constructors.
#include "packet.hpp"

namespace sedsnet::packet {

namespace detail {
bool utf8_valid(std::span<const uint8_t> p) {
    size_t i = 0;
    while (i < p.size()) {
        uint8_t c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len;
        uint32_t min, cp;
        if ((c & 0xE0) == 0xC0) {
            len = 2, min = 0x80, cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3, min = 0x800, cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4, min = 0x10000, cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > p.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += len;
    }
    return true;
}

}  // namespace detail

namespace {

/// `element_width`.
constexpr size_t element_width(MessageDataType dt) {
    switch (dt) {
        case MessageDataType::UInt8:
        case MessageDataType::Int8:
        case MessageDataType::Bool: return 1;
        case MessageDataType::UInt16:
        case MessageDataType::Int16: return 2;
        case MessageDataType::UInt32:
        case MessageDataType::Int32:
        case MessageDataType::Float32: return 4;
        case MessageDataType::UInt64:
        case MessageDataType::Int64:
        case MessageDataType::Float64: return 8;
        case MessageDataType::UInt128:
        case MessageDataType::Int128: return 16;
        case MessageDataType::String:
        case MessageDataType::Binary: return 1;
        case MessageDataType::NoData: return 0;
    }
    return 0;
}

/// `validate_dynamic_len_and_content_for_element`.
Result<void> validate_dynamic_len_and_content_for_element(const MessageElement& element,
                                                          std::span<const uint8_t> bytes) {
    switch (element.data_type()) {
        case MessageDataType::String: {
            size_t end = bytes.size();
            while (end > 0 && bytes[end - 1] == 0) --end;
            if (end > 0 && !detail::utf8_valid(bytes.first(end))) return Err(TelemetryError::InvalidUtf8());
            return Ok();
        }
        case MessageDataType::Binary: return Ok();
        default: {
            size_t w = element_width(element.data_type());
            if (w == 0 || bytes.size() % w != 0) return Err(TelemetryError::SizeMismatch(w, bytes.size()));
            return Ok();
        }
    }
}

}  // namespace

Result<void> Packet::validate_payload_against_element(const MessageElement& element,
                                                      std::span<const uint8_t> payload) {
    if (element.is_static()) {
        size_t need = element.count * data_type_size(element.data_type());
        if (payload.size() != need) return Err(TelemetryError::SizeMismatch(need, payload.size()));
        return Ok();
    }
    return validate_dynamic_len_and_content_for_element(element, payload);
}

Result<Packet> Packet::new_with_wire_contract(DataType ty, std::span<const DataEndpoint> endpoints,
                                              std::string_view sender, uint64_t timestamp, uint16_t nonce,
                                              SharedSlice<uint8_t> payload, std::optional<MessageElement> wire_shape,
                                              SharedSlice<uint64_t> wire_target_senders) {
    if (endpoints.empty()) return Err(TelemetryError::EmptyEndpoints());
    MessageElement element = wire_shape ? *wire_shape : message_meta(ty).element;
    SEDS_TRY(validate_payload_against_element(element, payload.span()));
    Packet p;
    p.ty_ = ty;
    p.sender_ = SharedStr(sender);
    p.endpoints_ = SharedSlice<DataEndpoint>::copy_from(endpoints);
    p.timestamp_ = timestamp;
    p.nonce_ = nonce;
    p.time_epoch_ = 0;
    p.payload_ = config::StandardSmallPayload::from_arc(std::move(payload));
    p.wire_shape_ = wire_shape;
    if (!wire_target_senders.empty()) p.wire_target_senders_ = std::move(wire_target_senders);
    return p;
}

Result<Packet> Packet::new_with_owned_wire_contract(DataType ty, SharedSlice<DataEndpoint> endpoints,
                                                    SharedStr sender, uint64_t timestamp, uint16_t nonce,
                                                    config::StandardSmallPayload payload,
                                                    std::optional<MessageElement> wire_shape,
                                                    std::optional<SharedSlice<uint64_t>> wire_target_senders) {
    if (endpoints.empty()) return Err(TelemetryError::EmptyEndpoints());
    MessageElement element = wire_shape ? *wire_shape : message_meta(ty).element;
    SEDS_TRY(validate_payload_against_element(element, payload.as_slice()));
    Packet p;
    p.ty_ = ty;
    p.sender_ = std::move(sender);
    p.endpoints_ = std::move(endpoints);
    p.timestamp_ = timestamp;
    p.nonce_ = nonce;
    p.time_epoch_ = 0;
    p.payload_ = std::move(payload);
    p.wire_shape_ = wire_shape;
    p.wire_target_senders_ = std::move(wire_target_senders);
    return p;
}

Result<Packet> Packet::make(DataType ty, std::span<const DataEndpoint> endpoints, std::string_view sender,
                            uint64_t timestamp, SharedSlice<uint8_t> payload) {
    return new_with_nonce(ty, endpoints, sender, timestamp, next_packet_nonce_for(timestamp), std::move(payload));
}

Result<Packet> Packet::new_local(DataType ty, SharedSlice<DataEndpoint> endpoints, SharedStr sender,
                                 uint64_t timestamp, config::StandardSmallPayload payload) {
    return new_with_owned_wire_contract(ty, std::move(endpoints), std::move(sender), timestamp,
                                        next_packet_nonce_for(timestamp), std::move(payload), std::nullopt,
                                        std::nullopt);
}

Result<Packet> Packet::new_with_nonce(DataType ty, std::span<const DataEndpoint> endpoints, std::string_view sender,
                                      uint64_t timestamp, uint16_t nonce, SharedSlice<uint8_t> payload) {
    return new_with_owned_wire_contract(ty, SharedSlice<DataEndpoint>::copy_from(endpoints), SharedStr(sender),
                                        timestamp, nonce, config::StandardSmallPayload::from_arc(std::move(payload)),
                                        std::nullopt, std::nullopt);
}

Result<Packet> Packet::from_prim_le_bytes(DataType ty, size_t width, size_t count, std::vector<uint8_t> bytes,
                                          std::span<const DataEndpoint> endpoints, uint64_t timestamp) {
    MessageDataType dt = get_data_type(ty);
    if (dt == MessageDataType::Bool || dt == MessageDataType::String || dt == MessageDataType::Binary) {
        return Err(TelemetryError::BadArg());
    }
    size_t element_size = data_type_size(dt);
    if (element_size != width) return Err(TelemetryError::TypeMismatch(element_size, width));
    size_t total_bytes = count * element_size;
    MessageElement element = message_meta(ty).element;
    if (element.is_static()) {
        size_t exact_bytes = element.count * element_size;
        if (total_bytes != exact_bytes) return Err(TelemetryError::SizeMismatch(exact_bytes, total_bytes));
    }
    std::string sender = config::runtime_device_identifier();
    return make(ty, endpoints, sender, timestamp, SharedSlice<uint8_t>::from_vector(std::move(bytes)));
}

Result<Packet> Packet::from_no_data(DataType ty, std::span<const DataEndpoint> endpoints, uint64_t timestamp) {
    MessageMeta meta = message_meta(ty);
    if (meta.element.is_static() && meta.element.count != 0) {
        return Err(TelemetryError::SizeMismatch(meta.element.count, 0));
    }
    std::string sender = config::runtime_device_identifier();
    return make(ty, endpoints, sender, timestamp, SharedSlice<uint8_t>());
}

Result<Packet> Packet::from_bool_slice(DataType ty, std::span<const bool> values,
                                       std::span<const DataEndpoint> endpoints, uint64_t timestamp) {
    if (get_data_type(ty) != MessageDataType::Bool) {
        return Err(TelemetryError::TypeMismatch(data_type_size(get_data_type(ty)), 1));
    }
    size_t total_bytes = values.size();
    MessageElement element = message_meta(ty).element;
    if (element.is_static() && total_bytes != element.count) {
        return Err(TelemetryError::SizeMismatch(element.count, total_bytes));
    }
    std::vector<uint8_t> bytes;
    bytes.reserve(total_bytes);
    for (bool b : values) bytes.push_back(b ? 1 : 0);
    std::string sender = config::runtime_device_identifier();
    return make(ty, endpoints, sender, timestamp, SharedSlice<uint8_t>::from_vector(std::move(bytes)));
}

Result<Packet> Packet::from_str_slice(DataType ty, std::string_view s, std::span<const DataEndpoint> endpoints,
                                      uint64_t timestamp) {
    if (get_data_type(ty) != MessageDataType::String) {
        return Err(TelemetryError::TypeMismatch(data_type_size(get_data_type(ty)), 1));
    }
    SharedSlice<uint8_t> bytes =
        SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size()));
    std::string sender = config::runtime_device_identifier();
    return make(ty, endpoints, sender, timestamp, std::move(bytes));
}

}  // namespace sedsnet::packet
