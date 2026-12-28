// Port of upstream `src/crypto.rs` (sedsnet 11.0.0). See crypto.hpp.

#include "crypto.hpp"

#include <atomic>
#include <cstring>

namespace sedsnet::crypto {

namespace {

constexpr std::size_t MANAGED_CREDENTIAL_BODY_LEN = 48;
constexpr std::uint8_t MANAGED_CREDENTIAL_MAGIC[8] = {'S', 'E', 'D', 'S', 'C', 'R', '1', '\0'};

constexpr std::uint8_t LABEL_MASTER_CREDENTIAL[] = {'S', 'E', 'D', 'S', '-', 'M', 'A', 'S', 'T', 'E', 'R',
                                                    '-', 'C', 'R', 'E', 'D', 'E', 'N', 'T', 'I', 'A', 'L'};
constexpr std::uint8_t LABEL_HMAC_STREAM[] = {'S', 'E', 'D', 'S', '-', 'H', 'M', 'A', 'C',
                                              '-', 'S', 'T', 'R', 'E', 'A', 'M'};
constexpr std::uint8_t LABEL_HMAC_TAG[] = {'S', 'E', 'D', 'S', '-', 'H', 'M', 'A', 'C', '-', 'T', 'A', 'G'};

using Bytes = std::span<const std::uint8_t>;

// Rust's `slice::as_ptr()` is never null, even for an empty slice; a
// `std::span` built from nothing may be. C providers see a non-null pointer
// either way.
const std::uint8_t kEmptyByte = 0;
std::uint8_t kEmptyOut = 0;

const std::uint8_t* nonnull(Bytes s) { return s.data() != nullptr ? s.data() : &kEmptyByte; }
std::uint8_t* nonnull(std::span<std::uint8_t> s) { return s.data() != nullptr ? s.data() : &kEmptyOut; }

/// Overwrite key material so a removed key does not linger in memory.
/// Volatile writes keep the compiler from dropping the stores as dead.
void wipe_bytes(std::uint8_t* bytes, std::size_t len) {
    volatile std::uint8_t* p = bytes;
    for (std::size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

void put_le32(std::uint8_t* out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

void put_le64(std::uint8_t* out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }
}

std::uint32_t get_le32(const std::uint8_t* in) {
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i) {
        v = (v << 8) | in[i];
    }
    return v;
}

std::uint64_t get_le64(const std::uint8_t* in) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | in[i];
    }
    return v;
}

struct Key32 {
    std::uint8_t bytes[32];
};

Key32 normalize_software_key(Bytes raw_key) {
    Key32 key{};
    if (raw_key.size() == 32) {
        std::memcpy(key.bytes, raw_key.data(), 32);
    } else {
        detail::Sha256::digest(raw_key, key.bytes);
    }
    return key;
}

struct SoftwareKey {
    bool present = false;
    std::uint32_t key_id = 0;
    std::uint8_t key[32] = {};
};

struct SoftwareKeyring {
    SoftwareKey keys[SOFTWARE_KEY_SLOTS];

    bool is_registered() const {
        for (const auto& slot : keys) {
            if (slot.present) {
                return true;
            }
        }
        return false;
    }

    std::optional<Key32> get(std::uint32_t key_id) const {
        for (const auto& slot : keys) {
            if (slot.present && slot.key_id == key_id) {
                Key32 out{};
                std::memcpy(out.bytes, slot.key, 32);
                return out;
            }
        }
        return std::nullopt;
    }

    CryptoResult<void> register_key(std::uint32_t key_id, Bytes raw_key) {
        if (raw_key.size() < SOFTWARE_KEY_MIN_LEN) {
            return CryptoError::bad_arg();
        }
        Key32 key = normalize_software_key(raw_key);
        CryptoResult<void> result = CryptoError::size_mismatch();
        SoftwareKey* target = nullptr;
        for (auto& slot : keys) {
            if (slot.present && slot.key_id == key_id) {
                target = &slot;
                break;
            }
        }
        if (target == nullptr) {
            for (auto& slot : keys) {
                if (!slot.present) {
                    target = &slot;
                    break;
                }
            }
        }
        if (target != nullptr) {
            target->present = true;
            target->key_id = key_id;
            std::memcpy(target->key, key.bytes, 32);
            result = CryptoResult<void>{};
        }
        wipe_bytes(key.bytes, sizeof key.bytes);
        return result;
    }

    bool remove(std::uint32_t key_id) {
        for (auto& slot : keys) {
            if (slot.present && slot.key_id == key_id) {
                wipe_bytes(slot.key, sizeof slot.key);
                slot.present = false;
                slot.key_id = 0;
                return true;
            }
        }
        return false;
    }

    void wipe() {
        for (auto& slot : keys) {
            if (slot.present) {
                wipe_bytes(slot.key, sizeof slot.key);
            }
            slot.present = false;
            slot.key_id = 0;
        }
    }
};

// Process-wide registries. As upstream (`static mut`), registration is meant
// for startup before concurrent router/relay work begins.
CCryptographyProvider C_SHIM{};
const CryptographyProvider* RUST_SHIM = nullptr;
SoftwareKeyring SOFTWARE_KEYS{};

CryptoResult<Key32> software_key_for(std::uint32_t key_id) {
    std::optional<Key32> key = SOFTWARE_KEYS.get(key_id);
    if (!key) {
        return CryptoError::bad_arg();
    }
    return *key;
}

void write_managed_credential_body(const ManagedCredential& credential, std::uint8_t* out) {
    std::memcpy(out, MANAGED_CREDENTIAL_MAGIC, 8);
    put_le64(out + 8, credential.subject_id);
    put_le32(out + 16, credential.key_id);
    put_le64(out + 20, credential.epoch);
    put_le64(out + 28, credential.not_before_ms);
    put_le64(out + 36, credential.not_after_ms);
    put_le32(out + 44, credential.permissions);
}

CryptoResult<ManagedCredential> read_managed_credential_body(Bytes bytes) {
    if (bytes.size() != MANAGED_CREDENTIAL_BODY_LEN ||
        std::memcmp(bytes.data(), MANAGED_CREDENTIAL_MAGIC, 8) != 0) {
        return CryptoError::bad_arg();
    }
    const std::uint8_t* b = bytes.data();
    ManagedCredential c;
    c.subject_id = get_le64(b + 8);
    c.key_id = get_le32(b + 16);
    c.epoch = get_le64(b + 20);
    c.not_before_ms = get_le64(b + 28);
    c.not_after_ms = get_le64(b + 36);
    c.permissions = get_le32(b + 44);
    return c;
}

void apply_hmac_stream(const Key32& key,
                       std::uint32_t key_id,
                       Bytes nonce,
                       Bytes aad,
                       Bytes input,
                       std::uint8_t* output) {
    std::uint8_t key_id_bytes[4];
    put_le32(key_id_bytes, key_id);
    std::uint64_t counter = 0;
    std::size_t offset = 0;
    while (offset < input.size()) {
        std::uint8_t counter_bytes[8];
        put_le64(counter_bytes, counter);
        const Bytes chunks[] = {Bytes(LABEL_HMAC_STREAM), Bytes(key_id_bytes), nonce, aad,
                                Bytes(counter_bytes)};
        std::uint8_t block[32];
        detail::hmac_sha256(key.bytes, chunks, block);
        const std::size_t remaining = input.size() - offset;
        const std::size_t take = remaining < sizeof block ? remaining : sizeof block;
        for (std::size_t idx = 0; idx < take; ++idx) {
            output[offset + idx] = static_cast<std::uint8_t>(input[offset + idx] ^ block[idx]);
        }
        offset += take;
        counter += 1;  // wrapping
    }
}

void software_tag(const Key32& key,
                  std::uint32_t key_id,
                  Bytes nonce,
                  Bytes aad,
                  Bytes ciphertext,
                  std::uint8_t out[32]) {
    std::uint8_t key_id_bytes[4];
    put_le32(key_id_bytes, key_id);
    const Bytes chunks[] = {Bytes(LABEL_HMAC_TAG), Bytes(key_id_bytes), nonce, aad, ciphertext};
    detail::hmac_sha256(key.bytes, chunks, out);
}

constexpr std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

}  // namespace

bool CryptoError::operator==(const CryptoError& other) const noexcept {
    if (kind != other.kind) {
        return false;
    }
    if (kind != Kind::HandlerError) {
        return true;
    }
    if (message == other.message) {
        return true;
    }
    if (message == nullptr || other.message == nullptr) {
        return false;
    }
    return std::strcmp(message, other.message) == 0;
}

CryptoResult<SealLengths> seal_with(const CryptographyProvider& provider,
                                    std::uint32_t key_id,
                                    Bytes nonce,
                                    Bytes aad,
                                    Bytes plaintext,
                                    std::span<std::uint8_t> ciphertext_out,
                                    std::span<std::uint8_t> tag_out) {
    return provider.seal(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
}

CryptoResult<std::size_t> open_with(const CryptographyProvider& provider,
                                    std::uint32_t key_id,
                                    Bytes nonce,
                                    Bytes aad,
                                    Bytes ciphertext,
                                    Bytes tag,
                                    std::span<std::uint8_t> plaintext_out) {
    return provider.open(key_id, nonce, aad, ciphertext, tag, plaintext_out);
}

void register_c_cryptography_provider(CCryptographyProvider provider) { C_SHIM = provider; }

void clear_c_cryptography_provider() { register_c_cryptography_provider(CCryptographyProvider{}); }

bool c_cryptography_provider_registered() {
    const CCryptographyProvider provider = C_SHIM;
    return provider.seal != nullptr && provider.open != nullptr;
}

void register_rust_cryptography_provider(const CryptographyProvider* provider) { RUST_SHIM = provider; }

void clear_rust_cryptography_provider() { RUST_SHIM = nullptr; }

bool rust_cryptography_provider_registered() { return RUST_SHIM != nullptr; }

CryptoResult<void> register_software_key(std::uint32_t key_id, Bytes key) {
    // As upstream: mutate a copy, publish it only on success, then wipe the
    // copy so no stray key material stays on the stack.
    SoftwareKeyring keyring = SOFTWARE_KEYS;
    CryptoResult<void> result = keyring.register_key(key_id, key);
    if (result.is_ok()) {
        SOFTWARE_KEYS = keyring;
    }
    keyring.wipe();
    return result;
}

bool remove_software_key(std::uint32_t key_id) { return SOFTWARE_KEYS.remove(key_id); }

bool software_key_registered(std::uint32_t key_id) {
    for (const auto& slot : SOFTWARE_KEYS.keys) {
        if (slot.present && slot.key_id == key_id) {
            return true;
        }
    }
    return false;
}

void clear_software_keys() { SOFTWARE_KEYS.wipe(); }

bool software_crypto_available() { return SOFTWARE_KEYS.is_registered(); }

bool registered_crypto_available() {
    return c_cryptography_provider_registered() || rust_cryptography_provider_registered() ||
           software_crypto_available();
}

CryptoResult<std::size_t> issue_managed_credential(Bytes root_key,
                                                   const ManagedCredential& credential,
                                                   std::span<std::uint8_t> out) {
    if (root_key.size() < SOFTWARE_KEY_MIN_LEN || out.size() < MANAGED_CREDENTIAL_LEN) {
        return CryptoError::bad_arg();
    }
    write_managed_credential_body(credential, out.data());
    const Key32 key = normalize_software_key(root_key);
    const Bytes chunks[] = {Bytes(LABEL_MASTER_CREDENTIAL),
                            Bytes(out.data(), MANAGED_CREDENTIAL_BODY_LEN)};
    std::uint8_t tag[32];
    detail::hmac_sha256(key.bytes, chunks, tag);
    std::memcpy(out.data() + MANAGED_CREDENTIAL_BODY_LEN, tag, sizeof tag);
    return MANAGED_CREDENTIAL_LEN;
}

CryptoResult<ManagedCredential> verify_managed_credential(Bytes root_key,
                                                          Bytes bytes,
                                                          std::uint64_t now_ms) {
    if (root_key.size() < SOFTWARE_KEY_MIN_LEN || bytes.size() != MANAGED_CREDENTIAL_LEN) {
        return CryptoError::bad_arg();
    }
    CryptoResult<ManagedCredential> parsed =
        read_managed_credential_body(bytes.first(MANAGED_CREDENTIAL_BODY_LEN));
    if (!parsed) {
        return parsed.error();
    }
    const ManagedCredential credential = *parsed;
    if (now_ms < credential.not_before_ms || now_ms > credential.not_after_ms) {
        return CryptoError::handler("credential expired");
    }
    const Key32 key = normalize_software_key(root_key);
    const Bytes chunks[] = {Bytes(LABEL_MASTER_CREDENTIAL), bytes.first(MANAGED_CREDENTIAL_BODY_LEN)};
    std::uint8_t expected[32];
    detail::hmac_sha256(key.bytes, chunks, expected);
    if (!detail::constant_time_eq(
            bytes.subspan(MANAGED_CREDENTIAL_BODY_LEN, MANAGED_CREDENTIAL_LEN - MANAGED_CREDENTIAL_BODY_LEN),
            Bytes(expected))) {
        return CryptoError::handler("credential signature");
    }
    return credential;
}

CryptoResult<SealLengths> seal_with_registered_c_provider(std::uint32_t key_id,
                                                          Bytes nonce,
                                                          Bytes aad,
                                                          Bytes plaintext,
                                                          std::span<std::uint8_t> ciphertext_out,
                                                          std::span<std::uint8_t> tag_out) {
    const CCryptographyProvider provider = C_SHIM;
    if (provider.seal == nullptr) {
        return CryptoError::bad_arg();
    }
    std::size_t ciphertext_len = 0;
    std::size_t tag_len = 0;
    const std::int32_t status =
        provider.seal(key_id, nonnull(nonce), nonce.size(), nonnull(aad), aad.size(), nonnull(plaintext),
                      plaintext.size(), nonnull(ciphertext_out), ciphertext_out.size(), &ciphertext_len,
                      nonnull(tag_out), tag_out.size(), &tag_len, provider.user);
    if (status != 0) {
        return CryptoError::handler("crypto seal");
    }
    if (ciphertext_len > ciphertext_out.size() || tag_len > tag_out.size()) {
        return CryptoError::size_mismatch();
    }
    return SealLengths{ciphertext_len, tag_len};
}

CryptoResult<std::size_t> open_with_registered_c_provider(std::uint32_t key_id,
                                                          Bytes nonce,
                                                          Bytes aad,
                                                          Bytes ciphertext,
                                                          Bytes tag,
                                                          std::span<std::uint8_t> plaintext_out) {
    const CCryptographyProvider provider = C_SHIM;
    if (provider.open == nullptr) {
        return CryptoError::bad_arg();
    }
    std::size_t plaintext_len = 0;
    const std::int32_t status =
        provider.open(key_id, nonnull(nonce), nonce.size(), nonnull(aad), aad.size(), nonnull(ciphertext),
                      ciphertext.size(), nonnull(tag), tag.size(), nonnull(plaintext_out),
                      plaintext_out.size(), &plaintext_len, provider.user);
    if (status != 0) {
        return CryptoError::handler("crypto open");
    }
    if (plaintext_len > plaintext_out.size()) {
        return CryptoError::size_mismatch();
    }
    return plaintext_len;
}

CryptoResult<SealLengths> seal_with_registered_crypto(std::uint32_t key_id,
                                                      Bytes nonce,
                                                      Bytes aad,
                                                      Bytes plaintext,
                                                      std::span<std::uint8_t> ciphertext_out,
                                                      std::span<std::uint8_t> tag_out) {
    if (c_cryptography_provider_registered()) {
        return seal_with_registered_c_provider(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
    }
    if (const CryptographyProvider* provider = RUST_SHIM) {
        return seal_with(*provider, key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
    }
    return detail::seal_with_software_key(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
}

CryptoResult<std::size_t> open_with_registered_crypto(std::uint32_t key_id,
                                                      Bytes nonce,
                                                      Bytes aad,
                                                      Bytes ciphertext,
                                                      Bytes tag,
                                                      std::span<std::uint8_t> plaintext_out) {
    if (c_cryptography_provider_registered()) {
        return open_with_registered_c_provider(key_id, nonce, aad, ciphertext, tag, plaintext_out);
    }
    if (const CryptographyProvider* provider = RUST_SHIM) {
        return open_with(*provider, key_id, nonce, aad, ciphertext, tag, plaintext_out);
    }
    return detail::open_with_software_key(key_id, nonce, aad, ciphertext, tag, plaintext_out);
}

namespace detail {

CryptoResult<SealLengths> seal_with_software_key(std::uint32_t key_id,
                                                 Bytes nonce,
                                                 Bytes aad,
                                                 Bytes plaintext,
                                                 std::span<std::uint8_t> ciphertext_out,
                                                 std::span<std::uint8_t> tag_out) {
    if (ciphertext_out.size() < plaintext.size() || tag_out.size() < SOFTWARE_TAG_LEN) {
        return CryptoError::size_mismatch();
    }
    CryptoResult<Key32> key = software_key_for(key_id);
    if (!key) {
        return key.error();
    }
    apply_hmac_stream(*key, key_id, nonce, aad, plaintext, ciphertext_out.data());
    std::uint8_t tag[32];
    software_tag(*key, key_id, nonce, aad, Bytes(ciphertext_out.data(), plaintext.size()), tag);
    std::memcpy(tag_out.data(), tag, SOFTWARE_TAG_LEN);
    return SealLengths{plaintext.size(), SOFTWARE_TAG_LEN};
}

CryptoResult<std::size_t> open_with_software_key(std::uint32_t key_id,
                                                 Bytes nonce,
                                                 Bytes aad,
                                                 Bytes ciphertext,
                                                 Bytes tag,
                                                 std::span<std::uint8_t> plaintext_out) {
    if (plaintext_out.size() < ciphertext.size() || tag.size() != SOFTWARE_TAG_LEN) {
        return CryptoError::size_mismatch();
    }
    CryptoResult<Key32> key = software_key_for(key_id);
    if (!key) {
        return key.error();
    }
    std::uint8_t expected[32];
    software_tag(*key, key_id, nonce, aad, ciphertext, expected);
    if (!constant_time_eq(tag, Bytes(expected, SOFTWARE_TAG_LEN))) {
        return CryptoError::handler("crypto open");
    }
    apply_hmac_stream(*key, key_id, nonce, aad, ciphertext, plaintext_out.data());
    return ciphertext.size();
}

bool constant_time_eq(Bytes a, Bytes b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    std::uint8_t diff = 0;
    for (std::size_t idx = 0; idx < a.size(); ++idx) {
        diff = static_cast<std::uint8_t>(diff | (a[idx] ^ b[idx]));
    }
    return diff == 0;
}

void hmac_sha256(const std::uint8_t key[32], std::span<const Bytes> chunks, std::uint8_t out[32]) noexcept {
    std::uint8_t ipad[64];
    std::uint8_t opad[64];
    std::memset(ipad, 0x36, sizeof ipad);
    std::memset(opad, 0x5c, sizeof opad);
    for (std::size_t idx = 0; idx < 32; ++idx) {
        ipad[idx] ^= key[idx];
        opad[idx] ^= key[idx];
    }

    Sha256 inner;
    inner.update(ipad);
    for (const Bytes& chunk : chunks) {
        inner.update(chunk);
    }
    std::uint8_t inner_hash[32];
    inner.finalize(inner_hash);

    Sha256 outer;
    outer.update(opad);
    outer.update(inner_hash);
    outer.finalize(out);
}

Sha256::Sha256() noexcept
    : state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19},
      buffer_{},
      buffer_len_(0),
      len_bits_(0) {}

void Sha256::digest(Bytes input, std::uint8_t out[32]) noexcept {
    Sha256 hasher;
    hasher.update(input);
    hasher.finalize(out);
}

void Sha256::update(Bytes input) noexcept {
    len_bits_ += static_cast<std::uint64_t>(input.size()) * 8u;  // wrapping
    if (buffer_len_ > 0) {
        const std::size_t room = 64 - buffer_len_;
        const std::size_t take = room < input.size() ? room : input.size();
        if (take > 0) {
            std::memcpy(buffer_ + buffer_len_, input.data(), take);
        }
        buffer_len_ += take;
        input = input.subspan(take);
        if (buffer_len_ == 64) {
            std::uint8_t block[64];
            std::memcpy(block, buffer_, 64);
            compress(block);
            buffer_len_ = 0;
        }
    }
    while (input.size() >= 64) {
        compress(input.data());
        input = input.subspan(64);
    }
    if (!input.empty()) {
        std::memcpy(buffer_, input.data(), input.size());
        buffer_len_ = input.size();
    }
}

void Sha256::finalize(std::uint8_t out[32]) noexcept {
    buffer_[buffer_len_] = 0x80;
    buffer_len_ += 1;
    if (buffer_len_ > 56) {
        std::memset(buffer_ + buffer_len_, 0, 64 - buffer_len_);
        std::uint8_t block[64];
        std::memcpy(block, buffer_, 64);
        compress(block);
        buffer_len_ = 0;
    }
    std::memset(buffer_ + buffer_len_, 0, 56 - buffer_len_);
    for (int i = 0; i < 8; ++i) {
        buffer_[56 + i] = static_cast<std::uint8_t>(len_bits_ >> (56 - 8 * i));
    }
    std::uint8_t block[64];
    std::memcpy(block, buffer_, 64);
    compress(block);

    for (std::size_t idx = 0; idx < 8; ++idx) {
        const std::uint32_t word = state_[idx];
        out[idx * 4] = static_cast<std::uint8_t>(word >> 24);
        out[idx * 4 + 1] = static_cast<std::uint8_t>(word >> 16);
        out[idx * 4 + 2] = static_cast<std::uint8_t>(word >> 8);
        out[idx * 4 + 3] = static_cast<std::uint8_t>(word);
    }
}

void Sha256::compress(const std::uint8_t block[64]) noexcept {
    static constexpr std::uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    std::uint32_t w[64];
    for (std::size_t idx = 0; idx < 16; ++idx) {
        w[idx] = (static_cast<std::uint32_t>(block[idx * 4]) << 24) |
                 (static_cast<std::uint32_t>(block[idx * 4 + 1]) << 16) |
                 (static_cast<std::uint32_t>(block[idx * 4 + 2]) << 8) |
                 static_cast<std::uint32_t>(block[idx * 4 + 3]);
    }
    for (std::size_t idx = 16; idx < 64; ++idx) {
        const std::uint32_t s0 = rotr(w[idx - 15], 7) ^ rotr(w[idx - 15], 18) ^ (w[idx - 15] >> 3);
        const std::uint32_t s1 = rotr(w[idx - 2], 17) ^ rotr(w[idx - 2], 19) ^ (w[idx - 2] >> 10);
        w[idx] = w[idx - 16] + s0 + w[idx - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (std::size_t idx = 0; idx < 64; ++idx) {
        const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + ch + K[idx] + w[idx];
        const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

}  // namespace detail

}  // namespace sedsnet::crypto
