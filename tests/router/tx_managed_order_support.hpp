// Port of upstream src/tests/managed_order_side_gate_causal.rs: the
// synthetic two-router (optionally three-router shared bus) chronology
// fixture, its audit trace and the pause points the router calls into
// (src/router/test_hooks.hpp). No application IDs or production policy.
//
// Porting notes:
// - Upstream records serde_json rows; here the rows are plain structs with
//   the same fields the tests read (queue rows compare by value, like the
//   JSON values upstream compares).
// - The JSON artifacts upstream writes only when SEDSNET_ORDER_CAUSAL_DIR is
//   set (`capture_shared_setup`, `write_case_artifact`, the `finish` report
//   and the panic dump) are diagnostics with no assertions and are not
//   reproduced.
#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "config.hpp"
#include "config/registry.hpp"
#include "discovery.hpp"
#include "lib.hpp"
#include "memory_admission.hpp"
#include "packet.hpp"
#include "router.hpp"
#include "router/test_hooks.hpp"
#include "routing_support.hpp"
#include "shared_bytes.hpp"
#include "wire_format.hpp"

namespace sedsnet::test::managed_order {

using namespace sedsnet::router;
using namespace std::chrono_literals;
namespace hooks = sedsnet::router::managed_order_side_gate_causal;

inline constexpr size_t LIMIT = 512;

/// `.unwrap()` that fails the test on an error.
template <class T>
T unwrap(Result<T> r, const char* what = "unwrap") {
    if (r.is_err()) {
        throw std::runtime_error(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " +
                                 r.error().to_string());
    }
    return std::move(r).value();
}
inline void unwrap(Result<void> r, const char* what = "unwrap") {
    if (r.is_err()) {
        throw std::runtime_error(std::string(what) + ": called `Result::unwrap()` on an `Err` value: " +
                                 r.error().to_string());
    }
}

inline std::string err_text(const Result<void>& r) { return r.is_ok() ? "Ok(())" : r.error().to_string(); }

/// `mpsc::channel::<()>()`: an unbounded signal.
class Signal {
public:
    void send() {
        std::lock_guard<std::mutex> g(m_);
        ++count_;
        cv_.notify_all();
    }
    bool recv_timeout(std::chrono::milliseconds t) {
        std::unique_lock<std::mutex> lk(m_);
        if (!cv_.wait_for(lk, t, [&] { return count_ > 0; })) return false;
        --count_;
        return true;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t count_ = 0;
};

/// The audit selector and schema are process-wide test state. Hold this through
/// the full case, including worker teardown.
inline std::mutex CASE;

/// `Worker`: a spawned thread joined on drop (`std::async` futures block in
/// their destructor). `join()` is `get()`; a panic (exception) rethrows.
using Worker = std::future<Result<void>>;
template <class F>
Worker spawn(F f) {
    return std::async(std::launch::async, std::move(f));
}

struct Pause {
    uint64_t id = 0;
    std::shared_ptr<Signal> reached;
    std::shared_ptr<Signal> resume;
};

struct AuditEvent {
    std::string phase;
    uint64_t us = 0;
    std::thread::id thread;
};

struct Audit {
    uintptr_t router = 0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::mutex events_m;
    std::vector<AuditEvent> events;
    std::atomic<uint64_t> lost{0};
    std::mutex pause_m;
    std::optional<Pause> pause;

    void event(const char* phase) {
        AuditEvent row{phase,
                       static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                 std::chrono::steady_clock::now() - started)
                                                 .count()),
                       std::this_thread::get_id()};
        std::lock_guard<std::mutex> g(events_m);
        if (events.size() == LIMIT) {
            lost.fetch_add(1, std::memory_order_relaxed);
        } else {
            events.push_back(std::move(row));
        }
    }
    void clear_events() {
        std::lock_guard<std::mutex> g(events_m);
        events.clear();
    }
};

inline std::mutex ACTIVE_M;
inline std::shared_ptr<Audit> ACTIVE;

inline std::shared_ptr<Audit> active(const Router& r) {
    std::lock_guard<std::mutex> g(ACTIVE_M);
    if (ACTIVE && ACTIVE->router == reinterpret_cast<uintptr_t>(&r)) return ACTIVE;
    return nullptr;
}

/// `data_meta`.
struct DataMeta {
    bool packed = false;
    uint64_t id = 0;
    std::optional<uint64_t> utc;
    std::optional<uint32_t> type;
    std::vector<uint8_t> bytes;
    size_t len = 0;
    friend bool operator==(const DataMeta&, const DataMeta&) = default;
};
inline DataMeta data_meta(const RouterItem& data) {
    DataMeta m;
    if (const Packet* p = data.as_packet()) {
        m.id = p->packet_id();
        m.utc = p->timestamp();
        m.type = p->data_type().as_u32();
        auto payload = p->payload();
        m.bytes.assign(payload.begin(), payload.begin() + std::min<size_t>(payload.size(), 64));
        m.len = payload.size();
    } else {
        m.packed = true;
        m.id = Router::get_hash(data);
        auto r = shared_bytes::with_slice(*data.as_packed(), [](std::span<const uint8_t> b) {
            return std::vector<uint8_t>(b.begin(), b.begin() + std::min<size_t>(b.size(), 2048));
        });
        if (r.is_ok()) m.bytes = std::move(r).value();
        m.len = data.as_packed()->len();
    }
    return m;
}

/// `item_meta`.
struct ItemMeta {
    /// 0 Broadcast, 2 ToSide, else the variant index (`ReplayOrOther`).
    size_t kind = 0;
    std::optional<RouterSideId> src;
    RouterSideId dst = 0;
    std::optional<DataMeta> data;
    friend bool operator==(const ItemMeta&, const ItemMeta&) = default;
};
inline ItemMeta item_meta(const RouterTxItem& item) {
    ItemMeta m;
    m.kind = item.v.index();
    if (const auto* b = item.as_broadcast()) {
        m.data = data_meta(b->data);
    } else if (const auto* t = item.as_to_side()) {
        m.src = t->src;
        m.dst = t->dst;
        m.data = data_meta(t->data);
    }
    return m;
}

/// One `queue()` row.
struct QueueRow {
    ItemMeta item;
    QueuedDelivery delivery = QueuedDelivery::Untracked;
    uint32_t accepted_type = 0;
    bool ignore_local = false;
    uint8_t flags = 0;
    uint8_t priority = 0;
    uint64_t since = 0;
    uint64_t retry_after = 0;
    friend bool operator==(const QueueRow&, const QueueRow&) = default;
};

/// `queue` (renamed: `sedsnet::queue` is a namespace): clone at most 32 actual queue records under Core; decode only
/// after drop.
inline std::vector<QueueRow> queue_rows(const Router& r) {
    std::vector<TxQueued> rows;
    {
        auto st = r.state.lock();
        for (const TxQueued& q : st->transmit_queue.iter()) {
            if (rows.size() == 32) break;
            rows.push_back(q);
        }
    }
    std::vector<QueueRow> out;
    for (const TxQueued& q : rows) {
        out.push_back(QueueRow{item_meta(q.item), q.delivery_state, q.accepted_type, q.ignore_local, q.disposable,
                               q.priority, q.deferred_since_ms, q.retry_after_ms});
    }
    return out;
}

/// `observe`: the detail value is built only when an audit targets `r`.
template <class F>
void observe(const Router& r, const char* phase, F value) {
    if (auto a = active(r)) {
        (void)value();
        (void)queue_rows(r);
        a->event(phase);
    }
}

/// `after_tail_guard`.
inline void after_tail_guard(const Router& r, const RouterItem& data, bool from_queue, bool ignore_local) {
    auto a = active(r);
    if (!a) return;
    const uint64_t id = data.as_packet() != nullptr ? data.as_packet()->packet_id() : 0;
    observe(r, "after_tail_guard", [&] { return data_meta(data); });
    std::optional<Pause> pause;
    {
        std::lock_guard<std::mutex> g(a->pause_m);
        if (a->pause && a->pause->id == id && !from_queue && !ignore_local) {
            pause = std::move(a->pause);
            a->pause.reset();
        }
    }
    if (pause) {
        EXPECT_TRUE(r.state.try_lock().has_value()) << "barrier must be outside Core";
        EXPECT_TRUE(config::try_prepared_schema_guard().has_value()) << "barrier must be outside schema";
        pause->reached->send();
        if (!pause->resume->recv_timeout(3s)) ADD_FAILURE() << "bounded producer barrier";
    }
}

/// `ExpiryPause`: a pause keyed by router and claim token.
struct ExpiryPause {
    uintptr_t router = 0;
    uint32_t token = 0;
    std::shared_ptr<Signal> reached;
    std::shared_ptr<Signal> resume;
};

struct PauseSlot {
    std::mutex m;
    std::optional<ExpiryPause> slot;

    void set(ExpiryPause p) {
        std::lock_guard<std::mutex> g(m);
        slot = std::move(p);
    }
    void hit(const Router& r, TxClaim claim, const char* outside_core, const char* bounded) {
        std::optional<ExpiryPause> pause;
        {
            std::lock_guard<std::mutex> g(m);
            if (slot && slot->router == reinterpret_cast<uintptr_t>(&r) && slot->token == claim.token) {
                pause = std::move(slot);
                slot.reset();
            }
        }
        if (pause) {
            EXPECT_TRUE(r.state.try_lock().has_value()) << outside_core;
            pause->reached->send();
            if (!pause->resume->recv_timeout(3s)) ADD_FAILURE() << bounded;
        }
    }
};

inline PauseSlot EXPIRY_PAUSE;
inline PauseSlot CHILD_DISPATCH_PAUSE;
inline PauseSlot GROUP_ACCOUNTING_PAUSE;

/// `before_local_expiry`.
inline void before_local_expiry(const Router& r, TxClaim claim) {
    EXPIRY_PAUSE.hit(r, claim, "expiry pause is outside Core", "bounded expiry owner barrier");
}
/// `before_local_child_dispatch`.
inline void before_local_child_dispatch(const Router& r, TxClaim claim) {
    CHILD_DISPATCH_PAUSE.hit(r, claim, "child dispatch pause outside Core", "bounded child dispatch barrier");
}
/// `before_local_group_accounting`.
inline void before_local_group_accounting(const Router& r, TxClaim claim) {
    GROUP_ACCOUNTING_PAUSE.hit(r, claim, "schema witness staging pause outside Core", "bounded accounting-stage pause");
}

inline void lib_observe(const Router& r, const char* phase) {
    observe(r, phase, [] { return 0; });
}

/// Install this module's implementations into the router's hook slots.
inline void install_hooks() {
    hooks::OBSERVE.store(&lib_observe);
    hooks::AFTER_TAIL_GUARD.store(&after_tail_guard);
    hooks::BEFORE_LOCAL_EXPIRY.store(&before_local_expiry);
    hooks::BEFORE_LOCAL_CHILD_DISPATCH.store(&before_local_child_dispatch);
    hooks::BEFORE_LOCAL_GROUP_ACCOUNTING.store(&before_local_group_accounting);
}

// ---- memory admission codec probe ----

inline std::mutex CODEC_PROBE_ROUTER_M;
inline std::weak_ptr<Router> CODEC_PROBE_ROUTER;
inline std::atomic<uint64_t> CODEC_PROBE_CALLS{0};
inline std::atomic<uint64_t> CODEC_PROBE_HELD{0};
inline std::atomic<bool> CODEC_PROBE_REFUSE{false};

inline bool codec_owner_probe(size_t additional, size_t /*largest*/) {
    if (additional >= 2000) {
        std::shared_ptr<Router> router;
        {
            std::lock_guard<std::mutex> g(CODEC_PROBE_ROUTER_M);
            router = CODEC_PROBE_ROUTER.lock();
        }
        if (router) {
            CODEC_PROBE_CALLS.fetch_add(1, std::memory_order_seq_cst);
            if (!router->state.try_lock().has_value()) CODEC_PROBE_HELD.fetch_add(1, std::memory_order_seq_cst);
            return !CODEC_PROBE_REFUSE.load(std::memory_order_seq_cst);
        }
    }
    return true;
}

struct CodecProbeReset {
    CodecProbeReset() = default;
    CodecProbeReset(const CodecProbeReset&) = delete;
    CodecProbeReset& operator=(const CodecProbeReset&) = delete;
    ~CodecProbeReset() {
        memory_admission::set_probe(nullptr);
        std::lock_guard<std::mutex> g(CODEC_PROBE_ROUTER_M);
        CODEC_PROBE_ROUTER.reset();
    }
};

// ---- side capacity callback probe ----

struct CapacityCallbackProbe {
    uintptr_t router = 0;
    DataType ty;
    std::shared_ptr<std::atomic<bool>> refusing;
    std::shared_ptr<std::mutex> attempts_m;
    std::shared_ptr<std::vector<std::pair<uint64_t, uint64_t>>> attempts;
};
inline std::mutex CAPACITY_CALLBACK_PROBE_M;
inline std::optional<CapacityCallbackProbe> CAPACITY_CALLBACK_PROBE;

inline Result<void> capacity_callback_probe(uintptr_t router, const Packet& packet) {
    std::lock_guard<std::mutex> g(CAPACITY_CALLBACK_PROBE_M);
    if (CAPACITY_CALLBACK_PROBE && CAPACITY_CALLBACK_PROBE->router == router &&
        CAPACITY_CALLBACK_PROBE->ty == packet.data_type()) {
        {
            std::lock_guard<std::mutex> ga(*CAPACITY_CALLBACK_PROBE->attempts_m);
            CAPACITY_CALLBACK_PROBE->attempts->emplace_back(packet.packet_id(), packet.timestamp());
        }
        if (CAPACITY_CALLBACK_PROBE->refusing->load(std::memory_order_acquire)) {
            return Err(TelemetryError::Io("shared priority queue saturated"));
        }
    }
    return Ok();
}

// ---- wire rows ----

struct WireRow {
    uint64_t id = 0;
    uint32_t type = 0;
    uint64_t utc = 0;
    std::vector<uint8_t> payload;
    size_t payload_len = 0;
    std::optional<wire_format::ReliableHeader> reliable;
    std::optional<std::vector<uint8_t>> raw;
};

struct WireLog {
    std::mutex m;
    std::vector<WireRow> rows;

    std::vector<WireRow> snapshot() {
        std::lock_guard<std::mutex> g(m);
        return rows;
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        rows.clear();
    }
    size_t len() {
        std::lock_guard<std::mutex> g(m);
        return rows.size();
    }
    bool is_empty() { return len() == 0; }
};

template <class T>
struct Shared {
    std::mutex m;
    T value;
    T get() {
        std::lock_guard<std::mutex> g(m);
        return value;
    }
    void clear() {
        std::lock_guard<std::mutex> g(m);
        value.clear();
    }
    template <class U>
    void push(U&& v) {
        std::lock_guard<std::mutex> g(m);
        value.push_back(std::forward<U>(v));
    }
};
using Seen = Shared<std::vector<std::pair<uint64_t, uint8_t>>>;

struct BusEntry {
    std::weak_ptr<Router> router;
    RouterSideId side;
};
using Bus = Shared<std::vector<BusEntry>>;

/// `capture_shared_setup`: writes a diagnostic snapshot only when
/// SEDSNET_ORDER_CAUSAL_DIR is set (not reproduced; no assertions).
inline void capture_shared_setup(const char* /*stage*/) {}

/// `write_case_artifact`: diagnostic artifact (not reproduced).
inline void write_case_artifact(const char* /*name*/) {}

struct Fixture {
    std::unique_lock<std::mutex> case_;
    std::unique_ptr<routing_test::CommonSchemaOnly> schema_;
    std::shared_ptr<Router> writer;
    std::shared_ptr<Router> peer;
    std::shared_ptr<Router> third;
    std::shared_ptr<Seen> third_seen = std::make_shared<Seen>();
    std::shared_ptr<std::atomic<uint64_t>> clock = std::make_shared<std::atomic<uint64_t>>(10000);
    DataEndpoint ep;
    DataType ty;
    std::shared_ptr<Audit> audit = std::make_shared<Audit>();
    std::shared_ptr<Seen> seen = std::make_shared<Seen>();
    std::shared_ptr<WireLog> wire = std::make_shared<WireLog>();
    std::shared_ptr<std::atomic<bool>> armed = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<Signal> entered = std::make_shared<Signal>();
    std::shared_ptr<Signal> release = std::make_shared<Signal>();
    uint16_t nonce = 0;

    Fixture() : Fixture(false, false, true) {}
    static std::unique_ptr<Fixture> make() { return std::make_unique<Fixture>(false, false, true); }
    static std::unique_ptr<Fixture> with_shared_sender(bool shared) {
        return std::make_unique<Fixture>(shared, false, true);
    }
    static std::unique_ptr<Fixture> with_peer_layout(bool shared, bool three) {
        return std::make_unique<Fixture>(shared, three, true);
    }
    static std::unique_ptr<Fixture> with_bus_profile(bool shared, bool three, bool hop) {
        return std::make_unique<Fixture>(shared, three, hop);
    }

    Fixture(bool shared, bool three, bool hop) : case_(CASE) {
        install_hooks();
        // The bounded setup capture holds discovery catalogs of the whole
        // registry; keep it what it is when the case runs alone.
        schema_ = std::make_unique<routing_test::CommonSchemaOnly>();
        ep = unwrap(config::register_endpoint("ORDER_AUDIT_ENDPOINT", false));
        ty = unwrap(config::register_data_type_with_description(
            "ORDER_AUDIT_VALUE", "Generic ordered publication chronology",
            MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), std::span<const DataEndpoint>(&ep, 1),
            ReliableMode::Ordered, 16));
        auto c = clock;
        auto clock_fn = [c] { return c->load(std::memory_order_relaxed); };
        writer = Router::new_with_clock(
            shared ? RouterConfig::make({}) : RouterConfig::make({}).with_sender("audit-writer"),
            make_fn_clock(clock_fn));
        std::vector<EndpointHandler> peer_handlers;
        auto got = seen;
        peer_handlers.push_back(EndpointHandler::new_packet_handler(ep, [got](const Packet& p) -> Result<void> {
            got->push(std::make_pair(p.packet_id(), p.payload()[0]));
            return Ok();
        }));
        RouterConfig peer_config = RouterConfig::make(std::move(peer_handlers));
        if (!shared) peer_config = peer_config.with_sender("audit-peer");
        peer = Router::new_with_clock(peer_config, make_fn_clock(clock_fn));
        audit->router = reinterpret_cast<uintptr_t>(writer.get());
        auto bus = std::make_shared<Bus>();
        auto w = wire;
        auto hold = armed;
        auto a = audit;
        std::weak_ptr<Router> rw = writer;
        auto entered_tx = entered;
        auto rx = release;
        const uintptr_t writer_ptr = reinterpret_cast<uintptr_t>(writer.get());
        RouterSideOptions bus_opts;
        bus_opts.reliable_enabled = hop;
        bus_opts.link_local_enabled = true;
        const RouterSideId side = writer->add_side_packed_with_options(
            "peer-link",
            [=](std::span<const uint8_t> bytes) -> Result<void> {
                SEDS_TRY_ASSIGN(wire_format::TelemetryFrameInfo info, wire_format::peek_frame_info(bytes));
                if (hold->load(std::memory_order_acquire) && discovery::is_discovery_type(info.envelope.ty) &&
                    hold->exchange(false, std::memory_order_acq_rel)) {
                    auto r = rw.lock();
                    EXPECT_TRUE(r->state.try_lock().has_value()) << "discovery callback Core unlocked";
                    EXPECT_TRUE(config::try_prepared_schema_guard().has_value()) << "discovery callback schema unlocked";
                    a->event("discovery_gate_held");
                    entered_tx->send();
                    if (!rx->recv_timeout(3s)) ADD_FAILURE() << "bounded real discovery callback hold";
                }
                SEDS_TRY_ASSIGN(Packet p, wire_format::unpack_packet(bytes));
                SEDS_TRY(capacity_callback_probe(writer_ptr, p));
                WireRow row;
                row.id = p.packet_id();
                row.type = p.data_type().as_u32();
                row.utc = p.timestamp();
                auto payload = p.payload();
                row.payload.assign(payload.begin(), payload.begin() + std::min<size_t>(payload.size(), 64));
                row.payload_len = payload.size();
                row.reliable = info.reliable;
                if (bytes.size() <= 2048) {
                    row.raw = std::vector<uint8_t>(bytes.begin(), bytes.end());
                } else {
                    a->lost.fetch_add(1, std::memory_order_relaxed);
                }
                {
                    std::lock_guard<std::mutex> g(w->m);
                    if (w->rows.size() < LIMIT) {
                        w->rows.push_back(row);
                    } else {
                        a->lost.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                a->event("wire");
                const std::vector<BusEntry> destinations = bus->get();
                for (size_t index = 0; index < destinations.size(); ++index) {
                    if (index != 0) {
                        SEDS_TRY(destinations[index].router.lock()->rx_packed_from_side(bytes,
                                                                                        destinations[index].side));
                    }
                }
                return Ok();
            },
            bus_opts);
        auto forwarder = [bus, a](size_t self_index, const char* phase) {
            return [bus, a, self_index, phase](std::span<const uint8_t> bytes) -> Result<void> {
                SEDS_TRY_ASSIGN(Packet p, wire_format::unpack_packet(bytes));
                (void)p;
                if (self_index == 1 && bytes.size() > 2048) a->lost.fetch_add(1, std::memory_order_relaxed);
                a->event(phase);
                const std::vector<BusEntry> destinations = bus->get();
                for (size_t index = 0; index < destinations.size(); ++index) {
                    if (index != self_index) {
                        SEDS_TRY(destinations[index].router.lock()->rx_packed_from_side(bytes,
                                                                                        destinations[index].side));
                    }
                }
                return Ok();
            };
        };
        const RouterSideId peer_side =
            peer->add_side_packed_with_options("writer-link", forwarder(1, "peer_to_writer"), bus_opts);
        bus->push(BusEntry{writer, side});
        bus->push(BusEntry{peer, peer_side});
        if (three) {
            std::vector<EndpointHandler> handlers;
            auto observed = third_seen;
            handlers.push_back(EndpointHandler::new_packet_handler(ep, [observed](const Packet& p) -> Result<void> {
                observed->push(std::make_pair(p.packet_id(), p.payload()[0]));
                return Ok();
            }));
            third = Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("audit-third"),
                                           make_fn_clock(clock_fn));
            const RouterSideId bus_side =
                third->add_side_packed_with_options("shared-bus", forwarder(2, "third_to_bus"), bus_opts);
            bus->push(BusEntry{third, bus_side});
        }
        unwrap(writer->announce_discovery());
        unwrap(peer->announce_discovery());
        if (third) unwrap(third->announce_discovery());
        drain();
        if (three) capture_shared_setup(hop ? "generic-default-initial8" : "rfd-initial8");
        for (uint8_t value : {1, 2, 3, 4, 3, 2, 1, 0, 1, 2}) {
            Packet p = packet(value);
            unwrap(writer->set_network_variable(std::move(p)));
            drain();
        }
        if (three) capture_shared_setup(hop ? "generic-default-warmup" : "rfd-warmup");
        seen->clear();
        third_seen->clear();
        wire->clear();
        audit->clear_events();
        std::lock_guard<std::mutex> g(ACTIVE_M);
        ACTIVE = audit;
    }

    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    ~Fixture() {
        std::lock_guard<std::mutex> g(ACTIVE_M);
        ACTIVE.reset();
    }

    Packet packet(uint8_t value) {
        ++nonce;
        const uint64_t now = clock->fetch_add(1, std::memory_order_relaxed) + 1;
        const uint8_t b[1] = {value};
        return unwrap(Packet::make(ty, std::span<const DataEndpoint>(&ep, 1), writer->sender_arc().view(), now,
                                   sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(b, 1))))
            .with_nonce(nonce);
    }

    void drain() {
        for (int i = 0; i < 8; ++i) {
            unwrap(writer->process_all_queues());
            unwrap(peer->process_all_queues());
            if (third) unwrap(third->process_all_queues());
            clock->fetch_add(1, std::memory_order_relaxed);
        }
    }

    void submit(Packet p) const {
        audit->event("submit_begin");
        Result<void> r = writer->set_network_variable(std::move(p));
        audit->event("submit_end");
        unwrap(std::move(r));
    }

    std::vector<uint64_t> finish(const char* name, const std::vector<uint64_t>& ids) const {
        const auto all = seen->get();
        std::vector<uint64_t> ordered;
        for (const auto& [id, value] : all) {
            if (std::find(ids.begin(), ids.end(), id) != ids.end()) ordered.push_back(id);
        }
        std::ostringstream line;
        line << "ORDER_CAUSAL case=" << name << " expected=[";
        for (uint64_t id : ids) line << id << ",";
        line << "] actual=[";
        for (uint64_t id : ordered) line << id << ",";
        line << "] lost=" << audit->lost.load(std::memory_order_relaxed);
        std::cout << line.str() << "\n";
        return ordered;
    }
};

// Focused metadata controls complement the real two-router collision above.
// The original claim uses the actual queue admission and N-conversion helpers;
// no application callback/delivery proof is inferred from these helper cases.
inline std::pair<TxClaim, TxClaim> two_claimed_siblings(Fixture& f, std::optional<uint64_t> since) {
    const RouterSideId second =
        f.writer->add_side_packet("anchor-second", [](const Packet&) -> Result<void> { return Ok(); });
    const RouterItem data = RouterItem::from_packet(f.packet(3));
    TxClaim claim;
    {
        auto st = f.writer->state.lock();
        EXPECT_EQ(st->transmit_queue.len(), 0u);
        const uint32_t token = std::max<uint32_t>(st->ordered_claim_seq + 1, 1);
        st->ordered_claim_seq = token;
        TxQueued row;
        row.disposable = 0;
        row.item = RouterTxItem::Broadcast{data};
        row.ignore_local = true;
        row.priority = 254;
        row.delivery_state = QueuedDelivery::ClaimedOrdered;
        row.accepted_type = f.ty.as_u32();
        row.deferred_since_ms = static_cast<uint64_t>(token);
        row.retry_after_ms = 0;
        unwrap(st->push_transmit(std::move(row)));
        claim = TxClaim{token, true, false};
    }
    const RouterSideId sides[2] = {0, second};
    auto work = unwrap(f.writer->admit_local_ordered_group(data, std::span(sides), claim, since));
    if (!work) throw std::runtime_error("admit_local_ordered_group: called `Option::unwrap()` on a `None` value");
    EXPECT_EQ(work->size(), 2u);
    auto st = f.writer->state.lock();
    EXPECT_EQ(st->transmit_queue.len(), 2u) << "N rows, not N+1";
    for (const auto& [item, owner] : *work) {
        (void)item;
        const TxQueued* row = st->transmit_queue.get(st->claim_index(owner.token).value());
        EXPECT_EQ(RouterInner::local_side_anchor(*row), since);
    }
    const TxClaim other = (*work)[1].second;
    EXPECT_EQ((*work)[0].second.token, claim.token);
    EXPECT_NE(claim.token, other.token);
    return {claim, other};
}

struct SecondPeer {
    std::shared_ptr<Router> router;
    std::shared_ptr<Shared<std::vector<uint64_t>>> got;
    DataEndpoint ep;
};

// Establish two real, distinct endpoint interests. A bare transport callback is
// not a discovered application destination and must not be assumed routable.
inline SecondPeer attach_second_actual_peer(Fixture& f) {
    DataEndpoint ep = unwrap(config::register_endpoint("ORDER_AUDIT_SECOND_ENDPOINT", false));
    const DataEndpoint eps[2] = {f.ep, ep};
    DataType ty = unwrap(config::register_data_type_with_description(
        "ORDER_AUDIT_MULTI_VALUE", "Generic two-side Ordered control",
        MessageElement::Static(1, MessageDataType::UInt8, MessageClass::Data), std::span(eps), ReliableMode::Ordered,
        16));
    f.ty = ty;
    unwrap(f.writer->enable_managed_variable(ty));
    // Explicit supported Fanout test profile; production default remains adaptive.
    unwrap(f.writer->set_source_route_mode(std::nullopt, RouteSelectionMode::Fanout));
    auto got = std::make_shared<Shared<std::vector<uint64_t>>>();
    std::vector<EndpointHandler> handlers;
    handlers.push_back(EndpointHandler::new_packet_handler(ep, [got](const Packet& p) -> Result<void> {
        got->push(p.packet_id());
        return Ok();
    }));
    auto c = f.clock;
    std::shared_ptr<Router> second =
        Router::new_with_clock(RouterConfig::make(std::move(handlers)).with_sender("audit-second-peer"),
                               make_fn_clock([c] { return c->load(std::memory_order_relaxed); }));
    struct Onward {
        std::mutex m;
        std::optional<BusEntry> dest;
    };
    auto onward = std::make_shared<Onward>();
    RouterSideOptions opts;
    opts.reliable_enabled = true;
    opts.link_local_enabled = true;
    const RouterSideId side = f.writer->add_side_packed_with_options(
        "second-actual-side",
        [onward](std::span<const uint8_t> bytes) -> Result<void> {
            BusEntry d;
            {
                std::lock_guard<std::mutex> g(onward->m);
                d = onward->dest.value();
            }
            return d.router.lock()->rx_packed_from_side(bytes, d.side);
        },
        opts);
    std::weak_ptr<Router> writer = f.writer;
    const RouterSideId back = second->add_side_packed_with_options(
        "writer-actual-side",
        [writer, side](std::span<const uint8_t> bytes) -> Result<void> {
            return writer.lock()->rx_packed_from_side(bytes, side);
        },
        opts);
    {
        std::lock_guard<std::mutex> g(onward->m);
        onward->dest = BusEntry{second, back};
    }
    unwrap(f.writer->announce_discovery());
    unwrap(second->announce_discovery());
    for (int i = 0; i < 12; ++i) {
        unwrap(f.writer->process_all_queues());
        unwrap(f.peer->process_all_queues());
        unwrap(second->process_all_queues());
        f.clock->fetch_add(1, std::memory_order_relaxed);
    }
    f.seen->clear();
    f.wire->clear();
    f.audit->clear_events();
    EXPECT_EQ(f.audit->lost.load(std::memory_order_relaxed), 0u) << "bounded setup capture must not overflow";
    return SecondPeer{second, got, ep};
}

inline Packet multi_packet(Fixture& f, DataEndpoint second, uint8_t value) {
    ++f.nonce;
    const uint64_t now = f.clock->fetch_add(1, std::memory_order_relaxed) + 1;
    const DataEndpoint eps[2] = {f.ep, second};
    const uint8_t b[1] = {value};
    return unwrap(Packet::make(f.ty, std::span(eps), f.writer->sender_arc().view(), now,
                               sedsnet::SharedSlice<uint8_t>::copy_from(std::span<const uint8_t>(b, 1))))
        .with_nonce(f.nonce);
}

inline void assert_two_selected_no_managed_cohort(const Fixture& f, const Packet& p) {
    const RouterItem data = RouterItem::from_packet(p);
    const RemoteSidePlan plan = unwrap(f.writer->remote_side_plan(data, std::nullopt));
    EXPECT_EQ(plan.target.size(), 2u) << "fixture must create two real selected application sides";
    std::map<uint64_t, RouterSideId> pending;
    {
        auto st = f.writer->state.lock();
        pending = unwrap(f.writer->expected_end_to_end_destinations_locked(*st, data, std::nullopt, false, false));
    }
    EXPECT_TRUE(pending.empty()) << "this control covers local-side ownership, not E2E transfer";
}

/// The accepted original-type rows' data IDs, in queue order.
inline std::vector<uint64_t> queued_ids(const std::vector<QueueRow>& rows, DataType ty) {
    std::vector<uint64_t> out;
    for (const QueueRow& row : rows) {
        if (row.accepted_type == ty.as_u32() && row.item.data) out.push_back(row.item.data->id);
    }
    return out;
}

/// Whether any wire row carries type `ty`.
inline bool wire_has_type(const std::vector<WireRow>& rows, uint32_t ty) {
    return std::any_of(rows.begin(), rows.end(), [&](const WireRow& r) { return r.type == ty; });
}

}  // namespace sedsnet::test::managed_order
