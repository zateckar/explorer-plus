// Passwords: one-time codes (RFC 4226 / 6238 vectors), the generator, CBOR, ES256 keys and
// authenticator data, entries, and the vault in a folder (sync conflicts, a new ring generation)
#include "credstore.h"
#include "pw_core.h"
#include "pw_vault.h"
#include "sync_test_util.h"
#include "sync_tests_common.h"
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

void test_entry() {
    pw::Entry e;
    e.id = pw::new_entry_id();
    e.title = L"Šk\x00f3da \x4e2d";
    e.username = L"me@example.com";
    e.password = L"p\x00e4ss";
    e.urls = L"https://a.example\nhttps://b.example";
    e.totp = L"otpauth://totp/x?secret=GEZDGNBV";
    e.created = 1;
    e.modified = 2;
    e.rpId = L"example.com";
    e.credId = Bytes(16, 3);
    e.userHandle = Bytes(8, 4);
    e.key = Bytes(104, 5);
    e.unknown.push_back({ 999, Bytes{ 1, 2, 3 } });
    pw::Entry f;
    CHECK(f.parse(e.serialize()));
    CHECK(f.id == e.id && f.title == e.title && f.username == e.username && f.password == e.password && f.urls == e.urls &&
          f.totp == e.totp && f.created == 1 && f.modified == 2 && f.rpId == e.rpId && f.credId == e.credId &&
          f.userHandle == e.userHandle && f.key == e.key && f.unknown.size() == 1 && f.unknown[0].first == 999 && f.is_passkey());
    Bytes b = e.serialize();
    b.resize(b.size() - 2);
    CHECK(!f.parse(b));
    CHECK(!f.parse(ascii("EPE2")));
    pw::Entry noId;
    noId.title = L"x";
    CHECK(!f.parse(noId.serialize()));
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

void test_vault() {
    std::wstring dir = tu::temp_root(L"pw");
    std::wstring folder = dir + L"\\Passwords";
    auto ks = synckeys::memory_key_store();
    pw::Vault v;
    CHECK(v.open(folder, *ks, true).st == sync::Status::Locked);        // no sync keys
    synckeys::Ring ring = ring_of(1);
    CHECK(ks->save_ring(ring));
    CHECK(v.open(folder, *ks, false).st == sync::Status::NotFound);
    CHECK(v.open(folder, *ks, true).ok() && v.is_open() && v.entries().empty());
    CHECK(exists(folder + L"\\keys.epk"));

    pw::Entry e;
    e.title = L"Bank";
    e.username = L"me";
    e.password = L"first";
    CHECK(v.save(e).ok() && e.id.size() == 32 && e.created && e.modified);
    CHECK(exists(folder + L"\\" + pw::entry_file_name(e.id)));
    // the file says nothing of what's in it
    std::string raw = tu::read(folder, pw::entry_file_name(e.id));
    CHECK(raw.find("first") == std::string::npos && raw.find("Bank") == std::string::npos);
    e.password = L"second";
    CHECK(v.save(e).ok() && e.history.find(L"\tfirst") != std::wstring::npos);
    pw::Entry passkey;
    passkey.title = L"example.com";
    passkey.rpId = L"example.com";
    passkey.credId = Bytes(32, 9);
    CHECK(v.save(passkey).ok() && v.entries().size() == 2);

    // another PC (another vault object) sees them
    pw::Vault w;
    CHECK(w.open(folder, *ks, false).ok() && w.entries().size() == 2 && w.find(e.id) && w.find(e.id)->password == L"second");
    CHECK(w.unreadable().empty());

    // a sync conflict: both PCs changed the entry; the copy of the newer one wins
    std::wstring own = folder + L"\\" + pw::entry_file_name(e.id);
    std::wstring keep = dir + L"\\older.epw";
    CHECK(CopyFileW(own.c_str(), keep.c_str(), FALSE));
    pw::Entry later = *w.find(e.id);
    later.password = L"third";
    Sleep(2);
    CHECK(w.save(later).ok());
    std::wstring conflicted = folder + L"\\" + sync::from_utf8(e.id) + L" (conflicted copy, PC2, 2026-12-19).epw";
    CHECK(MoveFileW(own.c_str(), conflicted.c_str()));
    CHECK(CopyFileW(keep.c_str(), own.c_str(), FALSE));
    CHECK(v.reload().ok() && v.entries().size() == 2);
    const pw::Entry* m = v.find(e.id);
    CHECK(m && m->password == L"third" && m->history.find(L"\tsecond") != std::wstring::npos && m->history.find(L"\tfirst") != std::wstring::npos);
    CHECK(!exists(conflicted) && exists(own));
    CHECK(w.reload().ok() && w.find(e.id)->password == L"third");

    // deleted
    CHECK(v.remove(passkey.id).ok() && v.entries().size() == 1 && !exists(folder + L"\\" + pw::entry_file_name(passkey.id)));

    // the ring moves on (a device removed): a new key under the new generation only, entries again under it
    std::string before = tu::read(folder, L"keys.epk");
    synckeys::Ring old = ring;
    synckeys::Ring::Gen g2;
    g2.gen = 2;
    g2.umk = crypto::random_key();
    ring.gens.push_back(g2);
    CHECK(ks->save_ring(ring));
    std::string entryBefore = tu::read(folder, pw::entry_file_name(e.id));
    pw::Vault r2;
    CHECK(r2.open(folder, *ks, false).ok() && r2.entries().size() == 1 && r2.find(e.id)->password == L"third");
    std::string after = tu::read(folder, L"keys.epk");
    CHECK(after != before && after.find("umk=" + synckeys::umk_id(g2.umk)) != std::string::npos);
    CHECK(tu::read(folder, pw::entry_file_name(e.id)).substr(4, 8) != entryBefore.substr(4, 8));   // another key
    // a PC still on the old generation can't open it
    auto oldKs = synckeys::memory_key_store();
    CHECK(oldKs->save_ring(old));
    pw::Vault r3;
    CHECK(r3.open(folder, *oldKs, false).st == sync::Status::Locked);
    // opened again with the same ring: nothing moves
    pw::Vault r4;
    CHECK(r4.open(folder, *ks, false).ok() && tu::read(folder, L"keys.epk") == after);

    // two PCs moved on at once: both key files are merged, every entry still opens
    std::wstring kf = folder + L"\\keys.epk";
    synckeys::Ring::Gen g3;
    g3.gen = 3;
    g3.umk = crypto::random_key();
    ring.gens.push_back(g3);
    CHECK(ks->save_ring(ring));
    pw::Vault a;
    CHECK(a.open(folder, *ks, false).ok());
    pw::Entry fromA;
    fromA.title = L"from A";
    CHECK(a.save(fromA).ok());
    std::wstring keysA = dir + L"\\keysA.epk";
    CHECK(CopyFileW(kf.c_str(), keysA.c_str(), FALSE));
    // (B: the key file from before A's move, opened with the same new ring)
    tu::write(folder, L"keys.epk", after);
    pw::Vault b;
    CHECK(b.open(folder, *ks, false).ok());
    pw::Entry fromB;
    fromB.title = L"from B";
    CHECK(b.save(fromB).ok());
    CHECK(CopyFileW(keysA.c_str(), (folder + L"\\keys (conflicted copy, A, 2026-12-19).epk").c_str(), FALSE));
    pw::Vault both;
    CHECK(both.open(folder, *ks, false).ok() && both.unreadable().empty() && both.entries().size() == 3);
    CHECK(!exists(folder + L"\\keys (conflicted copy, A, 2026-12-19).epk"));

    // entries without a key file
    DeleteFileW(kf.c_str());
    pw::Vault nk;
    CHECK(nk.open(folder, *ks, true).st == sync::Status::Rejected);

    // where the passwords are kept
    CHECK(pw::set_vault_folder_setting(L"D:\\Sync\\Passw\x00f6rds"));
    CHECK(pw::vault_folder_setting() == L"D:\\Sync\\Passw\x00f6rds");
    std::wstring ini = sync_settings_file();
    DeleteFileW((ini.substr(0, ini.find_last_of(L'\\')) + L"\\Passwords.ini").c_str());
    CHECK(pw::vault_folder_setting().empty());

    v.close();
    w.close();
    tu::rmrf(dir);
}

} // namespace

void run_pw_tests() {
    std::printf("passwords\n");
    test_otp();
    test_generator();
    test_cbor_and_passkeys();
    test_entry();
    test_vault();
}
