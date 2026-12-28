// Port of src/packet/decode.rs: typed little-endian payload decoding.
#include "packet.hpp"

namespace sedsnet::packet {

Result<void> Packet::ensure_kind(MessageDataType expected) const {
    MessageDataType dt = effective_data_type();
    if (dt != expected) return Err(TelemetryError::TypeMismatch(data_type_size(expected), data_type_size(dt)));
    return Ok();
}

template <class T>
Result<std::vector<T>> Packet::as_le_values(MessageDataType expected_kind) const {
    SEDS_TRY(ensure_kind(expected_kind));
    std::span<const uint8_t> bytes = payload();
    constexpr size_t width = le_width_v<T>;
    if (bytes.size() % width != 0) {
        return Err(TelemetryError::SizeMismatch((bytes.size() / width) * width, bytes.size()));
    }
    std::vector<T> out;
    out.reserve(bytes.size() / width);
    for (size_t off = 0; off + width <= bytes.size(); off += width) out.push_back(read_le<T>(bytes.data() + off));
    return out;
}

Result<std::vector<float>> Packet::data_as_f32() const { return as_le_values<float>(MessageDataType::Float32); }
Result<std::vector<double>> Packet::data_as_f64() const { return as_le_values<double>(MessageDataType::Float64); }
Result<std::vector<uint8_t>> Packet::data_as_u8() const { return as_le_values<uint8_t>(MessageDataType::UInt8); }
Result<std::vector<uint16_t>> Packet::data_as_u16() const { return as_le_values<uint16_t>(MessageDataType::UInt16); }
Result<std::vector<uint32_t>> Packet::data_as_u32() const { return as_le_values<uint32_t>(MessageDataType::UInt32); }
Result<std::vector<uint64_t>> Packet::data_as_u64() const { return as_le_values<uint64_t>(MessageDataType::UInt64); }
Result<std::vector<u128>> Packet::data_as_u128() const { return as_le_values<u128>(MessageDataType::UInt128); }
Result<std::vector<int8_t>> Packet::data_as_i8() const { return as_le_values<int8_t>(MessageDataType::Int8); }
Result<std::vector<int16_t>> Packet::data_as_i16() const { return as_le_values<int16_t>(MessageDataType::Int16); }
Result<std::vector<int32_t>> Packet::data_as_i32() const { return as_le_values<int32_t>(MessageDataType::Int32); }
Result<std::vector<int64_t>> Packet::data_as_i64() const { return as_le_values<int64_t>(MessageDataType::Int64); }
Result<std::vector<i128>> Packet::data_as_i128() const { return as_le_values<i128>(MessageDataType::Int128); }

Result<std::vector<bool>> Packet::data_as_bool() const {
    SEDS_TRY(ensure_kind(MessageDataType::Bool));
    std::vector<bool> out;
    for (uint8_t b : payload()) out.push_back(b != 0);
    return out;
}

Result<std::string> Packet::data_as_string() const {
    SEDS_TRY(ensure_kind(MessageDataType::String));
    std::span<const uint8_t> bytes = payload();
    size_t end = bytes.size();
    while (end > 0 && bytes[end - 1] == 0) --end;
    if (end == 0) return std::string();
    if (!detail::utf8_valid(bytes.first(end))) return Err(TelemetryError::InvalidUtf8());
    return std::string(reinterpret_cast<const char*>(bytes.data()), end);
}

Result<std::vector<uint8_t>> Packet::data_as_binary() const {
    SEDS_TRY(ensure_kind(MessageDataType::Binary));
    std::span<const uint8_t> bytes = payload();
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

}  // namespace sedsnet::packet
