// Passwords: one-time codes (RFC 4226 / 6238 vectors), the generator, CBOR, ES256 keys and
// authenticator data; KeePass databases (gzip, XML, KDBX 4 with every cipher and key derivation,
// a file KeePassXC made, passkeys as PEM); the vault (master password, sealed key, sync
// conflicts merged, Recycle Bin, a new ring generation, moved)
#include "credstore.h"
#include "pw_core.h"
#include "pw_kdbx_kat.h"
#include "pw_vault.h"
#include "sync_test_util.h"
#include "sync_tests_common.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {

using pw::Bytes;

Bytes ascii(const char* s) { return Bytes(s, s + strlen(s)); }

void test_otp() {
    Bytes b;
    CHECK(pw::base32_decode("MZXW6YTBOI", b) && std::string(b.begin(), b.end()) == "foobar");
    CHECK(pw::base32_decode("mzxw6===", b) && std::string(b.begin(), b.end()) == "foo");
    CHECK(pw::base32_decode("MZXW 6YTB-OI", b) && std::string(b.begin(), b.end()) == "foobar");
    CHECK(!pw::base32_decode("MZ1W", b));
    CHECK(!pw::base32_decode("MZ==XW", b));

    // RFC 4226, appendix D
    const char* hotp[] = { "755224", "287082", "359152", "969429", "338314", "254676", "287922", "162583", "399871", "520489" };
    Bytes k1 = ascii("12345678901234567890");
    for (int i = 0; i < 10; ++i) CHECK(pw::hotp(k1, (uint64_t)i, pw::OtpAlgo::Sha1, 6) == hotp[i]);

    // RFC 6238, appendix B (8 digits)
    pw::Totp t;
    t.digits = 8;
    t.secret = k1;
    CHECK(pw::totp_code(t, 59) == "94287082");
    CHECK(pw::totp_code(t, 1111111109) == "07081804");
    CHECK(pw::totp_code(t, 20000000000ull) == "65353130");
    t.algo = pw::OtpAlgo::Sha256;
    t.secret = ascii("12345678901234567890123456789012");
    CHECK(pw::totp_code(t, 59) == "46119246");
    CHECK(pw::totp_code(t, 1234567890) == "91819424");
    t.algo = pw::OtpAlgo::Sha512;
    t.secret = ascii("1234567890123456789012345678901234567890123456789012345678901234");
    CHECK(pw::totp_code(t, 59) == "90693936");
    CHECK(pw::totp_code(t, 2000000000) == "38618901");
    CHECK(pw::totp_remaining(t, 59) == 1 && pw::totp_remaining(t, 60) == 30);

    pw::Totp u;
    CHECK(pw::totp_parse("otpauth://totp/ACME%20Co:john@example.com?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ&issuer=ACME%20Co&algorithm=SHA1&digits=6&period=30", u));
    CHECK(u.issuer == "ACME Co" && u.account == "john@example.com" && u.digits == 6 && u.period == 30 && u.secret == k1);
    CHECK(pw::totp_parse("OTPAUTH://TOTP/x?secret=gezdgnbvgy3tqojq&digits=8&period=60&algorithm=sha256", u));
    CHECK(u.digits == 8 && u.period == 60 && u.algo == pw::OtpAlgo::Sha256 && u.account == "x");
    CHECK(pw::totp_parse("  gezd gnbv gy3t qojq  ", u) && u.secret.size() == 10 && u.digits == 6);
    CHECK(!pw::totp_parse("otpauth://hotp/x?secret=GEZDGNBV&counter=1", u));
    CHECK(!pw::totp_parse("otpauth://totp/x?secret=GEZDGNBV&digits=9", u));
    CHECK(!pw::totp_parse("otpauth://totp/x?issuer=nobody", u));
    CHECK(!pw::totp_parse("not a secret!", u));
    CHECK(!pw::totp_parse("", u));
}

void test_generator() {
    for (int i = 0; i < 50; ++i) {
        std::string s = pw::generate_password({});
        CHECK(s.size() == 20);
        CHECK(s.find_first_of("abcdefghijkmnopqrstuvwxyz") != std::string::npos && s.find_first_of("ABCDEFGHJKLMNPQRSTUVWXYZ") != std::string::npos &&
              s.find_first_of("23456789") != std::string::npos && s.find_first_of("!#$%&*+-=?@^_") != std::string::npos);
    }
    pw::GenOptions o;
    o.length = 32;
    o.symbols = false;
    o.upper = false;
    std::string s = pw::generate_password(o);
    CHECK(s.size() == 32 && s.find_first_not_of("abcdefghijkmnopqrstuvwxyz23456789") == std::string::npos);
    o.length = 1;
    CHECK(pw::generate_password(o).size() == 4);          // (room for every set)
    CHECK(pw::generate_password({}) != pw::generate_password({}));
}

void test_cbor_and_passkeys() {
    pw::Cbor c;
    c.uint(23); c.uint(24); c.uint(500); c.sint(-7); c.sint(-1000); c.text("a"); c.boolean(true); c.uint(0x100000000ull);
    CHECK(crypto::hex(c.b) == "171818" "1901f4" "26" "3903e7" "6161" "f5" "1b0000000100000000");

    Bytes info = pw::authenticator_info(pw::kAaguid);
    CHECK(info.size() > 40 && info[0] == 0xA5 && info[1] == 0x01 && info[2] == 0x82);
    CHECK(crypto::hex(info).find(crypto::hex(pw::kAaguid, 16)) != std::string::npos);

    // DER: r with its top bit set gets a zero byte, s with leading zeros loses them
    uint8_t rs[64] = {};
    rs[0] = 0x80; rs[31] = 1;
    rs[34] = 0x7f; rs[63] = 2;
    Bytes der = pw::der_signature(rs);
    CHECK(der[0] == 0x30 && der[2] == 0x02 && der[3] == 33 && der[4] == 0 && der[5] == 0x80);
    CHECK(der.size() == 2 + 35 + 32 && der[37] == 0x02 && der[38] == 30 && der[39] == 0x7f);
    uint8_t back[64];
    CHECK(pw::raw_signature(der, back) && memcmp(back, rs, 64) == 0);
    Bytes bad = der;
    bad[1]++;
    CHECK(!pw::raw_signature(bad, back));

    pw::P256 k;
    CHECK(k.generate());
    uint8_t x[32], y[32];
    CHECK(k.public_xy(x, y));
    Bytes msg = ascii("authenticator data || client data hash");
    Bytes sig;
    CHECK(k.sign(msg.data(), msg.size(), sig));
    CHECK(pw::p256_verify(x, y, msg.data(), msg.size(), sig));
    msg[0] ^= 1;
    CHECK(!pw::p256_verify(x, y, msg.data(), msg.size(), sig));
    pw::P256 other;
    CHECK(other.generate() && other.priv != k.priv);

    Bytes cose = pw::cose_es256(x, y);
    CHECK(cose.size() == 77 && cose[0] == 0xA5 && cose[1] == 0x01 && cose[2] == 0x02 && cose[3] == 0x03 && cose[4] == 0x26);
    Bytes cred(32, 7);
    Bytes made = pw::authenticator_data("example.com", pw::kFlagUP | pw::kFlagUV | pw::kFlagBE | pw::kFlagBS | pw::kFlagAT, 0, pw::kAaguid, &cred, &cose);
    crypto::Hash32 rp = crypto::sha256("example.com", 11);
    CHECK(made.size() == 37 + 16 + 2 + 32 + 77);
    CHECK(memcmp(made.data(), rp.data(), 32) == 0 && made[32] == 0x5D && made[33] == 0 && made[36] == 0);
    CHECK(memcmp(made.data() + 37, pw::kAaguid, 16) == 0 && made[53] == 0 && made[54] == 32);
    Bytes used = pw::authenticator_data("example.com", pw::kFlagUP | pw::kFlagUV | pw::kFlagBE | pw::kFlagBS, 5);
    CHECK(used.size() == 37 && used[32] == 0x1D && used[36] == 5);
    k.wipe();
    CHECK(k.priv.empty());
}

synckeys::Ring ring_of(int gens) {
    synckeys::Ring r;
    for (int g = 1; g <= gens; ++g) {
        synckeys::Ring::Gen x;
        x.gen = (uint32_t)g;
        x.umk = crypto::random_key();
        r.gens.push_back(x);
    }
    crypto::random(r.recSalt, 16);
    r.recKek = crypto::random_key();
    return r;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
Bytes unhex(const char* h) {
    Bytes b;
    crypto::unhex(h, b);
    return b;
}
Bytes bytes_of(const std::string& s) { return Bytes(s.begin(), s.end()); }
bool contains(const Bytes& hay, const std::string& needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

std::string kat_text() {
    std::string s;
    char b[80];
    for (int i = 0; i < 100; ++i) {
        snprintf(b, sizeof(b), "line %d: the quick brown fox %d\n", i, (i * i) % 97);
        s += b;
    }
    return s;
}

void test_gzip() {
    CHECK(kdbx::crc32("123456789", 9) == 0xCBF43926u);
    Bytes want = bytes_of(kat_text()), out;
    for (const char* h : { kat::kGzipStored, kat::kGzipFixed, kat::kGzipDynamic }) {
        Bytes gz = unhex(h);
        CHECK(kdbx::gunzip(gz, out) && out == want);
        CHECK(!kdbx::gunzip(gz, out, want.size() - 1));                 // over the limit
        Bytes bad = gz;
        bad[bad.size() - 6] ^= 1;                                       // the CRC
        CHECK(!kdbx::gunzip(bad, out));
        bad = gz;
        bad.resize(bad.size() / 2);                                     // cut short
        CHECK(!kdbx::gunzip(bad, out));
    }
    CHECK(kdbx::gunzip(kdbx::gzip(want), out) && out == want);
    CHECK(kdbx::gunzip(kdbx::gzip({}), out) && out.empty());
    Bytes big(200000);
    for (size_t i = 0; i < big.size(); ++i) big[i] = (uint8_t)(i * 7 + (i >> 9));
    CHECK(kdbx::gunzip(kdbx::gzip(big), out) && out == big);           // more than one stored block
    CHECK(!kdbx::gunzip(bytes_of("not gzip at all"), out));
}

void test_xml() {
    kdbx::Node r;
    std::string err;
    CHECK(kdbx::xml_parse("<?xml version=\"1.0\"?>\r\n<!-- c --><A x='1' y=\"&amp;&lt;\"><B>t &amp; &#x4e2d;&#65;</B><C/><D><![CDATA[<raw> & ]]></D>"
                          "<E>line\r\nline</E></A>", r, &err));
    CHECK(r.name == "A" && r.attr("x") && *r.attr("x") == "1" && *r.attr("y") == "&<");
    CHECK(r.child_text("B") == "t & \xe4\xb8\xad" "A" && r.child("C") && r.child_text("C").empty());
    CHECK(r.child_text("D") == "<raw> & " && r.child_text("E") == "line\nline");
    kdbx::Node again;
    CHECK(kdbx::xml_parse(kdbx::xml_write(r), again) && kdbx::xml_write(again) == kdbx::xml_write(r));
    r.need("F").text = "a\rb\x01<>&\"";                                 // (\x01 isn't XML: dropped)
    CHECK(kdbx::xml_parse(kdbx::xml_write(r), again) && again.child_text("F") == "a\rb<>&\"");
    CHECK(!kdbx::xml_parse("<A><B></A>", r));
    CHECK(!kdbx::xml_parse("<A>&bogus;</A>", r));
    CHECK(!kdbx::xml_parse("", r));
    std::string deep;
    for (int i = 0; i < 300; ++i) deep += "<a>";
    CHECK(!kdbx::xml_parse(deep, r));
}

void test_vardict() {
    kdbx::VarDict d;
    d.set_u32("P", 2);
    d.set_u64("M", 1ull << 33);
    d.set(kdbx::VarDict::ByteArray, "S", Bytes(32, 7));
    d.set(kdbx::VarDict::String, "name", bytes_of("x"));
    d.set_u32("P", 3);                                                  // replaced, not added
    Bytes b = d.serialize();
    kdbx::VarDict e;
    CHECK(e.parse(b.data(), b.size()) && e.items.size() == 4);
    CHECK(e.number("P", 0) == 3 && e.number("M", 0) == (1ull << 33) && e.bytes("S") == Bytes(32, 7) && e.number("none", 9) == 9);
    CHECK(b[0] == 0x00 && b[1] == 0x01);                                // version 1.0
    CHECK(!e.parse(b.data(), b.size() - 1));
}

// a database with small key derivation (the default is slow on purpose)
kdbx::Database small_db(const uint8_t* kdf, const uint8_t* cipher) {
    kdbx::Database db = kdbx::create("Test");
    db.cipher.assign(cipher, cipher + 16);
    db.kdf = kdbx::VarDict{};
    db.kdf.set(kdbx::VarDict::ByteArray, "$UUID", Bytes(kdf, kdf + 16));
    db.kdf.set(kdbx::VarDict::ByteArray, "S", Bytes(32, 1));
    if (kdf == kdbx::kKdfAes) {
        db.kdf.set_u64("R", 1000);
    } else {
        db.kdf.set_u32("P", 1);
        db.kdf.set_u64("M", 64 * 1024);
        db.kdf.set_u64("I", 2);
        db.kdf.set_u32("V", 0x13);
    }
    kdbx::Node& e = db.root_group().add("Entry");
    e.add("UUID", kdbx::new_uuid());
    kdbx::Node& s = e.add("String");
    s.add("Key", "Password");
    s.add("Value", "very secret value").set_attr("Protected", "True");
    kdbx::Node& t = e.add("String");
    t.add("Key", "Title");
    t.add("Value", "plain title");
    return db;
}

void test_kdbx() {
    crypto::Key key = kdbx::composite_key("pass"), wrong = kdbx::composite_key("Pass");
    // composite key: SHA-256(SHA-256(password)); no password and no key file: SHA-256 of nothing
    crypto::Hash32 h1 = crypto::sha256("pass", 4);
    crypto::Hash32 h2 = crypto::sha256(h1.data(), 32);
    CHECK(memcmp(key.data(), h2.data(), 32) == 0);
    crypto::Key kf;
    CHECK(kdbx::key_file_hash(Bytes(32, 0xAB), kf) && kf.data()[0] == 0xAB);
    CHECK(kdbx::key_file_hash(bytes_of(std::string(64, 'c')), kf) && kf.data()[0] == 0xCC);
    std::string check = crypto::hex(crypto::sha256(Bytes(32, 0x11).data(), 32).data(), 4);
    for (char& c : check) c = (char)toupper((unsigned char)c);         // (upper case, as KeePass writes it)
    std::string xml2 = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<KeyFile>\r\n\t<Meta>\r\n\t\t<Version>2.0</Version>\r\n\t</Meta>\r\n\t<Key>\r\n"
                       "\t\t<Data Hash=\"" + check + "\">\r\n\t\t\t11111111 11111111 11111111 11111111\r\n\t\t\t11111111 11111111 11111111 11111111\r\n"
                       "\t\t</Data>\r\n\t</Key>\r\n</KeyFile>";
    CHECK(kdbx::key_file_hash(bytes_of(xml2), kf) && kf.data()[0] == 0x11 && kf.data()[31] == 0x11);
    xml2[xml2.find(check) + 1] ^= 1;                                   // the check doesn't match
    CHECK(!kdbx::key_file_hash(bytes_of(xml2), kf));
    CHECK(kdbx::key_file_hash(bytes_of("any other file"), kf));
    crypto::Hash32 any = crypto::sha256("any other file", 14);
    CHECK(memcmp(kf.data(), any.data(), 32) == 0);

    struct Case { const uint8_t* kdf; const uint8_t* cipher; uint32_t version; uint32_t compression; };
    const Case cases[] = { { kdbx::kKdfArgon2id, kdbx::kCipherAes256, 0x00040000, 1 }, { kdbx::kKdfArgon2d, kdbx::kCipherChaCha20, 0x00040001, 1 },
                           { kdbx::kKdfAes, kdbx::kCipherAes256, 0x00040000, 0 }, { kdbx::kKdfAes, kdbx::kCipherChaCha20, 0x00040001, 0 } };
    for (const Case& c : cases) {
        kdbx::Database db = small_db(c.kdf, c.cipher);
        db.version = c.version;
        db.compression = c.compression;
        db.binaries.push_back(Bytes{ 1, 'a', 't', 't' });
        Bytes file;
        kdbx::KeyCache cache;
        CHECK(kdbx::write(db, key, file, &cache));
        CHECK(kdbx::file_version(file) == c.version);
        CHECK(!contains(file, "very secret value") && !contains(file, "plain title"));
        kdbx::Database back;
        CHECK(kdbx::read(file, key, back, &cache) == kdbx::Error::None);
        CHECK(kdbx::xml_write(back.xml) == kdbx::xml_write(db.xml) && back.binaries == db.binaries && back.cipher == db.cipher &&
              back.compression == c.compression && back.version == c.version);
        kdbx::Database x;
        CHECK(kdbx::read(file, key, x) == kdbx::Error::None);       // (no cache: derived again)
        CHECK(kdbx::read(file, wrong, x) == kdbx::Error::WrongKey);
        Bytes bad = file;
        bad[20] ^= 1;                                               // the header
        CHECK(kdbx::read(bad, key, x) != kdbx::Error::None);
        bad = file;
        bad[bad.size() - 40] ^= 1;                                  // the payload
        CHECK(kdbx::read(bad, key, x) == kdbx::Error::Damaged);
        bad = file;
        bad.resize(bad.size() - 10);
        CHECK(kdbx::read(bad, key, x) == kdbx::Error::Damaged);
        if (const wchar_t* s = _wgetenv(L"EP_KDBX_SAMPLE"))       // (for keepassxc-cli to check; password "pass")
            tu::write(s, L"case" + std::to_wstring(&c - cases) + L".kdbx", std::string(file.begin(), file.end()));
        // written twice: another seed, IV and inner key each time
        Bytes second;
        CHECK(kdbx::write(db, key, second, &cache) && second != file);
    }
    kdbx::Database x;
    CHECK(kdbx::read(bytes_of("plain text, not a database"), key, x) == kdbx::Error::NotKdbx);
    Bytes v3 = unhex("03d9a29a67fb4bb501000300");                      // KDBX 3.1
    v3.resize(64);
    CHECK(kdbx::file_version(v3) == 0x00030001 && kdbx::read(v3, key, x) == kdbx::Error::OldVersion);

    // times: base64 seconds since year 1, and ISO text
    uint64_t ft = kdbx::time_to_filetime("2025-06-07T08:09:10Z");
    CHECK(ft && kdbx::time_to_filetime(kdbx::filetime_to_time(ft)) == ft);
    SYSTEMTIME st{};
    FILETIME f{ (DWORD)ft, (DWORD)(ft >> 32) };
    FileTimeToSystemTime(&f, &st);
    CHECK(st.wYear == 2025 && st.wMonth == 6 && st.wDay == 7 && st.wHour == 8 && st.wMinute == 9 && st.wSecond == 10);
    uint8_t u[16];
    CHECK(kdbx::uuid_bytes(kdbx::new_uuid(), u) && kdbx::new_uuid() != kdbx::new_uuid());
}

void test_pem() {
    CHECK(pw::base64url(Bytes{ 0xfb, 0xff }) == "-_8");
    Bytes b;
    CHECK(pw::unbase64url("-_8", b) && b == (Bytes{ 0xfb, 0xff }));
    pw::P256 k;
    CHECK(k.generate());
    std::string pem = pw::pem_from_p256(k.priv);
    CHECK(pem.rfind("-----BEGIN PRIVATE KEY-----\n", 0) == 0 && pem.find("-----END PRIVATE KEY-----") != std::string::npos);
    Bytes back;
    CHECK(pw::p256_from_pem(pem, back) && back == k.priv);
    // KeePassXC's key (Python made it): the same public key comes out
    Bytes d = unhex(kat::kD), x = unhex(kat::kX), y = unhex(kat::kY);
    Bytes der = unhex("308187020100301306072a8648ce3d020106082a8648ce3d030107046d306b0201010420");
    der.insert(der.end(), d.begin(), d.end());
    Bytes tail = unhex("a14403420004");
    der.insert(der.end(), tail.begin(), tail.end());
    der.insert(der.end(), x.begin(), x.end());
    der.insert(der.end(), y.begin(), y.end());
    pw::P256 q;
    CHECK(pw::p256_from_pem("-----BEGIN PRIVATE KEY-----\n" + crypto::base64(der) + "\n-----END PRIVATE KEY-----\n", q.priv));
    uint8_t qx[32], qy[32];
    CHECK(q.public_xy(qx, qy) && memcmp(qx, x.data(), 32) == 0 && memcmp(qy, y.data(), 32) == 0);
    // without the public key (other apps leave it out): worked out from d
    Bytes shortDer = unhex("3041020100301306072a8648ce3d020106082a8648ce3d03010704273025020101");
    Bytes dd = unhex("0420");
    shortDer.insert(shortDer.end(), dd.begin(), dd.end());
    shortDer.insert(shortDer.end(), d.begin(), d.end());
    pw::P256 r;
    CHECK(pw::p256_from_pem("-----BEGIN PRIVATE KEY-----\r\n" + crypto::base64(shortDer) + "\r\n-----END PRIVATE KEY-----", r.priv));
    CHECK(r.priv == q.priv);
    // signs, and the signature checks out against the public key
    Bytes msg = ascii("sign me");
    Bytes sig;
    CHECK(r.sign(msg.data(), msg.size(), sig) && pw::p256_verify(x.data(), y.data(), msg.data(), msg.size(), sig));
    CHECK(!pw::p256_from_pem("-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----", back));
    CHECK(!pw::p256_from_pem("", back));
}

std::wstring write_temp(const std::wstring& dir, const std::wstring& name, const Bytes& b) {
    tu::write(dir, name, std::string(b.begin(), b.end()));
    return dir + L"\\" + name;
}

const pw::Entry* by_title(const pw::Vault& v, const std::wstring& t) {
    for (auto& e : v.entries()) if (e.title == t) return &e;
    return nullptr;
}

// a database KeePassXC made: every field where it's expected, and whatever this code doesn't use kept
void test_keepassxc_file() {
    std::wstring dir = tu::temp_root(L"pwkat");
    Bytes file = unhex(kat::kKdbx);
    kdbx::Database db;
    crypto::Key key = kdbx::composite_key("kat password");
    CHECK(kdbx::read(file, key, db) == kdbx::Error::None);
    CHECK(db.meta().child_text("DatabaseName") == "KAT" && db.version == 0x00040000);
    Bytes attach = unhex(kat::kAttach);
    CHECK(db.binaries.size() == 1 && Bytes(db.binaries[0].begin() + 1, db.binaries[0].end()) == attach);

    std::wstring path = write_temp(dir, L"kat.kdbx", file);
    auto ks = synckeys::memory_key_store();
    pw::Vault v;
    CHECK(v.open(path, *ks).st == sync::Status::Locked);
    CHECK(v.open_with(path, *ks, kdbx::composite_key("wrong")).st == sync::Status::Locked);
    CHECK(v.open_with(path, *ks, key).ok() && v.entries().size() == 3);
    const pw::Entry* bank = by_title(v, L"Bank & Co");
    CHECK(bank && bank->username == L"me" && bank->password == L"s3cret p\x00e4ssword <>" && bank->group.empty());
    CHECK(bank && bank->urls == L"https://bank.example\nhttps://login.bank.example" && bank->notes == L"first line\r\nsecond line");
    CHECK(bank && bank->history.find(L"\told one") != std::wstring::npos && bank->id == "00112233445566778899aabbccddeeff");
    pw::Totp t;
    CHECK(bank && pw::totp_parse(sync::to_utf8(bank->totp), t) && t.issuer == "Bank" && t.secret == ascii("1234567890"));
    const pw::Entry* to = by_title(v, L"TimeOtp");
    CHECK(to && pw::totp_parse(sync::to_utf8(to->totp), t) && t.digits == 8 && t.period == 60 && t.algo == pw::OtpAlgo::Sha256 &&
          t.secret == ascii("12345678901234567890"));
    const pw::Entry* pk = by_title(v, L"Example (Passkey)");
    CHECK(pk && pk->is_passkey() && pk->rpId == L"example.com" && pk->rpName == L"Example" && pk->userName == L"alice" && pk->group == L"Web");
    CHECK(pk && pk->credId == unhex(kat::kCred) && pk->userHandle == unhex(kat::kHandle) && !pk->key.empty());
    if (pk) {
        pw::P256 q;
        q.priv = pk->key;
        uint8_t qx[32], qy[32];
        CHECK(q.public_xy(qx, qy) && crypto::hex(qx, 32) == kat::kX && crypto::hex(qy, 32) == kat::kY);
        q.wipe();
    }
    // a change saved here: the attachment, the history and the passkey stay as they were
    pw::Entry e = *bank;
    e.password = L"new one";
    CHECK(v.save(e).ok());
    Bytes now;
    std::string raw = tu::read(dir, L"kat.kdbx");
    now.assign(raw.begin(), raw.end());
    kdbx::Database db2;
    CHECK(kdbx::read(now, key, db2) == kdbx::Error::None && db2.binaries.size() == 1 &&
          Bytes(db2.binaries[0].begin() + 1, db2.binaries[0].end()) == attach);
    pw::Vault w;
    CHECK(w.open(path, *ks).ok());                                      // (the key is remembered now)
    const pw::Entry* b2 = by_title(w, L"Bank & Co");
    CHECK(b2 && b2->password == L"new one" && b2->history.find(L"\ts3cret p\x00e4ssword <>") != std::wstring::npos &&
          b2->history.find(L"\told one") != std::wstring::npos);
    const pw::Entry* pk2 = by_title(w, L"Example (Passkey)");
    CHECK(pk && pk2 && pk2->key == pk->key && pk2->credId == pk->credId);
    std::string xml = kdbx::xml_write(db2.xml);
    CHECK(xml.find("KPEX_PASSKEY_FLAG_BE") != std::string::npos && xml.find("<Key>note.txt</Key>") != std::string::npos &&
          xml.find("KAT_custom") != std::string::npos);
    // (EP_KDBX_SAMPLE: a copy for keepassxc-cli to check)
    wchar_t sample[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"EP_KDBX_SAMPLE", sample, MAX_PATH)) CopyFileW(path.c_str(), (std::wstring(sample) + L"\\kat-saved.kdbx").c_str(), FALSE);
    v.close();
    w.close();
    tu::rmrf(dir);
}

void test_vault() {
    std::wstring dir = tu::temp_root(L"pw");
    std::wstring path = dir + L"\\Passwords.kdbx";
    auto ks = synckeys::memory_key_store();
    crypto::Key k1 = kdbx::composite_key("first master"), k2 = kdbx::composite_key("second master");
    pw::Vault v;
    CHECK(v.open(path, *ks).st == sync::Status::NotFound);
    CHECK(!pw::has_key_for(path, *ks));
    CHECK(v.create(path, *ks, k1).ok() && v.is_open() && v.entries().empty());
    CHECK(exists(path) && !exists(pw::sealed_key_path(path)));         // (no sync keys: nothing to seal with)
    CHECK(pw::has_key_for(path, *ks));
    pw::Vault again;
    CHECK(again.create(path, *ks, k1).st != sync::Status::Ok);          // there's one there already

    pw::Entry e;
    e.title = L"Bank";
    e.username = L"me";
    e.password = L"first";
    e.urls = L"https://a.example\nhttps://b.example\nhttps://c.example";
    e.totp = L"GEZDGNBVGY3TQOJQ";
    e.notes = L"one\r\ntwo";
    CHECK(v.save(e).ok() && e.id.size() == 32 && e.created && e.modified);
    std::string raw = tu::read(dir, L"Passwords.kdbx");
    CHECK(raw.find("first") == std::string::npos && raw.find("Bank") == std::string::npos);
    e.password = L"second";
    CHECK(v.save(e).ok() && e.history.find(L"\tfirst") != std::wstring::npos);
    const pw::Entry* got = v.find(e.id);
    pw::Totp code;                                                      // (a bare key is kept as KeePassXC's otpauth:// link)
    CHECK(got && got->urls == e.urls && got->notes == L"one\r\ntwo" && got->totp.rfind(L"otpauth://totp/Bank?secret=", 0) == 0 &&
          pw::totp_parse(sync::to_utf8(got->totp), code) && code.secret == ascii("1234567890"));
    // in KeePass' own fields
    {
        kdbx::Database db;
        std::string r = tu::read(dir, L"Passwords.kdbx");
        CHECK(kdbx::read(Bytes(r.begin(), r.end()), k1, db) == kdbx::Error::None);
        std::string xml = kdbx::xml_write(db.xml);
        CHECK(xml.find("<Key>KP2A_URL</Key>") != std::string::npos && xml.find("<Key>KP2A_URL_1</Key>") != std::string::npos &&
              xml.find("<Key>otp</Key>") != std::string::npos && xml.find("<History>") != std::string::npos);
    }
    pw::Entry passkey;
    pw::P256 key;
    CHECK(key.generate());
    passkey.title = L"Example (Passkey)";
    passkey.rpId = L"example.com";
    passkey.rpName = L"Example";
    passkey.userName = L"alice";
    passkey.username = L"alice";
    passkey.credId = Bytes(16, 9);
    passkey.userHandle = Bytes(8, 4);
    passkey.key = key.priv;
    CHECK(v.save(passkey).ok() && v.entries().size() == 2);
    {
        kdbx::Database db;
        std::string r = tu::read(dir, L"Passwords.kdbx");
        CHECK(kdbx::read(Bytes(r.begin(), r.end()), k1, db) == kdbx::Error::None);
        std::string xml = kdbx::xml_write(db.xml);
        CHECK(xml.find("<Key>KPEX_PASSKEY_PRIVATE_KEY_PEM</Key>") != std::string::npos &&
              xml.find("<Value>example.com</Value>") != std::string::npos && xml.find("<Tags>Passkey</Tags>") != std::string::npos &&
              xml.find(pw::base64url(Bytes(16, 9))) != std::string::npos);
    }

    // another PC (another vault object); this PC remembers the key
    pw::Vault w;
    CHECK(w.open(path, *ks).ok() && w.entries().size() == 2 && w.find(e.id) && w.find(e.id)->password == L"second");
    const pw::Entry* pk = w.find(passkey.id);
    CHECK(pk && pk->key == key.priv && pk->credId == passkey.credId && pk->userHandle == passkey.userHandle && pk->rpName == L"Example");
    // a PC that has neither the key nor sync keys: the master password
    auto other = synckeys::memory_key_store();
    pw::Vault o;
    CHECK(o.open(path, *other).st == sync::Status::Locked && !pw::has_key_for(path, *other));
    CHECK(o.open_with(path, *other, k2).st == sync::Status::Locked);
    CHECK(o.open_with(path, *other, k1).ok() && pw::has_key_for(path, *other));
    o.close();

    // the sync keys arrive: the key gets sealed beside the database; a PC with only the sync keys opens it
    synckeys::Ring ring = ring_of(1);
    CHECK(ks->save_ring(ring));
    pw::Vault s;
    CHECK(s.open(path, *ks).ok() && exists(pw::sealed_key_path(path)) && !s.key_predates_sync_keys());
    auto ringOnly = synckeys::memory_key_store();
    CHECK(ringOnly->save_ring(ring));
    CHECK(pw::has_key_for(path, *ringOnly));
    pw::Vault ro;
    CHECK(ro.open(path, *ringOnly).ok() && ro.entries().size() == 2);
    ro.close();
    s.close();

    // a sync conflict: both PCs changed the database; merged entry by entry
    std::wstring keep = dir + L"\\older.kdbx";
    CHECK(CopyFileW(path.c_str(), keep.c_str(), FALSE));
    pw::Entry later = *w.find(e.id);
    later.password = L"third";
    CHECK(w.save(later).ok());
    pw::Entry fromW;
    fromW.title = L"from W";
    CHECK(w.save(fromW).ok());
    std::wstring conflicted = dir + L"\\Passwords (conflicted copy, PC2, 2026-12-19).kdbx";
    CHECK(MoveFileW(path.c_str(), conflicted.c_str()));
    CHECK(CopyFileW(keep.c_str(), path.c_str(), FALSE));
    // (v: the older file, and a change of its own made meanwhile)
    CHECK(v.reload().ok());
    pw::Entry fromV;
    fromV.title = L"from V";
    CHECK(v.save(fromV).ok());
    CHECK(v.entries().size() == 4);
    const pw::Entry* m = v.find(e.id);
    CHECK(m && m->password == L"third" && m->history.find(L"\tsecond") != std::wstring::npos && m->history.find(L"\tfirst") != std::wstring::npos);
    CHECK(!exists(conflicted) && exists(path));
    CHECK(w.reload().ok() && w.find(e.id)->password == L"third" && w.entries().size() == 4);

    // deleted: into the Recycle Bin (gone from the list); a conflict doesn't bring it back
    CHECK(CopyFileW(path.c_str(), keep.c_str(), FALSE));
    CHECK(v.remove(passkey.id).ok() && v.entries().size() == 3 && !v.find(passkey.id));
    CHECK(MoveFileW(path.c_str(), conflicted.c_str()));
    CHECK(CopyFileW(keep.c_str(), path.c_str(), FALSE));
    CHECK(w.reload().ok() && w.entries().size() == 3 && !w.find(passkey.id));
    {
        kdbx::Database db;
        std::string r = tu::read(dir, L"Passwords.kdbx");
        CHECK(kdbx::read(Bytes(r.begin(), r.end()), k1, db) == kdbx::Error::None);
        std::string bin = db.meta().child_text("RecycleBinUUID");
        bool inBin = false;
        for (auto& g : db.root_group().children)
            if (g.name == "Group" && g.child_text("UUID") == bin)
                for (auto& x : g.children) inBin |= x.name == "Entry";
        CHECK(!bin.empty() && inBin);
    }

    // the ring moves on (a device removed): the key predates it until the master password changes
    synckeys::Ring::Gen g2;
    g2.gen = 2;
    g2.umk = crypto::random_key();
    ring.gens.push_back(g2);
    CHECK(ks->save_ring(ring));
    pw::Vault r2;
    CHECK(r2.open(path, *ks).ok() && r2.key_predates_sync_keys());
    CHECK(tu::read(dir, L"Passwords.kdbx.epk").find("umk=" + synckeys::umk_id(g2.umk)) != std::string::npos);   // (sealed again)
    CHECK(r2.change_key(k2).ok() && !r2.key_predates_sync_keys());
    // the other open vaults: the master password changed under them
    CHECK(w.reload().st == sync::Status::Locked);
    kdbx::Database withK2;
    CHECK(kdbx::read(bytes_of(tu::read(dir, L"Passwords.kdbx")), k2, withK2) == kdbx::Error::None);
    pw::Vault r3;
    CHECK(r3.open(path, *ks).ok() && r3.entries().size() == 3);         // (the new key, remembered)
    CHECK(o.open(path, *other).st == sync::Status::Locked);             // (that PC remembers the old one)

    // moved
    CHECK(CreateDirectoryW((dir + L"\\sub").c_str(), nullptr));
    std::wstring moved = dir + L"\\sub\\Moved.kdbx";
    CHECK(r3.move_to(moved).ok() && r3.path() == moved && exists(moved) && exists(pw::sealed_key_path(moved)));
    CHECK(!exists(path) && !exists(pw::sealed_key_path(path)));
    pw::Vault r4;
    CHECK(r4.open(moved, *ks).ok() && r4.entries().size() == 3);
    CHECK(r3.move_to(moved).ok());                                      // (same place: nothing to do)
    if (const wchar_t* s = _wgetenv(L"EP_KDBX_SAMPLE")) CopyFileW(moved.c_str(), (std::wstring(s) + L"\\vault.kdbx").c_str(), FALSE);

    // where the passwords are kept
    CHECK(pw::set_vault_file_setting(L"D:\\Sync\\Passw\x00f6rds.kdbx"));
    CHECK(pw::vault_file_setting() == L"D:\\Sync\\Passw\x00f6rds.kdbx");
    std::wstring ini = sync_settings_file();
    DeleteFileW((ini.substr(0, ini.find_last_of(L'\\')) + L"\\Passwords.ini").c_str());
    CHECK(pw::vault_file_setting().empty());

    key.wipe();
    v.close();
    w.close();
    r2.close();
    r3.close();
    r4.close();
    tu::rmrf(dir);
}

// a field of the file's header changed, and the header's SHA-256 made right again: the value
// after `find` (a VarDict item's type, name and length) becomes `with`
bool patch_header(Bytes& f, const Bytes& find, const Bytes& with) {
    size_t p = 12;
    while (p + 5 <= f.size()) {
        uint8_t id = f[p];
        uint32_t n;
        memcpy(&n, &f[p + 1], 4);
        p += 5 + n;
        if (id == 0) break;
    }
    if (p + 32 > f.size()) return false;
    auto it = std::search(f.begin(), f.begin() + (ptrdiff_t)p, find.begin(), find.end());
    if (it == f.begin() + (ptrdiff_t)p) return false;
    std::copy(with.begin(), with.end(), it + (ptrdiff_t)find.size());
    crypto::Hash32 h = crypto::sha256(f.data(), p);
    memcpy(f.data() + p, h.data(), 32);
    return true;
}
Bytes vardict_item(uint8_t type, const std::string& name, uint32_t len) {
    Bytes b{ type };
    uint32_t n = (uint32_t)name.size();
    b.insert(b.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
    b.insert(b.end(), name.begin(), name.end());
    b.insert(b.end(), (uint8_t*)&len, (uint8_t*)&len + 4);
    return b;
}
Bytes le64(uint64_t v) { return Bytes((uint8_t*)&v, (uint8_t*)&v + 8); }

// key derivation settings beyond what's allowed: said so (not "another cipher"), before any work
void test_kdf_limits() {
    crypto::Key key = kdbx::composite_key("pass");
    kdbx::Database x;
    kdbx::Database db = small_db(kdbx::kKdfAes, kdbx::kCipherAes256);
    Bytes file, bad;
    CHECK(kdbx::write(db, key, file));
    bad = file;
    CHECK(patch_header(bad, vardict_item(kdbx::VarDict::UInt64, "R", 8), le64(1000000001)) && kdbx::read(bad, key, x) == kdbx::Error::KeyDerivation);
    bad = file;
    CHECK(patch_header(bad, vardict_item(kdbx::VarDict::UInt64, "R", 8), le64(1000)) && kdbx::read(bad, key, x) == kdbx::Error::None);
    bad = file;
    CHECK(patch_header(bad, vardict_item(kdbx::VarDict::ByteArray, "$UUID", 16), Bytes{ 0xEE }) && kdbx::read(bad, key, x) == kdbx::Error::Unsupported);
    db.kdf.set_u64("R", 1000000001);
    CHECK(!kdbx::write(db, key, file));

    db = small_db(kdbx::kKdfArgon2id, kdbx::kCipherChaCha20);
    CHECK(kdbx::write(db, key, file));
    bad = file;
    CHECK(patch_header(bad, vardict_item(kdbx::VarDict::UInt64, "M", 8), le64(3ull << 30)) && kdbx::read(bad, key, x) == kdbx::Error::KeyDerivation);
    // the vault: what to change, in KeePassXC
    std::wstring dir = tu::temp_root(L"pw-kdf");
    std::wstring path = write_temp(dir, L"Passwords.kdbx", bad);
    auto ks = synckeys::memory_key_store();
    pw::Vault v;
    sync::Result r = v.open_with(path, *ks, key);
    CHECK(r.st == sync::Status::Rejected && r.message.find(L"key derivation") != std::wstring::npos && !v.is_open());
    tu::rmrf(dir);
}

// merging: a group or an entry with its times
kdbx::Node& group_in(kdbx::Node& parent, const std::string& uuid, uint64_t t) {
    kdbx::Node& g = parent.add("Group");
    g.add("UUID", uuid);
    g.add("Name", "group");
    kdbx::Node& times = g.add("Times");
    times.add("LastModificationTime", kdbx::filetime_to_time(t));
    times.add("LocationChanged", kdbx::filetime_to_time(t));
    return g;
}
void entry_in(kdbx::Node& g, const std::string& uuid, const char* title, uint64_t mod, uint64_t moved) {
    kdbx::Node& e = g.add("Entry");
    e.add("UUID", uuid);
    kdbx::Node& s = e.add("String");
    s.add("Key", "Title");
    s.add("Value", title);
    kdbx::Node& times = e.add("Times");
    times.add("LastModificationTime", kdbx::filetime_to_time(mod));
    times.add("LocationChanged", kdbx::filetime_to_time(moved));
}
kdbx::Node* group_of(kdbx::Node& g, const std::string& uuid) {
    if (g.child_text("UUID") == uuid) return &g;
    for (auto& c : g.children)
        if (c.name == "Group")
            if (kdbx::Node* f = group_of(c, uuid)) return f;
    return nullptr;
}
// the group an entry is in (and the entry)
kdbx::Node* entry_group(kdbx::Node& g, const std::string& uuid, kdbx::Node** entry = nullptr) {
    for (auto& c : g.children) {
        if (c.name == "Entry" && c.child_text("UUID") == uuid) {
            if (entry) *entry = &c;
            return &g;
        }
        if (c.name == "Group")
            if (kdbx::Node* f = entry_group(c, uuid, entry)) return f;
    }
    return nullptr;
}
std::string title_of(const kdbx::Node& e) {
    for (auto& s : e.children) if (s.name == "String" && s.child_text("Key") == "Title") return s.child_text("Value");
    return {};
}

void test_merge_cases() {
    const uint64_t t0 = kdbx::time_to_filetime("2026-01-01T00:00:00Z"), hour = 36000000000ull;
    // both deleted something at once, each into a Recycle Bin of its own: one bin, both in it
    {
        std::string x = kdbx::new_uuid(), y = kdbx::new_uuid(), ba = kdbx::new_uuid(), bb = kdbx::new_uuid();
        kdbx::Database a = kdbx::create("Test");
        entry_in(a.root_group(), x, "X", t0, t0);
        entry_in(a.root_group(), y, "Y", t0, t0);
        kdbx::Database b = a;
        auto to_bin = [&](kdbx::Database& db, const std::string& bin, const std::string& id) {
            db.meta().need("RecycleBinUUID").text = bin;
            kdbx::Node& root = db.root_group();
            kdbx::Node moving;
            for (size_t i = 0; i < root.children.size(); ++i)
                if (root.children[i].name == "Entry" && root.children[i].child_text("UUID") == id) {
                    moving = std::move(root.children[i]);
                    root.children.erase(root.children.begin() + (ptrdiff_t)i);
                    break;
                }
            moving.need("Times").need("LocationChanged").text = kdbx::filetime_to_time(t0 + hour);
            group_in(root, bin, t0 + hour).children.push_back(std::move(moving));
        };
        to_bin(a, ba, x);
        to_bin(b, bb, y);
        pw::merge(a, b);
        kdbx::Node* gx = entry_group(a.root_group(), x);
        kdbx::Node* gy = entry_group(a.root_group(), y);
        CHECK(a.meta().child_text("RecycleBinUUID") == ba && !group_of(a.root_group(), bb));
        CHECK(gx && gy && gx->child_text("UUID") == ba && gy->child_text("UUID") == ba);
        bool gone = false;
        for (auto& d : a.xml.need("Root").need("DeletedObjects").children) gone |= d.child_text("UUID") == bb;
        CHECK(gone);
        pw::merge(a, b);                                                // (that device's file again: still one bin)
        gy = entry_group(a.root_group(), y);
        CHECK(!group_of(a.root_group(), bb) && gy && gy->child_text("UUID") == ba);
        // the vault: neither is listed
        std::wstring dir = tu::temp_root(L"pw-bins");
        crypto::Key k = kdbx::composite_key("bins");
        Bytes file;
        CHECK(kdbx::write(a, k, file));
        std::wstring path = write_temp(dir, L"Passwords.kdbx", file);
        auto ks = synckeys::memory_key_store();
        pw::Vault v;
        CHECK(v.open_with(path, *ks, k).ok() && v.entries().empty());
        v.close();
        tu::rmrf(dir);
    }
    // a group deleted here (for good) isn't brought back by a copy from before; changed there later, it is
    {
        std::string g = kdbx::new_uuid(), z = kdbx::new_uuid();
        kdbx::Database a = kdbx::create("Test");
        entry_in(group_in(a.root_group(), g, t0), z, "Z", t0, t0);
        kdbx::Database b = a;
        auto& kids = a.root_group().children;
        kids.erase(std::remove_if(kids.begin(), kids.end(), [&](const kdbx::Node& n) { return n.name == "Group" && n.child_text("UUID") == g; }), kids.end());
        for (const std::string* id : { &g, &z }) {
            kdbx::Node& d = a.xml.need("Root").need("DeletedObjects").add("DeletedObject");
            d.add("UUID", *id);
            d.add("DeletionTime", kdbx::filetime_to_time(t0 + hour));
        }
        pw::merge(a, b);
        CHECK(!group_of(a.root_group(), g) && !entry_group(a.root_group(), z));
        group_of(b.root_group(), g)->need("Times").need("LastModificationTime").text = kdbx::filetime_to_time(t0 + 2 * hour);
        pw::merge(a, b);
        CHECK(group_of(a.root_group(), g) && !entry_group(a.root_group(), z));
    }
    // moved here later, changed there later: the change, where it was moved here, and when
    {
        std::string g1 = kdbx::new_uuid(), g2 = kdbx::new_uuid(), e = kdbx::new_uuid();
        kdbx::Database a = kdbx::create("Test"), b = kdbx::create("Test");
        b.xml.need("Root").need("Group").need("UUID").text = a.root_group().child_text("UUID");
        for (kdbx::Database* db : { &a, &b }) {
            group_in(db->root_group(), g1, t0);
            group_in(db->root_group(), g2, t0);
        }
        entry_in(*group_of(a.root_group(), g1), e, "E", t0, t0 + 2 * hour);
        entry_in(*group_of(b.root_group(), g2), e, "E changed", t0 + 3 * hour, t0 + hour);
        pw::merge(a, b);
        kdbx::Node* en = nullptr;
        kdbx::Node* at = entry_group(a.root_group(), e, &en);
        CHECK(at && at->child_text("UUID") == g1 && en && title_of(*en) == "E changed");
        CHECK(en && kdbx::time_to_filetime(en->need("Times").child_text("LocationChanged")) == t0 + 2 * hour);
    }
}

// a write that fails leaves the vault as it was; trying again writes it once. A conflicted copy
// under another master password is left (listed, not tried again) until merged with its own.
void test_vault_retries() {
    std::wstring dir = tu::temp_root(L"pw-retry");
    std::wstring path = dir + L"\\Passwords.kdbx", tmp = path + L".tmp";
    auto ks = synckeys::memory_key_store();
    crypto::Key k1 = kdbx::composite_key("retry one"), k3 = kdbx::composite_key("retry three");
    pw::Vault v;
    CHECK(v.create(path, *ks, k1).ok());
    pw::Entry e;
    e.title = L"Mail";
    e.password = L"p1";
    CHECK(v.save(e).ok());
    std::string id = e.id;

    CHECK(CreateDirectoryW(tmp.c_str(), nullptr));                     // (the file can't be written)
    pw::Entry n;
    n.title = L"New";
    CHECK(!v.save(n).ok() && v.entries().size() == 1);
    pw::Entry changed = *v.find(id);
    changed.password = L"p2";
    CHECK(!v.save(changed).ok() && v.find(id)->password == L"p1");
    CHECK(!v.remove(id).ok() && v.find(id));
    CHECK(RemoveDirectoryW(tmp.c_str()));
    CHECK(v.save(changed).ok() && v.save(n).ok() && v.entries().size() == 2);
    const pw::Entry* got = v.find(id);
    auto count = [](const std::wstring& h, const std::wstring& what) {
        size_t c = 0;
        for (size_t p = h.find(what); p != std::wstring::npos; p = h.find(what, p + 1)) ++c;
        return c;
    };
    CHECK(got && got->password == L"p2" && count(got->history, L"\tp1") == 1 && count(got->history, L"\tp2") == 0);
    pw::Vault w;
    CHECK(w.open(path, *ks).ok() && w.entries().size() == 2 && w.find(id)->password == L"p2");
    w.close();

    // a conflicted copy saved under another master password
    std::wstring otherDir = dir + L"\\other";
    CHECK(CreateDirectoryW(otherDir.c_str(), nullptr));
    {
        auto ks3 = synckeys::memory_key_store();
        pw::Vault o;
        CHECK(o.create(otherDir + L"\\Passwords.kdbx", *ks3, k3).ok());
        pw::Entry c;
        c.title = L"From the copy";
        CHECK(o.save(c).ok());
        o.close();
    }
    std::wstring copy = dir + L"\\Passwords (conflicted copy, PC3, 2026-12-19).kdbx";
    CHECK(CopyFileW((otherDir + L"\\Passwords.kdbx").c_str(), copy.c_str(), FALSE));
    CHECK(v.stale() && v.reload().ok() && v.entries().size() == 2);
    CHECK(v.unmerged() == std::vector<std::wstring>{ copy } && exists(copy));
    CHECK(!v.stale());                                                 // (not tried again)
    CHECK(v.merge_copy(copy, k1).st == sync::Status::Locked && exists(copy));
    CHECK(v.merge_copy(copy, k3).ok() && !exists(copy) && v.unmerged().empty() && v.entries().size() == 3 && by_title(v, L"From the copy"));
    pw::Vault again;
    CHECK(again.open_with(path, *ks, k1).ok() && again.entries().size() == 3);   // (written with this one's key)
    again.close();
    v.close();
    tu::rmrf(dir);
}

} // namespace

void run_pw_tests() {
    std::printf("passwords\n");
    test_otp();
    test_generator();
    test_cbor_and_passkeys();
    test_gzip();
    test_xml();
    test_vardict();
    test_kdbx();
    test_pem();
    test_keepassxc_file();
    test_vault();
    test_kdf_limits();
    test_merge_cases();
    test_vault_retries();
}
