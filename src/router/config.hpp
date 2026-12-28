// Port of src/router/config.rs: router configuration (`RouterConfig`) and the
// participating-role view the router keeps (`ActiveRoutingConfig`). Bodies
// are in router/config.cpp.
//
// Rust's by-value builders (`fn with_x(mut self, ..) -> Self`) are `const`
// members returning the modified copy.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "../config.hpp"
#include "router/common.hpp"
#include "router/handlers.hpp"
#include "router/p2p_types.hpp"
#if SEDSNET_FEATURE_TIMESYNC
#include "timesync.hpp"
#endif

namespace sedsnet::router {

/// `RouterConfig` (`#[derive(Clone)]`). The default member values are
/// `impl Default for RouterConfig` (the same as `RouterConfig::new([])`).
class RouterConfig {
public:
    RouterConfig() = default;

    /// `relay` (`pub(crate)`): the forwarding-only preset, sender "RELAY".
    static RouterConfig relay();
    /// `configured_sender` (`pub(crate)`): the sender override, else the
    /// runtime device identifier.
    SharedStr configured_sender() const;
    /// Default router E2E mode (`default_e2e_encryption_mode`): routers prefer
    /// encrypted payloads automatically for data types that request it.
    static RouterE2eEncryptionMode default_e2e_encryption_mode();
    /// `RouterConfig::new`: aborts (upstream panics) when a handler names a
    /// reserved router-internal endpoint.
    static RouterConfig make(std::vector<EndpointHandler> handlers);
    /// Enable or disable reliable delivery for this router instance.
    RouterConfig with_reliable_enabled(bool enabled) const;
    /// Override the sender identifier for this router instance.
    RouterConfig with_sender(std::string_view sender) const;
    /// Alias for `with_sender`; discovery uses this name for P2P service resolution.
    RouterConfig with_hostname(std::string_view hostname) const;
    /// Request a dynamic address assigned by the discovered network authority.
    RouterConfig with_dynamic_address() const;
    /// Request a preferred address. It is kept when unique and reassigned on conflict.
    RouterConfig with_requested_address(NodeAddress address) const;
    /// Require a static address. If two static nodes conflict, the oldest keeps it.
    RouterConfig with_static_address(NodeAddress address) const;
    /// Register a callback for local address or hostname changes after conflict resolution.
    RouterConfig on_address_change(ArcFn<Result<void>(AddressChange)> f) const;
    /// Configure this router's end-to-end cryptography policy.
    RouterConfig with_e2e_encryption(RouterE2eEncryptionMode mode) const;
    /// Configure the application-defined key id used for E2E encrypted payloads.
    RouterConfig with_e2e_key_id(uint32_t key_id) const;
    /// Override per-router queue and dedupe memory limits.
    Result<RouterConfig> with_memory_config(config::RuntimeMemoryConfig memory) const;
    /// Prefer a named router as discovery master whenever it is visible (an
    /// empty name clears the preference).
    RouterConfig with_preferred_discovery_master(std::string_view hostname) const;
#if SEDSNET_FEATURE_TIMESYNC
    /// Enables and configures built-in time synchronization for this router.
    RouterConfig with_timesync(timesync::TimeSyncConfig cfg) const;
#endif
    /// Check if the specified endpoint is local to this router (private
    /// upstream).
    bool is_local_endpoint(DataEndpoint ep) const;
    bool reliable_enabled() const { return reliable_enabled_; }
    AddressAssignmentMode address_mode() const { return address_mode_; }
    RouterE2eEncryptionMode e2e_encryption() const { return e2e_encryption_; }
    uint32_t e2e_key_id() const { return e2e_key_id_; }
#if SEDSNET_FEATURE_TIMESYNC
    std::optional<timesync::TimeSyncConfig> timesync_config() const { return timesync_; }
#endif
    config::RuntimeMemoryConfig memory_config() const { return memory_; }

    /// `pub(super) role`.
    routing_config::RoutingRole role = routing_config::RoutingRole::Router;
    /// `pub(super) preferred_discovery_master`.
    std::optional<SharedStr> preferred_discovery_master;

    /// `handlers` (read by `ActiveRoutingConfig::handlers`).
    std::span<const EndpointHandler> handlers() const { return handlers_.span(); }
    /// `address_change_handlers`.
    std::span<const AddressChangeHandler> address_change_handlers() const { return address_change_handlers_.span(); }

private:
    /// Handlers for local endpoints.
    SharedSlice<EndpointHandler> handlers_;
    /// Whether to enable reliable ordering/ACKs for reliable data types.
    bool reliable_enabled_ = true;
    /// Optional per-router sender override.
    std::optional<SharedStr> sender_;
    /// Address assignment policy used for P2P routing.
    AddressAssignmentMode address_mode_ = AddressAssignmentMode::Dynamic();
    /// Callbacks invoked when conflict resolution changes this router's identity.
    SharedSlice<AddressChangeHandler> address_change_handlers_;
    /// End-to-end cryptography behavior for user data.
    RouterE2eEncryptionMode e2e_encryption_ = RouterE2eEncryptionMode::Preferred;
    /// Application-defined key id passed to the cryptography provider.
    uint32_t e2e_key_id_ = 0;
    config::RuntimeMemoryConfig memory_ = config::RuntimeMemoryConfig::default_const();
#if SEDSNET_FEATURE_TIMESYNC
    std::optional<timesync::TimeSyncConfig> timesync_;
#endif
};

/// Retain application configuration only for a participating router
/// (`ActiveRoutingConfig`): a forwarding-only core keeps no dormant handler,
/// address-assignment, encryption-origin or local-clock configuration.
struct ActiveRoutingConfig {
    routing_config::RoutingRole role = routing_config::RoutingRole::Router;
    bool reliable_enabled_ = true;  // private `reliable_enabled`
    std::unique_ptr<RouterConfig> local;

    // ---- router/config.rs ----
    /// `ActiveRoutingConfig::new`.
    explicit ActiveRoutingConfig(RouterConfig cfg);
    std::span<const EndpointHandler> handlers() const;
    std::span<const AddressChangeHandler> address_change_handlers() const;
    bool is_local_endpoint(DataEndpoint ep) const;
    bool reliable_enabled() const;
    RouterE2eEncryptionMode e2e_encryption() const;
    uint32_t e2e_key_id() const;
#if SEDSNET_FEATURE_TIMESYNC
    std::optional<timesync::TimeSyncConfig> timesync_config() const;
#endif
};

}  // namespace sedsnet::router
