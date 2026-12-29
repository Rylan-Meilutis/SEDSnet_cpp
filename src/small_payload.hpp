// Port of src/small_payload.rs, plus the `StandardSmallPayload` that
// `sedsnet_macros::define_stack_payload!` generates in config/tuning.rs.
//
// `SmallPayload<INLINE>` keeps payloads of at most `min(INLINE, 255)` bytes
// inline and shares larger ones (`Arc<[u8]>`). With `compact-packet-store`
// it has a third variant, `Managed(ParkedPayload)`: bytes parked in the
// packet arena (packet_store.hpp), pinned on first full-slice access and
// released by `park_for_queue`.
//
// `StandardSmallPayload` is the macro's enum of `Inline1..InlineN` (powers
// of two up to `STACK_PAYLOAD_SIZE`) plus `Heap`; it behaves like
// `SmallPayload<N>` with `N` = the largest power of two not above
// `STACK_PAYLOAD_SIZE`, except for its heap byte cost
// (`size_of::<StandardSmallPayload>() + len`). With `compact-packet-store`
// upstream replaces it by `SmallPayload<STACK_PAYLOAD_SIZE>` (config/tuning.rs),
// and so does this port.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "config/tuning.hpp"
#include "error.hpp"
#include "shared_slice.hpp"
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
#include "packet_store.hpp"
#endif

namespace sedsnet {

namespace small_payload_detail {
constexpr size_t largest_pow2_at_most(size_t max) {
    size_t cap = 1;
    while (cap * 2 <= max) cap *= 2;
    return cap;
}
constexpr size_t round_up(size_t n, size_t align) { return (n + align - 1) / align * align; }
}  // namespace small_payload_detail

/// Rust layout sizes of upstream's payload enums, for the byte accounting
/// that charges `size_of::<T>()` (queue costs, `Packet` size, retained
/// reliable payloads). C++ layouts differ, and these sizes decide budget
/// admission and eviction that peers observe, so they are computed from
/// rustc's enum layout rules and checked against measurements: rustc 1.99.1
/// on upstream 6b8f12a, thumbv7em-none-eabihf (`--no-default-features
/// --features embedded`), arm-linux-androideabi (default features) and
/// aarch64-apple-darwin (both), each with and without
/// `compact-packet-store`, for `SmallPayload<K>` with K = 0..=79, 100, 127,
/// 128, 129, 200, 254, 255, 256, 300 and `MAX_STACK_PAYLOAD` = 1, 2, 4, 8,
/// 16, 32, 48, 64, 128, 200, 255, 300. Targets with 4-byte `u64` alignment
/// (i686) differ and are not modelled.
namespace rust_layout {
inline constexpr size_t W = sizeof(void*);

/// `size_of::<crate::packet_store::ParkedPayload>()` (the `Managed`
/// variant): 32 / 40 bytes on 32-bit no_std / std, 64 / 80 on 64-bit.
#if SEDSNET_FEATURE_STD
inline constexpr size_t PARKED_PAYLOAD = 10 * W;
#else
inline constexpr size_t PARKED_PAYLOAD = 8 * W;
#endif

/// `size_of::<SmallPayload<K>>()` without `compact-packet-store`:
/// `Inline { len: u8, buf: [u8; K] }` or `Heap(Arc<[u8]>)`. While the
/// inline variant fits beside the `Arc`'s non-null pointer (K + 1 <= W)
/// the enum is niche-filled to the `Arc`'s two words; otherwise it is
/// tagged: tag + len + K bytes, at least tag + `Arc`.
constexpr size_t small_payload_plain(size_t k) {
    if (k + 1 <= W) return 2 * W;
    const size_t inl = small_payload_detail::round_up(k + 2, W);
    return inl > 3 * W ? inl : 3 * W;
}
/// Whether `SmallPayload<K>` (plain) has a free niche (its tag byte at
/// offset 0): true for the tagged layout only.
constexpr bool small_payload_plain_has_niche(size_t k) { return k + 1 > W; }

/// `size_of::<SmallPayload<K>>()` with `compact-packet-store` (third
/// variant `Managed(ParkedPayload)`). Measured: niche-filled into the
/// `ParkedPayload` while K <= size - 6 (32-bit) / size - 10 (64-bit);
/// beyond that, the larger of tag + `ParkedPayload` and K + 3 bytes,
/// rounded to pointer alignment.
constexpr size_t small_payload_managed(size_t k) {
    const size_t niche_room = W == 8 ? 10 : 6;
    if (k + niche_room <= PARKED_PAYLOAD) return PARKED_PAYLOAD;
    const size_t tagged = W + PARKED_PAYLOAD;
    const size_t inl = small_payload_detail::round_up(k + 3, W);
    return inl > tagged ? inl : tagged;
}

/// `size_of::<StandardSmallPayload>()` without `compact-packet-store`: the
/// macro's `enum { Inline1(SmallPayload<1>), .., InlineL(SmallPayload<L>),
/// Heap(Arc<[u8]>) }` with L the largest power of two <= `n`. The largest
/// variant's tag byte is a niche when every other variant fits at offset W
/// inside it; otherwise the enum is tagged (W + the largest variant).
constexpr size_t standard_small_payload_plain(size_t n) {
    const size_t l = small_payload_detail::largest_pow2_at_most(n);
    const size_t largest = small_payload_plain(l);
    size_t other = 2 * W;  // Heap(Arc<[u8]>)
    if (l >= 2 && small_payload_plain(l / 2) > other) other = small_payload_plain(l / 2);
    if (small_payload_plain_has_niche(l) && W + other <= largest) return largest;
    return W + largest;
}
}  // namespace rust_layout

/// `SmallPayload<INLINE>`.
template <size_t INLINE>
class SmallPayload {
public:
    static constexpr size_t kInlineCap = INLINE < 255 ? INLINE : 255;

    enum class Kind : uint8_t {
        Inline,
        Heap,
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        Managed,
#endif
    };

    SmallPayload() = default;

    /// `SmallPayload::new`.
    static SmallPayload make(std::span<const uint8_t> data) {
        SmallPayload out;
        if (data.size() <= kInlineCap) {
            out.kind_ = Kind::Inline;
            out.len_ = static_cast<uint8_t>(data.size());
            if (!data.empty()) std::memcpy(out.buf_.data(), data.data(), data.size());
        } else {
            out.kind_ = Kind::Heap;
            out.heap_ = SharedSlice<uint8_t>::copy_from(data);
        }
        return out;
    }
    /// `SmallPayload::from_arc`: large values keep the supplied allocation.
    static SmallPayload from_arc(SharedSlice<uint8_t> data) {
        if (data.size() <= kInlineCap) return make(data.span());
        SmallPayload out;
        out.kind_ = Kind::Heap;
        out.heap_ = std::move(data);
        return out;
    }
    static SmallPayload from_vector(std::vector<uint8_t> data) { return from_arc(SharedSlice<uint8_t>::from_vector(std::move(data))); }
    /// `SmallPayload::Heap(arc)` without the inline check (upstream builds the
    /// variant directly in places).
    static SmallPayload heap_variant(SharedSlice<uint8_t> data) {
        SmallPayload out;
        out.kind_ = Kind::Heap;
        out.heap_ = std::move(data);
        return out;
    }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `SmallPayload::Managed(payload)`.
    static SmallPayload managed(packet_store::ParkedPayload payload) {
        SmallPayload out;
        out.kind_ = Kind::Managed;
        out.managed_.emplace(std::move(payload));
        return out;
    }
#endif

    Kind kind() const { return kind_; }

    /// `byte_cost_saturated`: inline length, heap length + `size_of::<Arc<[u8]>>()`,
    /// managed length.
    size_t byte_cost_saturated() const {
        switch (kind_) {
            case Kind::Inline: return len_;
            case Kind::Heap: return config::tuning_detail::saturating_add(heap_.size(), 2 * sizeof(void*));
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
            case Kind::Managed: return managed_->len();
#endif
        }
        return 0;
    }
    size_t byte_cost() const { return byte_cost_saturated(); }

    std::span<const uint8_t> as_slice() const {
        switch (kind_) {
            case Kind::Inline: return std::span<const uint8_t>(buf_.data(), len_);
            case Kind::Heap: return heap_.span();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
            case Kind::Managed: return managed_->as_slice();
#endif
        }
        return {};
    }
    operator std::span<const uint8_t>() const { return as_slice(); }  // NOLINT
    const uint8_t* data() const { return as_slice().data(); }
    size_t size() const {
        switch (kind_) {
            case Kind::Inline: return len_;
            case Kind::Heap: return heap_.size();
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
            case Kind::Managed: return managed_->len();
#endif
        }
        return 0;
    }
    size_t len() const { return size(); }
    bool empty() const { return size() == 0; }
    bool is_empty() const { return size() == 0; }
    bool is_inline() const { return kind_ == Kind::Inline; }

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// `with_slice`: inspection that pins a managed payload only for the call.
    template <class F>
    auto with_slice(F&& read) const -> Result<decltype(read(std::span<const uint8_t>()))> {
        switch (kind_) {
            case Kind::Inline: return read(std::span<const uint8_t>(buf_.data(), len_));
            case Kind::Heap: return read(heap_.span());
            case Kind::Managed: return managed_->with_slice(std::forward<F>(read));
        }
        return read(std::span<const uint8_t>());
    }
#endif

    /// `to_arc`: inline payloads allocate, heap payloads share.
    SharedSlice<uint8_t> to_arc() const {
        if (kind_ == Kind::Heap) return heap_;
        return SharedSlice<uint8_t>::copy_from(as_slice());
    }
    /// The shared heap storage (`SmallPayload::Heap(arc)`), when heap-backed.
    const SharedSlice<uint8_t>* heap() const { return kind_ == Kind::Heap ? &heap_ : nullptr; }
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    /// The parked payload (`SmallPayload::Managed(p)`), when managed.
    const packet_store::ParkedPayload* managed_payload() const {
        return kind_ == Kind::Managed ? &*managed_ : nullptr;
    }

    /// `park_for_queue`: release a managed payload's slice pin, or park a heap
    /// payload in the default arena when one is configured.
    Result<void> park_for_queue() {
        if (kind_ == Kind::Managed) {
            managed_->park();
            return Ok();
        }
        if (auto store = packet_store::default_store()) SEDS_TRY(park_for_queue_in_store(store));
        return Ok();
    }
    /// `park_for_queue_in_store` (private upstream; the queue tests use it).
    Result<void> park_for_queue_in_store(const std::shared_ptr<packet_store::PacketStore>& store) {
        Result<void> parked = park_in_store(store);
        // Queue parking is an optimization. The heap Arc already owns
        // these bytes; retaining it needs no allocation or extra copy.
        // Normal queue budgets/admission still bound retained traffic.
        if (parked.is_err() && parked.error().is(TelemetryError::Kind::Io, "memory pressure")) return Ok();
        return parked;
    }
    /// `park_in_store`.
    Result<void> park_in_store(const std::shared_ptr<packet_store::PacketStore>& store) {
        switch (kind_) {
            case Kind::Managed: managed_->park(); break;
            case Kind::Heap: {
                SEDS_TRY_ASSIGN(auto handle, store->store_shared(heap_));
                managed_.emplace(std::move(handle));
                kind_ = Kind::Managed;
                heap_ = SharedSlice<uint8_t>();
                break;
            }
            case Kind::Inline: break;
        }
        return Ok();
    }
#endif

    /// `read_range`: copy a field/range into caller storage without
    /// permanently pinning it.
    Result<void> read_range(size_t offset, std::span<uint8_t> out) const {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        if (kind_ == Kind::Managed) return managed_->read_range(offset, out);
#endif
        size_t len = size();
        if (offset > len || out.size() > len - offset) {
            return Err(TelemetryError::Unpack("payload range out of bounds"));
        }
        if (!out.empty()) std::memcpy(out.data(), as_slice().data() + offset, out.size());
        return Ok();
    }

    /// `Debug`.
    std::string debug_string() const {
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
        if (kind_ == Kind::Managed) return managed_->debug_string();
#endif
        return std::string(kind_ == Kind::Inline ? "SmallPayload::Inline(" : "SmallPayload::Heap(") +
               std::to_string(size()) + " bytes)";
    }

    friend bool operator==(const SmallPayload& a, const SmallPayload& b) {
        auto x = a.as_slice();
        auto y = b.as_slice();
        return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size()) == 0);
    }

    // SharedSlice<u8>-compatible accessors, so the arena-aware
    // `SharedBytes` (`SmallPayload<0>`) reads like `Arc<[u8]>`.
    std::span<const uint8_t> span() const { return as_slice(); }
    const uint8_t* begin() const { return as_slice().data(); }
    const uint8_t* end() const { return as_slice().data() + as_slice().size(); }
    uint8_t operator[](size_t i) const { return as_slice()[i]; }
    std::vector<uint8_t> to_vec() const {
        auto s = as_slice();
        return std::vector<uint8_t>(s.begin(), s.end());
    }

private:
    Kind kind_ = Kind::Inline;
    uint8_t len_ = 0;
    std::array<uint8_t, (kInlineCap == 0 ? 1 : kInlineCap)> buf_{};
    SharedSlice<uint8_t> heap_;
#if SEDSNET_FEATURE_COMPACT_PACKET_STORE
    std::optional<packet_store::ParkedPayload> managed_;
#endif
};

namespace config {

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE

/// `STACK_PAYLOAD_SIZE` inline bytes (upstream: `pub type StandardSmallPayload
/// = SmallPayload<STACK_PAYLOAD_SIZE>` with `compact-packet-store`).
inline constexpr size_t STANDARD_INLINE_CAPACITY = STACK_PAYLOAD_SIZE;

/// `size_of::<StandardSmallPayload>()` (= `SmallPayload<STACK_PAYLOAD_SIZE>`
/// with the `Managed` variant): 80 / 72 / 68 bytes for the default 64 on
/// 64-bit std / 64-bit no_std / 32-bit no_std (see `rust_layout`).
inline constexpr size_t STANDARD_SMALL_PAYLOAD_BYTES = rust_layout::small_payload_managed(STACK_PAYLOAD_SIZE);

/// `StandardSmallPayload` (= `SmallPayload<STACK_PAYLOAD_SIZE>`).
using StandardSmallPayload = SmallPayload<STACK_PAYLOAD_SIZE>;

#else  // !SEDSNET_FEATURE_COMPACT_PACKET_STORE

/// The inline capacity of `StandardSmallPayload`'s largest inline variant.
inline constexpr size_t STANDARD_INLINE_CAPACITY = small_payload_detail::largest_pow2_at_most(STACK_PAYLOAD_SIZE);

/// `size_of::<StandardSmallPayload>()` upstream: 72 on 64-bit and 68 on
/// 32-bit targets for the default `MAX_STACK_PAYLOAD` (64); see
/// `rust_layout::standard_small_payload_plain` for other sizes.
inline constexpr size_t STANDARD_SMALL_PAYLOAD_BYTES = rust_layout::standard_small_payload_plain(STACK_PAYLOAD_SIZE);

/// `StandardSmallPayload`.
class StandardSmallPayload {
public:
    StandardSmallPayload() = default;
    static StandardSmallPayload make(std::span<const uint8_t> data) {
        StandardSmallPayload out;
        out.inner_ = SmallPayload<STANDARD_INLINE_CAPACITY>::make(data);
        return out;
    }
    static StandardSmallPayload from_arc(SharedSlice<uint8_t> data) {
        StandardSmallPayload out;
        out.inner_ = SmallPayload<STANDARD_INLINE_CAPACITY>::from_arc(std::move(data));
        return out;
    }
    static StandardSmallPayload from_vector(std::vector<uint8_t> data) {
        return from_arc(SharedSlice<uint8_t>::from_vector(std::move(data)));
    }

    std::span<const uint8_t> as_slice() const { return inner_.as_slice(); }
    operator std::span<const uint8_t>() const { return as_slice(); }  // NOLINT
    const uint8_t* data() const { return inner_.data(); }
    size_t size() const { return inner_.size(); }
    size_t len() const { return inner_.size(); }
    bool empty() const { return inner_.empty(); }
    bool is_empty() const { return inner_.empty(); }
    bool is_inline() const { return inner_.is_inline(); }
    SharedSlice<uint8_t> to_arc() const { return inner_.to_arc(); }
    const SharedSlice<uint8_t>* heap() const { return inner_.heap(); }
    Result<void> read_range(size_t offset, std::span<uint8_t> out) const { return inner_.read_range(offset, out); }

    /// `ByteCost::byte_cost`: inline length, or
    /// `size_of::<StandardSmallPayload>() + len` for the heap variant.
    size_t byte_cost() const {
        if (inner_.is_inline()) return inner_.size();
        return STANDARD_SMALL_PAYLOAD_BYTES + inner_.size();
    }

    std::string debug_string() const {
        if (inner_.is_inline()) return inner_.debug_string();
        return "StandardSmallPayload::Heap(" + std::to_string(inner_.size()) + " bytes)";
    }

    friend bool operator==(const StandardSmallPayload& a, const StandardSmallPayload& b) { return a.inner_ == b.inner_; }

private:
    SmallPayload<STANDARD_INLINE_CAPACITY> inner_;
};

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_STORE

}  // namespace config

}  // namespace sedsnet
