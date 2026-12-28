// Port of src/crypto.rs.
#include "crypto.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>

namespace sedsnet::crypto {

namespace {

constexpr size_t MANAGED_CREDENTIAL_BODY_LEN = 48;
constexpr uint8_t MANAGED_CREDENTIAL_MAGIC[8] = {'S', 'E', 'D', 'S', 'C', 'R', '1', '\0'};

using Key32 = std::array<uint8_t, 32>;

/// `b"..."` byte-string literal (without the trailing NUL of a C string).
template <size_t N>
std::span<const uint8_t> bstr(const char (&s)[N]) {
    return {reinterpret_cast<const uint8_t*>(s), N - 1};
}

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

constexpr uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

constexpr uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32U - n)); }

class Sha256 {
public:
    static std::array<uint8_t, 32> digest(std::span<const uint8_t> input) {
        Sha256 hasher;
        hasher.update(input);
        return hasher.finalize();
    }

    void update(std::span<const uint8_t> input) {
        len_bits_ += static_cast<uint64_t>(input.size()) * 8U;  // wrapping
        if (buffer_len_ > 0) {
            const size_t take = std::min<size_t>(64 - buffer_len_, input.size());
            if (take > 0) std::memcpy(buffer_ + buffer_len_, input.data(), take);
            buffer_len_ += take;
            input = input.subspan(take);
            if (buffer_len_ == 64) {
                compress(buffer_);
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

    std::array<uint8_t, 32> finalize() {
        buffer_[buffer_len_] = 0x80;
        buffer_len_ += 1;
        if (buffer_len_ > 56) {
            std::memset(buffer_ + buffer_len_, 0, 64 - buffer_len_);
            compress(buffer_);
            buffer_len_ = 0;
        }
        std::memset(buffer_ + buffer_len_, 0, 56 - buffer_len_);
        for (int i = 0; i < 8; ++i) {
            buffer_[56 + i] = static_cast<uint8_t>(len_bits_ >> (56 - 8 * i));
        }
        compress(buffer_);

        std::array<uint8_t, 32> out{};
        for (size_t idx = 0; idx < 8; ++idx) {
            const uint32_t word = state_[idx];
            out[idx * 4] = static_cast<uint8_t>(word >> 24);
            out[idx * 4 + 1] = static_cast<uint8_t>(word >> 16);
            out[idx * 4 + 2] = static_cast<uint8_t>(word >> 8);
            out[idx * 4 + 3] = static_cast<uint8_t>(word);
        }
        return out;
    }

private:
    void compress(const uint8_t* block) {
        uint32_t w[64];
        for (size_t idx = 0; idx < 16; ++idx) {
            w[idx] = (static_cast<uint32_t>(block[idx * 4]) << 24) |
                     (static_cast<uint32_t>(block[idx * 4 + 1]) << 16) |
                     (static_cast<uint32_t>(block[idx * 4 + 2]) << 8) |
                     static_cast<uint32_t>(block[idx * 4 + 3]);
        }
        for (size_t idx = 16; idx < 64; ++idx) {
            const uint32_t s0 = rotr(w[idx - 15], 7) ^ rotr(w[idx - 15], 18) ^ (w[idx - 15] >> 3);
            const uint32_t s1 = rotr(w[idx - 2], 17) ^ rotr(w[idx - 2], 19) ^ (w[idx - 2] >> 10);
            w[idx] = w[idx - 16] + s0 + w[idx - 7] + s1;
        }

        uint32_t a = state_[0];
        uint32_t b = state_[1];
        uint32_t c = state_[2];
        uint32_t d = state_[3];
        uint32_t e = state_[4];
        uint32_t f = state_[5];
        uint32_t g = state_[6];
        uint32_t h = state_[7];

        for (size_t idx = 0; idx < 64; ++idx) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + s1 + ch + K[idx] + w[idx];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;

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

    uint32_t state_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                          0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buffer_[64] = {};
    size_t buffer_len_ = 0;
    uint64_t len_bits_ = 0;
};

// ---------------------------------------------------------------------------
// Little-endian helpers
// ---------------------------------------------------------------------------

template <class T>
void put_le(uint8_t* out, T value) {
    for (size_t i = 0; i < sizeof(T); ++i) {
        out[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

template <class T>
T get_le(const uint8_t* in) {
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
        value |= static_cast<T>(in[i]) << (8 * i);
    }
    return value;
}

template <class T>
std::array<uint8_t, sizeof(T)> to_le_bytes(T value) {
    std::array<uint8_t, sizeof(T)> out{};
    put_le(out.data(), value);
    return out;
}

// ---------------------------------------------------------------------------
// Global provider slots (upstream `static mut`)
// ---------------------------------------------------------------------------

CCryptographyProvider C_SHIM{nullptr, nullptr, nullptr};

const CryptographyProvider* RUST_SHIM = nullptr;

struct SoftwareKey {
    uint32_t key_id;
    std::array<uint8_t, 32> key;
};

struct SoftwareKeyring {
    std::array<std::optional<SoftwareKey>, SOFTWARE_KEY_SLOTS> keys{};

    bool is_registered() const {
        return std::any_of(keys.begin(), keys.end(), [](const auto& slot) { return slot.has_value(); });
    }

    std::optional<std::array<uint8_t, 32>> get(uint32_t key_id) const {
        for (const auto& slot : keys) {
            if (slot && slot->key_id == key_id) return slot->key;
        }
        return std::nullopt;
    }

    Result<void> register_key(uint32_t key_id, std::span<const uint8_t> raw_key) {
        if (raw_key.size() < SOFTWARE_KEY_MIN_LEN) {
            return Err(TelemetryError::BadArg());
        }
        const std::array<uint8_t, 32> key = detail::normalize_software_key(raw_key);
        for (auto& slot : keys) {
            if (slot && slot->key_id == key_id) {
                slot = SoftwareKey{key_id, key};
                return Ok();
            }
        }
        for (auto& slot : keys) {
            if (!slot) {
                slot = SoftwareKey{key_id, key};
                return Ok();
            }
        }
        return Err(TelemetryError::SizeMismatchError());
    }

    bool remove(uint32_t key_id) {
        for (auto& slot : keys) {
            if (slot && slot->key_id == key_id) {
                detail::wipe_bytes(slot->key);
                slot.reset();
                return true;
            }
        }
        return false;
    }

    void wipe() {
        for (auto& slot : keys) {
            if (slot) detail::wipe_bytes(slot->key);
            slot.reset();
        }
    }
};

SoftwareKeyring SOFTWARE_KEYS{};

Result<std::array<uint8_t, 32>> software_key_for(uint32_t key_id) {
    std::optional<std::array<uint8_t, 32>> key = SOFTWARE_KEYS.get(key_id);
    if (!key) return Err(TelemetryError::BadArg());
    return *key;
}

void write_managed_credential_body(const ManagedCredential& credential, uint8_t* out) {
    std::memcpy(out, MANAGED_CREDENTIAL_MAGIC, 8);
    put_le<uint64_t>(out + 8, credential.subject_id);
    put_le<uint32_t>(out + 16, credential.key_id);
    put_le<uint64_t>(out + 20, credential.epoch);
    put_le<uint64_t>(out + 28, credential.not_before_ms);
    put_le<uint64_t>(out + 36, credential.not_after_ms);
    put_le<uint32_t>(out + 44, credential.permissions);
}

Result<ManagedCredential> read_managed_credential_body(std::span<const uint8_t> bytes) {
    if (bytes.size() != MANAGED_CREDENTIAL_BODY_LEN ||
        std::memcmp(bytes.data(), MANAGED_CREDENTIAL_MAGIC, 8) != 0) {
        return Err(TelemetryError::BadArg());
    }
    const uint8_t* b = bytes.data();
    ManagedCredential credential;
    credential.subject_id = get_le<uint64_t>(b + 8);
    credential.key_id = get_le<uint32_t>(b + 16);
    credential.epoch = get_le<uint64_t>(b + 20);
    credential.not_before_ms = get_le<uint64_t>(b + 28);
    credential.not_after_ms = get_le<uint64_t>(b + 36);
    credential.permissions = get_le<uint32_t>(b + 44);
    return credential;
}

void apply_hmac_stream(const std::array<uint8_t, 32>& key,
                       uint32_t key_id,
                       std::span<const uint8_t> nonce,
                       std::span<const uint8_t> aad,
                       std::span<const uint8_t> input,
                       std::span<uint8_t> output) {
    const auto key_id_bytes = to_le_bytes<uint32_t>(key_id);
    uint64_t counter = 0;
    size_t offset = 0;
    while (offset < input.size()) {
        const auto counter_bytes = to_le_bytes<uint64_t>(counter);
        const std::array<uint8_t, 32> block = detail::hmac_sha256(
            key, {bstr("SEDS-HMAC-STREAM"), key_id_bytes, nonce, aad, counter_bytes});
        const size_t remaining = input.size() - offset;
        const size_t take = std::min(remaining, block.size());
        for (size_t idx = 0; idx < take; ++idx) {
            output[offset + idx] = static_cast<uint8_t>(input[offset + idx] ^ block[idx]);
        }
        offset += take;
        counter += 1;  // wrapping
    }
}

std::array<uint8_t, 32> software_tag(const std::array<uint8_t, 32>& key,
                                     uint32_t key_id,
                                     std::span<const uint8_t> nonce,
                                     std::span<const uint8_t> aad,
                                     std::span<const uint8_t> ciphertext) {
    const auto key_id_bytes = to_le_bytes<uint32_t>(key_id);
    return detail::hmac_sha256(key, {bstr("SEDS-HMAC-TAG"), key_id_bytes, nonce, aad, ciphertext});
}

}  // namespace

// ---------------------------------------------------------------------------
// detail (module-private upstream)
// ---------------------------------------------------------------------------

namespace detail {

void wipe_bytes(std::span<uint8_t> bytes) {
    volatile uint8_t* p = bytes.data();
    for (size_t i = 0; i < bytes.size(); ++i) {
        p[i] = 0;
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

bool constant_time_eq(std::span<const uint8_t> a, std::span<const uint8_t> b) {
    if (a.size() != b.size()) {
        return false;
    }
    uint8_t diff = 0;
    for (size_t idx = 0; idx < a.size(); ++idx) {
        diff = static_cast<uint8_t>(diff | (a[idx] ^ b[idx]));
    }
    return diff == 0;
}

std::array<uint8_t, 32> sha256_digest(std::span<const uint8_t> input) { return Sha256::digest(input); }

std::array<uint8_t, 32> hmac_sha256(const std::array<uint8_t, 32>& key,
                                    std::initializer_list<std::span<const uint8_t>> chunks) {
    uint8_t ipad[64];
    uint8_t opad[64];
    std::memset(ipad, 0x36, sizeof(ipad));
    std::memset(opad, 0x5c, sizeof(opad));
    for (size_t idx = 0; idx < key.size(); ++idx) {
        ipad[idx] ^= key[idx];
        opad[idx] ^= key[idx];
    }

    Sha256 inner;
    inner.update(ipad);
    for (const auto& chunk : chunks) {
        inner.update(chunk);
    }
    const std::array<uint8_t, 32> inner_hash = inner.finalize();

    Sha256 outer;
    outer.update(opad);
    outer.update(inner_hash);
    return outer.finalize();
}

std::array<uint8_t, 32> normalize_software_key(std::span<const uint8_t> raw_key) {
    if (raw_key.size() == 32) {
        std::array<uint8_t, 32> key{};
        std::memcpy(key.data(), raw_key.data(), 32);
        return key;
    }
    return Sha256::digest(raw_key);
}

Result<std::pair<size_t, size_t>> seal_with_software_key(uint32_t key_id,
                                                         std::span<const uint8_t> nonce,
                                                         std::span<const uint8_t> aad,
                                                         std::span<const uint8_t> plaintext,
                                                         std::span<uint8_t> ciphertext_out,
                                                         std::span<uint8_t> tag_out) {
    if (ciphertext_out.size() < plaintext.size() || tag_out.size() < SOFTWARE_TAG_LEN) {
        return Err(TelemetryError::SizeMismatchError());
    }
    SEDS_TRY_ASSIGN(const Key32 key, software_key_for(key_id));
    apply_hmac_stream(key, key_id, nonce, aad, plaintext, ciphertext_out);
    const std::array<uint8_t, 32> tag =
        software_tag(key, key_id, nonce, aad, ciphertext_out.first(plaintext.size()));
    std::memcpy(tag_out.data(), tag.data(), SOFTWARE_TAG_LEN);
    return std::pair<size_t, size_t>{plaintext.size(), SOFTWARE_TAG_LEN};
}

Result<size_t> open_with_software_key(uint32_t key_id,
                                      std::span<const uint8_t> nonce,
                                      std::span<const uint8_t> aad,
                                      std::span<const uint8_t> ciphertext,
                                      std::span<const uint8_t> tag,
                                      std::span<uint8_t> plaintext_out) {
    if (plaintext_out.size() < ciphertext.size() || tag.size() != SOFTWARE_TAG_LEN) {
        return Err(TelemetryError::SizeMismatchError());
    }
    SEDS_TRY_ASSIGN(const Key32 key, software_key_for(key_id));
    const std::array<uint8_t, 32> expected = software_tag(key, key_id, nonce, aad, ciphertext);
    if (!constant_time_eq(tag, std::span<const uint8_t>(expected).first(SOFTWARE_TAG_LEN))) {
        return Err(TelemetryError::HandlerError("crypto open"));
    }
    apply_hmac_stream(key, key_id, nonce, aad, ciphertext, plaintext_out);
    return ciphertext.size();
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

Result<std::pair<size_t, size_t>> seal_with(const CryptographyProvider& provider,
                                            uint32_t key_id,
                                            std::span<const uint8_t> nonce,
                                            std::span<const uint8_t> aad,
                                            std::span<const uint8_t> plaintext,
                                            std::span<uint8_t> ciphertext_out,
                                            std::span<uint8_t> tag_out) {
    return provider.seal(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
}

Result<size_t> open_with(const CryptographyProvider& provider,
                         uint32_t key_id,
                         std::span<const uint8_t> nonce,
                         std::span<const uint8_t> aad,
                         std::span<const uint8_t> ciphertext,
                         std::span<const uint8_t> tag,
                         std::span<uint8_t> plaintext_out) {
    return provider.open(key_id, nonce, aad, ciphertext, tag, plaintext_out);
}

void register_c_cryptography_provider(CCryptographyProvider provider) { C_SHIM = provider; }

void clear_c_cryptography_provider() {
    register_c_cryptography_provider(CCryptographyProvider{nullptr, nullptr, nullptr});
}

bool c_cryptography_provider_registered() {
    const CCryptographyProvider provider = C_SHIM;
    return provider.seal != nullptr && provider.open != nullptr;
}

void register_rust_cryptography_provider(const CryptographyProvider* provider) { RUST_SHIM = provider; }

void clear_rust_cryptography_provider() { RUST_SHIM = nullptr; }

bool rust_cryptography_provider_registered() { return RUST_SHIM != nullptr; }

Result<void> register_software_key(uint32_t key_id, std::span<const uint8_t> key) {
    SoftwareKeyring keyring = SOFTWARE_KEYS;
    Result<void> result = keyring.register_key(key_id, key);
    if (result.is_ok()) {
        SOFTWARE_KEYS = keyring;
    }
    keyring.wipe();
    return result;
}

bool remove_software_key(uint32_t key_id) { return SOFTWARE_KEYS.remove(key_id); }

bool software_key_registered(uint32_t key_id) {
    for (const auto& slot : SOFTWARE_KEYS.keys) {
        if (slot && slot->key_id == key_id) return true;
    }
    return false;
}

void clear_software_keys() { SOFTWARE_KEYS.wipe(); }

bool software_crypto_available() { return SOFTWARE_KEYS.is_registered(); }

bool registered_crypto_available() {
    return c_cryptography_provider_registered() || rust_cryptography_provider_registered() ||
           software_crypto_available();
}

Result<size_t> issue_managed_credential(std::span<const uint8_t> root_key,
                                        ManagedCredential credential,
                                        std::span<uint8_t> out) {
    if (root_key.size() < SOFTWARE_KEY_MIN_LEN || out.size() < MANAGED_CREDENTIAL_LEN) {
        return Err(TelemetryError::BadArg());
    }
    write_managed_credential_body(credential, out.data());
    const std::array<uint8_t, 32> key = detail::normalize_software_key(root_key);
    const std::array<uint8_t, 32> tag = detail::hmac_sha256(
        key, {bstr("SEDS-MASTER-CREDENTIAL"), std::span<const uint8_t>(out.first(MANAGED_CREDENTIAL_BODY_LEN))});
    std::memcpy(out.data() + MANAGED_CREDENTIAL_BODY_LEN, tag.data(), tag.size());
    return MANAGED_CREDENTIAL_LEN;
}

Result<ManagedCredential> verify_managed_credential(std::span<const uint8_t> root_key,
                                                    std::span<const uint8_t> bytes,
                                                    uint64_t now_ms) {
    if (root_key.size() < SOFTWARE_KEY_MIN_LEN || bytes.size() != MANAGED_CREDENTIAL_LEN) {
        return Err(TelemetryError::BadArg());
    }
    SEDS_TRY_ASSIGN(const ManagedCredential credential,
                    read_managed_credential_body(bytes.first(MANAGED_CREDENTIAL_BODY_LEN)));
    if (now_ms < credential.not_before_ms || now_ms > credential.not_after_ms) {
        return Err(TelemetryError::HandlerError("credential expired"));
    }
    const std::array<uint8_t, 32> key = detail::normalize_software_key(root_key);
    const std::array<uint8_t, 32> expected =
        detail::hmac_sha256(key, {bstr("SEDS-MASTER-CREDENTIAL"), bytes.first(MANAGED_CREDENTIAL_BODY_LEN)});
    if (!detail::constant_time_eq(bytes.subspan(MANAGED_CREDENTIAL_BODY_LEN, 32), expected)) {
        return Err(TelemetryError::HandlerError("credential signature"));
    }
    return credential;
}

Result<std::pair<size_t, size_t>> seal_with_registered_c_provider(uint32_t key_id,
                                                                  std::span<const uint8_t> nonce,
                                                                  std::span<const uint8_t> aad,
                                                                  std::span<const uint8_t> plaintext,
                                                                  std::span<uint8_t> ciphertext_out,
                                                                  std::span<uint8_t> tag_out) {
    const CCryptographyProvider provider = C_SHIM;
    if (provider.seal == nullptr) {
        return Err(TelemetryError::BadArg());
    }
    size_t ciphertext_len = 0;
    size_t tag_len = 0;
    const int32_t status = static_cast<int32_t>(provider.seal(key_id,
                                                              nonce.data(),
                                                              nonce.size(),
                                                              aad.data(),
                                                              aad.size(),
                                                              plaintext.data(),
                                                              plaintext.size(),
                                                              ciphertext_out.data(),
                                                              ciphertext_out.size(),
                                                              &ciphertext_len,
                                                              tag_out.data(),
                                                              tag_out.size(),
                                                              &tag_len,
                                                              provider.user));
    if (status != 0) {
        return Err(TelemetryError::HandlerError("crypto seal"));
    }
    if (ciphertext_len > ciphertext_out.size() || tag_len > tag_out.size()) {
        return Err(TelemetryError::SizeMismatchError());
    }
    return std::pair<size_t, size_t>{ciphertext_len, tag_len};
}

Result<size_t> open_with_registered_c_provider(uint32_t key_id,
                                               std::span<const uint8_t> nonce,
                                               std::span<const uint8_t> aad,
                                               std::span<const uint8_t> ciphertext,
                                               std::span<const uint8_t> tag,
                                               std::span<uint8_t> plaintext_out) {
    const CCryptographyProvider provider = C_SHIM;
    if (provider.open == nullptr) {
        return Err(TelemetryError::BadArg());
    }
    size_t plaintext_len = 0;
    const int32_t status = static_cast<int32_t>(provider.open(key_id,
                                                              nonce.data(),
                                                              nonce.size(),
                                                              aad.data(),
                                                              aad.size(),
                                                              ciphertext.data(),
                                                              ciphertext.size(),
                                                              tag.data(),
                                                              tag.size(),
                                                              plaintext_out.data(),
                                                              plaintext_out.size(),
                                                              &plaintext_len,
                                                              provider.user));
    if (status != 0) {
        return Err(TelemetryError::HandlerError("crypto open"));
    }
    if (plaintext_len > plaintext_out.size()) {
        return Err(TelemetryError::SizeMismatchError());
    }
    return plaintext_len;
}

Result<std::pair<size_t, size_t>> seal_with_registered_crypto(uint32_t key_id,
                                                              std::span<const uint8_t> nonce,
                                                              std::span<const uint8_t> aad,
                                                              std::span<const uint8_t> plaintext,
                                                              std::span<uint8_t> ciphertext_out,
                                                              std::span<uint8_t> tag_out) {
    if (c_cryptography_provider_registered()) {
        return seal_with_registered_c_provider(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
    }
    if (const CryptographyProvider* provider = RUST_SHIM) {
        return seal_with(*provider, key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
    }
    return detail::seal_with_software_key(key_id, nonce, aad, plaintext, ciphertext_out, tag_out);
}

Result<size_t> open_with_registered_crypto(uint32_t key_id,
                                           std::span<const uint8_t> nonce,
                                           std::span<const uint8_t> aad,
                                           std::span<const uint8_t> ciphertext,
                                           std::span<const uint8_t> tag,
                                           std::span<uint8_t> plaintext_out) {
    if (c_cryptography_provider_registered()) {
        return open_with_registered_c_provider(key_id, nonce, aad, ciphertext, tag, plaintext_out);
    }
    if (const CryptographyProvider* provider = RUST_SHIM) {
        return open_with(*provider, key_id, nonce, aad, ciphertext, tag, plaintext_out);
    }
    return detail::open_with_software_key(key_id, nonce, aad, ciphertext, tag, plaintext_out);
}

}  // namespace sedsnet::crypto
