#include "pw_kdbx.h"
#include "../third_party/monocypher/monocypher.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cstring>

namespace kdbx {

const uint8_t kCipherAes256[16] = { 0x31, 0xc1, 0xf2, 0xe6, 0xbf, 0x71, 0x43, 0x50, 0xbe, 0x58, 0x05, 0x21, 0x6a, 0xfc, 0x5a, 0xff };
const uint8_t kCipherChaCha20[16] = { 0xd6, 0x03, 0x8a, 0x2b, 0x8b, 0x6f, 0x4c, 0xb5, 0xa5, 0x24, 0x33, 0x9a, 0x31, 0xdb, 0xb5, 0x9a };
const uint8_t kKdfAes[16] = { 0xc9, 0xd9, 0xf3, 0x9a, 0x62, 0x8a, 0x44, 0x60, 0xbf, 0x74, 0x0d, 0x08, 0xc1, 0x8a, 0x4f, 0xea };
const uint8_t kKdfArgon2d[16] = { 0xef, 0x63, 0x6d, 0xdf, 0x8c, 0x29, 0x44, 0x4b, 0x91, 0xf7, 0xa9, 0xa4, 0x03, 0xe3, 0x0a, 0x0c };
const uint8_t kKdfArgon2id[16] = { 0x9e, 0x29, 0x8b, 0x19, 0x56, 0xdb, 0x47, 0x73, 0xb2, 0x3d, 0xfc, 0x3e, 0xc6, 0xf0, 0xa1, 0xe6 };

namespace {

constexpr uint32_t kSig1 = 0x9AA2D903, kSig2 = 0xB54BFB67;
constexpr uint32_t kInnerChaCha20 = 3;
constexpr size_t kBlockSize = 1u << 20;         // the HMAC blocks written
constexpr size_t kMaxFile = 512u << 20;
constexpr uint64_t kMaxAesRounds = 1000000000ull;  // (about half a minute; KeePassXC's 1 s is some 30 million)

void put16(Bytes& b, uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); }
void put32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
void put64(Bytes& b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
void putn(Bytes& b, const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint64_t get64(const uint8_t* p) { return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32); }

// ---- hashes and ciphers (Windows CNG; ChaCha20 and Argon2 from Monocypher)
struct Alg {
    BCRYPT_ALG_HANDLE h = nullptr;
    Alg(const wchar_t* id, ULONG flags = 0) { if (BCryptOpenAlgorithmProvider(&h, id, nullptr, flags) != 0) h = nullptr; }
    ~Alg() { if (h) BCryptCloseAlgorithmProvider(h, 0); }
};
struct KeyH {
    BCRYPT_KEY_HANDLE h = nullptr;
    ~KeyH() { if (h) BCryptDestroyKey(h); }
};

using Hash64 = std::array<uint8_t, 64>;
Hash64 sha512(std::initializer_list<std::pair<const void*, size_t>> parts) {
    Hash64 out{};
    static Alg a(BCRYPT_SHA512_ALGORITHM);
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!a.h || BCryptCreateHash(a.h, &h, nullptr, 0, nullptr, 0, 0) != 0) return out;
    for (auto& p : parts) BCryptHashData(h, (PUCHAR)p.first, (ULONG)p.second, 0);
    BCryptFinishHash(h, out.data(), 64, 0);
    BCryptDestroyHash(h);
    return out;
}
crypto::Hash32 sha256(std::initializer_list<std::pair<const void*, size_t>> parts) {
    crypto::Sha256 s;
    for (auto& p : parts) s.update(p.first, p.second);
    return s.final();
}

bool aes_key(const uint8_t key[32], const wchar_t* mode, Alg& a, KeyH& k) {
    if (!a.h || BCryptSetProperty(a.h, BCRYPT_CHAINING_MODE, (PUCHAR)mode, (ULONG)((wcslen(mode) + 1) * sizeof(wchar_t)), 0) != 0) return false;
    return BCryptGenerateSymmetricKey(a.h, &k.h, nullptr, 0, (PUCHAR)key, 32, 0) == 0;
}

bool aes_cbc(bool encrypt, const uint8_t key[32], const uint8_t iv[16], const Bytes& in, Bytes& out) {
    Alg a(BCRYPT_AES_ALGORITHM);
    KeyH k;
    if (!aes_key(key, BCRYPT_CHAIN_MODE_CBC, a, k)) return false;
    uint8_t v[16];
    memcpy(v, iv, 16);
    ULONG n = 0;
    auto run = [&](PUCHAR o, ULONG cap) {
        memcpy(v, iv, 16);
        return encrypt ? BCryptEncrypt(k.h, (PUCHAR)in.data(), (ULONG)in.size(), nullptr, v, 16, o, cap, &n, BCRYPT_BLOCK_PADDING)
                       : BCryptDecrypt(k.h, (PUCHAR)in.data(), (ULONG)in.size(), nullptr, v, 16, o, cap, &n, BCRYPT_BLOCK_PADDING);
    };
    if (run(nullptr, 0) != 0) return false;
    out.assign(n, 0);
    if (run(out.data(), (ULONG)out.size()) != 0) return false;
    out.resize(n);
    return true;
}

// AES-KDF: the key encrypted `rounds` times with AES-256-ECB under the seed, then SHA-256
bool aes_kdf(const crypto::Key& composite, const Bytes& seed, uint64_t rounds, crypto::Key& out) {
    if (seed.size() != 32 || rounds > kMaxAesRounds) return false;
    Alg a(BCRYPT_AES_ALGORITHM);
    KeyH k;
    if (!aes_key(seed.data(), BCRYPT_CHAIN_MODE_ECB, a, k)) return false;
    uint8_t buf[32];
    memcpy(buf, composite.data(), 32);
    ULONG n = 0;
    for (uint64_t i = 0; i < rounds; ++i)
        if (BCryptEncrypt(k.h, buf, 32, nullptr, nullptr, 0, buf, 32, &n, 0) != 0) return false;
    crypto::Hash32 h = crypto::sha256(buf, 32);
    memcpy(out.data(), h.data(), 32);
    crypto::wipe(buf, 32);
    return true;
}

bool argon2(const crypto::Key& composite, const VarDict& p, bool id, crypto::Key& out) {
    Bytes salt = p.bytes("S"), secret = p.bytes("K"), ad = p.bytes("A");
    uint64_t lanes = p.number("P", 0), mem = p.number("M", 0), passes = p.number("I", 0), ver = p.number("V", 0x13);
    if (ver != 0x13 || salt.size() < 8 || lanes < 1 || lanes > 64 || passes < 1 || passes > 100000 || mem < 8 * 1024 * lanes ||
        mem > (2ull << 30))
        return false;
    uint32_t blocks = (uint32_t)(mem / 1024);
    void* work = VirtualAlloc(nullptr, (SIZE_T)blocks * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!work) return false;
    crypto_argon2_config cfg{ id ? (uint32_t)CRYPTO_ARGON2_ID : (uint32_t)CRYPTO_ARGON2_D, blocks, (uint32_t)passes, (uint32_t)lanes };
    crypto_argon2_inputs in{ composite.data(), salt.data(), 32, (uint32_t)salt.size() };
    crypto_argon2_extras ex{ secret.empty() ? nullptr : secret.data(), ad.empty() ? nullptr : ad.data(), (uint32_t)secret.size(), (uint32_t)ad.size() };
    crypto_argon2(out.data(), 32, work, cfg, in, ex);
    crypto_wipe(work, (size_t)blocks * 1024);
    VirtualFree(work, 0, MEM_RELEASE);
    return true;
}

// Unsupported: a key derivation this doesn't know; KeyDerivation: its settings are out of range
// (or the memory isn't there)
Error transform(const crypto::Key& composite, const VarDict& kdf, crypto::Key& out) {
    Bytes uuid = kdf.bytes("$UUID");
    if (uuid.size() != 16) return Error::Unsupported;
    bool ok;
    if (memcmp(uuid.data(), kKdfAes, 16) == 0) ok = aes_kdf(composite, kdf.bytes("S"), kdf.number("R", 0), out);
    else if (memcmp(uuid.data(), kKdfArgon2d, 16) == 0) ok = argon2(composite, kdf, false, out);
    else if (memcmp(uuid.data(), kKdfArgon2id, 16) == 0) ok = argon2(composite, kdf, true, out);
    else return Error::Unsupported;
    return ok ? Error::None : Error::KeyDerivation;
}

Error transformed_key(const crypto::Key& composite, const VarDict& kdf, KeyCache* cache, crypto::Key& out) {
    Bytes params = kdf.serialize();
    if (cache && cache->valid && cache->kdfParams == params && crypto::equal(cache->composite.data(), composite.data(), 32)) {
        out = cache->transformed;
        return Error::None;
    }
    if (Error e = transform(composite, kdf, out); e != Error::None) return e;
    if (cache) {
        cache->kdfParams = params;
        cache->composite = composite;
        cache->transformed = out;
        cache->valid = true;
    }
    return Error::None;
}

// the inner random stream (ChaCha20): what protected values are XORed with, in document order
struct InnerStream {
    uint8_t key[32], nonce[12], block[64];
    uint32_t ctr = 0;
    size_t used = 64;
    explicit InnerStream(const Bytes& k) {
        Hash64 h = sha512({ { k.data(), k.size() } });
        memcpy(key, h.data(), 32);
        memcpy(nonce, h.data() + 32, 12);
    }
    ~InnerStream() { crypto_wipe(key, 32); crypto_wipe(block, 64); }
    void apply(uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            if (used == 64) {
                memset(block, 0, 64);
                crypto_chacha20_ietf(block, block, 64, key, nonce, ctr++);
                used = 0;
            }
            p[i] ^= block[used++];
        }
    }
};

// ---- XML
bool name_char(char c) { return isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.' || c == ':' || (unsigned char)c >= 0x80; }

void utf8_append(std::string& s, uint32_t c) {
    if (c < 0x80) s += (char)c;
    else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 0x3F)); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
}

struct XmlIn {
    std::string_view s;
    size_t p = 0;
    std::string err;
    bool fail(const char* what) { if (err.empty()) err = std::string(what) + " at " + std::to_string(p); return false; }
    bool starts(std::string_view t) const { return s.substr(p, t.size()) == t; }
    void spaces() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p; }
    bool skip_past(std::string_view t) {
        size_t e = s.find(t, p);
        if (e == std::string_view::npos) return fail("unterminated markup");
        p = e + t.size();
        return true;
    }
    // text up to `stop`, entities and line ends as XML has them
    bool text(char stop, std::string& out) {
        while (p < s.size() && s[p] != stop) {
            char c = s[p];
            if (stop == '<' && c == '<') break;
            if (c == '&') {
                size_t semi = s.find(';', p);
                if (semi == std::string_view::npos || semi - p > 12) return fail("bad entity");
                std::string_view e = s.substr(p + 1, semi - p - 1);
                if (e == "lt") out += '<';
                else if (e == "gt") out += '>';
                else if (e == "amp") out += '&';
                else if (e == "quot") out += '"';
                else if (e == "apos") out += '\'';
                else if (e.size() > 1 && e[0] == '#') {
                    uint32_t v = 0;
                    bool hex = e[1] == 'x' || e[1] == 'X';
                    std::string_view d = e.substr(hex ? 2 : 1);
                    if (d.empty()) return fail("bad character reference");
                    for (char x : d) {
                        int dv = isdigit((unsigned char)x) ? x - '0' : hex && isxdigit((unsigned char)x) ? (tolower(x) - 'a' + 10) : -1;
                        if (dv < 0 || v > 0x10FFFF) return fail("bad character reference");
                        v = v * (hex ? 16 : 10) + (uint32_t)dv;
                    }
                    if (v == 0 || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return fail("bad character reference");
                    utf8_append(out, v);
                } else {
                    return fail("unknown entity");
                }
                p = semi + 1;
                continue;
            }
            if (c == '\r') {                    // line ends: \r\n and \r alone are \n
                out += '\n';
                ++p;
                if (p < s.size() && s[p] == '\n') ++p;
                continue;
            }
            out += c;
            ++p;
        }
        return true;
    }
    bool misc() {                               // comments, processing instructions, doctype
        for (;;) {
            spaces();
            if (starts("<?")) { if (!skip_past("?>")) return false; continue; }
            if (starts("<!--")) { if (!skip_past("-->")) return false; continue; }
            if (starts("<!DOCTYPE")) { if (!skip_past(">")) return false; continue; }
            return true;
        }
    }
    bool name(std::string& out) {
        size_t b = p;
        while (p < s.size() && name_char(s[p])) ++p;
        if (p == b) return fail("expected a name");
        out.assign(s.substr(b, p - b));
        return true;
    }
    bool element(Node& n, int depth) {
        if (depth > 200) return fail("nested too deep");
        if (p >= s.size() || s[p] != '<') return fail("expected an element");
        ++p;
        if (!name(n.name)) return false;
        for (;;) {
            spaces();
            if (p >= s.size()) return fail("unterminated tag");
            if (s[p] == '/') {
                if (!starts("/>")) return fail("bad tag end");
                p += 2;
                return true;
            }
            if (s[p] == '>') { ++p; break; }
            std::string an, av;
            if (!name(an)) return false;
            spaces();
            if (p >= s.size() || s[p] != '=') return fail("expected =");
            ++p;
            spaces();
            if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) return fail("expected a quoted value");
            char q = s[p++];
            if (!text(q, av)) return false;
            if (p >= s.size()) return fail("unterminated attribute");
            ++p;
            for (char& c : av) if (c == '\n' || c == '\t') c = ' ';    // (attribute values: blanks)
            n.attrs.push_back({ std::move(an), std::move(av) });
        }
        // content
        std::string txt;
        for (;;) {
            if (p >= s.size()) return fail("unterminated element");
            if (starts("</")) {
                p += 2;
                std::string end;
                if (!name(end)) return false;
                if (end != n.name) return fail("mismatched end tag");
                spaces();
                if (p >= s.size() || s[p] != '>') return fail("bad end tag");
                ++p;
                break;
            }
            if (starts("<!--")) { if (!skip_past("-->")) return false; continue; }
            if (starts("<?")) { if (!skip_past("?>")) return false; continue; }
            if (starts("<![CDATA[")) {
                size_t e = s.find("]]>", p + 9);
                if (e == std::string_view::npos) return fail("unterminated CDATA");
                txt.append(s.substr(p + 9, e - p - 9));
                p = e + 3;
                continue;
            }
            if (s[p] == '<') {
                n.children.emplace_back();
                if (!element(n.children.back(), depth + 1)) return false;
                continue;
            }
            if (!text('<', txt)) return false;
        }
        if (n.children.empty()) n.text = std::move(txt);    // (around children: only blanks)
        return true;
    }
};

bool xml_char_ok(uint32_t c) { return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) || (c >= 0xE000 && c <= 0xFFFD) || c >= 0x10000; }

// escaped for XML; characters XML 1.0 can't hold (control characters, broken UTF-8) are left out
void escape(std::string& out, std::string_view s, bool attr) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + len > s.size()) { ++i; continue; }
        uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
        bool ok = true;
        for (size_t k = 1; k < len; ++k) {
            unsigned char d = (unsigned char)s[i + k];
            if ((d & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (d & 0x3F);
        }
        if (!ok || !xml_char_ok(cp)) { ++i; continue; }
        if (len == 1) {
            switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += attr ? "&quot;" : "\""; break;
                case '\r': out += "&#xD;"; break;
                case '\n': out += attr ? "&#xA;" : "\n"; break;
                case '\t': out += attr ? "&#x9;" : "\t"; break;
                default: out += (char)c;
            }
        } else {
            out.append(s.substr(i, len));
        }
        i += len;
    }
}

// written with protected values XORed with the stream (and base64), in document order
void write_node(std::string& out, const Node& n, int depth, InnerStream* stream) {
    out.append((size_t)depth, '\t');
    out += '<';
    out += n.name;
    bool prot = false;
    for (auto& a : n.attrs) {
        out += ' ';
        out += a.first;
        out += "=\"";
        escape(out, a.second, true);
        out += '"';
        if (a.first == "Protected" && is_true(a.second)) prot = true;
    }
    if (n.children.empty()) {
        std::string t = n.text;
        if (prot && stream) {
            stream->apply((uint8_t*)t.data(), t.size());
            t = crypto::base64(t.data(), t.size());
        }
        if (t.empty()) out += " />\n";
        else {
            out += '>';
            escape(out, t, false);
            out += "</" + n.name + ">\n";
        }
        if (prot) crypto::wipe(t.data(), t.size());
        return;
    }
    out += ">\n";
    for (auto& c : n.children) write_node(out, c, depth + 1, stream);
    out.append((size_t)depth, '\t');
    out += "</" + n.name + ">\n";
}

// protected values: base64 of the XORed bytes in, plain text out
bool unprotect(Node& n, InnerStream& stream) {
    if (n.children.empty()) {
        const std::string* a = n.attr("Protected");
        if (a && is_true(*a)) {
            Bytes b;
            if (!crypto::unbase64(n.text, b)) return false;
            stream.apply(b.data(), b.size());
            crypto::wipe(n.text.data(), n.text.size());
            n.text.assign(b.begin(), b.end());
            crypto::wipe(b.data(), b.size());
        }
        return true;
    }
    for (auto& c : n.children) if (!unprotect(c, stream)) return false;
    return true;
}

// ---- header
struct Header {
    uint32_t version = 0;
    Bytes cipher, seed, iv, kdf, publicCustom;
    uint32_t compression = 0;
    std::vector<std::pair<uint8_t, Bytes>> other;
    size_t end = 0;                             // the header's bytes: [0, end)
};

Error parse_header(const Bytes& f, Header& h) {
    if (f.size() < 12 || get32(f.data()) != kSig1 || get32(f.data() + 4) != kSig2) return Error::NotKdbx;
    h.version = get32(f.data() + 8);
    if ((h.version >> 16) < 4) return Error::OldVersion;
    if ((h.version >> 16) > 4) return Error::Unsupported;
    size_t p = 12;
    for (;;) {
        if (p + 5 > f.size()) return Error::Damaged;
        uint8_t id = f[p];
        uint32_t n = get32(f.data() + p + 1);
        p += 5;
        if (n > f.size() - p) return Error::Damaged;
        Bytes v(f.begin() + (ptrdiff_t)p, f.begin() + (ptrdiff_t)(p + n));
        p += n;
        switch (id) {
            case 0: h.end = p; return Error::None;
            case 2: h.cipher = v; break;
            case 3: if (n != 4) return Error::Damaged; h.compression = get32(v.data()); break;
            case 4: h.seed = v; break;
            case 7: h.iv = v; break;
            case 11: h.kdf = v; break;
            case 12: h.publicCustom = v; break;
            default: h.other.push_back({ id, v }); break;
        }
    }
}

Bytes block_hmac_key(uint64_t index, const Hash64& hmacKey) {
    uint8_t ix[8];
    for (int i = 0; i < 8; ++i) ix[i] = (uint8_t)(index >> (8 * i));
    Hash64 k = sha512({ { ix, 8 }, { hmacKey.data(), 64 } });
    return Bytes(k.begin(), k.end());
}

crypto::Hash32 block_hmac(uint64_t index, const Hash64& hmacKey, const uint8_t* data, uint32_t n) {
    Bytes key = block_hmac_key(index, hmacKey);
    Bytes msg;
    put64(msg, index);
    put32(msg, n);
    putn(msg, data, n);
    return crypto::hmac_sha256(key.data(), key.size(), msg.data(), msg.size());
}

void derive(const Bytes& seed, const crypto::Key& transformed, crypto::Key& cipherKey, Hash64& hmacKey) {
    crypto::Hash32 c = sha256({ { seed.data(), seed.size() }, { transformed.data(), 32 } });
    memcpy(cipherKey.data(), c.data(), 32);
    uint8_t one = 1;
    hmacKey = sha512({ { seed.data(), seed.size() }, { transformed.data(), 32 }, { &one, 1 } });
}

bool crypt(bool encrypt, const Bytes& cipher, const crypto::Key& key, const Bytes& iv, const Bytes& in, Bytes& out) {
    if (cipher.size() == 16 && memcmp(cipher.data(), kCipherAes256, 16) == 0) {
        if (iv.size() != 16) return false;
        return aes_cbc(encrypt, key.data(), iv.data(), in, out);
    }
    if (cipher.size() == 16 && memcmp(cipher.data(), kCipherChaCha20, 16) == 0) {
        if (iv.size() != 12) return false;
        out.resize(in.size());
        crypto_chacha20_ietf(out.data(), in.data(), in.size(), key.data(), iv.data(), 0);
        return true;
    }
    return false;
}

} // namespace

// ------------------------------------------------------------------ gzip
uint32_t crc32(const void* data, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static bool made = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        return true;
    }();
    (void)made;
    const uint8_t* p = (const uint8_t*)data;
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

namespace {

// inflate after zlib's "puff": canonical Huffman codes decoded a bit at a time
struct Bits {
    const uint8_t* p;
    size_t n, pos = 0;
    uint32_t buf = 0;
    int cnt = 0;
    bool err = false;
    int get(int need) {
        while (cnt < need) {
            if (pos >= n) { err = true; return 0; }
            buf |= (uint32_t)p[pos++] << cnt;
            cnt += 8;
        }
        int v = (int)(buf & ((1u << need) - 1));
        buf >>= need;
        cnt -= need;
        return v;
    }
};

struct Huff {
    uint16_t count[16];
    uint16_t symbol[320];
};

// lengths -> code; <0 over-subscribed, >0 incomplete, 0 complete
int build(Huff& h, const uint8_t* len, int n) {
    memset(h.count, 0, sizeof h.count);
    for (int s = 0; s < n; ++s) h.count[len[s]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int l = 1; l < 16; ++l) {
        left <<= 1;
        left -= h.count[l];
        if (left < 0) return left;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int l = 1; l < 15; ++l) offs[l + 1] = (uint16_t)(offs[l] + h.count[l]);
    for (int s = 0; s < n; ++s) if (len[s]) h.symbol[offs[len[s]]++] = (uint16_t)s;
    return left;
}

int decode(Bits& b, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; ++l) {
        code |= b.get(1);
        if (b.err) return -1;
        int count = h.count[l];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

const uint16_t kLenBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
const uint8_t kLenExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
const uint16_t kDistBase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                 6145, 8193, 12289, 16385, 24577 };
const uint8_t kDistExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

bool codes(Bits& b, Bytes& out, const Huff& lit, const Huff& dist, size_t limit) {
    for (;;) {
        int sym = decode(b, lit);
        if (sym < 0) return false;
        if (sym < 256) {
            if (out.size() >= limit) return false;
            out.push_back((uint8_t)sym);
            continue;
        }
        if (sym == 256) return true;
        sym -= 257;
        if (sym >= 29) return false;
        size_t len = kLenBase[sym] + (size_t)b.get(kLenExtra[sym]);
        int ds = decode(b, dist);
        if (ds < 0 || ds >= 30) return false;
        size_t d = kDistBase[ds] + (size_t)b.get(kDistExtra[ds]);
        if (b.err || d > out.size() || out.size() + len > limit) return false;
        size_t from = out.size() - d;
        for (size_t i = 0; i < len; ++i) out.push_back(out[from + i]);
    }
}

} // namespace

bool inflate(const uint8_t* data, size_t n, Bytes& out, size_t limit) {
    out.clear();
    Bits b{ data, n };
    Huff lit, dist;
    for (;;) {
        int last = b.get(1), type = b.get(2);
        if (b.err) return false;
        if (type == 0) {
            b.buf = 0;
            b.cnt = 0;
            if (b.pos + 4 > n) return false;
            uint16_t len = get16(data + b.pos), nlen = get16(data + b.pos + 2);
            b.pos += 4;
            if ((uint16_t)~nlen != len || b.pos + len > n || out.size() + len > limit) return false;
            out.insert(out.end(), data + b.pos, data + b.pos + len);
            b.pos += len;
        } else if (type == 1) {
            uint8_t l[288];
            int s = 0;
            for (; s < 144; ++s) l[s] = 8;
            for (; s < 256; ++s) l[s] = 9;
            for (; s < 280; ++s) l[s] = 7;
            for (; s < 288; ++s) l[s] = 8;
            build(lit, l, 288);
            uint8_t dl[30];
            memset(dl, 5, sizeof dl);
            build(dist, dl, 30);
            if (!codes(b, out, lit, dist, limit)) return false;
        } else if (type == 2) {
            int nlen = b.get(5) + 257, ndist = b.get(5) + 1, ncode = b.get(4) + 4;
            if (b.err || nlen > 286 || ndist > 30) return false;
            static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
            uint8_t lengths[320] = {};
            for (int i = 0; i < ncode; ++i) lengths[order[i]] = (uint8_t)b.get(3);
            Huff lencode;
            if (b.err || build(lencode, lengths, 19) != 0) return false;
            int idx = 0;
            while (idx < nlen + ndist) {
                int sym = decode(b, lencode);
                if (sym < 0) return false;
                if (sym < 16) { lengths[idx++] = (uint8_t)sym; continue; }
                int len = 0, rep;
                if (sym == 16) {
                    if (idx == 0) return false;
                    len = lengths[idx - 1];
                    rep = 3 + b.get(2);
                } else if (sym == 17) {
                    rep = 3 + b.get(3);
                } else {
                    rep = 11 + b.get(7);
                }
                if (b.err || idx + rep > nlen + ndist) return false;
                while (rep--) lengths[idx++] = (uint8_t)len;
            }
            if (lengths[256] == 0) return false;
            int e = build(lit, lengths, nlen);
            if (e < 0 || (e > 0 && nlen - lit.count[0] != 1)) return false;
            e = build(dist, lengths + nlen, ndist);
            if (e < 0 || (e > 0 && ndist - dist.count[0] != 1)) return false;
            if (!codes(b, out, lit, dist, limit)) return false;
        } else {
            return false;
        }
        if (last) return true;
    }
}

bool gunzip(const Bytes& in, Bytes& out, size_t limit) {
    if (in.size() < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) return false;
    uint8_t flags = in[3];
    size_t p = 10;
    if (flags & 4) {
        if (p + 2 > in.size()) return false;
        p += 2 + get16(in.data() + p);
    }
    for (uint8_t f : { (uint8_t)8, (uint8_t)16 })
        if (flags & f) {
            while (p < in.size() && in[p]) ++p;
            ++p;
        }
    if (flags & 2) p += 2;
    if (p + 8 > in.size()) return false;
    // the deflate data, then CRC-32 and size; how long the deflate data is shows only by decoding it
    if (!inflate(in.data() + p, in.size() - p - 8, out, limit)) return false;
    const uint8_t* tail = in.data() + in.size() - 8;
    return get32(tail) == crc32(out.data(), out.size()) && get32(tail + 4) == (uint32_t)out.size();
}

Bytes gzip(const Bytes& in) {
    Bytes o = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff };
    size_t p = 0;
    do {
        size_t n = std::min<size_t>(in.size() - p, 65535);
        o.push_back(p + n == in.size() ? 1 : 0);
        put16(o, (uint16_t)n);
        put16(o, (uint16_t)~n);
        putn(o, in.data() + p, n);
        p += n;
    } while (p < in.size());
    put32(o, crc32(in.data(), in.size()));
    put32(o, (uint32_t)in.size());
    return o;
}

// ------------------------------------------------------------------ XML
Node* Node::child(std::string_view n) {
    for (auto& c : children) if (c.name == n) return &c;
    return nullptr;
}
const Node* Node::child(std::string_view n) const {
    for (auto& c : children) if (c.name == n) return &c;
    return nullptr;
}
Node& Node::need(std::string_view n) {
    if (Node* c = child(n)) return *c;
    return add(std::string(n));
}
Node& Node::add(std::string n, std::string t) {
    children.emplace_back();
    children.back().name = std::move(n);
    children.back().text = std::move(t);
    text.clear();
    return children.back();
}
const std::string* Node::attr(std::string_view n) const {
    for (auto& a : attrs) if (a.first == n) return &a.second;
    return nullptr;
}
void Node::set_attr(std::string_view n, std::string v) {
    for (auto& a : attrs) if (a.first == n) { a.second = std::move(v); return; }
    attrs.push_back({ std::string(n), std::move(v) });
}
void Node::remove_attr(std::string_view n) {
    attrs.erase(std::remove_if(attrs.begin(), attrs.end(), [&](auto& a) { return a.first == n; }), attrs.end());
}
std::string Node::child_text(std::string_view n) const {
    const Node* c = child(n);
    return c ? c->text : std::string();
}

bool xml_parse(std::string_view s, Node& root, std::string* error) {
    root = Node{};
    if (s.size() >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s.remove_prefix(3);
    XmlIn in{ s };
    bool ok = in.misc() && in.element(root, 0) && in.misc();
    if (ok && in.p != s.size()) ok = in.fail("content after the document element");
    if (!ok && error) *error = in.err;
    return ok;
}

std::string xml_write(const Node& root) {
    std::string out = "<?xml version=\"1.0\" encoding=\"utf-8\" standalone=\"yes\"?>\n";
    write_node(out, root, 0, nullptr);
    return out;
}

// ------------------------------------------------------------------ variant dictionary
bool VarDict::parse(const uint8_t* p, size_t n) {
    items.clear();
    if (n < 2 || (get16(p) >> 8) != 1) return false;
    size_t i = 2;
    for (;;) {
        if (i >= n) return false;
        uint8_t type = p[i++];
        if (type == 0) return true;
        if (i + 4 > n) return false;
        uint32_t kl = get32(p + i);
        i += 4;
        if (kl > n - i) return false;
        std::string name((const char*)p + i, kl);
        i += kl;
        if (i + 4 > n) return false;
        uint32_t vl = get32(p + i);
        i += 4;
        if (vl > n - i) return false;
        items.push_back({ type, std::move(name), Bytes(p + i, p + i + vl) });
        i += vl;
    }
}

Bytes VarDict::serialize() const {
    Bytes b;
    put16(b, 0x0100);
    for (auto& it : items) {
        b.push_back(it.type);
        put32(b, (uint32_t)it.name.size());
        putn(b, it.name.data(), it.name.size());
        put32(b, (uint32_t)it.value.size());
        putn(b, it.value.data(), it.value.size());
    }
    b.push_back(0);
    return b;
}

const VarDict::Item* VarDict::find(std::string_view name) const {
    for (auto& it : items) if (it.name == name) return &it;
    return nullptr;
}
uint64_t VarDict::number(std::string_view name, uint64_t def) const {
    const Item* it = find(name);
    if (!it) return def;
    if (it->type == UInt32 && it->value.size() == 4) return get32(it->value.data());
    if (it->type == UInt64 && it->value.size() == 8) return get64(it->value.data());
    return def;
}
Bytes VarDict::bytes(std::string_view name) const {
    const Item* it = find(name);
    return it ? it->value : Bytes();
}
void VarDict::set(uint8_t type, std::string name, Bytes value) {
    for (auto& it : items) if (it.name == name) { it.type = type; it.value = std::move(value); return; }
    items.push_back({ type, std::move(name), std::move(value) });
}
void VarDict::set_u32(std::string name, uint32_t v) { Bytes b; put32(b, v); set(UInt32, std::move(name), b); }
void VarDict::set_u64(std::string name, uint64_t v) { Bytes b; put64(b, v); set(UInt64, std::move(name), b); }

// ------------------------------------------------------------------ keys
crypto::Key composite_key(std::string_view password, const crypto::Key* keyFileHash) {
    crypto::Sha256 s;
    if (!password.empty()) {
        crypto::Hash32 p = crypto::sha256(password.data(), password.size());
        s.update(p.data(), 32);
        crypto::wipe(p.data(), 32);
    }
    if (keyFileHash) s.update(keyFileHash->data(), 32);
    crypto::Hash32 h = s.final();
    crypto::Key k;
    memcpy(k.data(), h.data(), 32);
    crypto::wipe(h.data(), 32);
    return k;
}

bool key_file_hash(const Bytes& file, crypto::Key& out) {
    if (file.empty()) return false;
    std::string s(file.begin(), file.end());
    // KeePass' XML key file: <KeyFile><Meta><Version>1.0|2.0</Version></Meta><Key><Data ...>
    if (s.find("<KeyFile") != std::string::npos) {
        Node root;
        if (xml_parse(s, root) && root.name == "KeyFile") {
            std::string ver = root.child("Meta") ? root.child("Meta")->child_text("Version") : "";
            const Node* key = root.child("Key");
            const Node* data = key ? key->child("Data") : nullptr;
            if (data) {
                Bytes d;
                if (ver.rfind("2.", 0) == 0) {
                    std::string hex;
                    for (char c : data->text) if (isxdigit((unsigned char)c)) hex += c;
                    if (!crypto::unhex(hex, d) || d.size() != 32) return false;
                    if (const std::string* h = data->attr("Hash")) {
                        crypto::Hash32 sum = crypto::sha256(d.data(), d.size());
                        Bytes want;
                        if (!crypto::unhex(*h, want) || want.size() != 4 || memcmp(want.data(), sum.data(), 4) != 0) return false;
                    }
                } else {
                    if (!crypto::unbase64(data->text, d) || d.size() != 32) return false;
                }
                memcpy(out.data(), d.data(), 32);
                return true;
            }
        }
    }
    if (file.size() == 32) {
        memcpy(out.data(), file.data(), 32);
        return true;
    }
    if (file.size() == 64) {
        Bytes d;
        if (crypto::unhex(s, d) && d.size() == 32) {
            memcpy(out.data(), d.data(), 32);
            return true;
        }
    }
    crypto::Hash32 h = crypto::sha256(file.data(), file.size());
    memcpy(out.data(), h.data(), 32);
    return true;
}

// ------------------------------------------------------------------ the database
uint32_t file_version(const Bytes& f) {
    if (f.size() < 12 || get32(f.data()) != kSig1 || get32(f.data() + 4) != kSig2) return 0;
    return get32(f.data() + 8);
}

Error read(const Bytes& f, const crypto::Key& composite, Database& db, KeyCache* cache) {
    if (f.size() > kMaxFile) return Error::Unsupported;
    Header h;
    if (Error e = parse_header(f, h); e != Error::None) return e;
    if (h.seed.size() != 32 || h.compression > 1) return Error::Damaged;
    if (h.cipher.size() != 16 || (memcmp(h.cipher.data(), kCipherAes256, 16) != 0 && memcmp(h.cipher.data(), kCipherChaCha20, 16) != 0))
        return Error::Unsupported;
    VarDict kdf;
    if (!kdf.parse(h.kdf.data(), h.kdf.size())) return Error::Damaged;
    if (f.size() < h.end + 64) return Error::Damaged;
    crypto::Hash32 hh = crypto::sha256(f.data(), h.end);
    if (memcmp(hh.data(), f.data() + h.end, 32) != 0) return Error::Damaged;

    crypto::Key transformed, cipherKey;
    if (Error e = transformed_key(composite, kdf, cache, transformed); e != Error::None) return e;
    Hash64 hmacKey;
    derive(h.seed, transformed, cipherKey, hmacKey);
    crypto::wipe(transformed.data(), 32);
    // the header's HMAC: the key is right (and the header is as written)
    Bytes hk = block_hmac_key(~0ull, hmacKey);
    crypto::Hash32 hm = crypto::hmac_sha256(hk.data(), hk.size(), f.data(), h.end);
    if (!crypto::equal(hm.data(), f.data() + h.end + 32, 32)) return Error::WrongKey;

    // the HMAC blocks
    Bytes enc;
    size_t p = h.end + 64;
    for (uint64_t index = 0;; ++index) {
        if (p + 36 > f.size()) return Error::Damaged;
        const uint8_t* mac = f.data() + p;
        int32_t n = (int32_t)get32(f.data() + p + 32);
        p += 36;
        if (n < 0 || (size_t)n > f.size() - p) return Error::Damaged;
        crypto::Hash32 want = block_hmac(index, hmacKey, f.data() + p, (uint32_t)n);
        if (!crypto::equal(want.data(), mac, 32)) return Error::Damaged;
        if (n == 0) break;
        putn(enc, f.data() + p, (size_t)n);
        p += (size_t)n;
    }
    Bytes plain;
    bool ok = crypt(false, h.cipher, cipherKey, h.iv, enc, plain);
    crypto::wipe(cipherKey.data(), 32);
    if (!ok) return Error::Damaged;
    if (h.compression == 1) {
        Bytes un;
        ok = gunzip(plain, un);
        crypto::wipe(plain.data(), plain.size());
        if (!ok) return Error::Damaged;
        plain.swap(un);
    }

    // the inner header
    Database out;
    uint32_t streamId = 0;
    Bytes streamKey;
    size_t q = 0;
    for (;;) {
        if (q + 5 > plain.size()) return Error::Damaged;
        uint8_t id = plain[q];
        uint32_t n = get32(plain.data() + q + 1);
        q += 5;
        if (n > plain.size() - q) return Error::Damaged;
        const uint8_t* v = plain.data() + q;
        q += n;
        if (id == 0) break;
        if (id == 1 && n == 4) streamId = get32(v);
        else if (id == 2) streamKey.assign(v, v + n);
        else if (id == 3) out.binaries.push_back(Bytes(v, v + n));
    }
    if (streamId != kInnerChaCha20 || streamKey.empty()) return Error::Unsupported;
    std::string_view xml((const char*)plain.data() + q, plain.size() - q);
    ok = xml_parse(xml, out.xml) && out.xml.name == "KeePassFile";
    crypto::wipe(plain.data(), plain.size());
    if (!ok) return Error::Damaged;
    InnerStream stream(streamKey);
    if (!unprotect(out.xml, stream)) return Error::Damaged;

    out.version = h.version;
    out.cipher = h.cipher;
    out.compression = h.compression;
    out.kdf = kdf;
    out.publicCustomData = h.publicCustom;
    out.otherHeader = h.other;
    db = std::move(out);
    return Error::None;
}

bool write(const Database& db, const crypto::Key& composite, Bytes& out, KeyCache* cache) {
    bool chacha = db.cipher.size() == 16 && memcmp(db.cipher.data(), kCipherChaCha20, 16) == 0;
    Bytes seed(32), iv(chacha ? 12 : 16), streamKey(64);
    crypto::random(seed.data(), seed.size());
    crypto::random(iv.data(), iv.size());
    crypto::random(streamKey.data(), streamKey.size());

    Bytes h;
    put32(h, kSig1);
    put32(h, kSig2);
    put32(h, db.version);
    auto field = [&](uint8_t id, const Bytes& v) {
        h.push_back(id);
        put32(h, (uint32_t)v.size());
        putn(h, v.data(), v.size());
    };
    field(2, db.cipher);
    Bytes comp;
    put32(comp, db.compression);
    field(3, comp);
    field(4, seed);
    field(7, iv);
    field(11, db.kdf.serialize());
    if (!db.publicCustomData.empty()) field(12, db.publicCustomData);
    for (auto& o : db.otherHeader) field(o.first, o.second);
    field(0, Bytes{ '\r', '\n', '\r', '\n' });
    size_t headerEnd = h.size();

    crypto::Key transformed, cipherKey;
    if (transformed_key(composite, db.kdf, cache, transformed) != Error::None) return false;
    Hash64 hmacKey;
    derive(seed, transformed, cipherKey, hmacKey);
    crypto::wipe(transformed.data(), 32);
    crypto::Hash32 hs = crypto::sha256(h.data(), headerEnd);
    putn(h, hs.data(), 32);
    Bytes hk = block_hmac_key(~0ull, hmacKey);
    crypto::Hash32 hm = crypto::hmac_sha256(hk.data(), hk.size(), h.data(), headerEnd);
    putn(h, hm.data(), 32);

    // the inner header and the XML
    Bytes plain;
    auto inner = [&](uint8_t id, const void* v, size_t n) {
        plain.push_back(id);
        put32(plain, (uint32_t)n);
        putn(plain, v, n);
    };
    uint8_t sid[4] = { (uint8_t)kInnerChaCha20, 0, 0, 0 };
    inner(1, sid, 4);
    inner(2, streamKey.data(), streamKey.size());
    for (auto& b : db.binaries) inner(3, b.data(), b.size());
    inner(0, nullptr, 0);
    {
        InnerStream stream(streamKey);
        std::string xml = "<?xml version=\"1.0\" encoding=\"utf-8\" standalone=\"yes\"?>\n";
        write_node(xml, db.xml, 0, &stream);
        putn(plain, xml.data(), xml.size());
        crypto::wipe(xml.data(), xml.size());
    }
    crypto::wipe(streamKey.data(), streamKey.size());
    if (db.compression == 1) {
        Bytes z = gzip(plain);
        crypto::wipe(plain.data(), plain.size());
        plain.swap(z);
    }
    Bytes enc;
    bool ok = crypt(true, db.cipher, cipherKey, iv, plain, enc);
    crypto::wipe(plain.data(), plain.size());
    crypto::wipe(cipherKey.data(), 32);
    if (!ok) return false;

    uint64_t index = 0;
    for (size_t p = 0;; ++index) {
        size_t n = std::min(kBlockSize, enc.size() - p);
        crypto::Hash32 mac = block_hmac(index, hmacKey, enc.data() + p, (uint32_t)n);
        putn(h, mac.data(), 32);
        put32(h, (uint32_t)n);
        putn(h, enc.data() + p, n);
        p += n;
        if (n == 0) break;
    }
    out.swap(h);
    return true;
}

// ------------------------------------------------------------------ values
namespace {
constexpr uint64_t kSecondsTo1601 = 50491123200ull;     // 0001-01-01 to 1601-01-01
}

uint64_t time_to_filetime(const std::string& text) {
    if (text.empty()) return 0;
    if (text.find('-') != std::string::npos && text.find('T') != std::string::npos) {
        SYSTEMTIME st{};
        int y, mo, d, hh, mi, ss;
        if (sscanf(text.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &hh, &mi, &ss) != 6) return 0;
        st.wYear = (WORD)y; st.wMonth = (WORD)mo; st.wDay = (WORD)d; st.wHour = (WORD)hh; st.wMinute = (WORD)mi; st.wSecond = (WORD)ss;
        FILETIME ft{};
        if (!SystemTimeToFileTime(&st, &ft)) return 0;
        return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }
    Bytes b;
    if (!crypto::unbase64(text, b) || b.size() != 8) return 0;
    uint64_t s = get64(b.data());
    if (s < kSecondsTo1601) return 0;
    return (s - kSecondsTo1601) * 10000000ull;
}

std::string filetime_to_time(uint64_t ft) {
    Bytes b;
    put64(b, ft / 10000000ull + kSecondsTo1601);
    return crypto::base64(b);
}

std::string now_time() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return filetime_to_time(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
}

std::string uuid_text(const uint8_t u[16]) { return crypto::base64(u, 16); }
std::string new_uuid() {
    uint8_t u[16];
    crypto::random(u, 16);
    return uuid_text(u);
}
bool uuid_bytes(const std::string& text, uint8_t u[16]) {
    Bytes b;
    if (!crypto::unbase64(text, b) || b.size() != 16) return false;
    memcpy(u, b.data(), 16);
    return true;
}

namespace {
void times(Node& parent, const std::string& now) {
    Node& t = parent.add("Times");
    t.add("CreationTime", now);
    t.add("LastModificationTime", now);
    t.add("LastAccessTime", now);
    t.add("ExpiryTime", now);
    t.add("Expires", "False");
    t.add("UsageCount", "0");
    t.add("LocationChanged", now);
}
}

Database create(const std::string& name) {
    Database db;
    db.version = 0x00040000;
    db.cipher.assign(kCipherAes256, kCipherAes256 + 16);
    db.compression = 1;
    db.kdf.set(VarDict::ByteArray, "$UUID", Bytes(kKdfArgon2id, kKdfArgon2id + 16));
    Bytes salt(32);
    crypto::random(salt.data(), salt.size());
    db.kdf.set(VarDict::ByteArray, "S", salt);
    db.kdf.set_u32("P", 2);
    db.kdf.set_u64("M", 64ull << 20);
    db.kdf.set_u64("I", 6);
    db.kdf.set_u32("V", 0x13);

    std::string now = now_time(), zero = std::string(22, 'A') + "==";
    Node& x = db.xml;
    x.name = "KeePassFile";
    Node& m = x.add("Meta");
    m.add("Generator", "Explorer Plus");
    m.add("DatabaseName", name);
    m.add("DatabaseNameChanged", now);
    m.add("DatabaseDescription");
    m.add("DatabaseDescriptionChanged", now);
    m.add("DefaultUserName");
    m.add("DefaultUserNameChanged", now);
    m.add("MaintenanceHistoryDays", "365");
    m.add("Color");
    m.add("MasterKeyChanged", now);
    m.add("MasterKeyChangeRec", "-1");
    m.add("MasterKeyChangeForce", "-1");
    Node& mp = m.add("MemoryProtection");
    mp.add("ProtectTitle", "False");
    mp.add("ProtectUserName", "False");
    mp.add("ProtectPassword", "True");
    mp.add("ProtectURL", "False");
    mp.add("ProtectNotes", "False");
    m.add("CustomIcons");
    m.add("RecycleBinEnabled", "True");
    m.add("RecycleBinUUID", zero);
    m.add("RecycleBinChanged", now);
    m.add("EntryTemplatesGroup", zero);
    m.add("EntryTemplatesGroupChanged", now);
    m.add("LastSelectedGroup", zero);
    m.add("LastTopVisibleGroup", zero);
    m.add("HistoryMaxItems", "10");
    m.add("HistoryMaxSize", "6291456");
    m.add("SettingsChanged", now);
    m.add("CustomData");
    Node& r = x.add("Root");
    Node& g = r.add("Group");
    g.add("UUID", new_uuid());
    g.add("Name", name);
    g.add("Notes");
    g.add("IconID", "49");
    times(g, now);
    g.add("IsExpanded", "True");
    g.add("DefaultAutoTypeSequence");
    g.add("EnableAutoType", "null");
    g.add("EnableSearching", "null");
    g.add("LastTopVisibleEntry", zero);
    r.add("DeletedObjects");
    return db;
}

} // namespace kdbx
