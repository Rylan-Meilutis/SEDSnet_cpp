// Port of upstream `src/crypto.rs` (sedsnet 11.0.0).
//
// Feature-gated cryptography provider interfaces.
//
// Registered C/C++ providers are preferred so std builds can use OS crypto
// APIs and embedded builds can use hardware accelerators or secure elements.
// A small software fallback (HMAC-SHA256 stream + tag) is also available when
// a key is registered. Its output is byte-identical to the Rust crate's, so
// C++ and Rust nodes sharing a key interoperate.
//
// Error convention: upstream returns `TelemetryResult<T>` but only ever
// produces three `TelemetryError` variants here (`BadArg`,
// `SizeMismatchError` and `HandlerError(&'static str)`). This module keeps
// those three in a small local `CryptoError` so it stays self-contained;
// callers that speak `sedsnet::TelemetryError` map them one-to-one.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace sedsnet::crypto {

/// Number of software fallback keys held at once.
inline constexpr std::size_t SOFTWARE_KEY_SLOTS = 8;
/// Shortest software key or managed-credential root key accepted, in bytes.
inline constexpr std::size_t SOFTWARE_KEY_MIN_LEN = 16;
/// Tag length the software fallback writes, in bytes.
inline constexpr std::size_t SOFTWARE_TAG_LEN = 16;
inline constexpr std::size_t MANAGED_CREDENTIAL_LEN = 80;

/// The subset of upstream `TelemetryError` this module produces.
struct CryptoError {
    enum class Kind : std::uint8_t {
        /// `TelemetryError::BadArg`
        BadArg,
        /// `TelemetryError::SizeMismatchError`
        SizeMismatchError,
        /// `TelemetryError::HandlerError(message)`
        HandlerError,
    };

    Kind kind = Kind::BadArg;
    /// Static message for `HandlerError` (nullptr otherwise).
    const char* message = nullptr;

    static constexpr CryptoError bad_arg() noexcept { return {Kind::BadArg, nullptr}; }
    static constexpr CryptoError size_mismatch() noexcept {
        return {Kind::SizeMismatchError, nullptr};
    }
    static constexpr CryptoError handler(const char* msg) noexcept {
        return {Kind::HandlerError, msg};
    }

    bool operator==(const CryptoError& other) const noexcept;
};

/// `Result<T, CryptoError>` without exceptions.
template <class T>
class CryptoResult {
public:
    CryptoResult(T value) : value_(std::move(value)) {}  // NOLINT(google-explicit-constructor)
    CryptoResult(CryptoError error) : error_(error) {}   // NOLINT(google-explicit-constructor)

    bool has_value() const noexcept { return value_.has_value(); }
    explicit operator bool() const noexcept { return has_value(); }
    bool is_ok() const noexcept { return has_value(); }
    bool is_err() const noexcept { return !has_value(); }

    T& value() noexcept { return *value_; }
    const T& value() const noexcept { return *value_; }
    T& operator*() noexcept { return *value_; }
    const T& operator*() const noexcept { return *value_; }
    const T* operator->() const noexcept { return &*value_; }
    /// Only meaningful when `!has_value()`.
    const CryptoError& error() const noexcept { return error_; }
    /// Rust `Result::ok()`.
    std::optional<T> ok() const { return value_; }

private:
    std::optional<T> value_;
    CryptoError error_{};
};

template <>
class CryptoResult<void> {
public:
    CryptoResult() = default;
    CryptoResult(CryptoError error) : ok_(false), error_(error) {}  // NOLINT(google-explicit-constructor)

    bool has_value() const noexcept { return ok_; }
    explicit operator bool() const noexcept { return ok_; }
    bool is_ok() const noexcept { return ok_; }
    bool is_err() const noexcept { return !ok_; }
    const CryptoError& error() const noexcept { return error_; }

private:
    bool ok_ = true;
    CryptoError error_{};
};

/// `(ciphertext_len, tag_len)` as upstream's `(usize, usize)`.
using SealLengths = std::pair<std::size_t, std::size_t>;

/// C++-side AEAD-like payload cryptography provider (upstream Rust trait
/// `CryptographyProvider: Sync`).
///
/// `key_id` is application-defined. `nonce` and `aad` are passed through by
/// the caller; the provider is responsible for enforcing the algorithm's
/// expected sizes. Implementations must be safe to call from several threads.
class CryptographyProvider {
public:
    virtual ~CryptographyProvider() = default;

    virtual CryptoResult<SealLengths> seal(std::uint32_t key_id,
                                           std::span<const std::uint8_t> nonce,
                                           std::span<const std::uint8_t> aad,
                                           std::span<const std::uint8_t> plaintext,
                                           std::span<std::uint8_t> ciphertext_out,
                                           std::span<std::uint8_t> tag_out) const = 0;

    virtual CryptoResult<std::size_t> open(std::uint32_t key_id,
                                           std::span<const std::uint8_t> nonce,
                                           std::span<const std::uint8_t> aad,
                                           std::span<const std::uint8_t> ciphertext,
                                           std::span<const std::uint8_t> tag,
                                           std::span<std::uint8_t> plaintext_out) const = 0;
};

/// Use a provider directly without any C ABI involvement.
CryptoResult<SealLengths> seal_with(const CryptographyProvider& provider,
                                    std::uint32_t key_id,
                                    std::span<const std::uint8_t> nonce,
                                    std::span<const std::uint8_t> aad,
                                    std::span<const std::uint8_t> plaintext,
                                    std::span<std::uint8_t> ciphertext_out,
                                    std::span<std::uint8_t> tag_out);

/// Use a provider directly without any C ABI involvement.
CryptoResult<std::size_t> open_with(const CryptographyProvider& provider,
                                    std::uint32_t key_id,
                                    std::span<const std::uint8_t> nonce,
                                    std::span<const std::uint8_t> aad,
                                    std::span<const std::uint8_t> ciphertext,
                                    std::span<const std::uint8_t> tag,
                                    std::span<std::uint8_t> plaintext_out);

extern "C" {
/// ABI-compatible with `SedsCryptoSealFn` in `sedsnet.h` (`SedsResult` is an
/// int-sized enum; upstream also types the return as `i32`). 0 means success.
typedef std::int32_t (*CSealFn)(std::uint32_t key_id,
                                const std::uint8_t* nonce,
                                std::size_t nonce_len,
                                const std::uint8_t* aad,
                                std::size_t aad_len,
                                const std::uint8_t* plaintext,
                                std::size_t plaintext_len,
                                std::uint8_t* ciphertext_out,
                                std::size_t ciphertext_cap,
                                std::size_t* ciphertext_len_out,
                                std::uint8_t* tag_out,
                                std::size_t tag_cap,
                                std::size_t* tag_len_out,
                                void* user);

/// ABI-compatible with `SedsCryptoOpenFn` in `sedsnet.h`. 0 means success.
typedef std::int32_t (*COpenFn)(std::uint32_t key_id,
                                const std::uint8_t* nonce,
                                std::size_t nonce_len,
                                const std::uint8_t* aad,
                                std::size_t aad_len,
                                const std::uint8_t* ciphertext,
                                std::size_t ciphertext_len,
                                const std::uint8_t* tag,
                                std::size_t tag_len,
                                std::uint8_t* plaintext_out,
                                std::size_t plaintext_cap,
                                std::size_t* plaintext_len_out,
                                void* user);
}

struct CCryptographyProvider {
    CSealFn seal = nullptr;
    COpenFn open = nullptr;
    void* user = nullptr;
};

/// Register a C callback provider. This should be called during board
/// startup before concurrent router/relay work begins.
void register_c_cryptography_provider(CCryptographyProvider provider);
void clear_c_cryptography_provider();
bool c_cryptography_provider_registered();

/// Register a C++ cryptography provider for process-wide router/relay E2E
/// traffic (upstream `register_rust_cryptography_provider`; the name is kept
/// so the two trees read side by side).
///
/// Registered providers are preferred over the software fallback. The
/// provider must outlive its registration (upstream takes `&'static`). Call
/// during startup before concurrent router work.
void register_rust_cryptography_provider(const CryptographyProvider* provider);
void clear_rust_cryptography_provider();
bool rust_cryptography_provider_registered();

/// Register a software fallback key for `key_id`.
///
/// The fallback uses HMAC-SHA256 to derive a stream and authenticate the
/// ciphertext. Keys shorter than 16 bytes are rejected with `BadArg`. A
/// 32-byte key is used as is; any other length is hashed to 32 bytes with
/// SHA-256. Registering an existing `key_id` replaces (rotates) its key in
/// place. At most 8 keys are held; a ninth distinct `key_id` fails with
/// `SizeMismatchError`.
CryptoResult<void> register_software_key(std::uint32_t key_id, std::span<const std::uint8_t> key);

/// Remove and wipe the software fallback key for `key_id`. Returns whether a
/// key was registered under that id.
bool remove_software_key(std::uint32_t key_id);

/// Whether a software fallback key is registered for `key_id`.
bool software_key_registered(std::uint32_t key_id);

/// Remove and wipe every software fallback key.
void clear_software_keys();

bool software_crypto_available();

bool registered_crypto_available();

struct ManagedCredential {
    std::uint64_t subject_id = 0;
    std::uint32_t key_id = 0;
    std::uint64_t epoch = 0;
    std::uint64_t not_before_ms = 0;
    std::uint64_t not_after_ms = 0;
    std::uint32_t permissions = 0;

    bool operator==(const ManagedCredential&) const = default;
};

/// Issue a compact master-signed credential into `out` (at least
/// `MANAGED_CREDENTIAL_LEN` bytes). Returns the bytes written.
CryptoResult<std::size_t> issue_managed_credential(std::span<const std::uint8_t> root_key,
                                                   const ManagedCredential& credential,
                                                   std::span<std::uint8_t> out);

/// Verify a compact master-signed credential and check its validity window.
CryptoResult<ManagedCredential> verify_managed_credential(std::span<const std::uint8_t> root_key,
                                                          std::span<const std::uint8_t> bytes,
                                                          std::uint64_t now_ms);

CryptoResult<SealLengths> seal_with_registered_c_provider(std::uint32_t key_id,
                                                          std::span<const std::uint8_t> nonce,
                                                          std::span<const std::uint8_t> aad,
                                                          std::span<const std::uint8_t> plaintext,
                                                          std::span<std::uint8_t> ciphertext_out,
                                                          std::span<std::uint8_t> tag_out);

CryptoResult<std::size_t> open_with_registered_c_provider(std::uint32_t key_id,
                                                          std::span<const std::uint8_t> nonce,
                                                          std::span<const std::uint8_t> aad,
                                                          std::span<const std::uint8_t> ciphertext,
                                                          std::span<const std::uint8_t> tag,
                                                          std::span<std::uint8_t> plaintext_out);

/// Seal with the C provider if registered, else the C++ provider, else the
/// software key for `key_id`.
CryptoResult<SealLengths> seal_with_registered_crypto(std::uint32_t key_id,
                                                      std::span<const std::uint8_t> nonce,
                                                      std::span<const std::uint8_t> aad,
                                                      std::span<const std::uint8_t> plaintext,
                                                      std::span<std::uint8_t> ciphertext_out,
                                                      std::span<std::uint8_t> tag_out);

/// Open with the C provider if registered, else the C++ provider, else the
/// software key for `key_id`.
CryptoResult<std::size_t> open_with_registered_crypto(std::uint32_t key_id,
                                                      std::span<const std::uint8_t> nonce,
                                                      std::span<const std::uint8_t> aad,
                                                      std::span<const std::uint8_t> ciphertext,
                                                      std::span<const std::uint8_t> tag,
                                                      std::span<std::uint8_t> plaintext_out);

// Module-private in upstream; exposed here for unit tests and known-answer
// checks only.
namespace detail {

CryptoResult<SealLengths> seal_with_software_key(std::uint32_t key_id,
                                                 std::span<const std::uint8_t> nonce,
                                                 std::span<const std::uint8_t> aad,
                                                 std::span<const std::uint8_t> plaintext,
                                                 std::span<std::uint8_t> ciphertext_out,
                                                 std::span<std::uint8_t> tag_out);

CryptoResult<std::size_t> open_with_software_key(std::uint32_t key_id,
                                                 std::span<const std::uint8_t> nonce,
                                                 std::span<const std::uint8_t> aad,
                                                 std::span<const std::uint8_t> ciphertext,
                                                 std::span<const std::uint8_t> tag,
                                                 std::span<std::uint8_t> plaintext_out);

/// Streaming SHA-256 (FIPS 180-4), as upstream's private `Sha256`.
class Sha256 {
public:
    Sha256() noexcept;
    static void digest(std::span<const std::uint8_t> input, std::uint8_t out[32]) noexcept;
    void update(std::span<const std::uint8_t> input) noexcept;
    /// Consumes the running state (upstream `finalize(self)`).
    void finalize(std::uint8_t out[32]) noexcept;

private:
    void compress(const std::uint8_t block[64]) noexcept;

    std::uint32_t state_[8];
    std::uint8_t buffer_[64];
    std::size_t buffer_len_;
    std::uint64_t len_bits_;
};

/// HMAC-SHA256 over the concatenation of `chunks` with a 32-byte key.
void hmac_sha256(const std::uint8_t key[32],
                 std::span<const std::span<const std::uint8_t>> chunks,
                 std::uint8_t out[32]) noexcept;

bool constant_time_eq(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

}  // namespace detail

}  // namespace sedsnet::crypto
