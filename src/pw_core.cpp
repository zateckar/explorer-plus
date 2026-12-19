#include "pw_core.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cstring>

namespace pw {

// 8cb771ec-d896-4d2e-86e5-818cbd878292
const uint8_t kAaguid[16] = { 0x8c, 0xb7, 0x71, 0xec, 0xd8, 0x96, 0x4d, 0x2e, 0x86, 0xe5, 0x81, 0x8c, 0xbd, 0x87, 0x82, 0x92 };

// ------------------------------------------------------------------ one-time codes
bool base32_decode(std::string_view s, Bytes& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0;
    bool padding = false;
    for (char c : s) {
        if (c == ' ' || c == '-' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') { padding = true; continue; }
        if (padding) return false;                  // (text after the padding)
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a';
        else if (c >= '2' && c <= '7') v = c - '2' + 26;
        else return false;
        acc = (acc << 5) | (uint32_t)v;
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
        }
    }
    return true;
}

Bytes hmac(OtpAlgo a, const Bytes& key, const void* data, size_t n) {
    LPCWSTR id = a == OtpAlgo::Sha512 ? BCRYPT_SHA512_ALGORITHM : a == OtpAlgo::Sha256 ? BCRYPT_SHA256_ALGORITHM : BCRYPT_SHA1_ALGORITHM;
    size_t len = a == OtpAlgo::Sha512 ? 64 : a == OtpAlgo::Sha256 ? 32 : 20;
    Bytes out(len);
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, id, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return {};
    // (an empty key: BCrypt wants a non-null pointer)
    static uint8_t none = 0;
    NTSTATUS st = BCryptHash(alg, key.empty() ? &none : (PUCHAR)key.data(), (ULONG)key.size(), (PUCHAR)data, (ULONG)n, out.data(), (ULONG)len);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st != 0) return {};
    return out;
}

std::string hotp(const Bytes& key, uint64_t counter, OtpAlgo a, int digits) {
    uint8_t msg[8];
    for (int i = 7; i >= 0; --i) { msg[i] = (uint8_t)counter; counter >>= 8; }
    Bytes h = hmac(a, key, msg, 8);
    if (h.empty()) return {};
    int off = h.back() & 0x0F;
    uint32_t bin = ((uint32_t)(h[off] & 0x7F) << 24) | ((uint32_t)h[off + 1] << 16) | ((uint32_t)h[off + 2] << 8) | h[off + 3];
    uint32_t mod = 1;
    for (int i = 0; i < digits; ++i) mod *= 10;
    std::string s = std::to_string(bin % mod);
    if ((int)s.size() < digits) s.insert(0, (size_t)digits - s.size(), '0');
    return s;
}

std::string totp_code(const Totp& t, uint64_t unixTime) {
    if (!t.valid() || t.period <= 0) return {};
    return hotp(t.secret, unixTime / (uint64_t)t.period, t.algo, t.digits);
}

int totp_remaining(const Totp& t, uint64_t unixTime) {
    if (t.period <= 0) return 0;
    return t.period - (int)(unixTime % (uint64_t)t.period);
}

uint64_t unix_now() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t v = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (v - 116444736000000000ull) / 10000000ull;
}

static std::string url_decode(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            o += (char)std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16);
            i += 2;
        } else if (s[i] == '+') {
            o += ' ';
        } else {
            o += s[i];
        }
    }
    return o;
}

static bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}

bool totp_parse(std::string_view text, Totp& out) {
    out = Totp{};
    while (!text.empty() && isspace((unsigned char)text.front())) text.remove_prefix(1);
    while (!text.empty() && isspace((unsigned char)text.back())) text.remove_suffix(1);
    if (text.empty()) return false;
    constexpr std::string_view scheme = "otpauth://";
    if (text.size() < scheme.size() || !iequals(text.substr(0, scheme.size()), scheme)) {
        // the secret alone
        if (!base32_decode(text, out.secret) || out.secret.empty()) { out.secret.clear(); return false; }
        return true;
    }
    std::string_view rest = text.substr(scheme.size());
    size_t slash = rest.find('/');
    if (slash == std::string_view::npos || !iequals(rest.substr(0, slash), "totp")) return false;   // (HOTP: counters don't sync)
    rest.remove_prefix(slash + 1);
    size_t q = rest.find('?');
    std::string label = url_decode(rest.substr(0, q));
    if (size_t c = label.find(':'); c != std::string::npos) {
        out.issuer = label.substr(0, c);
        out.account = label.substr(c + 1);
        while (!out.account.empty() && out.account.front() == ' ') out.account.erase(0, 1);
    } else {
        out.account = label;
    }
    bool haveSecret = false;
    if (q != std::string_view::npos) {
        std::string_view qs = rest.substr(q + 1);
        while (!qs.empty()) {
            size_t amp = qs.find('&');
            std::string_view kv = qs.substr(0, amp);
            qs = amp == std::string_view::npos ? std::string_view() : qs.substr(amp + 1);
            size_t eq = kv.find('=');
            if (eq == std::string_view::npos) continue;
            std::string_view k = kv.substr(0, eq);
            std::string v = url_decode(kv.substr(eq + 1));
            if (iequals(k, "secret")) {
                if (!base32_decode(v, out.secret) || out.secret.empty()) return false;
                haveSecret = true;
            } else if (iequals(k, "issuer")) {
                out.issuer = v;
            } else if (iequals(k, "algorithm")) {
                if (iequals(v, "SHA1")) out.algo = OtpAlgo::Sha1;
                else if (iequals(v, "SHA256")) out.algo = OtpAlgo::Sha256;
                else if (iequals(v, "SHA512")) out.algo = OtpAlgo::Sha512;
                else return false;
            } else if (iequals(k, "digits")) {
                int d = atoi(v.c_str());
                if (d < 6 || d > 8) return false;
                out.digits = d;
            } else if (iequals(k, "period")) {
                int p = atoi(v.c_str());
                if (p < 1 || p > 3600) return false;
                out.period = p;
            }
        }
    }
    if (!haveSecret) { out = Totp{}; return false; }
    return true;
}

// ------------------------------------------------------------------ generator
std::string generate_password(const GenOptions& o) {
    static const char* sets[4] = { "abcdefghijkmnopqrstuvwxyz", "ABCDEFGHJKLMNPQRSTUVWXYZ", "23456789", "!#$%&*+-=?@^_" };
    bool use[4] = { o.lower, o.upper, o.digits, o.symbols };
    std::string alphabet;
    int chosen = 0;
    for (int i = 0; i < 4; ++i) if (use[i]) { alphabet += sets[i]; ++chosen; }
    if (alphabet.empty()) { alphabet = sets[0]; use[0] = true; chosen = 1; }
    int len = std::clamp(o.length, std::max(4, chosen), 128);
    // rejection sampling: a byte below the largest multiple of the alphabet's size
    uint32_t n = (uint32_t)alphabet.size(), limit = 256 - 256 % n;
    for (;;) {
        std::string s;
        while ((int)s.size() < len) {
            uint8_t buf[64];
            crypto::random(buf, sizeof buf);
            for (uint8_t c : buf) if (c < limit && (int)s.size() < len) s += alphabet[c % n];
            crypto::wipe(buf, sizeof buf);
        }
        bool all = true;
        for (int i = 0; i < 4; ++i) if (use[i] && s.find_first_of(sets[i]) == std::string::npos) all = false;
        if (all) return s;
    }
}

// ------------------------------------------------------------------ CBOR
void Cbor::head(uint8_t major, uint64_t v) {
    uint8_t m = (uint8_t)(major << 5);
    if (v < 24) { b.push_back(m | (uint8_t)v); return; }
    int n = v <= 0xFF ? 1 : v <= 0xFFFF ? 2 : v <= 0xFFFFFFFFull ? 4 : 8;
    b.push_back(m | (uint8_t)(n == 1 ? 24 : n == 2 ? 25 : n == 4 ? 26 : 27));
    for (int i = n - 1; i >= 0; --i) b.push_back((uint8_t)(v >> (8 * i)));
}
void Cbor::bytes(const void* p, size_t n) {
    head(2, n);
    b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n);
}
void Cbor::text(std::string_view s) {
    head(3, s.size());
    b.insert(b.end(), s.begin(), s.end());
}

// ------------------------------------------------------------------ P-256
namespace {
struct Alg {
    BCRYPT_ALG_HANDLE h = nullptr;
    Alg() { BCryptOpenAlgorithmProvider(&h, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0); }
    ~Alg() { if (h) BCryptCloseAlgorithmProvider(h, 0); }
};
struct KeyH {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~KeyH() { if (h) BCryptDestroyKey(h); }
};
constexpr size_t kBlob = sizeof(BCRYPT_ECCKEY_BLOB) + 3 * 32;
}

bool P256::generate() {
    Alg a;
    KeyH k;
    if (!a.h || BCryptGenerateKeyPair(a.h, &k.h, 256, 0) != 0 || BCryptFinalizeKeyPair(k.h, 0) != 0) return false;
    ULONG n = 0;
    if (BCryptExportKey(k.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, nullptr, 0, &n, 0) != 0 || n != kBlob) return false;
    priv.assign(n, 0);
    if (BCryptExportKey(k.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, priv.data(), n, &n, 0) != 0) { wipe(); return false; }
    return true;
}

bool P256::public_xy(uint8_t x[32], uint8_t y[32]) const {
    if (priv.size() != kBlob) return false;
    auto* h = (const BCRYPT_ECCKEY_BLOB*)priv.data();
    if (h->dwMagic != BCRYPT_ECDSA_PRIVATE_P256_MAGIC || h->cbKey != 32) return false;
    memcpy(x, priv.data() + sizeof(*h), 32);
    memcpy(y, priv.data() + sizeof(*h) + 32, 32);
    return true;
}

bool P256::sign(const void* msg, size_t n, Bytes& derSig) const {
    uint8_t x[32], y[32];
    if (!public_xy(x, y)) return false;
    Alg a;
    KeyH k;
    if (!a.h || BCryptImportKeyPair(a.h, nullptr, BCRYPT_ECCPRIVATE_BLOB, &k.h, (PUCHAR)priv.data(), (ULONG)priv.size(), 0) != 0) return false;
    crypto::Hash32 hash = crypto::sha256(msg, n);
    uint8_t rs[64];
    ULONG got = 0;
    if (BCryptSignHash(k.h, nullptr, hash.data(), 32, rs, 64, &got, 0) != 0 || got != 64) return false;
    derSig = der_signature(rs);
    return true;
}

void P256::wipe() {
    if (!priv.empty()) crypto::wipe(priv.data(), priv.size());
    priv.clear();
}

bool p256_verify(const uint8_t x[32], const uint8_t y[32], const void* msg, size_t n, const Bytes& derSig) {
    uint8_t rs[64];
    if (!raw_signature(derSig, rs)) return false;
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
    auto* h = (BCRYPT_ECCKEY_BLOB*)blob;
    h->dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    h->cbKey = 32;
    memcpy(blob + sizeof(*h), x, 32);
    memcpy(blob + sizeof(*h) + 32, y, 32);
    Alg a;
    KeyH k;
    if (!a.h || BCryptImportKeyPair(a.h, nullptr, BCRYPT_ECCPUBLIC_BLOB, &k.h, blob, sizeof blob, 0) != 0) return false;
    crypto::Hash32 hash = crypto::sha256(msg, n);
    return BCryptVerifySignature(k.h, nullptr, hash.data(), 32, rs, 64, 0) == 0;
}

// an ASN.1 INTEGER of a big-endian unsigned number: no leading zeros, but one before a high bit
static void der_int(Bytes& out, const uint8_t* v, size_t n) {
    size_t i = 0;
    while (i + 1 < n && v[i] == 0) ++i;
    bool pad = (v[i] & 0x80) != 0;
    out.push_back(0x02);
    out.push_back((uint8_t)(n - i + (pad ? 1 : 0)));
    if (pad) out.push_back(0);
    out.insert(out.end(), v + i, v + n);
}

Bytes der_signature(const uint8_t rs[64]) {
    Bytes body;
    der_int(body, rs, 32);
    der_int(body, rs + 32, 32);
    Bytes out{ 0x30, (uint8_t)body.size() };
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

bool raw_signature(const Bytes& der, uint8_t rs[64]) {
    if (der.size() < 8 || der[0] != 0x30 || der[1] != der.size() - 2) return false;
    size_t p = 2;
    for (int part = 0; part < 2; ++part) {
        if (p + 2 > der.size() || der[p] != 0x02) return false;
        size_t len = der[p + 1];
        p += 2;
        if (len == 0 || p + len > der.size()) return false;
        const uint8_t* v = der.data() + p;
        while (len > 32 && *v == 0) { ++v; --len; }
        if (len > 32) return false;
        memset(rs + part * 32, 0, 32);
        memcpy(rs + part * 32 + 32 - len, v, len);
        p += der[p - 1];
    }
    return p == der.size();
}

Bytes cose_es256(const uint8_t x[32], const uint8_t y[32]) {
    Cbor c;
    c.map(5);
    c.uint(1); c.uint(2);           // kty: EC2
    c.uint(3); c.sint(-7);          // alg: ES256
    c.sint(-1); c.uint(1);          // crv: P-256
    c.sint(-2); c.bytes(x, 32);
    c.sint(-3); c.bytes(y, 32);
    return c.b;
}

Bytes authenticator_data(std::string_view rpId, uint8_t flags, uint32_t signCount, const uint8_t* aaguid, const Bytes* credId,
                         const Bytes* coseKey) {
    crypto::Hash32 h = crypto::sha256(rpId.data(), rpId.size());
    Bytes out(h.begin(), h.end());
    out.push_back(flags);
    for (int i = 3; i >= 0; --i) out.push_back((uint8_t)(signCount >> (8 * i)));
    if (flags & kFlagAT) {
        out.insert(out.end(), aaguid, aaguid + 16);
        out.push_back((uint8_t)(credId->size() >> 8));
        out.push_back((uint8_t)credId->size());
        out.insert(out.end(), credId->begin(), credId->end());
        out.insert(out.end(), coseKey->begin(), coseKey->end());
    }
    return out;
}

Bytes authenticator_info(const uint8_t aaguid[16]) {
    // {1: ["FIDO_2_0", "FIDO_2_1"], 3: aaguid, 4: {"rk": true, "up": true, "uv": true},
    //  9: ["internal"], 10: [{"alg": -7, "type": "public-key"}]}
    Cbor c;
    c.map(5);
    c.uint(1); c.array(2); c.text("FIDO_2_0"); c.text("FIDO_2_1");
    c.uint(3); c.bytes(aaguid, 16);
    c.uint(4); c.map(3); c.text("rk"); c.boolean(true); c.text("up"); c.boolean(true); c.text("uv"); c.boolean(true);
    c.uint(9); c.array(1); c.text("internal");
    c.uint(10); c.array(1); c.map(2); c.text("alg"); c.sint(-7); c.text("type"); c.text("public-key");
    return c.b;
}

} // namespace pw
