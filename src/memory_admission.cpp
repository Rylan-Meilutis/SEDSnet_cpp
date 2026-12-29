// Port of src/memory_admission.rs.
#include "memory_admission.hpp"
#include "platform.hpp"

#include <atomic>

#include "config.hpp"
#include "sedsnet.h"
#include "wire_format.hpp"

namespace sedsnet::memory_admission {

namespace {

std::atomic<MemoryAdmissionProbeV2> PROBE_V2{nullptr};
std::atomic<MemoryAdmissionProbe> PROBE{nullptr};
std::atomic<size_t> REJECTED{0};

using config::tuning_detail::saturating_add;
using config::tuning_detail::saturating_mul;

Result<void> check_work(size_t additional_bytes, size_t largest_allocation, uint32_t work) {
    bool allowed;
    MemoryAdmissionProbeV2 extended = PROBE_V2.load(std::memory_order_acquire);
    if (extended != nullptr) {
        allowed = extended(additional_bytes, largest_allocation, work);
    } else {
        MemoryAdmissionProbe probe = PROBE.load(std::memory_order_acquire);
        if (probe == nullptr) return Ok();
        allowed = probe(additional_bytes, largest_allocation);
    }
    if (allowed) return Ok();
    REJECTED.fetch_add(1, std::memory_order_relaxed);
    return Err(TelemetryError::Io("memory pressure"));
}

Result<void> check_frame_kind(size_t len, bool ack, uint32_t work) {
    if (ack && len <= 128) return check(512, saturating_add(len, 32));
    return check_work(saturating_add(saturating_mul(len, 3), 2048), saturating_add(len, 32), work);
}

bool small_u8_shape(const MessageElement& e) {
    return e.is_static() && e.count <= 16 && e.data_type() == MessageDataType::UInt8;
}

}  // namespace

void set_probe(MemoryAdmissionProbe probe) {
    PROBE_V2.store(nullptr, std::memory_order_release);
    PROBE.store(probe, std::memory_order_release);
}

void set_probe_v2(MemoryAdmissionProbeV2 probe) {
    PROBE.store(nullptr, std::memory_order_release);
    PROBE_V2.store(probe, std::memory_order_release);
}

bool supports_work_kinds() { return PROBE_V2.load(std::memory_order_relaxed) != nullptr; }

bool has_probe() { return supports_work_kinds() || PROBE.load(std::memory_order_relaxed) != nullptr; }

size_t rejected_operations() { return REJECTED.load(std::memory_order_relaxed); }

Result<void> check(size_t additional_bytes, size_t largest_allocation) {
    return check_work(additional_bytes, largest_allocation, WORK_GENERAL);
}

Result<void> check_cached_transit(size_t len) {
    MemoryAdmissionProbeV2 probe = PROBE_V2.load(std::memory_order_acquire);
    if (probe == nullptr) return check_frame(len, false);
    if (probe(saturating_add(1024, saturating_mul(len, 2)), 256, WORK_CACHED_TRANSIT)) return Ok();
    REJECTED.fetch_add(1, std::memory_order_relaxed);
    return Err(TelemetryError::Io("memory pressure"));
}

Result<void> check_receive(std::span<const uint8_t> bytes) { return check_receive_with_role(bytes, false); }

Result<void> check_receive_with_role(std::span<const uint8_t> bytes, bool managed) {
    if (!has_probe()) return Ok();
    auto frame_r = wire_format::peek_routing_frame_info_unchecked(bytes);
    std::optional<wire_format::RoutingFrameInfo> frame;
    if (frame_r.is_ok()) frame = std::move(frame_r).value();
    bool ack = frame && (frame->ack_only() || frame->envelope.ty == DataType::RELIABLE_ACK ||
                         frame->envelope.ty == DataType::RELIABLE_PARTIAL_ACK ||
                         frame->envelope.ty == DataType::DISCOVERY_ANNOUNCE);
    if (!ack && supports_work_kinds() && bytes.size() <= 128 && !bytes.empty() && (bytes[0] & 0x11) == 0 && frame) {
        EndpointList eps = frame->envelope.endpoints();
        bool discovery_only = eps.size() == 1 && eps[0] == DataEndpoint::DISCOVERY;
        size_t owners = frame->envelope.target_sender_count();
        if (protected_discovery_request_shape(frame->envelope.ty, frame->empty_payload, discovery_only, owners,
                                              frame->envelope.wire_shape) ||
            protected_control_shape(frame->envelope.ty, eps.size(), owners, frame->envelope.wire_shape,
                                    frame->reliable.has_value(), managed)) {
            return check_frame_kind(bytes.size(), false, WORK_SMALL_PROTECTED);
        }
    }
    return check_frame(bytes.size(), ack);
}

bool protected_discovery_request_shape(DataType ty, bool empty, bool discovery_only, size_t owners,
                                       std::optional<MessageElement> shape) {
    return empty && discovery_only && owners == 0 &&
           (ty == DataType::DISCOVERY_TOPOLOGY_REQUEST || ty == DataType::DISCOVERY_SCHEMA_REQUEST) &&
           (!shape || *shape == message_meta(ty).element);
}

bool protected_control_shape(DataType ty, size_t endpoints, size_t owners, std::optional<MessageElement> shape,
                             bool reliable, bool managed) {
    if (endpoints > 3 || owners > 3 || (!reliable && owners == 0)) return false;
    auto meta = config::try_get_message_meta(ty);
    if (!meta) return false;
    return (meta->priority >= 200 || managed || owners != 0) && small_u8_shape(meta->element) &&
           (!shape || small_u8_shape(*shape));
}

Result<void> check_small_protected_decode(size_t len) { return check_frame_kind(len, false, WORK_SMALL_PROTECTED); }

Result<void> check_compact_reconstruction(size_t len, bool ack) {
    if (supports_work_kinds() && !ack && len <= 192) {
        return check(saturating_add(512, saturating_mul(len, 2)), saturating_add(len, 32));
    }
    return check_frame(len, ack);
}

Result<void> check_retained_fragment(std::span<const uint8_t> bytes, std::optional<size_t> retained) {
    if (supports_work_kinds() && bytes.size() <= 192 && retained && *retained < 64) {
        return check(saturating_add(1280, bytes.size()), 1024);
    }
    return check_receive(bytes);
}

Result<void> check_frame(size_t len, bool ack) { return check_frame_kind(len, ack, WORK_GENERAL); }

}  // namespace sedsnet::memory_admission

extern "C" SEDSNET_EXPORT void seds_set_memory_admission_probe(SedsMemoryAdmissionProbe probe) {
    sedsnet::memory_admission::set_probe(probe);
}
extern "C" SEDSNET_EXPORT void seds_set_memory_admission_probe_v2(SedsMemoryAdmissionProbeV2 probe) {
    sedsnet::memory_admission::set_probe_v2(probe);
}
extern "C" SEDSNET_EXPORT size_t seds_memory_admission_rejected(void) { return sedsnet::memory_admission::rejected_operations(); }
