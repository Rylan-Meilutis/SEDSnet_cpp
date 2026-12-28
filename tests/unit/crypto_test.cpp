// Port of the `#[cfg(test)]` tests in src/crypto.rs, plus checks of the
// `crypto` / `credential` lines of tests/fixtures/cross_binding_vectors.txt
// (consumed as in upstream tests/cross_binding_vectors.rs).
#include "crypto.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace sedsnet;
using namespace sedsnet::crypto;

template <size_t N>
std::span<const uint8_t> b(const char (&s)[N]) {
    return {reinterpret_cast<const uint8_t*>(s), N - 1};
}

std::vector<uint8_t> unhex(const std::string& text) {
    std::vector<uint8_t> out;
    if (text == "-") return out;
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(text.substr(i, 2), nullptr, 16)));
    }
    return out;
}

std::string hex(std::span<const uint8_t> bytes) {
    if (bytes.empty()) return "-";
    std::string out;
    char buf[3];
    for (uint8_t v : bytes) {
        std::snprintf(buf, sizeof(buf), "%02x", v);
        out += buf;
    }
    return out;
}

/// Resets every global provider slot around a test.
struct CryptoReset {
    CryptoReset() { reset(); }
    ~CryptoReset() { reset(); }
    static void reset() {
        clear_c_cryptography_provider();
        clear_rust_cryptography_provider();
        clear_software_keys();
    }
};

class XorShim final : public CryptographyProvider {
public:
    Result<std::pair<size_t, size_t>> seal(uint32_t key_id,
                                           std::span<const uint8_t>,
                                           std::span<const uint8_t>,
                                           std::span<const uint8_t> plaintext,
                                           std::span<uint8_t> ciphertext_out,
                                           std::span<uint8_t> tag_out) const override {
        if (ciphertext_out.size() < plaintext.size() || tag_out.size() < 4) {
            return Err(TelemetryError::SizeMismatchError());
        }
        for (size_t idx = 0; idx < plaintext.size(); ++idx) {
            ciphertext_out[idx] = static_cast<uint8_t>(plaintext[idx] ^ static_cast<uint8_t>(key_id));
        }
        std::memcpy(tag_out.data(), "SEDS", 4);
        return std::pair<size_t, size_t>{plaintext.size(), 4};
    }

    Result<size_t> open(uint32_t key_id,
                        std::span<const uint8_t>,
                        std::span<const uint8_t>,
                        std::span<const uint8_t> ciphertext,
                        std::span<const uint8_t> tag,
                        std::span<uint8_t> plaintext_out) const override {
        if (plaintext_out.size() < ciphertext.size() || tag.size() != 4 ||
            std::memcmp(tag.data(), "SEDS", 4) != 0) {
            return Err(TelemetryError::SizeMismatchError());
        }
        for (size_t idx = 0; idx < ciphertext.size(); ++idx) {
            plaintext_out[idx] = static_cast<uint8_t>(ciphertext[idx] ^ static_cast<uint8_t>(key_id));
        }
        return ciphertext.size();
    }
};

// ---------------------------------------------------------------------------
// Upstream tests
// ---------------------------------------------------------------------------

TEST(Crypto, RustEncryptionRoundtripsWithoutCCallbacks) {
    const XorShim provider;
    const std::array<uint8_t, 4> plaintext = {1, 2, 3, 4};
    const std::array<uint8_t, 12> nonce{};
    std::array<uint8_t, 8> ciphertext{};
    std::array<uint8_t, 8> tag{};
    auto sealed = seal_with(provider, 9, nonce, b("aad"), plaintext, ciphertext, tag);
    ASSERT_TRUE(sealed.is_ok());
    const auto [ciphertext_len, tag_len] = sealed.value();
    EXPECT_EQ(ciphertext_len, plaintext.size());
    EXPECT_EQ(tag_len, 4u);
    std::array<uint8_t, 8> opened{};
    auto opened_len = open_with(provider,
                                9,
                                nonce,
                                b("aad"),
                                std::span<const uint8_t>(ciphertext).first(ciphertext_len),
                                std::span<const uint8_t>(tag).first(tag_len),
                                opened);
    ASSERT_TRUE(opened_len.is_ok());
    EXPECT_EQ(opened_len.value(), plaintext.size());
    EXPECT_EQ(0, std::memcmp(opened.data(), plaintext.data(), plaintext.size()));
}

TEST(Crypto, SoftwareKeysRotateRemoveAndRejectShortKeys) {
    CryptoReset guard;
    clear_software_keys();
    const uint32_t key_id = 0x5EED0001;
    std::vector<uint8_t> short_key(SOFTWARE_KEY_MIN_LEN - 1, 7);
    EXPECT_EQ(register_software_key(key_id, short_key).error(), TelemetryError::BadArg());
    EXPECT_FALSE(software_key_registered(key_id));

    std::array<uint8_t, 32> k1;
    k1.fill(1);
    ASSERT_TRUE(register_software_key(key_id, k1).is_ok());
    EXPECT_TRUE(software_key_registered(key_id));
    std::array<uint8_t, 12> nonce;
    nonce.fill(3);
    std::array<uint8_t, 4> ciphertext{};
    std::array<uint8_t, SOFTWARE_TAG_LEN> tag{};
    ASSERT_TRUE(detail::seal_with_software_key(key_id, nonce, b("a"), b("data"), ciphertext, tag).is_ok());

    // Rotation replaces the key in place: old ciphertext no longer opens.
    std::array<uint8_t, 32> k2;
    k2.fill(2);
    ASSERT_TRUE(register_software_key(key_id, k2).is_ok());
    std::array<uint8_t, 4> opened{};
    EXPECT_TRUE(detail::open_with_software_key(key_id, nonce, b("a"), ciphertext, tag, opened).is_err());

    EXPECT_TRUE(remove_software_key(key_id));
    EXPECT_FALSE(remove_software_key(key_id));
    EXPECT_FALSE(software_key_registered(key_id));
    EXPECT_EQ(detail::seal_with_software_key(key_id, nonce, b("a"), b("data"), ciphertext, tag).error(),
              TelemetryError::BadArg());

    std::vector<uint8_t> min_key(SOFTWARE_KEY_MIN_LEN, 9);
    for (uint32_t id = 0; id < SOFTWARE_KEY_SLOTS; ++id) {
        ASSERT_TRUE(register_software_key(id, min_key).is_ok());
    }
    EXPECT_EQ(register_software_key(99, min_key).error(), TelemetryError::SizeMismatchError());
    clear_software_keys();
    EXPECT_FALSE(software_crypto_available());
}

TEST(Crypto, ManagedCredentialsVerifyAndRejectTamperOrExpiry) {
    const auto root = b("root key material with at least 32 bytes");
    ManagedCredential credential;
    credential.subject_id = 0xAABB;
    credential.key_id = 7;
    credential.epoch = 11;
    credential.not_before_ms = 100;
    credential.not_after_ms = 1000;
    credential.permissions = 0x05;
    std::array<uint8_t, MANAGED_CREDENTIAL_LEN> bytes{};
    auto len = issue_managed_credential(root, credential, bytes);
    ASSERT_TRUE(len.is_ok());
    EXPECT_EQ(len.value(), MANAGED_CREDENTIAL_LEN);
    auto verified = verify_managed_credential(root, bytes, 500);
    ASSERT_TRUE(verified.is_ok());
    EXPECT_EQ(verified.value(), credential);

    auto tampered = bytes;
    tampered[20] ^= 0x01;
    EXPECT_TRUE(verify_managed_credential(root, tampered, 500).is_err());
    EXPECT_TRUE(verify_managed_credential(root, bytes, 1001).is_err());
}

// ---------------------------------------------------------------------------
// Additional port checks
// ---------------------------------------------------------------------------

TEST(Crypto, Sha256KnownAnswers) {
    EXPECT_EQ(hex(detail::sha256_digest({})),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(hex(detail::sha256_digest(b("abc"))),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(hex(detail::sha256_digest(b("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    std::vector<uint8_t> million(1000000, 'a');
    EXPECT_EQ(hex(detail::sha256_digest(million)),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Crypto, HmacSha256MatchesRfc4231StyleConstruction) {
    // RFC 4231 test case 2 uses a 4-byte key "Jefe"; HMAC zero-pads short
    // keys, so the same MAC results from the 32-byte zero-padded key.
    std::array<uint8_t, 32> key{};
    std::memcpy(key.data(), "Jefe", 4);
    EXPECT_EQ(hex(detail::hmac_sha256(key, {b("what do ya want "), b("for nothing?")})),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

TEST(Crypto, KeyNormalizationAndConstantTimeEq) {
    std::array<uint8_t, 32> raw;
    for (size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<uint8_t>(i);
    EXPECT_EQ(detail::normalize_software_key(raw), raw);
    const auto sixteen = b("0123456789abcdef");
    EXPECT_EQ(detail::normalize_software_key(sixteen), detail::sha256_digest(sixteen));

    const std::array<uint8_t, 3> x = {1, 2, 3};
    const std::array<uint8_t, 3> y = {1, 2, 4};
    const std::array<uint8_t, 2> z = {1, 2};
    EXPECT_TRUE(detail::constant_time_eq(x, x));
    EXPECT_FALSE(detail::constant_time_eq(x, y));
    EXPECT_FALSE(detail::constant_time_eq(x, z));

    std::array<uint8_t, 4> w = {9, 9, 9, 9};
    detail::wipe_bytes(w);
    EXPECT_EQ(w, (std::array<uint8_t, 4>{}));
}

TEST(Crypto, SoftwareSizeChecks) {
    CryptoReset guard;
    ASSERT_TRUE(register_software_key(1, b("0123456789abcdef0123456789abcdef")).is_ok());
    std::array<uint8_t, 3> small_ct{};
    std::array<uint8_t, SOFTWARE_TAG_LEN> tag{};
    std::array<uint8_t, SOFTWARE_TAG_LEN - 1> small_tag{};
    std::array<uint8_t, 4> ct{};
    EXPECT_EQ(seal_with_registered_crypto(1, {}, {}, b("data"), small_ct, tag).error(),
              TelemetryError::SizeMismatchError());
    EXPECT_EQ(seal_with_registered_crypto(1, {}, {}, b("data"), ct, small_tag).error(),
              TelemetryError::SizeMismatchError());
    auto sealed = seal_with_registered_crypto(1, {}, {}, b("data"), ct, tag);
    ASSERT_TRUE(sealed.is_ok());
    std::array<uint8_t, 4> out{};
    EXPECT_EQ(open_with_registered_crypto(1, {}, {}, ct, small_tag, out).error(),
              TelemetryError::SizeMismatchError());
    EXPECT_EQ(open_with_registered_crypto(1, {}, {}, ct, tag, std::span<uint8_t>(out).first(3)).error(),
              TelemetryError::SizeMismatchError());
    tag[0] ^= 1;
    EXPECT_EQ(open_with_registered_crypto(1, {}, {}, ct, tag, out).error(),
              TelemetryError::HandlerError("crypto open"));
}

TEST(Crypto, ManagedCredentialArgumentErrors) {
    const auto root = b("0123456789abcdef");
    ManagedCredential credential;
    credential.not_after_ms = 10;
    std::array<uint8_t, MANAGED_CREDENTIAL_LEN> out{};
    EXPECT_EQ(issue_managed_credential(b("short"), credential, out).error(), TelemetryError::BadArg());
    EXPECT_EQ(issue_managed_credential(root, credential, std::span<uint8_t>(out).first(79)).error(),
              TelemetryError::BadArg());
    ASSERT_TRUE(issue_managed_credential(root, credential, out).is_ok());
    EXPECT_EQ(verify_managed_credential(root, std::span<const uint8_t>(out).first(79), 5).error(),
              TelemetryError::BadArg());
    EXPECT_EQ(verify_managed_credential(b("short"), out, 5).error(), TelemetryError::BadArg());
    EXPECT_EQ(verify_managed_credential(root, out, 11).error(),
              TelemetryError::HandlerError("credential expired"));
    auto bad_sig = out;
    bad_sig[79] ^= 1;
    EXPECT_EQ(verify_managed_credential(root, bad_sig, 5).error(),
              TelemetryError::HandlerError("credential signature"));
    auto bad_magic = out;
    bad_magic[0] ^= 1;
    EXPECT_EQ(verify_managed_credential(root, bad_magic, 5).error(), TelemetryError::BadArg());
}

// C provider shim -------------------------------------------------------------

struct CShimState {
    int seal_calls = 0;
    int open_calls = 0;
    SedsResult status = SEDS_OK;
    size_t report_len_extra = 0;
};

extern "C" SedsResult test_c_seal(uint32_t key_id,
                                  const uint8_t*,
                                  size_t,
                                  const uint8_t*,
                                  size_t,
                                  const uint8_t* plaintext,
                                  size_t plaintext_len,
                                  uint8_t* ciphertext_out,
                                  size_t ciphertext_cap,
                                  size_t* ciphertext_len_out,
                                  uint8_t* tag_out,
                                  size_t tag_cap,
                                  size_t* tag_len_out,
                                  void* user) {
    auto* state = static_cast<CShimState*>(user);
    state->seal_calls++;
    if (ciphertext_cap < plaintext_len || tag_cap < 2) return SEDS_SIZE_MISMATCH_ERROR;
    for (size_t i = 0; i < plaintext_len; ++i) ciphertext_out[i] = plaintext[i] ^ static_cast<uint8_t>(key_id);
    tag_out[0] = 0xC0;
    tag_out[1] = 0xDE;
    *ciphertext_len_out = plaintext_len + state->report_len_extra;
    *tag_len_out = 2;
    return state->status;
}

extern "C" SedsResult test_c_open(uint32_t key_id,
                                  const uint8_t*,
                                  size_t,
                                  const uint8_t*,
                                  size_t,
                                  const uint8_t* ciphertext,
                                  size_t ciphertext_len,
                                  const uint8_t*,
                                  size_t,
                                  uint8_t* plaintext_out,
                                  size_t plaintext_cap,
                                  size_t* plaintext_len_out,
                                  void* user) {
    auto* state = static_cast<CShimState*>(user);
    state->open_calls++;
    if (plaintext_cap < ciphertext_len) return SEDS_SIZE_MISMATCH_ERROR;
    for (size_t i = 0; i < ciphertext_len; ++i) plaintext_out[i] = ciphertext[i] ^ static_cast<uint8_t>(key_id);
    *plaintext_len_out = ciphertext_len + state->report_len_extra;
    return state->status;
}

TEST(Crypto, CProviderIsPreferredAndChecked) {
    CryptoReset guard;
    const XorShim rust_provider;
    CShimState state;
    EXPECT_FALSE(registered_crypto_available());
    register_rust_cryptography_provider(&rust_provider);
    EXPECT_TRUE(rust_cryptography_provider_registered());
    EXPECT_TRUE(registered_crypto_available());

    // Only seal registered: not considered registered, falls to the C++ provider.
    register_c_cryptography_provider(CCryptographyProvider{&test_c_seal, nullptr, &state});
    EXPECT_FALSE(c_cryptography_provider_registered());
    std::array<uint8_t, 4> ct{};
    std::array<uint8_t, 8> tag{};
    auto sealed = seal_with_registered_crypto(5, {}, {}, b("abcd"), ct, tag);
    ASSERT_TRUE(sealed.is_ok());
    EXPECT_EQ(sealed.value().second, 4u);
    EXPECT_EQ(state.seal_calls, 0);
    // Calling the C shim directly with a missing callback is BadArg.
    EXPECT_EQ(open_with_registered_c_provider(5, {}, {}, ct, tag, ct).error(), TelemetryError::BadArg());

    register_c_cryptography_provider(CCryptographyProvider{&test_c_seal, &test_c_open, &state});
    EXPECT_TRUE(c_cryptography_provider_registered());
    sealed = seal_with_registered_crypto(5, {}, {}, b("abcd"), ct, tag);
    ASSERT_TRUE(sealed.is_ok());
    EXPECT_EQ(sealed.value(), (std::pair<size_t, size_t>{4, 2}));
    EXPECT_EQ(state.seal_calls, 1);
    std::array<uint8_t, 4> out{};
    auto opened = open_with_registered_crypto(5, {}, {}, ct, std::span<const uint8_t>(tag).first(2), out);
    ASSERT_TRUE(opened.is_ok());
    EXPECT_EQ(opened.value(), 4u);
    EXPECT_EQ(0, std::memcmp(out.data(), "abcd", 4));

    state.status = SEDS_ERR;
    EXPECT_EQ(seal_with_registered_crypto(5, {}, {}, b("abcd"), ct, tag).error(),
              TelemetryError::HandlerError("crypto seal"));
    EXPECT_EQ(open_with_registered_crypto(5, {}, {}, ct, tag, out).error(),
              TelemetryError::HandlerError("crypto open"));
    state.status = SEDS_OK;
    state.report_len_extra = 1;
    EXPECT_EQ(seal_with_registered_crypto(5, {}, {}, b("abcd"), ct, tag).error(),
              TelemetryError::SizeMismatchError());
    EXPECT_EQ(open_with_registered_crypto(5, {}, {}, ct, tag, out).error(), TelemetryError::SizeMismatchError());

    clear_c_cryptography_provider();
    EXPECT_FALSE(c_cryptography_provider_registered());
    clear_rust_cryptography_provider();
    EXPECT_FALSE(rust_cryptography_provider_registered());
    EXPECT_FALSE(registered_crypto_available());
}

// Cross-binding vectors --------------------------------------------------------

std::vector<std::vector<std::string>> read_vector_rows() {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(std::string(SEDSNET_TEST_FIXTURES) + "/cross_binding_vectors.txt");
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream fields(line);
        std::vector<std::string> row;
        std::string field;
        while (fields >> field) row.push_back(field);
        if (!row.empty()) rows.push_back(std::move(row));
    }
    return rows;
}

TEST(Crypto, CrossBindingVectors) {
    CryptoReset guard;
    const auto rows = read_vector_rows();
    ASSERT_FALSE(rows.empty()) << "missing fixture";
    size_t keys = 0, cryptos = 0, credentials = 0;
    for (const auto& row : rows) {
        if (row[0] != "key") continue;
        ASSERT_EQ(row.size(), 3u);
        const auto key_id = static_cast<uint32_t>(std::stoul(row[1]));
        ASSERT_TRUE(register_software_key(key_id, unhex(row[2])).is_ok());
        ++keys;
    }
    for (const auto& row : rows) {
        if (row[0] == "crypto") {
            ASSERT_EQ(row.size(), 7u);
            const auto key_id = static_cast<uint32_t>(std::stoul(row[1]));
            const auto nonce = unhex(row[2]);
            const auto aad = unhex(row[3]);
            const auto plain = unhex(row[4]);
            std::vector<uint8_t> ciphertext(plain.size());
            std::array<uint8_t, 32> tag{};
            auto sealed = seal_with_registered_crypto(key_id, nonce, aad, plain, ciphertext, tag);
            ASSERT_TRUE(sealed.is_ok());
            const auto [clen, tlen] = sealed.value();
            EXPECT_EQ(hex(std::span<const uint8_t>(ciphertext).first(clen)), row[5]) << "crypto " << key_id;
            EXPECT_EQ(hex(std::span<const uint8_t>(tag).first(tlen)), row[6]) << "crypto " << key_id;
            std::vector<uint8_t> opened(clen);
            auto olen = open_with_registered_crypto(key_id,
                                                    nonce,
                                                    aad,
                                                    std::span<const uint8_t>(ciphertext).first(clen),
                                                    std::span<const uint8_t>(tag).first(tlen),
                                                    opened);
            ASSERT_TRUE(olen.is_ok());
            opened.resize(olen.value());
            EXPECT_EQ(opened, plain);
            ++cryptos;
        } else if (row[0] == "credential") {
            ASSERT_EQ(row.size(), 10u);
            const auto root = unhex(row[1]);
            ManagedCredential credential;
            credential.subject_id = std::stoull(row[2]);
            credential.key_id = static_cast<uint32_t>(std::stoull(row[3]));
            credential.epoch = std::stoull(row[4]);
            credential.not_before_ms = std::stoull(row[5]);
            credential.not_after_ms = std::stoull(row[6]);
            credential.permissions = static_cast<uint32_t>(std::stoull(row[7]));
            const uint64_t now = std::stoull(row[8]);
            std::array<uint8_t, MANAGED_CREDENTIAL_LEN> out{};
            auto len = issue_managed_credential(root, credential, out);
            ASSERT_TRUE(len.is_ok());
            EXPECT_EQ(hex(std::span<const uint8_t>(out).first(len.value())), row[9]);
            auto verified = verify_managed_credential(root, std::span<const uint8_t>(out).first(len.value()), now);
            ASSERT_TRUE(verified.is_ok());
            EXPECT_EQ(verified.value(), credential);
            ++credentials;
        }
    }
    EXPECT_GT(keys, 0u);
    EXPECT_GT(cryptos, 0u);
    EXPECT_GT(credentials, 0u);
}

}  // namespace
