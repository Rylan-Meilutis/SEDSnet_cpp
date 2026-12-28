// Tests for src/crypto.{hpp,cpp}: the upstream `crypto.rs` unit tests,
// FIPS 180-4 / RFC 4231 known answers for the in-tree SHA-256 and
// HMAC-SHA256, and the `key`, `crypto` and `credential` rows of the shared
// cross-binding vectors (Rust is the reference that generated them).

#include "crypto.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace sedsnet::crypto;
using Bytes = std::vector<std::uint8_t>;

Bytes from_str(const char* s) { return Bytes(s, s + std::strlen(s)); }

Bytes unhex(const std::string& hex) {
    Bytes out;
    if (hex == "-") {
        return out;
    }
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<std::uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

std::string hex(std::span<const std::uint8_t> bytes) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (std::uint8_t b : bytes) {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 0xF]);
    }
    return s;
}

void reset_crypto_state() {
    clear_c_cryptography_provider();
    clear_rust_cryptography_provider();
    clear_software_keys();
}

// ---- upstream `mod tests` -------------------------------------------------

struct XorShim final : CryptographyProvider {
    CryptoResult<SealLengths> seal(std::uint32_t key_id,
                                   std::span<const std::uint8_t>,
                                   std::span<const std::uint8_t>,
                                   std::span<const std::uint8_t> plaintext,
                                   std::span<std::uint8_t> ciphertext_out,
                                   std::span<std::uint8_t> tag_out) const override {
        if (ciphertext_out.size() < plaintext.size() || tag_out.size() < 4) {
            return CryptoError::size_mismatch();
        }
        for (std::size_t i = 0; i < plaintext.size(); ++i) {
            ciphertext_out[i] = static_cast<std::uint8_t>(plaintext[i] ^ static_cast<std::uint8_t>(key_id));
        }
        std::memcpy(tag_out.data(), "SEDS", 4);
        return SealLengths{plaintext.size(), 4};
    }

    CryptoResult<std::size_t> open(std::uint32_t key_id,
                                   std::span<const std::uint8_t>,
                                   std::span<const std::uint8_t>,
                                   std::span<const std::uint8_t> ciphertext,
                                   std::span<const std::uint8_t> tag,
                                   std::span<std::uint8_t> plaintext_out) const override {
        if (plaintext_out.size() < ciphertext.size() || tag.size() != 4 || std::memcmp(tag.data(), "SEDS", 4) != 0) {
            return CryptoError::size_mismatch();
        }
        for (std::size_t i = 0; i < ciphertext.size(); ++i) {
            plaintext_out[i] = static_cast<std::uint8_t>(ciphertext[i] ^ static_cast<std::uint8_t>(key_id));
        }
        return ciphertext.size();
    }
};

TEST(Crypto, RustEncryptionRoundtripsWithoutCCallbacks) {
    const XorShim provider;
    const std::array<std::uint8_t, 4> plaintext{1, 2, 3, 4};
    const std::array<std::uint8_t, 12> nonce{};
    const Bytes aad = from_str("aad");
    std::array<std::uint8_t, 8> ciphertext{};
    std::array<std::uint8_t, 8> tag{};
    auto sealed = seal_with(provider, 9, nonce, aad, plaintext, ciphertext, tag);
    ASSERT_TRUE(sealed);
    const auto [ciphertext_len, tag_len] = *sealed;
    EXPECT_EQ(ciphertext_len, plaintext.size());
    EXPECT_EQ(tag_len, 4u);
    std::array<std::uint8_t, 8> opened{};
    auto opened_len = open_with(provider, 9, nonce, aad, std::span(ciphertext).first(ciphertext_len),
                                std::span(tag).first(tag_len), opened);
    ASSERT_TRUE(opened_len);
    EXPECT_EQ(*opened_len, plaintext.size());
    EXPECT_EQ(0, std::memcmp(opened.data(), plaintext.data(), plaintext.size()));
}

TEST(Crypto, SoftwareKeysRotateRemoveAndRejectShortKeys) {
    clear_software_keys();
    const std::uint32_t key_id = 0x5EED0001;
    const Bytes short_key(SOFTWARE_KEY_MIN_LEN - 1, 7);
    EXPECT_EQ(register_software_key(key_id, short_key).error(), CryptoError::bad_arg());
    EXPECT_TRUE(register_software_key(key_id, short_key).is_err());
    EXPECT_FALSE(software_key_registered(key_id));

    ASSERT_TRUE(register_software_key(key_id, Bytes(32, 1)));
    EXPECT_TRUE(software_key_registered(key_id));
    const std::array<std::uint8_t, 12> nonce{3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};
    const Bytes a = from_str("a");
    const Bytes data = from_str("data");
    std::array<std::uint8_t, 4> ciphertext{};
    std::array<std::uint8_t, SOFTWARE_TAG_LEN> tag{};
    ASSERT_TRUE(detail::seal_with_software_key(key_id, nonce, a, data, ciphertext, tag));

    // Rotation replaces the key in place: old ciphertext no longer opens.
    ASSERT_TRUE(register_software_key(key_id, Bytes(32, 2)));
    std::array<std::uint8_t, 4> opened{};
    EXPECT_TRUE(detail::open_with_software_key(key_id, nonce, a, ciphertext, tag, opened).is_err());

    EXPECT_TRUE(remove_software_key(key_id));
    EXPECT_FALSE(remove_software_key(key_id));
    EXPECT_FALSE(software_key_registered(key_id));
    auto missing = detail::seal_with_software_key(key_id, nonce, a, data, ciphertext, tag);
    ASSERT_TRUE(missing.is_err());
    EXPECT_EQ(missing.error(), CryptoError::bad_arg());

    for (std::uint32_t id = 0; id < SOFTWARE_KEY_SLOTS; ++id) {
        ASSERT_TRUE(register_software_key(id, Bytes(SOFTWARE_KEY_MIN_LEN, 9)));
    }
    auto full = register_software_key(99, Bytes(SOFTWARE_KEY_MIN_LEN, 9));
    ASSERT_TRUE(full.is_err());
    EXPECT_EQ(full.error(), CryptoError::size_mismatch());
    clear_software_keys();
    EXPECT_FALSE(software_crypto_available());
}

TEST(Crypto, ManagedCredentialsVerifyAndRejectTamperOrExpiry) {
    const Bytes root = from_str("root key material with at least 32 bytes");
    ManagedCredential credential;
    credential.subject_id = 0xAABB;
    credential.key_id = 7;
    credential.epoch = 11;
    credential.not_before_ms = 100;
    credential.not_after_ms = 1'000;
    credential.permissions = 0x05;
    std::array<std::uint8_t, MANAGED_CREDENTIAL_LEN> bytes{};
    auto len = issue_managed_credential(root, credential, bytes);
    ASSERT_TRUE(len);
    EXPECT_EQ(*len, MANAGED_CREDENTIAL_LEN);
    auto verified = verify_managed_credential(root, bytes, 500);
    ASSERT_TRUE(verified);
    EXPECT_EQ(*verified, credential);

    auto tampered = bytes;
    tampered[20] ^= 0x01;
    EXPECT_TRUE(verify_managed_credential(root, tampered, 500).is_err());
    EXPECT_TRUE(verify_managed_credential(root, bytes, 1'001).is_err());
}

// ---- additional behaviour checks -----------------------------------------

TEST(Crypto, ManagedCredentialErrorsMatchUpstream) {
    const Bytes root = from_str("root key material with at least 32 bytes");
    ManagedCredential credential;
    credential.not_before_ms = 10;
    credential.not_after_ms = 20;
    std::array<std::uint8_t, MANAGED_CREDENTIAL_LEN> bytes{};
    std::array<std::uint8_t, MANAGED_CREDENTIAL_LEN - 1> small{};
    EXPECT_EQ(issue_managed_credential(Bytes(15, 1), credential, bytes).error(), CryptoError::bad_arg());
    EXPECT_EQ(issue_managed_credential(root, credential, small).error(), CryptoError::bad_arg());
    ASSERT_TRUE(issue_managed_credential(root, credential, bytes));

    EXPECT_EQ(verify_managed_credential(root, small, 15).error(), CryptoError::bad_arg());
    EXPECT_EQ(verify_managed_credential(root, bytes, 9).error(), CryptoError::handler("credential expired"));
    EXPECT_EQ(verify_managed_credential(root, bytes, 21).error(), CryptoError::handler("credential expired"));
    EXPECT_TRUE(verify_managed_credential(root, bytes, 10));
    EXPECT_TRUE(verify_managed_credential(root, bytes, 20));

    auto bad_sig = bytes;
    bad_sig[MANAGED_CREDENTIAL_LEN - 1] ^= 0x80;
    EXPECT_EQ(verify_managed_credential(root, bad_sig, 15).error(), CryptoError::handler("credential signature"));
    auto bad_magic = bytes;
    bad_magic[0] ^= 0x01;
    EXPECT_EQ(verify_managed_credential(root, bad_magic, 15).error(), CryptoError::bad_arg());
    // The issued bytes carry an oversized buffer's tail untouched.
    std::array<std::uint8_t, MANAGED_CREDENTIAL_LEN + 4> big{};
    big.back() = 0xEE;
    auto len = issue_managed_credential(root, credential, big);
    ASSERT_TRUE(len);
    EXPECT_EQ(*len, MANAGED_CREDENTIAL_LEN);
    EXPECT_EQ(big.back(), 0xEE);
}

TEST(Crypto, SoftwareSealSizeChecksAndTagTamper) {
    reset_crypto_state();
    ASSERT_TRUE(register_software_key(1, Bytes(32, 0x42)));
    const Bytes nonce(12, 0);
    const Bytes plain = from_str("hello world, a longer message than one 32 byte block!!");
    Bytes ct(plain.size());
    std::array<std::uint8_t, SOFTWARE_TAG_LEN> tag{};
    Bytes small_ct(plain.size() - 1);
    std::array<std::uint8_t, SOFTWARE_TAG_LEN - 1> small_tag{};
    EXPECT_EQ(seal_with_registered_crypto(1, nonce, {}, plain, small_ct, tag).error(), CryptoError::size_mismatch());
    EXPECT_EQ(seal_with_registered_crypto(1, nonce, {}, plain, ct, small_tag).error(), CryptoError::size_mismatch());
    auto sealed = seal_with_registered_crypto(1, nonce, {}, plain, ct, tag);
    ASSERT_TRUE(sealed);
    EXPECT_EQ(sealed->first, plain.size());
    EXPECT_EQ(sealed->second, SOFTWARE_TAG_LEN);

    Bytes out(plain.size());
    // Tag length must be exactly SOFTWARE_TAG_LEN when opening.
    EXPECT_EQ(open_with_registered_crypto(1, nonce, {}, ct, std::span(tag).first(15), out).error(),
              CryptoError::size_mismatch());
    auto bad = tag;
    bad[3] ^= 1;
    EXPECT_EQ(open_with_registered_crypto(1, nonce, {}, ct, bad, out).error(), CryptoError::handler("crypto open"));
    // Different AAD fails authentication.
    EXPECT_TRUE(open_with_registered_crypto(1, nonce, from_str("x"), ct, tag, out).is_err());
    auto opened = open_with_registered_crypto(1, nonce, {}, ct, tag, out);
    ASSERT_TRUE(opened);
    EXPECT_EQ(out, plain);
    reset_crypto_state();
}

struct CShimState {
    int seal_calls = 0;
    int open_calls = 0;
    std::int32_t status = 0;
    std::size_t report_len = 0;
    bool saw_null = false;
};

extern "C" std::int32_t c_seal(std::uint32_t key_id,
                               const std::uint8_t* nonce,
                               std::size_t,
                               const std::uint8_t* aad,
                               std::size_t,
                               const std::uint8_t* plaintext,
                               std::size_t plaintext_len,
                               std::uint8_t* ciphertext_out,
                               std::size_t,
                               std::size_t* ciphertext_len_out,
                               std::uint8_t* tag_out,
                               std::size_t,
                               std::size_t* tag_len_out,
                               void* user) {
    auto* st = static_cast<CShimState*>(user);
    st->seal_calls++;
    st->saw_null |= nonce == nullptr || aad == nullptr || plaintext == nullptr;
    for (std::size_t i = 0; i < plaintext_len; ++i) {
        ciphertext_out[i] = static_cast<std::uint8_t>(plaintext[i] + key_id);
    }
    tag_out[0] = 0xAB;
    *ciphertext_len_out = st->report_len ? st->report_len : plaintext_len;
    *tag_len_out = 1;
    return st->status;
}

extern "C" std::int32_t c_open(std::uint32_t key_id,
                               const std::uint8_t* nonce,
                               std::size_t,
                               const std::uint8_t* aad,
                               std::size_t,
                               const std::uint8_t* ciphertext,
                               std::size_t ciphertext_len,
                               const std::uint8_t*,
                               std::size_t,
                               std::uint8_t* plaintext_out,
                               std::size_t,
                               std::size_t* plaintext_len_out,
                               void* user) {
    auto* st = static_cast<CShimState*>(user);
    st->open_calls++;
    st->saw_null |= nonce == nullptr || aad == nullptr;
    for (std::size_t i = 0; i < ciphertext_len; ++i) {
        plaintext_out[i] = static_cast<std::uint8_t>(ciphertext[i] - key_id);
    }
    *plaintext_len_out = st->report_len ? st->report_len : ciphertext_len;
    return st->status;
}

TEST(Crypto, RegisteredCryptoPrefersCThenProviderThenSoftware) {
    reset_crypto_state();
    EXPECT_FALSE(registered_crypto_available());
    const Bytes nonce(12, 0);
    const Bytes plain = from_str("abc");
    Bytes ct(8);
    Bytes tag(16);

    // Nothing registered: software path with no key -> BadArg.
    EXPECT_EQ(seal_with_registered_crypto(1, nonce, {}, plain, ct, tag).error(), CryptoError::bad_arg());
    EXPECT_EQ(seal_with_registered_c_provider(1, nonce, {}, plain, ct, tag).error(), CryptoError::bad_arg());
    EXPECT_EQ(open_with_registered_c_provider(1, nonce, {}, plain, tag, ct).error(), CryptoError::bad_arg());

    ASSERT_TRUE(register_software_key(2, Bytes(16, 5)));
    EXPECT_TRUE(software_crypto_available());
    EXPECT_TRUE(registered_crypto_available());
    auto sw = seal_with_registered_crypto(2, nonce, {}, plain, ct, tag);
    ASSERT_TRUE(sw);
    EXPECT_EQ(sw->second, SOFTWARE_TAG_LEN);

    static const XorShim xor_shim;
    register_rust_cryptography_provider(&xor_shim);
    EXPECT_TRUE(rust_cryptography_provider_registered());
    auto rs = seal_with_registered_crypto(2, nonce, {}, plain, ct, tag);
    ASSERT_TRUE(rs);
    EXPECT_EQ(rs->second, 4u);
    EXPECT_EQ(ct[0], 'a' ^ 2);

    CShimState st;
    // Half a provider does not count as registered.
    register_c_cryptography_provider(CCryptographyProvider{&c_seal, nullptr, &st});
    EXPECT_FALSE(c_cryptography_provider_registered());
    register_c_cryptography_provider(CCryptographyProvider{&c_seal, &c_open, &st});
    EXPECT_TRUE(c_cryptography_provider_registered());
    auto cs = seal_with_registered_crypto(2, nonce, {}, plain, ct, tag);
    ASSERT_TRUE(cs);
    EXPECT_EQ(cs->first, 3u);
    EXPECT_EQ(cs->second, 1u);
    EXPECT_EQ(ct[0], 'a' + 2);
    EXPECT_EQ(st.seal_calls, 1);
    Bytes out(8);
    auto co = open_with_registered_crypto(2, nonce, {}, std::span(ct).first(3), std::span(tag).first(1), out);
    ASSERT_TRUE(co);
    EXPECT_EQ(*co, 3u);
    EXPECT_EQ(out[0], 'a');
    EXPECT_EQ(st.open_calls, 1);
    // Rust passes non-null pointers even for empty slices.
    EXPECT_FALSE(st.saw_null);

    st.status = 7;
    EXPECT_EQ(seal_with_registered_crypto(2, nonce, {}, plain, ct, tag).error(), CryptoError::handler("crypto seal"));
    EXPECT_EQ(open_with_registered_crypto(2, nonce, {}, plain, tag, out).error(), CryptoError::handler("crypto open"));
    st.status = 0;
    st.report_len = 9;  // beyond the 8-byte buffers
    EXPECT_EQ(seal_with_registered_crypto(2, nonce, {}, plain, ct, tag).error(), CryptoError::size_mismatch());
    EXPECT_EQ(open_with_registered_crypto(2, nonce, {}, plain, tag, out).error(), CryptoError::size_mismatch());

    clear_c_cryptography_provider();
    EXPECT_FALSE(c_cryptography_provider_registered());
    clear_rust_cryptography_provider();
    EXPECT_FALSE(rust_cryptography_provider_registered());
    reset_crypto_state();
    EXPECT_FALSE(registered_crypto_available());
}

// ---- known-answer tests for the primitives --------------------------------

std::string sha256_hex(const Bytes& input) {
    std::uint8_t out[32];
    detail::Sha256::digest(input, out);
    return hex(out);
}

TEST(CryptoKat, Sha256Fips180) {
    EXPECT_EQ(sha256_hex({}), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(sha256_hex(from_str("abc")), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(sha256_hex(from_str("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(sha256_hex(from_str("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu")),
              "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    EXPECT_EQ(sha256_hex(Bytes(1'000'000, 'a')), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(CryptoKat, Sha256StreamingMatchesOneShot) {
    Bytes data(1'000);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 31 + 7);
    }
    for (std::size_t len : {0u, 1u, 55u, 56u, 63u, 64u, 65u, 119u, 120u, 128u, 1'000u}) {
        const Bytes msg(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(len));
        for (std::size_t chunk : {1u, 3u, 63u, 64u, 65u}) {
            detail::Sha256 h;
            for (std::size_t off = 0; off < len; off += chunk) {
                h.update(std::span(msg).subspan(off, std::min(chunk, len - off)));
            }
            std::uint8_t out[32];
            h.finalize(out);
            EXPECT_EQ(hex(out), sha256_hex(msg)) << "len " << len << " chunk " << chunk;
        }
    }
}

// HMAC with a key of at most 64 bytes zero-pads it, so RFC 4231 cases whose
// keys fit in 32 bytes run through the fixed 32-byte-key HMAC unchanged.
std::string hmac_hex(const Bytes& key, const std::vector<Bytes>& chunks) {
    std::uint8_t k[32] = {};
    std::memcpy(k, key.data(), key.size());
    std::vector<std::span<const std::uint8_t>> spans(chunks.begin(), chunks.end());
    std::uint8_t out[32];
    detail::hmac_sha256(k, spans, out);
    return hex(out);
}

TEST(CryptoKat, HmacSha256Rfc4231) {
    EXPECT_EQ(hmac_hex(Bytes(20, 0x0b), {from_str("Hi There")}),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_EQ(hmac_hex(from_str("Jefe"), {from_str("what do ya want "), from_str("for nothing?")}),
              "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    EXPECT_EQ(hmac_hex(Bytes(20, 0xaa), {Bytes(50, 0xdd)}),
              "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
    Bytes key4;
    for (std::uint8_t i = 1; i <= 25; ++i) {
        key4.push_back(i);
    }
    EXPECT_EQ(hmac_hex(key4, {Bytes(50, 0xcd)}), "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b");
    EXPECT_EQ(hmac_hex(Bytes(20, 0x0c), {from_str("Test With Truncation")}).substr(0, 32),
              "a3b6167473100ee06e0c796c2955552b");
}

TEST(CryptoKat, ConstantTimeEq) {
    const Bytes a{1, 2, 3};
    const Bytes b{1, 2, 3};
    const Bytes c{1, 2, 4};
    const Bytes d{1, 2};
    EXPECT_TRUE(detail::constant_time_eq(a, b));
    EXPECT_FALSE(detail::constant_time_eq(a, c));
    EXPECT_FALSE(detail::constant_time_eq(a, d));
    EXPECT_TRUE(detail::constant_time_eq({}, {}));
}

// ---- cross-binding vectors -------------------------------------------------

#ifndef SEDSNET_FIXTURES_DIR
// tests/unit/crypto_test.cpp -> tests/fixtures
std::string fixtures_dir() {
    std::string f = __FILE__;
    const auto slash = f.find_last_of("/\\");
    return (slash == std::string::npos ? std::string(".") : f.substr(0, slash)) + "/../fixtures";
}
#else
std::string fixtures_dir() { return SEDSNET_FIXTURES_DIR; }
#endif

std::vector<std::vector<std::string>> fixture_rows() {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(fixtures_dir() + "/cross_binding_vectors.txt");
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream fields(line);
        std::vector<std::string> row;
        std::string field;
        while (fields >> field) {
            row.push_back(field);
        }
        if (!row.empty()) {
            rows.push_back(row);
        }
    }
    return rows;
}

TEST(CryptoCrossBinding, KeysCryptoAndCredentialRowsMatchRust) {
    const auto rows = fixture_rows();
    ASSERT_FALSE(rows.empty()) << "missing " << fixtures_dir() << "/cross_binding_vectors.txt";
    reset_crypto_state();

    std::size_t keys = 0;
    std::size_t cryptos = 0;
    std::size_t credentials = 0;
    std::map<std::uint32_t, Bytes> key_bytes;
    for (const auto& row : rows) {
        if (row[0] != "key") {
            continue;
        }
        ASSERT_EQ(row.size(), 3u);
        const auto key_id = static_cast<std::uint32_t>(std::stoul(row[1]));
        key_bytes[key_id] = unhex(row[2]);
        ASSERT_TRUE(register_software_key(key_id, key_bytes[key_id])) << "register key " << key_id;
        ++keys;
    }

    for (const auto& row : rows) {
        if (row[0] == "crypto") {
            ASSERT_EQ(row.size(), 7u);
            const auto key_id = static_cast<std::uint32_t>(std::stoul(row[1]));
            const Bytes nonce = unhex(row[2]);
            const Bytes aad = unhex(row[3]);
            const Bytes plain = unhex(row[4]);
            Bytes ciphertext(plain.size());
            std::array<std::uint8_t, 64> tag{};
            auto sealed = seal_with_registered_crypto(key_id, nonce, aad, plain, ciphertext, tag);
            ASSERT_TRUE(sealed) << "seal " << key_id;
            const auto [clen, tlen] = *sealed;
            EXPECT_EQ(hex(std::span(ciphertext).first(clen)), row[5]) << "crypto " << key_id << " ciphertext";
            EXPECT_EQ(hex(std::span(tag).first(tlen)), row[6]) << "crypto " << key_id << " tag";
            Bytes opened(clen);
            auto olen = open_with_registered_crypto(key_id, nonce, aad, std::span(ciphertext).first(clen),
                                                    std::span(tag).first(tlen), opened);
            ASSERT_TRUE(olen) << "open " << key_id;
            opened.resize(*olen);
            EXPECT_EQ(opened, plain) << "crypto " << key_id << " open";
            // The Rust-generated frame halves open here too.
            const Bytes rust_ct = unhex(row[5]);
            const Bytes rust_tag = unhex(row[6]);
            Bytes opened_rust(rust_ct.size());
            ASSERT_TRUE(open_with_registered_crypto(key_id, nonce, aad, rust_ct, rust_tag, opened_rust));
            EXPECT_EQ(opened_rust, plain);
            ++cryptos;
        } else if (row[0] == "credential") {
            ASSERT_EQ(row.size(), 10u);
            const Bytes root = unhex(row[1]);
            ManagedCredential credential;
            credential.subject_id = std::stoull(row[2]);
            credential.key_id = static_cast<std::uint32_t>(std::stoull(row[3]));
            credential.epoch = std::stoull(row[4]);
            credential.not_before_ms = std::stoull(row[5]);
            credential.not_after_ms = std::stoull(row[6]);
            credential.permissions = static_cast<std::uint32_t>(std::stoull(row[7]));
            const std::uint64_t now = std::stoull(row[8]);
            std::array<std::uint8_t, MANAGED_CREDENTIAL_LEN> out{};
            auto len = issue_managed_credential(root, credential, out);
            ASSERT_TRUE(len);
            EXPECT_EQ(hex(std::span(out).first(*len)), row[9]) << "credential";
            auto verified = verify_managed_credential(root, std::span(out).first(*len), now);
            ASSERT_TRUE(verified) << "credential fields";
            EXPECT_EQ(*verified, credential);
            auto verified_rust = verify_managed_credential(root, unhex(row[9]), now);
            ASSERT_TRUE(verified_rust);
            EXPECT_EQ(*verified_rust, credential);
            ++credentials;
        }
    }
    EXPECT_GT(keys, 0u);
    EXPECT_GT(cryptos, 0u);
    EXPECT_GT(credentials, 0u);
    reset_crypto_state();
}

}  // namespace
