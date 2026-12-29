// Port of src/packet_store.rs (`compact-packet-store`, plus the
// `compact-packet-compression` codec): a private, bounded packet arena.
// Live objects are never relocated. Buffers move through handles; a pinned
// view prevents movement until dropped. Large buffers can be excluded from
// compaction. No allocation occurs in plain store/read/pin/compact/drop
// operations after arena construction.
//
// Mapping notes:
// - `Arc<PacketStore>` is `std::shared_ptr<PacketStore>`; `PacketStore`
//   derives `enable_shared_from_this` so `store(&self)` can hand out handles
//   that keep the arena alive, like upstream's `self: &Arc<Self>` methods.
// - `UnsafeCell<u8>` bytes are a plain array behind the arena mutex; only
//   pinned (immovable) slots are read outside the lock.
// - Upstream `expect`/`assert!` failures (handle or pin count overflow, a
//   compressed payload parked as plain) abort.
// - The C ABI functions upstream defines in this file
//   (`seds_packet_store_configure`, `seds_packet_store_compact`,
//   `seds_packet_store_stats`) are defined in packet_store.cpp.
#pragma once

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "error.hpp"
#include "lock.hpp"
#include "shared_slice.hpp"

namespace sedsnet::packet_store {

/// Accounting includes the fixed arena and handle table, not just live
/// payloads (`#[repr(C)]`; the C ABI's `SedsPacketStoreStats`).
struct StoreStats {
    size_t capacity = 0;
    size_t live_bytes = 0;
    size_t largest_gap = 0;
    size_t live_handles = 0;
    size_t pinned_bytes = 0;
    size_t moves = 0;
    size_t rejected = 0;
    size_t reserved_bytes = 0;

    bool operator==(const StoreStats&) const = default;
    /// `Debug`.
    std::string debug_string() const;
};

/// One arena slot (`Slot`, private upstream).
struct Slot {
    size_t offset = 0;
    size_t len = 0;
    size_t refs = 0;
    size_t pins = 0;
    bool compressed = false;
    std::optional<size_t> next;
    size_t source = 0;
};
/// `size_of::<Slot>()` upstream (five words, an `Option<usize>` and a bool):
/// 64 bytes on aarch64-apple-darwin, 32 on thumbv7em-none-eabihf (measured
/// with rustc 1.99.1 on upstream 6b8f12a, `compact-packet-store`).
inline constexpr size_t RUST_SLOT_BYTES = 8 * sizeof(size_t);

/// The arena state (`State`, private upstream).
struct State {
    std::unique_ptr<uint8_t[]> bytes;
    size_t bytes_len = 0;
    std::unique_ptr<Slot[]> slots;
    size_t slots_len = 0;
    size_t movable_limit = 0;
    size_t moves = 0;
    size_t rejected = 0;
    std::optional<size_t> head;

    Result<size_t> reserve(size_t len, bool compressed, size_t source);
    std::optional<size_t> gap(size_t need) const;
    void compact();
};

class StoredBytes;

/// Thread-safe, fixed-capacity arena. Configure it before starting network workers.
/// Embedded access uses SEDSnet's existing telemetry_lock/unlock hooks: they must
/// support nesting, including calls made while a router lock is held.
class PacketStore : public std::enable_shared_from_this<PacketStore> {
public:
    /// Reserve payload bytes and a fixed handle table once. `movable_limit`
    /// excludes larger allocations from compaction (`SIZE_MAX` moves all
    /// sizes). The returned shared pointer is a startup allocation, not a
    /// hot-path one.
    static Result<std::shared_ptr<PacketStore>> make(size_t capacity, size_t handles, size_t movable_limit);

    /// Copy a payload into the arena; compact automatically only if a contiguous
    /// gap is missing. Exhaustion returns an error, never evicts another handle.
    Result<StoredBytes> store(std::span<const uint8_t> bytes);
    /// Coalesce parking of shared Arc owners into one arena handle. The address
    /// is a hint only: content is compared so allocator address reuse cannot
    /// alias unrelated payloads.
    Result<StoredBytes> store_shared(const SharedSlice<uint8_t>& bytes);
    void compact();
    StoreStats stats() const;

    /// `Debug` (prints the stats).
    std::string debug_string() const { return stats().debug_string(); }

    /// The arena state (tests reach the private `state` field).
    lock::RouterMutex<State>& state() { return state_; }

private:
    friend class StoredBytes;
    friend class PinnedBytes;
#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
    friend class PacketCodec;
#endif
    PacketStore() = default;
    Result<StoredBytes> insert(std::span<const uint8_t> bytes, size_t logical, bool compressed, size_t source);

    lock::RouterMutex<State> state_;
};

class PinnedBytes;

/// Shared ownership of one arena slot. Cloning allocates no payload/control block.
class StoredBytes {
public:
    StoredBytes(const StoredBytes& other);
    StoredBytes& operator=(const StoredBytes& other);
    StoredBytes(StoredBytes&& other) noexcept;
    StoredBytes& operator=(StoredBytes&& other) noexcept;
    ~StoredBytes();

    size_t len() const { return len_; }
    bool is_empty() const { return len_ == 0; }
    size_t stored_len() const;
    bool is_compressed() const;
    /// A raw view is available only for plain payloads. Compressed field reads use
    /// read_range instead, so no second full-size decompressed buffer is retained.
    Result<PinnedBytes> pin() const;
    /// Read a plain byte range into caller storage, without allocating.
    Result<void> read_range(size_t offset, std::span<uint8_t> out) const;

    /// `Debug`: `StoredBytes { len: .., stored_len: .. }`.
    std::string debug_string() const;

    /// The slot index (tests reach the private `slot` field).
    std::optional<size_t> slot() const { return slot_; }
    const std::shared_ptr<PacketStore>& store() const { return store_; }

private:
    friend class PacketStore;
    friend class PinnedBytes;
    friend class ParkedPayload;
#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
    friend class PacketCodec;
    PinnedBytes pin_encoded() const;
#endif
    StoredBytes(std::shared_ptr<PacketStore> store, std::optional<size_t> slot, size_t len)
        : store_(std::move(store)), slot_(slot), len_(len) {}
    void release();

    std::shared_ptr<PacketStore> store_;
    std::optional<size_t> slot_;
    size_t len_ = 0;
};

/// Immutable view. Its allocation cannot move, be reused, or disappear until drop.
/// Owned views may be kept for synchronous FFI or asynchronous DMA, but the view
/// must outlive all raw-pointer consumers (and be dropped outside an ISR unless
/// the configured lock hooks permit it).
class PinnedBytes {
public:
    PinnedBytes(const PinnedBytes&) = delete;
    PinnedBytes& operator=(const PinnedBytes&) = delete;
    PinnedBytes(PinnedBytes&& other) noexcept : handle_(std::move(other.handle_)), live_(other.live_) {
        other.live_ = false;
    }
    PinnedBytes& operator=(PinnedBytes&& other) noexcept;
    ~PinnedBytes();

    /// `Deref<Target = [u8]>`.
    std::span<const uint8_t> as_slice() const;
    operator std::span<const uint8_t>() const { return as_slice(); }  // NOLINT(google-explicit-constructor)
    const uint8_t* data() const { return as_slice().data(); }
    size_t size() const { return as_slice().size(); }
    bool empty() const { return size() == 0; }
    bool is_empty() const { return size() == 0; }

private:
    friend class StoredBytes;
    explicit PinnedBytes(StoredBytes handle) : handle_(std::move(handle)), live_(true) {}
    void unpin();

    StoredBytes handle_;
    bool live_ = false;
};

/// Optional process-wide arena for queue parking. Replacing it affects new
/// parking only: old handles retain their original arena until dropped.
void set_default_store(std::shared_ptr<PacketStore> store);
/// (`pub(crate)` upstream.)
std::shared_ptr<PacketStore> default_store();

/// An ordinary slice API pins on first access. Exclusive queue parking releases
/// that pin. Concurrent readers can never invalidate each other's references.
class ParkedPayload {
public:
    /// (`pub(crate)` upstream.) Aborts for a compressed handle.
    explicit ParkedPayload(StoredBytes handle);
    /// `Clone`: a new handle reference with no pinned view.
    ParkedPayload(const ParkedPayload& other) : ParkedPayload(other.handle_) {}
    ParkedPayload& operator=(const ParkedPayload& other);
    ParkedPayload(ParkedPayload&& other) noexcept;
    ParkedPayload& operator=(ParkedPayload&& other) noexcept;
    ~ParkedPayload() = default;

    /// (`pub(crate)` upstream.)
    bool same_owner(const ParkedPayload& other) const;
    size_t len() const { return handle_.len(); }
    bool is_empty() const { return handle_.is_empty(); }
    /// Internal inspection pins only for this call, preserving movability of
    /// queued frames that have no ordinary full-slice consumer.
    template <class F>
    auto with_slice(F&& read) const -> Result<decltype(read(std::span<const uint8_t>()))> {
        auto view = handle_.pin();
        if (view.is_err()) return Err(std::move(view).error());
        return read(view.value().as_slice());
    }
    /// Pins on first access; the pin is kept until `park` or drop.
    std::span<const uint8_t> as_slice() const;
    void park();
    Result<void> read_range(size_t offset, std::span<uint8_t> out) const { return handle_.read_range(offset, out); }
    /// `Debug` (the handle's).
    std::string debug_string() const { return handle_.debug_string(); }

    const StoredBytes& handle() const { return handle_; }

private:
    StoredBytes handle_;
    lock::RouterMutex<std::optional<PinnedBytes>> view_;
};

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
/// Preflight reservation for one bounded codec. Excludes packet arena bytes
/// and caller field output; includes context buffers, scratch and this object.
struct CodecMemory {
    size_t workspace_bytes = 0;
    size_t encode_scratch_bytes = 0;
    size_t decode_scratch_bytes = 0;
    size_t total_bytes = 0;
    bool operator==(const CodecMemory&) const = default;
};

/// Fixed Zstd contexts. Zstd cannot malloc or resize these static workspaces.
/// The word buffers guarantee the required alignment and are never resized.
class PacketCodec {
public:
    static Result<CodecMemory> memory_requirements(size_t chunk);
    /// Reject oversized context reservations before allocating. All codec
    /// allocations happen here; subsequent operations never grow workspace.
    static Result<PacketCodec> make(size_t chunk, size_t workspace_budget);

    /// The fixed allocated capacity, rather than an estimate of live Zstd use.
    size_t workspace_bytes() const { return (encoder_len_ + decoder_len_) * 8; }
    size_t decoded_chunks() const { return decoded_chunks_; }
    size_t primed_workspace_bytes() const { return workspace_bytes(); }
    size_t chunk_bytes() const { return chunk_; }

    /// Two-pass encoding uses only chunk-sized scratch. First measure the
    /// representation; then reserve exactly that many arena bytes and write
    /// directly into its private slot. Encoding errors or insufficient
    /// scratch fall back to plain storage.
    Result<StoredBytes> store(const std::shared_ptr<PacketStore>& store, std::span<const uint8_t> data,
                              std::span<uint8_t> scratch);
    /// Decode only chunks intersecting this field/range. Decoder scratch is
    /// at most chunk bytes; unrelated chunks are skipped without decoding.
    Result<void> read_range(const StoredBytes& handle, size_t offset, std::span<uint8_t> out,
                            std::span<uint8_t> scratch);

private:
    PacketCodec() = default;
    static Result<std::pair<size_t, size_t>> sizes(size_t chunk);
    Result<size_t> encode_chunk(std::span<const uint8_t> raw, std::span<uint8_t> scratch);

    std::unique_ptr<uint64_t[]> encoder_;
    size_t encoder_len_ = 0;
    std::unique_ptr<uint64_t[]> decoder_;
    size_t decoder_len_ = 0;
    size_t chunk_ = 0;
    size_t decoded_chunks_ = 0;
};

/// Owns both reusable scratch buffers and enforces one preflight RAM budget.
/// The budget covers fixed buffers and object size, excluding allocator bookkeeping.
class BoundedPacketCodec {
public:
    static Result<BoundedPacketCodec> make(size_t chunk, size_t memory_budget);
    size_t reserved_bytes() const;
    size_t decoded_chunks() const { return codec_.decoded_chunks(); }
    Result<StoredBytes> store(const std::shared_ptr<PacketStore>& store, std::span<const uint8_t> data) {
        return codec_.store(store, data, std::span<uint8_t>(encode_.get(), encode_len_));
    }
    Result<void> read_range(const StoredBytes& handle, size_t offset, std::span<uint8_t> out) {
        return codec_.read_range(handle, offset, out, std::span<uint8_t>(decode_.get(), decode_len_));
    }

private:
    explicit BoundedPacketCodec(PacketCodec codec) : codec_(std::move(codec)) {}
    PacketCodec codec_;
    std::unique_ptr<uint8_t[]> encode_;
    size_t encode_len_ = 0;
    std::unique_ptr<uint8_t[]> decode_;
    size_t decode_len_ = 0;
};

/// `size_of::<BoundedPacketCodec>()` upstream (four `Vec`s and two `usize`:
/// 14 words: 112 / 56 bytes measured on aarch64-apple-darwin /
/// thumbv7em-none-eabihf with `compact-packet-compression`), counted in a
/// bounded codec's budget.
inline constexpr size_t RUST_BOUNDED_PACKET_CODEC_BYTES = 14 * sizeof(size_t);
#endif  // SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

}  // namespace sedsnet::packet_store

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_STORE
