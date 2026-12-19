#pragma once
#include "crypto.h"
#include <cstdint>
#include <string>
#include <string_view>

// Passwords (pw_vault.h): the pure parts. One-time codes, the password generator, and what a
// passkey needs: CBOR, ES256 keys (Windows CNG: Monocypher has no P-256), authenticator data.
// Unit-tested (tests/pw_tests.cpp) against RFC 4226 / 6238 and round trips through CNG.
namespace pw {

using crypto::Bytes;

// ------------------------------------------------------------------ one-time codes
enum class OtpAlgo { Sha1, Sha256, Sha512 };
struct Totp {
    Bytes secret;
    OtpAlgo algo = OtpAlgo::Sha1;
    int digits = 6;                         // 6 to 8
    int period = 30;                        // seconds
    std::string issuer, account;
    bool valid() const { return !secret.empty(); }
};
// what the user pasted: an otpauth://totp/... link (a QR code's text) or the secret alone, in
// base32 (blanks and dashes ignored). False: neither, or a link with values out of range.
bool totp_parse(std::string_view text, Totp& out);
std::string totp_code(const Totp& t, uint64_t unixTime);
int totp_remaining(const Totp& t, uint64_t unixTime);       // seconds the code has left
std::string hotp(const Bytes& key, uint64_t counter, OtpAlgo a, int digits);
Bytes hmac(OtpAlgo a, const Bytes& key, const void* data, size_t n);
// RFC 4648 base32: any case, '=' padding, blanks and dashes ignored
bool base32_decode(std::string_view s, Bytes& out);
uint64_t unix_now();

// ------------------------------------------------------------------ generator
struct GenOptions {
    int length = 20;
    bool lower = true, upper = true, digits = true, symbols = true;
};
// uniform over the chosen sets, with at least one character of each
std::string generate_password(const GenOptions& o);

// ------------------------------------------------------------------ CBOR (encoding)
struct Cbor {
    Bytes b;
    void head(uint8_t major, uint64_t v);
    void uint(uint64_t v) { head(0, v); }
    void sint(int64_t v) { if (v >= 0) head(0, (uint64_t)v); else head(1, (uint64_t)(-1 - v)); }
    void bytes(const void* p, size_t n);
    void text(std::string_view s);
    void array(size_t n) { head(4, n); }
    void map(size_t n) { head(5, n); }
    void boolean(bool v) { b.push_back(v ? 0xF5 : 0xF4); }
};

// ------------------------------------------------------------------ passkeys
// An ES256 key (ECDSA on P-256 with SHA-256).
struct P256 {
    Bytes priv;                             // BCRYPT_ECCPRIVATE_BLOB: header, X, Y, d
    bool generate();
    bool public_xy(uint8_t x[32], uint8_t y[32]) const;
    bool sign(const void* msg, size_t n, Bytes& derSig) const;     // over SHA-256(msg); DER as WebAuthn wants
    void wipe();
};
bool p256_verify(const uint8_t x[32], const uint8_t y[32], const void* msg, size_t n, const Bytes& derSig);
Bytes der_signature(const uint8_t rs[64]);
bool raw_signature(const Bytes& der, uint8_t rs[64]);
Bytes cose_es256(const uint8_t x[32], const uint8_t y[32]);

// authenticator data: SHA-256(rpId) | flags | sign count (big-endian), and for a new
// credential the attested data: AAGUID | credential ID length (big-endian u16) | ID | COSE key
enum : uint8_t { kFlagUP = 0x01, kFlagUV = 0x04, kFlagBE = 0x08, kFlagBS = 0x10, kFlagAT = 0x40 };
Bytes authenticator_data(std::string_view rpId, uint8_t flags, uint32_t signCount, const uint8_t* aaguid = nullptr,
                         const Bytes* credId = nullptr, const Bytes* coseKey = nullptr);
// authenticatorGetInfo (CTAP 2.1) as the Windows passkey plugin registration takes it
Bytes authenticator_info(const uint8_t aaguid[16]);
// Explorer Plus' AAGUID: which kind of authenticator made a passkey (sites may show its name)
extern const uint8_t kAaguid[16];

} // namespace pw
