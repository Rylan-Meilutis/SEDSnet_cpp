// Port of src/c_api/packet.rs: packet payload accessors, packing and
// unpacking.
#include "../c_api.hpp"
#include "platform.hpp"

#include <cstring>
#include <new>

#include "../wire_format.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

/// `impl_seds_pkt_get_typed_from_packet!`.
template <class T, class Decode>
int32_t get_typed_from_packet(const SedsPacketView* pkt, T* out, size_t out_elems, Decode decode) {
    if (pkt == nullptr) return status_from_err(TelemetryError::BadArg());
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return status_from_err(TelemetryError::BadArg());
    auto vals = decode(*tpkt);
    if (vals.is_err()) return status_from_err(vals.error());
    const auto& v = vals.value();
    const size_t needed = v.size();
    if (needed == 0) return 0;
    if (out == nullptr || out_elems == 0 || out_elems < needed) return static_cast<int32_t>(needed);
    for (size_t i = 0; i < needed; ++i) out[i] = v[i];
    return static_cast<int32_t>(needed);
}

/// `extract_typed_into` / `vectorize_data`: native reads of `count`
/// elements (unaligned), copied out.
template <class T>
bool extract_typed_into(const SedsPacketView& view, size_t elem_size, size_t count, void* out) {
    if (view.payload == nullptr) return false;     // NullBasePtr
    if (elem_size != sizeof(T)) return false;      // ElemSizeMismatch
    if (count == 0) return false;                  // ZeroCount
    if (count > SIZE_MAX / elem_size) return false;  // Overflow
    std::memcpy(out, view.payload, count * sizeof(T));
    return true;
}

SedsPacketView make_view(uint32_t ty, size_t data_size, std::string_view sender, const std::vector<uint32_t>& eps,
                         uint64_t timestamp, std::span<const uint8_t> payload, const uint8_t* payload_ptr,
                         uint16_t time_epoch) {
    SedsPacketView view{};
    view.ty = ty;
    view.data_size = data_size;
    view.sender = nonnull(sender.data());
    view.sender_len = sender.size();
    view.endpoints = nonnull(eps.data());
    view.num_endpoints = eps.size();
    view.timestamp = timestamp;
    view.payload = payload_ptr;
    view.payload_len = payload.size();
    view.time_epoch = time_epoch;
    return view;
}

}  // namespace

extern "C" SEDSNET_EXPORT const void* seds_pkt_bytes_ptr(const SedsPacketView* pkt, size_t* out_len) {
    if (pkt == nullptr) return nullptr;
    if (out_len != nullptr) *out_len = pkt->payload_len;
    return pkt->payload;
}

extern "C" SEDSNET_EXPORT const void* seds_pkt_data_ptr(const SedsPacketView* pkt, size_t elem_size, size_t* out_count) {
    if (pkt == nullptr || !width_is_valid(elem_size)) return nullptr;
    if (elem_size == 0 || pkt->payload_len % elem_size != 0) {
        if (out_count != nullptr) *out_count = 0;
        return nullptr;
    }
    const size_t count = pkt->payload_len / elem_size;
    if (out_count != nullptr) *out_count = count;
    return pkt->payload;
}

#define SEDS_IMPL_PKT_GET(fname, method, T)                                                         \
    extern "C" SEDSNET_EXPORT int32_t fname(const SedsPacketView* pkt, T* out, size_t out_elems) {                \
        return get_typed_from_packet<T>(pkt, out, out_elems, [](const Packet& p) { return p.method(); }); \
    }

SEDS_IMPL_PKT_GET(seds_pkt_get_f32, data_as_f32, float)
SEDS_IMPL_PKT_GET(seds_pkt_get_f64, data_as_f64, double)
SEDS_IMPL_PKT_GET(seds_pkt_get_u8, data_as_u8, uint8_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_u16, data_as_u16, uint16_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_u32, data_as_u32, uint32_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_u64, data_as_u64, uint64_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_i8, data_as_i8, int8_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_i16, data_as_i16, int16_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_i32, data_as_i32, int32_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_i64, data_as_i64, int64_t)
SEDS_IMPL_PKT_GET(seds_pkt_get_bool, data_as_bool, bool)

#undef SEDS_IMPL_PKT_GET

extern "C" SEDSNET_EXPORT int32_t seds_pkt_get_string(const SedsPacketView* pkt, char* buf, size_t buf_len) {
    if (pkt == nullptr) return status_from_err(TelemetryError::BadArg());
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return status_from_err(TelemetryError::BadArg());
    auto s = tpkt->data_as_string();
    if (s.is_err()) return status_from_err(s.error());
    return write_str_to_buf(s.value(), buf, buf_len);
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_get_string_len(const SedsPacketView* pkt) {
    if (pkt == nullptr) return status_from_err(TelemetryError::BadArg());
    auto tpkt = view_to_packet(*pkt);
    if (!tpkt) return status_from_err(TelemetryError::BadArg());
    auto s = tpkt->data_as_string();
    if (s.is_err()) return status_from_err(s.error());
    return static_cast<int32_t>(s.value().size() + 1);
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_copy_bytes(const SedsPacketView* pkt, void* dst, size_t dst_len) {
    if (pkt == nullptr) return status_from_err(TelemetryError::BadArg());
    const size_t needed = pkt->payload_len;
    if (needed == 0) return 0;
    if (pkt->payload == nullptr) return status_from_err(TelemetryError::BadArg());
    if (dst == nullptr || dst_len < needed) return static_cast<int32_t>(needed);
    std::memcpy(dst, pkt->payload, needed);
    return static_cast<int32_t>(needed);
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_copy_data(const SedsPacketView* pkt, size_t elem_size, void* dst, size_t dst_elems) {
    if (pkt == nullptr || !width_is_valid(elem_size)) return status_from_err(TelemetryError::BadArg());
    if (elem_size == 0 || pkt->payload_len % elem_size != 0) return status_from_err(TelemetryError::BadArg());
    const size_t count = pkt->payload_len / elem_size;
    if (count == 0) return 0;
    if (dst == nullptr || dst_elems == 0 || dst_elems < count) return static_cast<int32_t>(count);
    if (pkt->payload == nullptr) return status_from_err(TelemetryError::BadArg());
    if (count > SIZE_MAX / elem_size) return status_from_err(TelemetryError::BadArg());
    std::memcpy(dst, pkt->payload, count * elem_size);
    return static_cast<int32_t>(count);
}

extern "C" SEDSNET_EXPORT SedsResult seds_pkt_get_typed(const SedsPacketView* pkt, void* out, size_t count, size_t elem_size,
                                         SedsElemKind elem_kind) {
    if (pkt == nullptr || !width_is_valid(elem_size)) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const SedsPacketView& view = *pkt;
    if (view.payload_len == 0) return as_seds_result(0);
    if (view.payload == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    if (elem_size == 0 || view.payload_len % elem_size != 0) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    const size_t needed = view.payload_len / elem_size;
    if (out == nullptr || count == 0 || count < needed) return as_seds_result(static_cast<int32_t>(needed));

    bool ok = false;
    const uint32_t kind = static_cast<uint32_t>(elem_kind);
    if (kind == SEDS_EK_UNSIGNED) {
        switch (elem_size) {
            case 1: ok = extract_typed_into<uint8_t>(view, elem_size, needed, out); break;
            case 2: ok = extract_typed_into<uint16_t>(view, elem_size, needed, out); break;
            case 4: ok = extract_typed_into<uint32_t>(view, elem_size, needed, out); break;
            case 8: ok = extract_typed_into<uint64_t>(view, elem_size, needed, out); break;
            case 16: ok = extract_typed_into<u128>(view, elem_size, needed, out); break;
            default: break;
        }
    } else if (kind == SEDS_EK_SIGNED) {
        switch (elem_size) {
            case 1: ok = extract_typed_into<int8_t>(view, elem_size, needed, out); break;
            case 2: ok = extract_typed_into<int16_t>(view, elem_size, needed, out); break;
            case 4: ok = extract_typed_into<int32_t>(view, elem_size, needed, out); break;
            case 8: ok = extract_typed_into<int64_t>(view, elem_size, needed, out); break;
            case 16: ok = extract_typed_into<i128>(view, elem_size, needed, out); break;
            default: break;
        }
    } else if (kind == SEDS_EK_FLOAT) {
        switch (elem_size) {
            case 4: ok = extract_typed_into<float>(view, elem_size, needed, out); break;
            case 8: ok = extract_typed_into<double>(view, elem_size, needed, out); break;
            default: break;
        }
    }
    if (!ok) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(static_cast<int32_t>(needed));
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_pack_len(const SedsPacketView* view) {
    if (view == nullptr) return status_from_err(TelemetryError::BadArg());
    auto pkt = view_to_packet(*view);
    if (!pkt) return status_from_err(TelemetryError::BadArg());
    if (auto v = pkt->validate(); v.is_err()) return status_from_err(v.error());
    return static_cast<int32_t>(wire_format::packet_wire_size(*pkt));
}

extern "C" SEDSNET_EXPORT int32_t seds_pkt_pack(const SedsPacketView* view, uint8_t* out, size_t out_len) {
    if (view == nullptr) return status_from_err(TelemetryError::BadArg());
    auto pkt = view_to_packet(*view);
    if (!pkt) return status_from_err(TelemetryError::BadArg());
    if (auto v = pkt->validate(); v.is_err()) return status_from_err(v.error());
    const auto bytes = wire_format::pack_packet(*pkt);
    const size_t needed = bytes.size();
    if (out == nullptr || out_len == 0 || out_len < needed) return static_cast<int32_t>(needed);
    std::memcpy(out, bytes.data(), needed);
    return static_cast<int32_t>(needed);
}

extern "C" SEDSNET_EXPORT SedsOwnedPacket* seds_pkt_unpack_owned(const uint8_t* bytes, size_t len) {
    if (len > 0 && bytes == nullptr) return nullptr;
    auto tpkt = wire_format::unpack_packet(byte_span(bytes, len));
    if (tpkt.is_err()) return nullptr;
    if (tpkt->validate().is_err()) return nullptr;
    std::vector<uint32_t> endpoints_u32;
    for (const DataEndpoint e : tpkt->endpoints()) endpoints_u32.push_back(e.as_u32());
    return new (std::nothrow) SedsOwnedPacket{std::move(tpkt).value(), std::move(endpoints_u32)};
}

extern "C" SEDSNET_EXPORT void seds_owned_pkt_free(SedsOwnedPacket* p) { delete p; }

extern "C" SEDSNET_EXPORT SedsResult seds_owned_pkt_view(const SedsOwnedPacket* pkt, SedsPacketView* out_view) {
    if (pkt == nullptr || out_view == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    const Packet& inner = pkt->inner;
    const auto payload = inner.payload();
    *out_view = make_view(inner.data_type().as_u32(), inner.data_size(), inner.sender(), pkt->endpoints_u32,
                          inner.timestamp(), payload, nonnull(payload.data()), inner.time_epoch());
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_pkt_validate_packed(const uint8_t* bytes, size_t len) {
    if (len > 0 && bytes == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    auto p = wire_format::unpack_packet(byte_span(bytes, len));
    if (p.is_err()) return as_seds_result(status_from_err(TelemetryError::Unpack("bad packet")));
    return as_seds_result(ok_or_status(p->validate()));
}

extern "C" SEDSNET_EXPORT SedsOwnedHeader* seds_pkt_unpack_header_owned(const uint8_t* bytes, size_t len) {
    if (len > 0 && bytes == nullptr) return nullptr;
    auto env = wire_format::peek_envelope(byte_span(bytes, len));
    if (env.is_err()) return nullptr;
    std::vector<uint32_t> endpoints_u32;
    for (const DataEndpoint e : env->endpoints) endpoints_u32.push_back(e.as_u32());
    auto* owned = new (std::nothrow) SedsOwnedHeader;
    if (owned == nullptr) return nullptr;
    owned->ty = env->ty.as_u32();
    owned->sender = env->sender;
    owned->endpoints_u32 = std::move(endpoints_u32);
    owned->timestamp = env->timestamp_ms;
    owned->time_epoch = env->time_epoch;
    return owned;
}

extern "C" SEDSNET_EXPORT void seds_owned_header_free(SedsOwnedHeader* h) { delete h; }

extern "C" SEDSNET_EXPORT SedsResult seds_owned_header_view(const SedsOwnedHeader* h, SedsPacketView* out_view) {
    if (h == nullptr || out_view == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    *out_view = make_view(h->ty, 0, h->sender.view(), h->endpoints_u32, h->timestamp, {}, nullptr, h->time_epoch);
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}
