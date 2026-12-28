// Port of the non-test code of src/router.rs: the free helpers and the
// `Router` destructor. Every other `impl Router` method lives in the
// src/router/<file>.cpp named by its declaration group in router.hpp.
#include "router.hpp"

#include "config.hpp"

namespace sedsnet::router {

Router::~Router() = default;

bool discovery_is_hop_local_advertisement(DataType ty, bool transparent) {
    return ty == DataType::DISCOVERY_ANNOUNCE || ty == DataType::DISCOVERY_TIMESYNC_SOURCES ||
           ty == DataType::DISCOVERY_TOPOLOGY || ty == DataType::DISCOVERY_LINK_CAPABILITIES ||
           (ty == DataType::DISCOVERY_ADDRESS && !transparent);
}

bool has_nonlocal_endpoint(std::span<const DataEndpoint> eps, const ActiveRoutingConfig& cfg) {
    for (DataEndpoint ep : eps) {
        if (!cfg.is_local_endpoint(ep)) return true;
    }
    return false;
}

bool force_remote_for_type(DataType ty) {
    if (ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK ||
        ty == DataType::RELIABLE_PACKET_REQUEST || ty == DataType::P2P_MESSAGE) {
        return true;
    }
#if SEDSNET_FEATURE_TIMESYNC
    return ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
           ty == DataType::TIME_SYNC_RESPONSE;
#else
    return false;
#endif
}

bool is_internal_control_type(DataType ty) {
    if (ty == DataType::RELIABLE_ACK || ty == DataType::RELIABLE_PARTIAL_ACK ||
        ty == DataType::RELIABLE_PACKET_REQUEST || ty == DataType::P2P_MESSAGE) {
        return true;
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (ty == DataType::TIME_SYNC_ANNOUNCE || ty == DataType::TIME_SYNC_REQUEST ||
        ty == DataType::TIME_SYNC_RESPONSE) {
        return true;
    }
#endif
    return discovery::is_discovery_type(ty);
}

Result<void> with_retries(const Router& self, DataEndpoint dest, const RouterItem& data, const Packet* pkt_for_ctx,
                          const wire_format::TelemetryEnvelope* env_for_ctx, bool called_from_queue,
                          DynFnMut<Result<void>()> run) {
    auto outcome = self.retry_with_attempts(config::runtime_max_handler_retries(), run);
    if (outcome.is_ok()) {
        const size_t attempts = outcome.value();
        if (attempts > 1) {
            auto st = self.state.lock();
            st->total_handler_retries = sat_add_u64(st->total_handler_retries, static_cast<uint64_t>(attempts - 1));
        }
        return Ok();
    }
    auto [e, attempts] = std::move(outcome).error();
    {
        auto st = self.state.lock();
        st->total_handler_failures = sat_add_u64(st->total_handler_failures, 1);
        st->total_handler_retries = sat_add_u64(st->total_handler_retries, static_cast<uint64_t>(attempts));
    }

    // If handler fails, remove from dedupe so it can be retried later if resent.
    self.remove_pkt_id(data);

    // Emit error packet (to local endpoints).
    if (pkt_for_ctx != nullptr) {
        (void)self.handle_callback_error(*pkt_for_ctx, dest, e, called_from_queue);
    } else if (env_for_ctx != nullptr) {
        (void)self.handle_callback_error_from_env(*env_for_ctx, dest, e, called_from_queue);
    }

    return Err(TelemetryError::HandlerError("local handler failed"));
}

}  // namespace sedsnet::router
