// Port of src/crypto.rs: feature-gated cryptography provider interfaces.
//
// Registered C/C++ providers are preferred so std builds can use OS crypto
// APIs and embedded builds can use hardware accelerators or secure elements.
// A small software fallback is also available when a key is registered.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <utility>

#include "error.hpp"
#include "sedsnet.h"

namespace sedsnet::crypto {

/// Number of software fallback keys held at once.
inline constexpr size_t SOFTWARE_KEY_SLOTS = 8;
/// Shortest software key or managed-credential root key accepted, in bytes.
inline constexpr size_t SOFTWARE_KEY_MIN_LEN = 16;
/// Tag length the software fallback writes, in bytes.
inline constexpr size_t SOFTWARE_TAG_LEN = 16;
inline constexpr size_t MANAGED_CREDENTIAL_LEN = 80;

static_assert(SOFTWARE_KEY_SLOTS == SEDS_CRYPTO_SOFTWARE_KEY_SLOTS);
static_assert(SOFTWARE_KEY_MIN_LEN == SEDS_CRYPTO_SOFTWARE_KEY_MIN_LEN);
static_assert(SOFTWARE_TAG_LEN == SEDS_CRYPTO_SOFTWARE_TAG_LEN);
static_assert(MANAGED_CREDENTIAL_LEN == SEDS_MANAGED_CREDENTIAL_LEN);

/// Rust-side (here C++-side) AEAD-like payload cryptography provider
/// (upstream trait `CryptographyProvider: Sync`).
///
/// `key_id` is application-defined. `nonce` and `aad` are passed through by
/// the caller; the provider is responsible for enforcing the algorithm's
/// expected sizes. Implementations must be safe to call from several threads.
class CryptographyProvider {
public:
    virtual ~CryptographyProvider() = default;

    virtual Result<std::pair<size_t, size_t>> seal(uint32_t key_id,
                                                   std::span<const uint8_t> nonce,
                                                   std::span<const uint8_t> aad,
                                                   std::span<const uint8_t> plaintext,
                                                   std::span<uint8_t> ciphertext_out,
                                                   std::span<uint8_t> tag_out) const = 0;

    virtual Result<size_t> open(uint32_t key_id,
                                std::span<const uint8_t> nonce,
                                std::span<const uint8_t> aad,
                                std::span<const uint8_t> ciphertext,
                                std::span<const uint8_t> tag,
                                std::span<uint8_t> plaintext_out) const = 0;
};

/// Use a provider directly without any C ABI involvement.
Result<std::pair<size_t, size_t>> seal_with(const CryptographyProvider& provider,
                                            uint32_t key_id,
                                            std::span<const uint8_t> nonce,
                                            std::span<const uint8_t> aad,
                                            std::span<const uint8_t> plaintext,
                                            std::span<uint8_t> ciphertext_out,
                                            std::span<uint8_t> tag_out);

/// Use a provider directly without any C ABI involvement.
Result<size_t> open_with(const CryptographyProvider& provider,
                         uint32_t key_id,
                         std::span<const uint8_t> nonce,
                         std::span<const uint8_t> aad,
                         std::span<const uint8_t> ciphertext,
                         std::span<const uint8_t> tag,
                         std::span<uint8_t> plaintext_out);

/// C seal callback (upstream `CSealFn`). Aliases the header's own typedef so
/// function pointers from `seds_crypto_register_provider` pass through as is.
/// Upstream declares the return type as `i32`; `SedsResult` is an `int`-sized
/// C enum, so the calling convention is identical. `nullptr` = `None`.
using CSealFn = SedsCryptoSealFn;
/// C open callback (upstream `COpenFn`).
using COpenFn = SedsCryptoOpenFn;

/// Upstream `CCryptographyProvider` (`Option<CSealFn>`, `Option<COpenFn>`,
/// `*mut c_void`).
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
/// traffic (upstream `register_rust_cryptography_provider`, which takes a
/// `&'static dyn CryptographyProvider`: `provider` must outlive its
/// registration).
///
/// Registered providers are preferred over the software fallback. Call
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
Result<void> register_software_key(uint32_t key_id, std::span<const uint8_t> key);
/// Remove and wipe the software fallback key for `key_id`. Returns whether a
/// key was registered under that id.
bool remove_software_key(uint32_t key_id);
/// Whether a software fallback key is registered for `key_id`.
bool software_key_registered(uint32_t key_id);
/// Remove and wipe every software fallback key.
void clear_software_keys();
bool software_crypto_available();
bool registered_crypto_available();

/// Upstream `ManagedCredential`.
struct ManagedCredential {
    uint64_t subject_id = 0;
    uint32_t key_id = 0;
    uint64_t epoch = 0;
    uint64_t not_before_ms = 0;
    uint64_t not_after_ms = 0;
    uint32_t permissions = 0;

    friend bool operator==(const ManagedCredential&, const ManagedCredential&) = default;
};

/// Issue a compact master-signed credential.
///
/// This is a low-bandwidth alternative to user-managed cert files. Devices
/// still need a provisioned root key or pinned master identity to verify
/// credentials.
Result<size_t> issue_managed_credential(std::span<const uint8_t> root_key,
                                        ManagedCredential credential,
                                        std::span<uint8_t> out);

/// Verify a compact master-signed credential and check its validity window.
Result<ManagedCredential> verify_managed_credential(std::span<const uint8_t> root_key,
                                                    std::span<const uint8_t> bytes,
                                                    uint64_t now_ms);

Result<std::pair<size_t, size_t>> seal_with_registered_c_provider(uint32_t key_id,
                                                                  std::span<const uint8_t> nonce,
                                                                  std::span<const uint8_t> aad,
                                                                  std::span<const uint8_t> plaintext,
                                                                  std::span<uint8_t> ciphertext_out,
                                                                  std::span<uint8_t> tag_out);

Result<size_t> open_with_registered_c_provider(uint32_t key_id,
                                               std::span<const uint8_t> nonce,
                                               std::span<const uint8_t> aad,
                                               std::span<const uint8_t> ciphertext,
                                               std::span<const uint8_t> tag,
                                               std::span<uint8_t> plaintext_out);

/// Seal with the C provider if registered, else the C++ provider, else the
/// software keyring.
Result<std::pair<size_t, size_t>> seal_with_registered_crypto(uint32_t key_id,
                                                              std::span<const uint8_t> nonce,
                                                              std::span<const uint8_t> aad,
                                                              std::span<const uint8_t> plaintext,
                                                              std::span<uint8_t> ciphertext_out,
                                                              std::span<uint8_t> tag_out);

/// Open with the C provider if registered, else the C++ provider, else the
/// software keyring.
Result<size_t> open_with_registered_crypto(uint32_t key_id,
                                           std::span<const uint8_t> nonce,
                                           std::span<const uint8_t> aad,
                                           std::span<const uint8_t> ciphertext,
                                           std::span<const uint8_t> tag,
                                           std::span<uint8_t> plaintext_out);

/// Module-private items of upstream crypto.rs, exposed for the unit tests
/// (upstream tests reach them through `use super::*`).
namespace detail {

Result<std::pair<size_t, size_t>> seal_with_software_key(uint32_t key_id,
                                                         std::span<const uint8_t> nonce,
                                                         std::span<const uint8_t> aad,
                                                         std::span<const uint8_t> plaintext,
                                                         std::span<uint8_t> ciphertext_out,
                                                         std::span<uint8_t> tag_out);

Result<size_t> open_with_software_key(uint32_t key_id,
                                      std::span<const uint8_t> nonce,
                                      std::span<const uint8_t> aad,
                                      std::span<const uint8_t> ciphertext,
                                      std::span<const uint8_t> tag,
                                      std::span<uint8_t> plaintext_out);

/// Overwrite bytes with volatile stores so removed key material does not
/// linger in memory.
void wipe_bytes(std::span<uint8_t> bytes);

/// Length-checked, data-independent-time byte comparison.
bool constant_time_eq(std::span<const uint8_t> a, std::span<const uint8_t> b);

/// SHA-256 of `input`.
std::array<uint8_t, 32> sha256_digest(std::span<const uint8_t> input);

/// HMAC-SHA256 with a 32-byte key over the concatenation of `chunks`.
std::array<uint8_t, 32> hmac_sha256(const std::array<uint8_t, 32>& key,
                                    std::initializer_list<std::span<const uint8_t>> chunks);

/// 32-byte keys are used as is; any other length is SHA-256 hashed.
std::array<uint8_t, 32> normalize_software_key(std::span<const uint8_t> raw_key);

}  // namespace detail

}  // namespace sedsnet::crypto
