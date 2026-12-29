// Port of src/c_api/crypto.rs: cryptography provider, software keys,
// managed credentials and sealing.
#include "../c_api.hpp"
#include "platform.hpp"

#include "../crypto.hpp"

using namespace sedsnet;
using namespace sedsnet::c_api;

namespace {

/// `slice::from_raw_parts_mut(ptr, len)` over a pointer checked non-NULL
/// (kept even for len 0, as Rust does, for C providers that see it).
std::span<uint8_t> mut_span(uint8_t* ptr, size_t len) { return std::span<uint8_t>(ptr, len); }

}  // namespace

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_register_provider(SedsCryptoSealFn seal, SedsCryptoOpenFn open, void* user) {
    if (seal == nullptr || open == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    crypto::register_c_cryptography_provider(crypto::CCryptographyProvider{seal, open, user});
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT void seds_crypto_clear_provider(void) { crypto::clear_c_cryptography_provider(); }

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_register_software_key(uint32_t key_id, const uint8_t* key, size_t key_len) {
    if (key_len == 0 || key == nullptr) return as_seds_result(status_from_err(TelemetryError::BadArg()));
    return as_seds_result(ok_or_status(crypto::register_software_key(key_id, byte_span(key, key_len))));
}

extern "C" SEDSNET_EXPORT void seds_crypto_clear_software_keys(void) { crypto::clear_software_keys(); }

/// Remove and wipe the software key for `key_id`; true when one was registered.
extern "C" SEDSNET_EXPORT bool seds_crypto_remove_software_key(uint32_t key_id) { return crypto::remove_software_key(key_id); }

/// True when a software key is registered for `key_id`.
extern "C" SEDSNET_EXPORT bool seds_crypto_software_key_registered(uint32_t key_id) {
    return crypto::software_key_registered(key_id);
}

/// True when at least one software key is registered.
extern "C" SEDSNET_EXPORT bool seds_crypto_software_available(void) { return crypto::software_crypto_available(); }

/// True when a C provider (seal and open) is registered.
extern "C" SEDSNET_EXPORT bool seds_crypto_provider_registered(void) { return crypto::c_cryptography_provider_registered(); }

/// True when any cryptography source can seal.
extern "C" SEDSNET_EXPORT bool seds_crypto_available(void) { return crypto::registered_crypto_available(); }

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_issue_managed_credential(const uint8_t* root_key, size_t root_key_len,
                                                           uint64_t subject_id, uint32_t key_id, uint64_t epoch,
                                                           uint64_t not_before_ms, uint64_t not_after_ms,
                                                           uint32_t permissions, uint8_t* out, size_t out_cap,
                                                           size_t* out_len) {
    if ((root_key_len > 0 && root_key == nullptr) || out == nullptr || out_len == nullptr) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    crypto::ManagedCredential credential;
    credential.subject_id = subject_id;
    credential.key_id = key_id;
    credential.epoch = epoch;
    credential.not_before_ms = not_before_ms;
    credential.not_after_ms = not_after_ms;
    credential.permissions = permissions;
    auto res = crypto::issue_managed_credential(byte_span(root_key, root_key_len), credential, mut_span(out, out_cap));
    if (res.is_err()) return as_seds_result(status_from_err(res.error()));
    *out_len = res.value();
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_verify_managed_credential(const uint8_t* root_key, size_t root_key_len,
                                                            const uint8_t* credential, size_t credential_len,
                                                            uint64_t now_ms, SedsManagedCredentialInfo* out_info) {
    if ((root_key_len > 0 && root_key == nullptr) || credential == nullptr ||
        credential_len != crypto::MANAGED_CREDENTIAL_LEN || out_info == nullptr) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto res = crypto::verify_managed_credential(byte_span(root_key, root_key_len),
                                                 byte_span(credential, credential_len), now_ms);
    if (res.is_err()) return as_seds_result(status_from_err(res.error()));
    const auto& info = res.value();
    SedsManagedCredentialInfo out{};
    out.subject_id = info.subject_id;
    out.key_id = info.key_id;
    out.epoch = info.epoch;
    out.not_before_ms = info.not_before_ms;
    out.not_after_ms = info.not_after_ms;
    out.permissions = info.permissions;
    *out_info = out;
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_seal(uint32_t key_id, const uint8_t* nonce, size_t nonce_len, const uint8_t* aad,
                                       size_t aad_len, const uint8_t* plaintext, size_t plaintext_len,
                                       uint8_t* ciphertext_out, size_t ciphertext_cap, size_t* ciphertext_len_out,
                                       uint8_t* tag_out, size_t tag_cap, size_t* tag_len_out) {
    if ((nonce_len > 0 && nonce == nullptr) || (aad_len > 0 && aad == nullptr) ||
        (plaintext_len > 0 && plaintext == nullptr) || ciphertext_out == nullptr || ciphertext_len_out == nullptr ||
        tag_out == nullptr || tag_len_out == nullptr) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto res = crypto::seal_with_registered_crypto(key_id, byte_span(nonce, nonce_len), byte_span(aad, aad_len),
                                                   byte_span(plaintext, plaintext_len),
                                                   mut_span(ciphertext_out, ciphertext_cap), mut_span(tag_out, tag_cap));
    if (res.is_err()) return as_seds_result(status_from_err(res.error()));
    *ciphertext_len_out = res.value().first;
    *tag_len_out = res.value().second;
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}

extern "C" SEDSNET_EXPORT SedsResult seds_crypto_open(uint32_t key_id, const uint8_t* nonce, size_t nonce_len, const uint8_t* aad,
                                       size_t aad_len, const uint8_t* ciphertext, size_t ciphertext_len,
                                       const uint8_t* tag, size_t tag_len, uint8_t* plaintext_out,
                                       size_t plaintext_cap, size_t* plaintext_len_out) {
    if ((nonce_len > 0 && nonce == nullptr) || (aad_len > 0 && aad == nullptr) ||
        (ciphertext_len > 0 && ciphertext == nullptr) || (tag_len > 0 && tag == nullptr) ||
        plaintext_out == nullptr || plaintext_len_out == nullptr) {
        return as_seds_result(status_from_err(TelemetryError::BadArg()));
    }
    auto res = crypto::open_with_registered_crypto(key_id, byte_span(nonce, nonce_len), byte_span(aad, aad_len),
                                                   byte_span(ciphertext, ciphertext_len), byte_span(tag, tag_len),
                                                   mut_span(plaintext_out, plaintext_cap));
    if (res.is_err()) return as_seds_result(status_from_err(res.error()));
    *plaintext_len_out = res.value();
    return as_seds_result(status_from_result_code(SedsResultCode::SedsOk));
}
