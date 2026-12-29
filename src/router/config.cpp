// Port of src/router/config.rs.
#include <cstdlib>
#include "platform.hpp"

#include "router.hpp"

namespace sedsnet::router {

RouterConfig RouterConfig::relay() {
    RouterConfig cfg = RouterConfig().with_sender("RELAY");
    cfg.role = routing_config::RoutingRole::Relay;
    return cfg;
}

SharedStr RouterConfig::configured_sender() const {
    if (sender_) return *sender_;
    return SharedStr(config::runtime_device_identifier());
}

RouterE2eEncryptionMode RouterConfig::default_e2e_encryption_mode() { return RouterE2eEncryptionMode::Preferred; }

RouterConfig RouterConfig::make(std::vector<EndpointHandler> handlers) {
    for (const EndpointHandler& handler : handlers) {
        // assert!: "reserved internal endpoint handlers must not be user-registered"
        if (endpoint_is_router_internal(handler.endpoint)) SEDSNET_PANIC("reserved internal endpoint handlers must not be user-registered");
    }
    RouterConfig cfg;
    cfg.role = routing_config::RoutingRole::Router;
    cfg.handlers_ = SharedSlice<EndpointHandler>::from_vector(std::move(handlers));
    cfg.reliable_enabled_ = true;
    cfg.sender_.reset();
    cfg.address_mode_ = AddressAssignmentMode::Dynamic();
    cfg.e2e_encryption_ = default_e2e_encryption_mode();
    cfg.e2e_key_id_ = 0;
    cfg.memory_ = config::RuntimeMemoryConfig::default_const();
    cfg.preferred_discovery_master.reset();
#if SEDSNET_FEATURE_TIMESYNC
    cfg.timesync_.reset();
#endif
    return cfg;
}

RouterConfig RouterConfig::with_reliable_enabled(bool enabled) const {
    RouterConfig cfg = *this;
    cfg.reliable_enabled_ = enabled;
    return cfg;
}

RouterConfig RouterConfig::with_sender(std::string_view sender) const {
    RouterConfig cfg = *this;
    cfg.sender_ = SharedStr(sender);
    return cfg;
}

RouterConfig RouterConfig::with_hostname(std::string_view hostname) const { return with_sender(hostname); }

RouterConfig RouterConfig::with_dynamic_address() const {
    RouterConfig cfg = *this;
    cfg.address_mode_ = AddressAssignmentMode::Dynamic();
    return cfg;
}

RouterConfig RouterConfig::with_requested_address(NodeAddress address) const {
    RouterConfig cfg = *this;
    cfg.address_mode_ = AddressAssignmentMode::Requested(address);
    return cfg;
}

RouterConfig RouterConfig::with_static_address(NodeAddress address) const {
    RouterConfig cfg = *this;
    cfg.address_mode_ = AddressAssignmentMode::Static(address);
    return cfg;
}

RouterConfig RouterConfig::on_address_change(ArcFn<Result<void>(AddressChange)> f) const {
    RouterConfig cfg = *this;
    std::vector<AddressChangeHandler> handlers = address_change_handlers_.to_vec();
    handlers.push_back(AddressChangeHandler{std::move(f)});
    cfg.address_change_handlers_ = SharedSlice<AddressChangeHandler>::from_vector(std::move(handlers));
    return cfg;
}

RouterConfig RouterConfig::with_e2e_encryption(RouterE2eEncryptionMode mode) const {
    RouterConfig cfg = *this;
    cfg.e2e_encryption_ = mode;
    return cfg;
}

RouterConfig RouterConfig::with_e2e_key_id(uint32_t key_id) const {
    RouterConfig cfg = *this;
    cfg.e2e_key_id_ = key_id;
    return cfg;
}

Result<RouterConfig> RouterConfig::with_memory_config(config::RuntimeMemoryConfig memory) const {
    SEDS_TRY(memory.validate());
    RouterConfig cfg = *this;
    cfg.memory_ = memory;
    return cfg;
}

RouterConfig RouterConfig::with_preferred_discovery_master(std::string_view hostname) const {
    RouterConfig cfg = *this;
    if (hostname.empty()) {
        cfg.preferred_discovery_master.reset();
    } else {
        cfg.preferred_discovery_master = SharedStr(hostname);
    }
    return cfg;
}

#if SEDSNET_FEATURE_TIMESYNC
RouterConfig RouterConfig::with_timesync(timesync::TimeSyncConfig cfg_in) const {
    RouterConfig cfg = *this;
    cfg.timesync_ = cfg_in;
    return cfg;
}
#endif

bool RouterConfig::is_local_endpoint(DataEndpoint ep) const {
    if (endpoint_is_router_internal(ep)) return false;
    for (const EndpointHandler& h : handlers_.span()) {
        if (h.endpoint == ep) return true;
    }
    return false;
}

ActiveRoutingConfig::ActiveRoutingConfig(RouterConfig cfg)
    : role(cfg.role), reliable_enabled_(cfg.reliable_enabled()) {
    if (routing_config::local_services(role)) local = std::make_unique<RouterConfig>(std::move(cfg));
}

std::span<const EndpointHandler> ActiveRoutingConfig::handlers() const {
    return local ? local->handlers() : std::span<const EndpointHandler>();
}

std::span<const AddressChangeHandler> ActiveRoutingConfig::address_change_handlers() const {
    return local ? local->address_change_handlers() : std::span<const AddressChangeHandler>();
}

bool ActiveRoutingConfig::is_local_endpoint(DataEndpoint ep) const { return local && local->is_local_endpoint(ep); }

bool ActiveRoutingConfig::reliable_enabled() const { return reliable_enabled_; }

RouterE2eEncryptionMode ActiveRoutingConfig::e2e_encryption() const {
    return local ? local->e2e_encryption() : RouterE2eEncryptionMode::Disabled;
}

uint32_t ActiveRoutingConfig::e2e_key_id() const { return local ? local->e2e_key_id() : 0; }

#if SEDSNET_FEATURE_TIMESYNC
std::optional<timesync::TimeSyncConfig> ActiveRoutingConfig::timesync_config() const {
    return local ? local->timesync_config() : std::nullopt;
}
#endif

}  // namespace sedsnet::router
