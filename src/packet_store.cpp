// Port of src/packet_store.rs.
#include "packet_store.hpp"
#include "platform.hpp"

#if SEDSNET_FEATURE_COMPACT_PACKET_STORE

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#endif

#ifndef SEDS_ENABLE_COMPACT_PACKET_STORE
#define SEDS_ENABLE_COMPACT_PACKET_STORE 1
#endif
#include "sedsnet.h"

namespace sedsnet::packet_store {

namespace {

TelemetryError pressure() { return TelemetryError::Io("memory pressure"); }

size_t checked_inc(size_t v) {
    if (v == SIZE_MAX) SEDSNET_PANIC("packet handle overflow");  // "packet handle overflow" / "packet pin overflow"
    return v + 1;
}

}  // namespace

std::string StoreStats::debug_string() const {
    return "StoreStats { capacity: " + std::to_string(capacity) + ", live_bytes: " + std::to_string(live_bytes) +
           ", largest_gap: " + std::to_string(largest_gap) + ", live_handles: " + std::to_string(live_handles) +
           ", pinned_bytes: " + std::to_string(pinned_bytes) + ", moves: " + std::to_string(moves) +
           ", rejected: " + std::to_string(rejected) + ", reserved_bytes: " + std::to_string(reserved_bytes) + " }";
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

Result<size_t> State::reserve(size_t len, bool compressed, size_t source) {
    std::optional<size_t> slot;
    for (size_t i = 0; i < slots_len; ++i) {
        if (slots[i].refs == 0) {
            slot = i;
            break;
        }
    }
    if (!slot) {
        rejected += 1;  // wrapping_add
        return Err(pressure());
    }
    std::optional<size_t> offset = gap(len);
    if (!offset) {
        compact();
        offset = gap(len);
    }
    if (!offset) {
        rejected += 1;
        return Err(pressure());
    }
    std::optional<size_t> previous;
    std::optional<size_t> next = head;
    while (next) {
        const size_t i = *next;
        if (slots[i].offset > *offset) break;
        previous = i;
        next = slots[i].next;
    }
    Slot fresh;
    fresh.offset = *offset;
    fresh.len = len;
    fresh.refs = 1;
    fresh.pins = 0;
    fresh.compressed = compressed;
    fresh.next = next;
    fresh.source = source;
    slots[*slot] = fresh;
    if (previous) {
        slots[*previous].next = *slot;
    } else {
        head = *slot;
    }
    return *slot;
}

std::optional<size_t> State::gap(size_t need) const {
    size_t end = 0;
    std::optional<size_t> cursor = head;
    while (cursor) {
        const Slot& slot = slots[*cursor];
        if (slot.offset - end >= need) return end;
        end = slot.offset + slot.len;
        cursor = slot.next;
    }
    if (bytes_len - end >= need) return end;
    return std::nullopt;
}

void State::compact() {
    std::optional<size_t> cursor = head;
    size_t end = 0;
    while (cursor) {
        const size_t i = *cursor;
        const Slot s = slots[i];
        cursor = s.next;
        if (s.pins == 0 && s.len <= movable_limit && s.offset != end) {
            // The destination is a free gap or this slot's old bytes.
            // Ascending traversal never crosses a preceding pinned slot.
            std::memmove(bytes.get() + end, bytes.get() + s.offset, s.len);
            slots[i].offset = end;
            moves += 1;  // wrapping_add
        } else {
            end = s.offset;
        }
        end += s.len;
    }
}

// ---------------------------------------------------------------------------
// PacketStore
// ---------------------------------------------------------------------------

Result<std::shared_ptr<PacketStore>> PacketStore::make(size_t capacity, size_t handles, size_t movable_limit) {
    if (capacity == 0 || handles == 0) return Err(pressure());
    std::unique_ptr<uint8_t[]> bytes(new (std::nothrow) uint8_t[capacity]);
    if (!bytes) return Err(pressure());
    std::memset(bytes.get(), 0, capacity);
    std::unique_ptr<Slot[]> slots(new (std::nothrow) Slot[handles]);
    if (!slots) return Err(pressure());
    std::shared_ptr<PacketStore> store(new (std::nothrow) PacketStore());
    if (!store) return Err(pressure());
    {
        auto st = store->state_.lock();
        st->bytes = std::move(bytes);
        st->bytes_len = capacity;
        st->slots = std::move(slots);
        st->slots_len = handles;
        st->movable_limit = movable_limit;
        st->moves = 0;
        st->rejected = 0;
        st->head.reset();
    }
    return store;
}

Result<StoredBytes> PacketStore::store(std::span<const uint8_t> bytes) { return insert(bytes, bytes.size(), false, 0); }

Result<StoredBytes> PacketStore::store_shared(const SharedSlice<uint8_t>& bytes) {
    return insert(bytes.span(), bytes.size(), false, reinterpret_cast<uintptr_t>(bytes.data()));
}

Result<StoredBytes> PacketStore::insert(std::span<const uint8_t> bytes, size_t logical, bool compressed,
                                        size_t source) {
    std::shared_ptr<PacketStore> self = shared_from_this();
    if (bytes.empty()) return StoredBytes(std::move(self), std::nullopt, logical);
    auto st = state_.lock();
    if (source != 0) {
        for (size_t i = 0; i < st->slots_len; ++i) {
            const Slot& s = st->slots[i];
            if (s.refs != 0 && !s.compressed && s.source == source && s.len == bytes.size() &&
                std::memcmp(st->bytes.get() + s.offset, bytes.data(), s.len) == 0) {
                st->slots[i].refs = checked_inc(st->slots[i].refs);
                return StoredBytes(std::move(self), i, logical);
            }
        }
    }
    auto slot = st->reserve(bytes.size(), compressed, source);
    if (slot.is_err()) return Err(std::move(slot).error());
    const size_t offset = st->slots[slot.value()].offset;
    std::memcpy(st->bytes.get() + offset, bytes.data(), bytes.size());
    return StoredBytes(std::move(self), slot.value(), logical);
}

void PacketStore::compact() { state_.lock()->compact(); }

StoreStats PacketStore::stats() const {
    auto st = state_.lock();
    size_t end = 0;
    size_t largest = 0;
    std::optional<size_t> cursor = st->head;
    while (cursor) {
        const Slot& s = st->slots[*cursor];
        largest = std::max(largest, s.offset - end);
        end = s.offset + s.len;
        cursor = s.next;
    }
    largest = std::max(largest, st->bytes_len - end);
    StoreStats out;
    out.capacity = st->bytes_len;
    for (size_t i = 0; i < st->slots_len; ++i) {
        const Slot& s = st->slots[i];
        if (s.refs != 0) {
            out.live_bytes += s.len;
            out.live_handles += 1;
            if (s.pins != 0) out.pinned_bytes += s.len;
        }
    }
    out.largest_gap = largest;
    out.moves = st->moves;
    out.rejected = st->rejected;
    out.reserved_bytes = st->bytes_len + st->slots_len * RUST_SLOT_BYTES;
    return out;
}

// ---------------------------------------------------------------------------
// StoredBytes
// ---------------------------------------------------------------------------

StoredBytes::StoredBytes(const StoredBytes& other) : store_(other.store_), slot_(other.slot_), len_(other.len_) {
    if (slot_) {
        auto st = store_->state_.lock();
        st->slots[*slot_].refs = checked_inc(st->slots[*slot_].refs);
    }
}

StoredBytes& StoredBytes::operator=(const StoredBytes& other) {
    if (this != &other) {
        StoredBytes copy(other);
        *this = std::move(copy);
    }
    return *this;
}

StoredBytes::StoredBytes(StoredBytes&& other) noexcept
    : store_(std::move(other.store_)), slot_(std::exchange(other.slot_, std::nullopt)), len_(other.len_) {}

StoredBytes& StoredBytes::operator=(StoredBytes&& other) noexcept {
    if (this != &other) {
        release();
        store_ = std::move(other.store_);
        slot_ = std::exchange(other.slot_, std::nullopt);
        len_ = other.len_;
    }
    return *this;
}

StoredBytes::~StoredBytes() { release(); }

void StoredBytes::release() {
    if (!slot_ || !store_) return;
    const size_t i = *slot_;
    slot_.reset();
    auto st = store_->state_.lock();
    st->slots[i].refs -= 1;
    if (st->slots[i].refs == 0) {
        if (st->head == std::optional<size_t>(i)) {
            st->head = st->slots[i].next;
        } else {
            std::optional<size_t> cursor = st->head;
            while (cursor) {
                const size_t previous = *cursor;
                if (st->slots[previous].next == std::optional<size_t>(i)) {
                    st->slots[previous].next = st->slots[i].next;
                    break;
                }
                cursor = st->slots[previous].next;
            }
        }
        st->slots[i] = Slot{};
    }
}

size_t StoredBytes::stored_len() const {
    if (!slot_) return 0;
    return store_->state_.lock()->slots[*slot_].len;
}

bool StoredBytes::is_compressed() const {
    if (!slot_) return false;
    return store_->state_.lock()->slots[*slot_].compressed;
}

Result<PinnedBytes> StoredBytes::pin() const {
    if (slot_) {
        auto st = store_->state_.lock();
        if (st->slots[*slot_].compressed) {
            return Err(TelemetryError::Io("compressed payload requires range decoding"));
        }
        st->slots[*slot_].pins = checked_inc(st->slots[*slot_].pins);
    }
    return PinnedBytes(StoredBytes(*this));
}

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION
PinnedBytes StoredBytes::pin_encoded() const {
    if (slot_) {
        auto st = store_->state_.lock();
        st->slots[*slot_].pins = checked_inc(st->slots[*slot_].pins);
    }
    return PinnedBytes(StoredBytes(*this));
}
#endif

Result<void> StoredBytes::read_range(size_t offset, std::span<uint8_t> out) const {
    if (offset > SIZE_MAX - out.size() || offset + out.size() > len_) {
        return Err(TelemetryError::Unpack("payload range out of bounds"));
    }
    SEDS_TRY_ASSIGN(auto view, pin());
    auto bytes = view.as_slice();
    if (!out.empty()) std::memcpy(out.data(), bytes.data() + offset, out.size());
    return Ok();
}

std::string StoredBytes::debug_string() const {
    return "StoredBytes { len: " + std::to_string(len_) + ", stored_len: " + std::to_string(stored_len()) + " }";
}

// ---------------------------------------------------------------------------
// PinnedBytes
// ---------------------------------------------------------------------------

PinnedBytes& PinnedBytes::operator=(PinnedBytes&& other) noexcept {
    if (this != &other) {
        unpin();
        handle_ = std::move(other.handle_);
        live_ = std::exchange(other.live_, false);
    }
    return *this;
}

PinnedBytes::~PinnedBytes() { unpin(); }

void PinnedBytes::unpin() {
    if (!live_) return;
    live_ = false;
    if (handle_.slot_) handle_.store_->state_.lock()->slots[*handle_.slot_].pins -= 1;
}

std::span<const uint8_t> PinnedBytes::as_slice() const {
    if (!handle_.slot_) return {};
    auto st = handle_.store_->state_.lock();
    const Slot& s = st->slots[*handle_.slot_];
    return std::span<const uint8_t>(st->bytes.get() + s.offset, s.len);
}

// ---------------------------------------------------------------------------
// Default store
// ---------------------------------------------------------------------------

namespace {
lock::RouterMutex<std::shared_ptr<PacketStore>>& default_store_cell() {
    static lock::RouterMutex<std::shared_ptr<PacketStore>> cell;
    return cell;
}
}  // namespace

void set_default_store(std::shared_ptr<PacketStore> store) {
    std::shared_ptr<PacketStore> old;
    {
        auto guard = default_store_cell().lock();
        old = std::exchange(*guard, std::move(store));
    }
}

std::shared_ptr<PacketStore> default_store() { return *default_store_cell().lock(); }

// ---------------------------------------------------------------------------
// ParkedPayload
// ---------------------------------------------------------------------------

ParkedPayload::ParkedPayload(StoredBytes handle) : handle_(std::move(handle)) {
    if (handle_.is_compressed()) SEDSNET_PANIC("assertion failed: assert!(!handle.is_compressed())");  // assert!(!handle.is_compressed())
}

ParkedPayload& ParkedPayload::operator=(const ParkedPayload& other) {
    if (this != &other) {
        ParkedPayload copy(other);
        *this = std::move(copy);
    }
    return *this;
}

ParkedPayload::ParkedPayload(ParkedPayload&& other) noexcept : handle_(std::move(other.handle_)) {
    std::optional<PinnedBytes> view = std::move(*other.view_.lock());
    *view_.lock() = std::move(view);
}

ParkedPayload& ParkedPayload::operator=(ParkedPayload&& other) noexcept {
    if (this != &other) {
        std::optional<PinnedBytes> view = std::move(*other.view_.lock());
        // Release this payload's pin before its handle reference.
        { *view_.lock() = std::move(view); }
        handle_ = std::move(other.handle_);
    }
    return *this;
}

bool ParkedPayload::same_owner(const ParkedPayload& other) const {
    return handle_.store_.get() == other.handle_.store_.get() && handle_.slot_.has_value() &&
           handle_.slot_ == other.handle_.slot_ && handle_.len_ == other.handle_.len_;
}

std::span<const uint8_t> ParkedPayload::as_slice() const {
    auto view = view_.lock();
    if (!view->has_value()) {
        auto pinned = handle_.pin();
        if (pinned.is_err()) SEDSNET_PANIC("plain parked payload");  // "plain parked payload"
        view->emplace(std::move(pinned).value());
    }
    // The pin remains in self until an exclusive park releases it or self is
    // dropped, so the returned view cannot overlap unpinning.
    return (*view)->as_slice();
}

void ParkedPayload::park() {
    std::optional<PinnedBytes> released;
    {
        auto view = view_.lock();
        released = std::move(*view);
        view->reset();
    }
}

// ---------------------------------------------------------------------------
// Compression
// ---------------------------------------------------------------------------

#if SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

namespace {

Result<size_t> zstd_result(size_t n) {
    if (ZSTD_isError(n) != 0) return Err(TelemetryError::Io("fixed codec workspace exhausted"));
    return n;
}

Result<size_t> aligned_size(size_t bytes) {
    if (bytes > SIZE_MAX - 7) return Err(pressure());
    return (bytes + 7) & ~size_t{7};
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

}  // namespace

Result<std::pair<size_t, size_t>> PacketCodec::sizes(size_t chunk) {
    if (chunk == 0 || chunk > UINT32_MAX) return Err(TelemetryError::Io("invalid compression chunk size"));
    // Use exactly the same compression parameters as the static context
    // below, no dictionary.
    const ZSTD_compressionParameters params = ZSTD_getCParams(1, static_cast<unsigned long long>(chunk), 0);
    SEDS_TRY_ASSIGN(size_t encoder, zstd_result(ZSTD_estimateCCtxSize_usingCParams(params)));
    SEDS_TRY_ASSIGN(size_t decoder, zstd_result(ZSTD_estimateDCtxSize()));
    SEDS_TRY_ASSIGN(size_t enc, aligned_size(encoder));
    SEDS_TRY_ASSIGN(size_t dec, aligned_size(decoder));
    return std::make_pair(enc, dec);
}

Result<CodecMemory> PacketCodec::memory_requirements(size_t chunk) {
    SEDS_TRY_ASSIGN(auto sz, sizes(chunk));
    const auto [encoder, decoder] = sz;
    if (encoder > SIZE_MAX - decoder) return Err(pressure());
    CodecMemory out;
    out.workspace_bytes = encoder + decoder;
    out.encode_scratch_bytes = ZSTD_compressBound(chunk);
    out.decode_scratch_bytes = chunk;
    size_t total = out.workspace_bytes;
    for (size_t add : {out.encode_scratch_bytes, out.decode_scratch_bytes, RUST_BOUNDED_PACKET_CODEC_BYTES}) {
        if (total > SIZE_MAX - add) return Err(pressure());
        total += add;
    }
    out.total_bytes = total;
    return out;
}

Result<PacketCodec> PacketCodec::make(size_t chunk, size_t workspace_budget) {
    SEDS_TRY_ASSIGN(auto sz, sizes(chunk));
    const auto [enc, dec] = sz;
    if (enc > SIZE_MAX - dec) return Err(pressure());
    if (enc + dec > workspace_budget) return Err(TelemetryError::Io("codec workspace exceeds budget"));
    PacketCodec codec;
    codec.encoder_len_ = enc / 8;
    codec.encoder_.reset(new (std::nothrow) uint64_t[codec.encoder_len_]());
    if (!codec.encoder_) return Err(pressure());
    codec.decoder_len_ = dec / 8;
    codec.decoder_.reset(new (std::nothrow) uint64_t[codec.decoder_len_]());
    if (!codec.decoder_) return Err(pressure());
    // Both buffers are 8-byte aligned, correctly sized, and owned until codec
    // drop. Static initialization never allocates internally.
    ZSTD_CCtx* c = ZSTD_initStaticCCtx(codec.encoder_.get(), enc);
    ZSTD_DCtx* d = ZSTD_initStaticDCtx(codec.decoder_.get(), dec);
    if (c == nullptr || d == nullptr) return Err(pressure());
    const ZSTD_compressionParameters params = ZSTD_getCParams(1, static_cast<unsigned long long>(chunk), 0);
    SEDS_TRY(zstd_result(ZSTD_CCtx_setCParams(c, params)));
    codec.chunk_ = chunk;
    codec.decoded_chunks_ = 0;
    if (codec.workspace_bytes() > workspace_budget) return Err(pressure());
    return codec;
}

Result<size_t> PacketCodec::encode_chunk(std::span<const uint8_t> raw, std::span<uint8_t> scratch) {
    if (scratch.size() < raw.size()) return Err(TelemetryError::Io("encode scratch too small"));
    // Pointers are derived per call: the static context lives at the start
    // of the encoder words.
    const size_t n = ZSTD_compress2(reinterpret_cast<ZSTD_CCtx*>(encoder_.get()), scratch.data(), scratch.size(),
                                    raw.data(), raw.size());
    auto checked = zstd_result(n);
    if (checked.is_ok() && checked.value() < raw.size()) return checked.value();
    if (!raw.empty()) std::memcpy(scratch.data(), raw.data(), raw.size());
    return raw.size();
}

Result<StoredBytes> PacketCodec::store(const std::shared_ptr<PacketStore>& store, std::span<const uint8_t> data,
                                       std::span<uint8_t> scratch) {
    if (data.empty() || scratch.size() < std::min(chunk_, data.size())) return store->store(data);
    size_t used = 0;
    for (size_t at = 0; at < data.size(); at += chunk_) {
        auto raw = data.subspan(at, std::min(chunk_, data.size() - at));
        SEDS_TRY_ASSIGN(size_t n, encode_chunk(raw, scratch));
        if (used > SIZE_MAX - 8 || used + 8 > SIZE_MAX - n || used + 8 + n >= data.size()) return store->store(data);
        used = used + 8 + n;
    }
    Result<size_t> reserved = store->state_.lock()->reserve(used, true, 0);
    if (reserved.is_err()) return Err(std::move(reserved).error());
    const size_t slot = reserved.value();
    StoredBytes handle(store, slot, data.size());
    Result<void> result = [&]() -> Result<void> {
        auto st = store->state_.lock();
        const size_t offset = st->slots[slot].offset;
        size_t cursor = 0;
        for (size_t at = 0; at < data.size(); at += chunk_) {
            auto raw = data.subspan(at, std::min(chunk_, data.size() - at));
            SEDS_TRY_ASSIGN(size_t n, encode_chunk(raw, scratch));
            if (cursor > SIZE_MAX - 8 || cursor + 8 > SIZE_MAX - n || cursor + 8 + n > used) {
                return Err(TelemetryError::Io("codec size changed"));
            }
            // This slot is private, unpinned and lock-protected; every write
            // is checked within its exact reserved length.
            uint8_t* dst = st->bytes.get() + offset + cursor;
            write_u32_le(dst, static_cast<uint32_t>(raw.size()));
            write_u32_le(dst + 4, static_cast<uint32_t>(n));
            std::memcpy(dst + 8, scratch.data(), n);
            cursor = cursor + 8 + n;
        }
        if (cursor != used) return Err(TelemetryError::Io("codec size changed"));
        return Ok();
    }();
    // Drop/rollback happens only after the arena lock above is released.
    SEDS_TRY(result);
    return handle;
}

Result<void> PacketCodec::read_range(const StoredBytes& handle, size_t offset, std::span<uint8_t> out,
                                     std::span<uint8_t> scratch) {
    if (offset > SIZE_MAX - out.size() || offset + out.size() > handle.len()) {
        return Err(TelemetryError::Unpack("payload range out of bounds"));
    }
    const size_t end = offset + out.size();
    if (!handle.is_compressed()) return handle.read_range(offset, out);
    if (out.empty()) return Ok();
    PinnedBytes pinned = handle.pin_encoded();
    const std::span<const uint8_t> view = pinned.as_slice();
    size_t cursor = 0;
    size_t logical = 0;
    while (logical < end) {
        if (cursor > view.size() || view.size() - cursor < 8) return Err(TelemetryError::Unpack("invalid stored chunk"));
        const size_t raw = read_u32_le(view.data() + cursor);
        const size_t n = read_u32_le(view.data() + cursor + 4);
        cursor += 8;
        if (cursor > view.size() || view.size() - cursor < n) return Err(TelemetryError::Unpack("invalid stored chunk"));
        const std::span<const uint8_t> bytes = view.subspan(cursor, n);
        if (raw == 0 || raw > chunk_ || n > raw || n == 0) {
            return Err(TelemetryError::Unpack("invalid stored chunk size"));
        }
        if (logical + raw > offset) {
            std::span<const uint8_t> decoded;
            if (n == raw) {
                decoded = bytes;
            } else {
                if (scratch.size() < raw) return Err(TelemetryError::Io("field decode scratch too small"));
                const size_t r = ZSTD_decompressDCtx(reinterpret_cast<ZSTD_DCtx*>(decoder_.get()), scratch.data(),
                                                     raw, bytes.data(), bytes.size());
                if (zstd_result(r).is_err()) return Err(TelemetryError::Unpack("stored chunk decode failed"));
                if (r != raw) return Err(TelemetryError::Unpack("stored chunk size mismatch"));
                decoded_chunks_ += 1;  // wrapping_add
                decoded = std::span<const uint8_t>(scratch.data(), raw);
            }
            const size_t from = std::max(offset, logical);
            const size_t to = std::min(end, logical + raw);
            std::memcpy(out.data() + (from - offset), decoded.data() + (from - logical), to - from);
        }
        cursor += n;
        logical += raw;
    }
    return Ok();
}

Result<BoundedPacketCodec> BoundedPacketCodec::make(size_t chunk, size_t memory_budget) {
    SEDS_TRY_ASSIGN(auto required, PacketCodec::memory_requirements(chunk));
    if (required.total_bytes > memory_budget) return Err(TelemetryError::Io("codec memory exceeds budget"));
    SEDS_TRY_ASSIGN(auto codec, PacketCodec::make(chunk, required.workspace_bytes));
    BoundedPacketCodec out(std::move(codec));
    out.encode_.reset(new (std::nothrow) uint8_t[required.encode_scratch_bytes == 0 ? 1 : required.encode_scratch_bytes]());
    if (!out.encode_) return Err(pressure());
    out.encode_len_ = required.encode_scratch_bytes;
    out.decode_.reset(new (std::nothrow) uint8_t[required.decode_scratch_bytes == 0 ? 1 : required.decode_scratch_bytes]());
    if (!out.decode_) return Err(pressure());
    out.decode_len_ = required.decode_scratch_bytes;
    if (out.reserved_bytes() > memory_budget) return Err(pressure());
    return out;
}

size_t BoundedPacketCodec::reserved_bytes() const {
    return codec_.workspace_bytes() + encode_len_ + decode_len_ + RUST_BOUNDED_PACKET_CODEC_BYTES;
}

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_COMPRESSION

}  // namespace sedsnet::packet_store

// ---------------------------------------------------------------------------
// C ABI (defined in packet_store.rs upstream)
// ---------------------------------------------------------------------------

static_assert(sizeof(SedsPacketStoreStats) == sizeof(sedsnet::packet_store::StoreStats),
              "StoreStats is the C ABI's SedsPacketStoreStats");

/// Configure the default arena before worker startup. A zero capacity disables
/// parking for new items; existing handles retain their old arena safely.
/// Status matches SEDS_OK (0) / SEDS_IO (-14).
extern "C" SEDSNET_EXPORT int32_t seds_packet_store_configure(size_t capacity, size_t handles, size_t movable_limit) {
    using namespace sedsnet;
    if (capacity == 0) {
        packet_store::set_default_store(nullptr);
        return 0;
    }
    auto store = packet_store::PacketStore::make(capacity, handles, movable_limit);
    if (store.is_err()) return static_cast<int32_t>(TelemetryErrorCode::Io);
    packet_store::set_default_store(std::move(store).value());
    return 0;
}

extern "C" SEDSNET_EXPORT void seds_packet_store_compact(void) {
    if (auto store = sedsnet::packet_store::default_store()) store->compact();
}

/// Copy statistics for the current default arena. No allocation.
extern "C" SEDSNET_EXPORT int32_t seds_packet_store_stats(SedsPacketStoreStats* out) {
    using namespace sedsnet;
    if (out == nullptr) return static_cast<int32_t>(TelemetryErrorCode::BadArg);
    auto store = packet_store::default_store();
    if (!store) return static_cast<int32_t>(TelemetryErrorCode::Io);
    const packet_store::StoreStats stats = store->stats();
    out->capacity = stats.capacity;
    out->live_bytes = stats.live_bytes;
    out->largest_gap = stats.largest_gap;
    out->live_handles = stats.live_handles;
    out->pinned_bytes = stats.pinned_bytes;
    out->moves = stats.moves;
    out->rejected = stats.rejected;
    out->reserved_bytes = stats.reserved_bytes;
    return 0;
}

#endif  // SEDSNET_FEATURE_COMPACT_PACKET_STORE
