// Port of src/c_api/util.rs: conversions between C packet views and owned
// packets, and C string buffer writing.
#include "../c_api.hpp"

#include <algorithm>
#include <cstring>

namespace sedsnet::c_api {

namespace {
alignas(16) const unsigned char EMPTY_SENTINEL[16] = {};
}  // namespace

const void* empty_sentinel() { return EMPTY_SENTINEL; }

std::optional<std::string_view> utf8_arg(const char* ptr, size_t len) {
    if (len == 0) return std::string_view();
    auto bytes = byte_span(ptr, len);
    if (!packet::detail::utf8_valid(bytes)) return std::nullopt;
    return std::string_view(ptr, len);
}

std::optional<Packet> view_to_packet(const SedsPacketView& view) {
    // Map type
    auto ty = DataType::try_from_u32(view.ty);
    if (!ty) return std::nullopt;

    // Upstream builds the slices with `slice::from_raw_parts`, which requires
    // a non-null pointer; a NULL array with a nonzero length is rejected here
    // instead of being dereferenced.
    if (view.endpoints == nullptr && view.num_endpoints != 0) return std::nullopt;

    // Endpoints (u32 -> DataEndpoint)
    std::vector<DataEndpoint> eps;
    eps.reserve(view.num_endpoints);
    for (size_t i = 0; i < view.num_endpoints; ++i) {
        auto ep = DataEndpoint::try_from_u32(view.endpoints[i]);
        if (!ep) return std::nullopt;
        eps.push_back(*ep);
    }

    // Sender
    std::string_view sender;
    if (view.sender != nullptr && view.sender_len != 0) {
        auto s = utf8_arg(view.sender, view.sender_len);
        if (!s) return std::nullopt;
        sender = *s;
    }

    // Payload bytes
    if (view.payload == nullptr && view.payload_len != 0) return std::nullopt;
    auto bytes = byte_span(view.payload, view.payload_len);

    // Keep the C view honest
    if (view.data_size != view.payload_len) return std::nullopt;

    auto payload = SharedSlice<uint8_t>::copy_from(bytes);

    // A nonzero epoch on a view passed in is stated (a stamp taken in that
    // epoch); 0 leaves it to the router, which fills in its current epoch.
    auto pkt = Packet::make(*ty, eps, sender, view.timestamp, std::move(payload));
    if (pkt.is_err()) return std::nullopt;
    if (view.time_epoch != 0) return std::move(pkt).value().with_time_epoch(view.time_epoch);
    return std::move(pkt).value();
}

int32_t write_str_to_buf(std::string_view s, char* buf, size_t buf_len) {
    if (buf == nullptr && buf_len != 0) return status_from_err(TelemetryError::BadArg());
    const size_t needed = s.size() + 1;  // include NUL

    // Query mode: tell caller required buffer size (including NUL)
    if (buf == nullptr || buf_len == 0) return static_cast<int32_t>(needed);

    const size_t ncopy = std::min(s.size(), buf_len - 1);
    if (ncopy > 0) std::memcpy(buf, s.data(), ncopy);
    buf[ncopy] = 0;

    // If too small, return required size (not success)
    if (buf_len < needed) return static_cast<int32_t>(needed);

    return status_from_result_code(SedsResultCode::SedsOk);
}

}  // namespace sedsnet::c_api
