// Port of src/router/construct.rs: router construction.
//
// `Router::new_with_clock` is the `Router` constructor (the C++ router is
// immovable, so it is built in place); `RouterInner`'s constructor builds
// the three bounded queues exactly as construct.rs does. The order of the
// clock reads (birth, last seen, origin epoch) is upstream's.
#include "small_map.hpp"
#include "router.hpp"

namespace sedsnet::router {

RouterInner::RouterInner(const config::RuntimeMemoryConfig& mem)
    : memory(mem),
      received_queue(BoundedDeque<RouterRxItem>::make(mem.max_queue_budget, mem.starting_queue_size,
                                                      mem.queue_grow_step)),
      transmit_queue(BoundedDeque<TxQueued>::make(mem.max_queue_budget, mem.starting_queue_size,
                                                  mem.queue_grow_step)),
      recent_rx(BoundedDeque<uint64_t>::make(mem.recent_rx_queue_bytes(), mem.recent_rx_queue_bytes(),
                                             mem.queue_grow_step)) {}

#if SEDSNET_FEATURE_STD
std::shared_ptr<Router> Router::make(RouterConfig cfg) {
    return std::make_shared<Router>(std::move(cfg), std::make_unique<StdMonotonicClock>());
}
#endif

std::shared_ptr<Router> Router::new_with_clock(RouterConfig cfg, std::unique_ptr<Clock> clock) {
    return std::make_shared<Router>(std::move(cfg), std::move(clock));
}

struct Router::ConstructParts {
    RouterConfig cfg;
    SharedStr hostname;
    // RouterInner is built in place inside `Router::state`; these are the
    // values construct.rs puts into it.
    config::RuntimeMemoryConfig memory;
    std::unique_ptr<LocalServicesState> local_services;
    AddressBookEntry local_address;
    peer_record::PeerMap<AddressBookEntry> address_book;
    OrdMap<NodeAddress, std::string> address_by_value;
    uint64_t local_sender_hash = 0;
    uint32_t own_source = 0;
    std::optional<SharedStr> preferred_discovery_master;
    std::unique_ptr<IsrRxQueue> isr_rx_queue;
    std::shared_ptr<Clock> clock;
    std::shared_ptr<std::atomic<uint32_t>> managed_filter;
#if SEDSNET_FEATURE_TIMESYNC
    std::unique_ptr<lock::RouterMutex<TimeSyncRuntime>> timesync;
    std::shared_ptr<std::atomic<uint16_t>> timesync_epoch;
#endif
    uint16_t origin_epoch = 0;
};

namespace {

Router::ConstructParts construct_parts(RouterConfig cfg, std::unique_ptr<Clock> clock_in) {
    Router::ConstructParts parts;
    parts.clock = std::shared_ptr<Clock>(std::move(clock_in));
    const Clock& clock = *parts.clock;
#if SEDSNET_FEATURE_TIMESYNC
    const std::optional<timesync::TimeSyncConfig> timesync_cfg = cfg.timesync_config();
    parts.timesync_epoch = std::make_shared<std::atomic<uint16_t>>(0);
#endif
    std::optional<SharedStr> preferred_discovery_master = cfg.preferred_discovery_master;
    const config::RuntimeMemoryConfig memory = cfg.memory_config();
    const bool local_services_enabled = routing_config::local_services(cfg.role);
    const SharedStr hostname = cfg.configured_sender();
    const AddressAssignmentMode address_mode = cfg.address_mode();
    const uint64_t instance_seq = static_cast<uint64_t>(ROUTER_INSTANCE_SEQ.fetch_add(1, std::memory_order_relaxed));
    const uint64_t owner_hash = Router::sender_hash(hostname.view()) ^ instance_seq;
    const NodeAddress fallback = Router::fallback_address_for_hostname(hostname.view());
    const NodeAddress requested = address_mode.requested_address();
    const NodeAddress address = requested == 0 ? fallback : requested;
    AddressBookEntry local_address;
    local_address.hostname = hostname;
    local_address.address = address;
    local_address.requested_address = requested;
    local_address.mode = address_mode;
    local_address.birth_ms = sat_add_u64(sat_mul_u64(clock.now_ms(), 1'000'000), instance_seq);
    local_address.owner_hash = owner_hash;
    local_address.last_seen_ms = clock.now_ms();
    peer_record::PeerMap<AddressBookEntry> address_book;
    if (local_services_enabled) {
        address_book.emplace(hostname.to_string(), std::make_unique<AddressBookEntry>(local_address));
    }
    OrdMap<NodeAddress, std::string> address_by_value;
    if (local_services_enabled) address_by_value.emplace(address, hostname.to_string());
    parts.managed_filter = std::make_shared<std::atomic<uint32_t>>(0);
    const uint64_t local_sender_hash = Router::sender_hash(hostname.view());
    const uint32_t own_source = packet::sender_address_u32(hostname.view());
    parts.origin_epoch = boot_epoch(clock.now_ms(), instance_seq);

    parts.memory = memory;
    if (local_services_enabled) {
        auto local = std::make_unique<LocalServicesState>(ManagedTypes::make(parts.managed_filter));
#if SEDSNET_FEATURE_STD
        local->managed_registration_epoch = 0;
        local->managed_cache_epoch = 0;
        local->managed_registration_dirty = false;
#endif
        local->next_p2p_stream_id = 1;
        parts.local_services = std::move(local);
    }
    parts.local_address = std::move(local_address);
    parts.address_book = std::move(address_book);
    parts.address_by_value = std::move(address_by_value);
    parts.local_sender_hash = local_sender_hash;
    parts.own_source = own_source;
    parts.preferred_discovery_master = std::move(preferred_discovery_master);

    if (local_services_enabled) {
        parts.isr_rx_queue =
            std::make_unique<IsrRxQueue>(memory.max_queue_budget, memory.starting_queue_size, memory.queue_grow_step);
    }
#if SEDSNET_FEATURE_TIMESYNC
    if (local_services_enabled) {
        parts.timesync =
            std::make_unique<lock::RouterMutex<TimeSyncRuntime>>(std::in_place, timesync_cfg, parts.timesync_epoch);
    }
#endif
    parts.hostname = hostname;
    parts.cfg = std::move(cfg);
    return parts;
}

}  // namespace

Router::Router(RouterConfig cfg, std::unique_ptr<Clock> clock)
    : Router(construct_parts(std::move(cfg), std::move(clock))) {}

Router::Router(ConstructParts&& parts)
    : sender_(parts.hostname),
      cfg(std::move(parts.cfg)),
      state(std::in_place, parts.memory),
      isr_rx_queue(std::move(parts.isr_rx_queue)),
      clock(std::move(parts.clock)),
      managed_filter(std::move(parts.managed_filter)),
#if SEDSNET_FEATURE_TIMESYNC
      timesync(std::move(parts.timesync)),
      timesync_epoch(std::move(parts.timesync_epoch)),
#endif
      origin_epoch(parts.origin_epoch) {
    RouterInner& st = state.get_mut();
#if SEDSNET_FEATURE_STD
    st.p2p_revision = 1;
#endif
    st.codec_reserved_bytes = 0;
    st.local_services = std::move(parts.local_services);
    st.local_address = std::move(parts.local_address);
    st.address_book = std::move(parts.address_book);
    st.address_by_value = std::move(parts.address_by_value);
    st.local_sender_hash = parts.local_sender_hash;
    st.own_source = parts.own_source;
    st.preferred_discovery_master = std::move(parts.preferred_discovery_master);
}

}  // namespace sedsnet::router
