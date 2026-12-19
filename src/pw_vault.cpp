#include "pw_vault.h"
#include "credstore.h"
#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include <map>

namespace pw {

using kdbx::Node;
using sync::Result;
using sync::Status;

namespace {

std::string u8(const std::wstring& w) { return sync::to_utf8(w); }
std::wstring w16(const std::string& s) { return sync::from_utf8(s); }

bool read_file(const std::wstring& path, Bytes& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart <= (512ll << 20);
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(h);
    return ok;
}

// written whole or not at all: a temporary beside it (*.tmp: the sync leaves those alone), then
// moved over it
bool write_file(const std::wstring& path, const Bytes& data) {
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = (data.empty() || (WriteFile(h, data.data(), (DWORD)data.size(), &w, nullptr) && w == data.size())) && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool stamp_of(const std::wstring& p, uint64_t& size, uint64_t& time) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return false;
    size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    time = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    return true;
}

std::wstring folder_of(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}
std::wstring name_of(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
std::wstring lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

// the copies a sync conflict left beside `path` ("Passwords (conflicted copy, PC, date).kdbx",
// and Dropbox's "Passwords (PC's conflicted copy date).kdbx"); `path` = "<stem><ext>"
std::vector<std::wstring> conflict_copies(const std::wstring& path) {
    std::wstring name = name_of(path);
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = dot == std::wstring::npos ? name : name.substr(0, dot), ext = dot == std::wstring::npos ? L"" : name.substr(dot);
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((folder_of(path) + L"\\" + stem + L" (*)" + ext).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring n = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && lower(n).find(L"conflicted copy") != std::wstring::npos &&
            lower(n.substr(n.size() - ext.size())) == lower(ext))
            out.push_back(folder_of(path) + L"\\" + n);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    std::sort(out.begin(), out.end());
    return out;
}

Result fail(Status st, const std::wstring& msg) { return Result::fail(st, msg); }

Result from_error(kdbx::Error e) {
    switch (e) {
        case kdbx::Error::None: return {};
        case kdbx::Error::WrongKey: return fail(Status::Locked, L"The master password (or key file) isn't right.");
        case kdbx::Error::NotKdbx: return fail(Status::Rejected, L"This file isn't a KeePass database.");
        case kdbx::Error::OldVersion:
            return fail(Status::Rejected, L"This KeePass database is in the older KDBX 3 format. Open it in KeePassXC or KeePass and save it as "
                                          L"KDBX 4 (KeePassXC: Database settings > Security > Encryption, format KDBX 4; KeePass: "
                                          L"Database settings > Security, key derivation Argon2).");
        case kdbx::Error::Unsupported:
            return fail(Status::Rejected, L"This KeePass database uses a cipher or key derivation Explorer Plus can't open (Twofish, say). "
                                          L"In KeePassXC or KeePass, set its encryption to AES-256 or ChaCha20, and its key derivation "
                                          L"to Argon2 or AES-KDF.");
        case kdbx::Error::KeyDerivation:
            return fail(Status::Rejected, L"This KeePass database's key derivation settings are more than Explorer Plus can use (or the "
                                          L"memory for them isn't free): Argon2 up to 2 GB of memory and 64 threads, AES-KDF up to "
                                          L"a billion rounds. In KeePassXC or KeePass, lower them (Database settings > Security).");
        case kdbx::Error::Damaged: break;
    }
    return fail(Status::Fatal, L"The database is damaged, or isn't all there yet (still being synced?).");
}

// ---- the XML: UUIDs, groups, entries
std::string uuid_hex(const Node& n) {
    uint8_t u[16];
    if (!kdbx::uuid_bytes(n.child_text("UUID"), u)) return {};
    return crypto::hex(u, 16);
}
std::string uuid_text_of(const std::string& hex) {
    Bytes b;
    if (!crypto::unhex(hex, b) || b.size() != 16) return {};
    return kdbx::uuid_text(b.data());
}
bool is_zero_uuid(const std::string& hex) { return hex.empty() || hex == std::string(32, '0'); }

Node* find_group(Node& g, const std::string& id) {
    if (uuid_hex(g) == id) return &g;
    for (auto& c : g.children)
        if (c.name == "Group")
            if (Node* f = find_group(c, id)) return f;
    return nullptr;
}
// the group holding group `id`
Node* group_parent(Node& g, const std::string& id) {
    for (auto& c : g.children)
        if (c.name == "Group") {
            if (uuid_hex(c) == id) return &g;
            if (Node* f = group_parent(c, id)) return f;
        }
    return nullptr;
}

struct EntryAt {
    Node* parent = nullptr;
    size_t index = 0;
    Node& node() const { return parent->children[index]; }
};
bool find_entry(Node& g, const std::string& id, EntryAt& at) {
    for (size_t i = 0; i < g.children.size(); ++i) {
        Node& c = g.children[i];
        if (c.name == "Entry" && uuid_hex(c) == id) { at = { &g, i }; return true; }
        if (c.name == "Group" && find_entry(c, id, at)) return true;
    }
    return false;
}

uint64_t time_of(const Node& n, std::string_view which) {
    const Node* t = n.child("Times");
    return t ? kdbx::time_to_filetime(t->child_text(which)) : 0;
}
uint64_t mod_time(const Node& n) { return time_of(n, "LastModificationTime"); }

void strip(Node& n, std::string_view name) {
    n.children.erase(std::remove_if(n.children.begin(), n.children.end(), [&](const Node& c) { return c.name == name; }), n.children.end());
}

// every database has these before anything holds a reference into it (adding one would move the rest)
void prepare(kdbx::Database& db) {
    Node& meta = db.xml.need("Meta");
    meta.need("CustomIcons");
    meta.need("MemoryProtection");
    Node& root = db.xml.need("Root");
    root.need("Group");
    root.need("DeletedObjects");
}

int history_max(const Node& meta) {
    std::string s = meta.child_text("HistoryMaxItems");
    if (s.empty()) return 10;
    int v = atoi(s.c_str());
    return v < 0 ? 1 << 30 : v;
}

// ---- fields (<String><Key>..</Key><Value>..</Value></String>)
const Node* string_node(const Node& e, std::string_view key) {
    for (auto& c : e.children)
        if (c.name == "String" && c.child_text("Key") == key) return &c;
    return nullptr;
}
std::string get_string(const Node& e, std::string_view key) {
    const Node* s = string_node(e, key);
    return s ? s->child_text("Value") : std::string();
}
void set_string(Node& e, std::string_view key, const std::string& value, bool protect) {
    for (auto& c : e.children)
        if (c.name == "String" && c.child_text("Key") == key) {
            Node& v = c.need("Value");
            crypto::wipe(v.text.data(), v.text.size());
            v.text = value;
            if (protect) v.set_attr("Protected", "True");
            return;
        }
    Node s;
    s.name = "String";
    s.add("Key", std::string(key));
    Node& v = s.add("Value", value);
    if (protect) v.set_attr("Protected", "True");
    // after the other fields, before AutoType / History / attachments
    size_t at = e.children.size();
    for (size_t i = 0; i < e.children.size(); ++i) {
        const std::string& n = e.children[i].name;
        if (n == "String") at = i + 1;
        else if ((n == "AutoType" || n == "History" || n == "Binary") && at == e.children.size()) at = i;
    }
    e.children.insert(e.children.begin() + (ptrdiff_t)at, std::move(s));
}
void remove_strings(Node& e, const std::function<bool(const std::string&)>& which) {
    e.children.erase(std::remove_if(e.children.begin(), e.children.end(),
                                    [&](const Node& c) { return c.name == "String" && which(c.child_text("Key")); }),
                     e.children.end());
}
bool protects(const Node& meta, std::string_view field) {
    const Node* mp = meta.child("MemoryProtection");
    std::string v = mp ? mp->child_text("Protect" + std::string(field)) : "";
    if (v.empty()) return field == "Password";
    return kdbx::is_true(v);
}

// Notes: the database's line ends are \n, the edit box's \r\n
std::wstring crlf(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        if (c == L'\r') continue;
        if (c == L'\n') o += L'\r';
        o += c;
    }
    return o;
}
std::string no_cr(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}

std::string pct(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '@') o += (char)c;
        else {
            char b[4];
            snprintf(b, sizeof b, "%%%02X", c);
            o += b;
        }
    }
    return o;
}

std::string upper(std::string s) {
    for (char& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

// the one-time code as an otpauth:// link (or what was typed): KeePassXC's "otp", KeePass' TimeOtp-*,
// the older KeePassXC "TOTP Seed" / "TOTP Settings"
std::string totp_of(const Node& e) {
    std::string otp = get_string(e, "otp");
    if (!otp.empty()) return otp;
    std::string label = pct(get_string(e, "Title"));
    if (label.empty()) label = "code";
    Bytes secret;
    std::string s;
    if (!(s = get_string(e, "TimeOtp-Secret-Base32")).empty()) {
        std::string link = "otpauth://totp/" + label + "?secret=" + upper(s);
        std::string len = get_string(e, "TimeOtp-Length"), per = get_string(e, "TimeOtp-Period"), alg = get_string(e, "TimeOtp-Algorithm");
        if (!len.empty()) link += "&digits=" + len;
        if (!per.empty()) link += "&period=" + per;
        if (alg == "HMAC-SHA-256") link += "&algorithm=SHA256";
        else if (alg == "HMAC-SHA-512") link += "&algorithm=SHA512";
        return link;
    }
    if (!(s = get_string(e, "TimeOtp-Secret-Hex")).empty()) {
        std::string h;
        for (char c : s) if (isxdigit((unsigned char)c)) h += c;
        crypto::unhex(h, secret);
    } else if (!(s = get_string(e, "TimeOtp-Secret-Base64")).empty()) {
        crypto::unbase64(s, secret);
    } else if (!(s = get_string(e, "TimeOtp-Secret")).empty()) {
        secret.assign(s.begin(), s.end());
    }
    if (!secret.empty()) {
        std::string link = "otpauth://totp/" + label + "?secret=" + upper(crypto::base32(secret.data(), secret.size()));
        std::string len = get_string(e, "TimeOtp-Length"), per = get_string(e, "TimeOtp-Period"), alg = get_string(e, "TimeOtp-Algorithm");
        if (!len.empty()) link += "&digits=" + len;
        if (!per.empty()) link += "&period=" + per;
        if (alg == "HMAC-SHA-256") link += "&algorithm=SHA256";
        else if (alg == "HMAC-SHA-512") link += "&algorithm=SHA512";
        crypto::wipe(secret.data(), secret.size());
        return link;
    }
    std::string seed = get_string(e, "TOTP Seed");
    if (!seed.empty()) {
        std::string set = get_string(e, "TOTP Settings");            // "30;6" (period;digits)
        std::string link = "otpauth://totp/" + label + "?secret=" + upper(seed);
        size_t semi = set.find(';');
        if (semi != std::string::npos) {
            link += "&period=" + set.substr(0, semi);
            std::string d = set.substr(semi + 1);
            if (!d.empty() && isdigit((unsigned char)d[0])) link += "&digits=" + d;
        }
        return link;
    }
    return {};
}
bool totp_field(const std::string& key) {
    return key == "otp" || key.rfind("TimeOtp-", 0) == 0 || key == "TOTP Seed" || key == "TOTP Settings";
}

std::wstring date_text(uint64_t ft) {
    FILETIME f{ (DWORD)ft, (DWORD)(ft >> 32) };
    SYSTEMTIME utc{}, st{};
    FileTimeToSystemTime(&f, &utc);
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st)) st = utc;
    wchar_t b[32];
    swprintf(b, 32, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return b;
}

bool natural_less(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return a.size() < b.size();       // KP2A_URL < KP2A_URL_1 < ... < KP2A_URL_10
    return a < b;
}

Entry view_of(const Node& n, const std::wstring& group) {
    Entry e;
    e.id = uuid_hex(n);
    e.group = group;
    e.title = w16(get_string(n, "Title"));
    e.username = w16(get_string(n, "UserName"));
    e.password = w16(get_string(n, "Password"));
    e.notes = crlf(w16(get_string(n, "Notes")));
    e.totp = w16(totp_of(n));
    std::string url = get_string(n, "URL");
    std::vector<std::pair<std::string, std::string>> more;
    for (auto& c : n.children)
        if (c.name == "String") {
            std::string k = c.child_text("Key");
            if (k.rfind("KP2A_URL", 0) == 0 && !c.child_text("Value").empty()) more.push_back({ k, c.child_text("Value") });
        }
    std::sort(more.begin(), more.end(), [](auto& a, auto& b) { return natural_less(a.first, b.first); });
    std::string urls = url;
    for (auto& m : more) urls += (urls.empty() ? "" : "\n") + m.second;
    e.urls = w16(urls);
    e.created = time_of(n, "CreationTime");
    e.modified = mod_time(n);
    // passkey (KeePassXC's fields)
    std::string rp = get_string(n, "KPEX_PASSKEY_RELYING_PARTY");
    std::string pem = get_string(n, "KPEX_PASSKEY_PRIVATE_KEY_PEM");
    if (!rp.empty() && !pem.empty()) {
        e.rpId = w16(rp);
        std::string un = get_string(n, "KPEX_PASSKEY_USERNAME");
        if (un.empty()) un = get_string(n, "KPXC_PASSKEY_USERNAME");
        e.userName = w16(un);
        e.userDisplayName = e.userName;
        std::string id = get_string(n, "KPEX_PASSKEY_CREDENTIAL_ID");
        if (id.empty()) id = get_string(n, "KPEX_PASSKEY_GENERATED_USER_ID");
        unbase64url(id, e.credId);
        unbase64url(get_string(n, "KPEX_PASSKEY_USER_HANDLE"), e.userHandle);
        if (!p256_from_pem(pem, e.key)) e.key.clear();
        e.rpName = e.title;
        size_t tag = e.rpName.rfind(L" (Passkey)");
        if (tag != std::wstring::npos && tag + 10 == e.rpName.size()) e.rpName.resize(tag);
        if (e.rpName.empty()) e.rpName = e.rpId;
    }
    // earlier passwords: the history's versions, newest first, each password once
    if (const Node* h = n.child("History")) {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& x : h->children)
            if (x.name == "Entry") v.push_back({ mod_time(x), get_string(x, "Password") });
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::vector<std::string> seen{ get_string(n, "Password") };
        for (auto& p : v) {
            if (p.second.empty() || std::find(seen.begin(), seen.end(), p.second) != seen.end()) continue;
            seen.push_back(p.second);
            e.history += (e.history.empty() ? L"" : L"\n") + date_text(p.first) + L"\t" + w16(p.second);
        }
        for (auto& p : v) crypto::wipe(p.second.data(), p.second.size());
        for (auto& s : seen) crypto::wipe(s.data(), s.size());
    }
    return e;
}

void add_times(Node& parent, const std::string& now) {
    Node& t = parent.add("Times");
    t.add("CreationTime", now);
    t.add("LastModificationTime", now);
    t.add("LastAccessTime", now);
    t.add("ExpiryTime", now);
    t.add("Expires", "False");
    t.add("UsageCount", "0");
    t.add("LocationChanged", now);
}

Node new_entry_node(const std::string& uuid, const std::string& now) {
    Node e;
    e.name = "Entry";
    e.add("UUID", uuid);
    e.add("IconID", "0");
    e.add("ForegroundColor");
    e.add("BackgroundColor");
    e.add("OverrideURL");
    e.add("Tags");
    add_times(e, now);
    for (const char* k : { "Title", "UserName", "Password", "URL", "Notes" }) {
        Node& s = e.add("String");
        s.add("Key", k);
        Node& v = s.add("Value");
        if (strcmp(k, "Password") == 0) v.set_attr("Protected", "True");
    }
    Node& at = e.add("AutoType");
    at.add("Enabled", "True");
    at.add("DataTransferObfuscation", "0");
    e.add("History");
    return e;
}

// the entry's fields from `e`, where they differ from `before` (what the entry held); true when something changed
bool apply(Node& n, const Entry& e, const Entry& before, const Node& meta, bool isNew) {
    bool changed = false;
    auto field = [&](const char* key, const std::wstring& now, const std::wstring& was, bool notes = false) {
        if (now == was) return;
        set_string(n, key, notes ? no_cr(u8(now)) : u8(now), protects(meta, key));
        changed = true;
    };
    field("Title", e.title, before.title);
    field("Notes", e.notes, before.notes, true);
    if (e.is_passkey()) {
        if (isNew) {
            std::string rp = u8(e.rpId);
            set_string(n, "UserName", u8(e.userName), protects(meta, "UserName"));
            set_string(n, "URL", "https://" + rp, protects(meta, "URL"));
            set_string(n, "KPEX_PASSKEY_USERNAME", u8(e.userName), false);
            set_string(n, "KPEX_PASSKEY_CREDENTIAL_ID", base64url(e.credId), true);
            set_string(n, "KPEX_PASSKEY_PRIVATE_KEY_PEM", pem_from_p256(e.key), true);
            set_string(n, "KPEX_PASSKEY_RELYING_PARTY", rp, false);
            set_string(n, "KPEX_PASSKEY_USER_HANDLE", base64url(e.userHandle), true);
            set_string(n, "KPEX_PASSKEY_FLAG_BE", "1", false);
            set_string(n, "KPEX_PASSKEY_FLAG_BS", "1", false);
            n.need("Tags").text = "Passkey";
            changed = true;
        }
        return changed;
    }
    field("UserName", e.username, before.username);
    field("Password", e.password, before.password);
    if (e.urls != before.urls) {
        std::vector<std::string> list;
        std::string all = u8(e.urls);
        size_t at = 0;
        while (at <= all.size()) {
            size_t nl = all.find('\n', at);
            std::string u = all.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            if (!u.empty() && u.back() == '\r') u.pop_back();
            if (!u.empty()) list.push_back(u);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
        set_string(n, "URL", list.empty() ? "" : list[0], protects(meta, "URL"));
        remove_strings(n, [](const std::string& k) { return k.rfind("KP2A_URL", 0) == 0; });
        for (size_t i = 1; i < list.size(); ++i)
            set_string(n, i == 1 ? "KP2A_URL" : "KP2A_URL_" + std::to_string(i - 1), list[i], false);
        changed = true;
    }
    if (e.totp != before.totp) {
        remove_strings(n, totp_field);
        std::string t = u8(e.totp);
        if (!t.empty()) {
            if (t.rfind("otpauth://", 0) != 0 && t.rfind("OTPAUTH://", 0) != 0) {
                // the bare secret: as KeePassXC writes one
                std::string secret;
                for (char c : t) if (c != ' ' && c != '-') secret += (char)toupper((unsigned char)c);
                std::string label = pct(u8(e.title.empty() ? L"code" : e.title));
                t = "otpauth://totp/" + label + "?secret=" + secret + "&period=30&digits=6&issuer=" + label;
            }
            set_string(n, "otp", t, true);
        }
        changed = true;
    }
    return changed;
}

// ---- merging
// `e` (from `from`) with its attachments and icon taken into `into`
void import_refs(Node& e, const kdbx::Database& from, kdbx::Database& into) {
    for (auto& c : e.children) {
        if (c.name == "Binary") {
            Node* v = c.child("Value");
            const std::string* ref = v ? v->attr("Ref") : nullptr;
            if (!ref) continue;
            size_t i = (size_t)atoi(ref->c_str());
            if (i >= from.binaries.size()) continue;
            size_t at = 0;
            while (at < into.binaries.size() && into.binaries[at] != from.binaries[i]) ++at;
            if (at == into.binaries.size()) into.binaries.push_back(from.binaries[i]);
            v->set_attr("Ref", std::to_string(at));
        } else if (c.name == "CustomIconUUID" && !c.text.empty()) {
            const Node* fm = from.xml.child("Meta");
            const Node* icons = fm ? fm->child("CustomIcons") : nullptr;
            Node& mine = into.xml.need("Meta").need("CustomIcons");
            bool have = false;
            for (auto& ic : mine.children) if (ic.child_text("UUID") == c.text) have = true;
            if (!have && icons)
                for (auto& ic : icons->children)
                    if (ic.child_text("UUID") == c.text) { mine.children.push_back(ic); break; }
        } else if (c.name == "History") {
            for (auto& h : c.children) if (h.name == "Entry") import_refs(h, from, into);
        }
    }
}

// the versions, oldest first, one per modification time, without the entry's own, at most `max`
void set_history(Node& e, std::vector<Node>& versions, int max) {
    uint64_t own = mod_time(e);
    std::stable_sort(versions.begin(), versions.end(), [](const Node& a, const Node& b) { return mod_time(a) < mod_time(b); });
    std::vector<Node> keep;
    for (auto& v : versions) {
        strip(v, "History");
        uint64_t t = mod_time(v);
        if (t == own || (!keep.empty() && mod_time(keep.back()) == t)) continue;
        keep.push_back(std::move(v));
    }
    if ((int)keep.size() > max) keep.erase(keep.begin(), keep.end() - max);
    Node& h = e.need("History");
    h.children = std::move(keep);
    h.text.clear();
}

void collect_entries(const Node& g, std::vector<std::pair<const Node*, std::string>>& out) {
    std::string id = uuid_hex(g);
    for (auto& c : g.children) {
        if (c.name == "Entry") out.push_back({ &c, id });
        else if (c.name == "Group") collect_entries(c, out);
    }
}

// ---- the sealed key (EPK1 text)
//   EPK1
//   umk=<umk_id>
//   since=<umk_id of the generation current when this key was set>
//   key=<base64 SEAL(KDF(UMK, "ep kdbx key"), "ep kdbx key " + umk, composite key)>
struct Sealed {
    std::string umk, since;
    Bytes sealed;
    bool parse(const Bytes& b) {
        std::string s(b.begin(), b.end());
        size_t at = 0;
        bool first = true;
        while (at < s.size()) {
            size_t nl = s.find('\n', at);
            std::string line = s.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            at = nl == std::string::npos ? s.size() : nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (first) { if (line != "EPK1") return false; first = false; continue; }
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "umk") umk = v;
            else if (k == "since") since = v;
            else if (k == "key" && !crypto::unbase64(v, sealed)) return false;
        }
        return !first && !umk.empty() && !sealed.empty();
    }
};

bool open_sealed(const std::wstring& file, const synckeys::Ring& ring, crypto::Key& key, std::string& umk, std::string& since) {
    Bytes b;
    Sealed s;
    if (!read_file(file, b) || !s.parse(b)) return false;
    const synckeys::Ring::Gen* g = ring.find(s.umk);
    if (!g) return false;
    Bytes plain;
    if (!crypto::open(crypto::kdf(g->umk, "ep kdbx key"), "ep kdbx key " + s.umk, s.sealed, plain) || plain.size() != 32) return false;
    memcpy(key.data(), plain.data(), 32);
    crypto::wipe(plain.data(), plain.size());
    umk = s.umk;
    since = s.since;
    return true;
}

std::wstring secret_name(const std::wstring& path) {
    std::string p = u8(lower(path));
    crypto::Hash32 h = crypto::sha256(p.data(), p.size());
    return L"kdbx." + w16(crypto::hex(h.data(), 8));
}

} // namespace

// ------------------------------------------------------------------ passkey encodings
std::string base64url(const Bytes& b) {
    std::string s = crypto::base64(b);
    for (char& c : s) c = c == '+' ? '-' : c == '/' ? '_' : c;
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}
bool unbase64url(std::string_view s, Bytes& out) {
    std::string t(s);
    for (char& c : t) c = c == '-' ? '+' : c == '_' ? '/' : c;
    while (t.size() % 4) t += '=';
    return crypto::unbase64(t, out);
}

namespace {
const uint8_t kOidEc[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };            // 1.2.840.10045.2.1
const uint8_t kOidP256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };    // 1.2.840.10045.3.1.7

struct Der {
    const uint8_t* p;
    size_t n, i = 0;
    bool next(uint8_t& tag, const uint8_t*& v, size_t& len) {
        if (i + 2 > n) return false;
        tag = p[i++];
        size_t l = p[i++];
        if (l & 0x80) {
            int k = (int)(l & 0x7f);
            if (k < 1 || k > 2 || i + (size_t)k > n) return false;
            l = 0;
            while (k--) l = (l << 8) | p[i++];
        }
        if (l > n - i) return false;
        v = p + i;
        len = l;
        i += l;
        return true;
    }
};

bool same(const uint8_t* v, size_t n, const uint8_t* want, size_t wn) { return n == wn && memcmp(v, want, n) == 0; }

// the public point of a key given without one (NCrypt computes it)
bool public_from_pkcs8(const Bytes& der, uint8_t x[32], uint8_t y[32]) {
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    bool ok = false;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == 0 &&
        NCryptImportKey(prov, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, nullptr, &key, (PBYTE)der.data(), (DWORD)der.size(), NCRYPT_SILENT_FLAG) == 0) {
        uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
        DWORD n = 0;
        if (NCryptExportKey(key, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, blob, sizeof blob, &n, 0) == 0 && n == sizeof blob) {
            memcpy(x, blob + sizeof(BCRYPT_ECCKEY_BLOB), 32);
            memcpy(y, blob + sizeof(BCRYPT_ECCKEY_BLOB) + 32, 32);
            ok = true;
        }
    }
    if (key) NCryptFreeObject(key);
    if (prov) NCryptFreeObject(prov);
    return ok;
}
} // namespace

std::string pem_from_p256(const Bytes& priv) {
    if (priv.size() != sizeof(BCRYPT_ECCKEY_BLOB) + 96) return {};
    const auto* h = (const BCRYPT_ECCKEY_BLOB*)priv.data();
    if (h->dwMagic != BCRYPT_ECDSA_PRIVATE_P256_MAGIC || h->cbKey != 32) return {};
    const uint8_t* xy = priv.data() + sizeof(*h);
    const uint8_t* d = xy + 64;
    // PKCS#8 PrivateKeyInfo { 0, { ecPublicKey, prime256v1 }, OCTET STRING ECPrivateKey { 1, d, [1] { BIT STRING 04|X|Y } } }
    Bytes b = { 0x30, 0x81, 0x87, 0x02, 0x01, 0x00, 0x30, 0x13, 0x06, 0x07 };
    b.insert(b.end(), kOidEc, kOidEc + 7);
    b.push_back(0x06);
    b.push_back(0x08);
    b.insert(b.end(), kOidP256, kOidP256 + 8);
    for (uint8_t c : { 0x04, 0x6d, 0x30, 0x6b, 0x02, 0x01, 0x01, 0x04, 0x20 }) b.push_back(c);
    b.insert(b.end(), d, d + 32);
    for (uint8_t c : { 0xa1, 0x44, 0x03, 0x42, 0x00, 0x04 }) b.push_back(c);
    b.insert(b.end(), xy, xy + 64);
    std::string body = crypto::base64(b);
    crypto::wipe(b.data(), b.size());
    std::string pem = "-----BEGIN PRIVATE KEY-----\n";
    for (size_t i = 0; i < body.size(); i += 64) pem += body.substr(i, 64) + "\n";
    pem += "-----END PRIVATE KEY-----\n";
    crypto::wipe(body.data(), body.size());
    return pem;
}

bool p256_from_pem(std::string_view pem, Bytes& priv) {
    priv.clear();
    size_t b = pem.find("-----BEGIN PRIVATE KEY-----"), e = pem.find("-----END PRIVATE KEY-----");
    if (b == std::string_view::npos || e == std::string_view::npos || e < b) return false;
    std::string body;
    for (char c : pem.substr(b + 27, e - b - 27)) if (!isspace((unsigned char)c)) body += c;
    Bytes der;
    if (!crypto::unbase64(body, der)) return false;
    crypto::wipe(body.data(), body.size());
    uint8_t tag;
    const uint8_t* v;
    size_t len;
    Der outer{ der.data(), der.size() };
    bool ok = false, p256 = false;
    uint8_t d[32] = {}, x[32], y[32];
    bool havePub = false;
    if (outer.next(tag, v, len) && tag == 0x30) {
        Der info{ v, len };
        const uint8_t* algv;
        size_t algn;
        if (info.next(tag, v, len) && tag == 0x02 && info.next(tag, algv, algn) && tag == 0x30) {
            Der alg{ algv, algn };
            if (alg.next(tag, v, len) && tag == 0x06 && same(v, len, kOidEc, 7)) {
                if (alg.next(tag, v, len) && tag == 0x06 && same(v, len, kOidP256, 8)) p256 = true;
                const uint8_t* kv;
                size_t kn;
                if (info.next(tag, kv, kn) && tag == 0x04) {
                    Der ecw{ kv, kn };
                    if (ecw.next(tag, v, len) && tag == 0x30) {
                        Der ec{ v, len };
                        if (ec.next(tag, v, len) && tag == 0x02 && ec.next(tag, v, len) && tag == 0x04 && len >= 1 && len <= 32) {
                            memcpy(d + 32 - len, v, len);
                            ok = true;
                            while (ec.next(tag, v, len)) {
                                Der in{ v, len };
                                const uint8_t* iv;
                                size_t il;
                                if (tag == 0xa0 && in.next(tag, iv, il) && tag == 0x06 && same(iv, il, kOidP256, 8)) p256 = true;
                                else if (tag == 0xa1 && in.next(tag, iv, il) && tag == 0x03 && il == 66 && iv[0] == 0 && iv[1] == 4) {
                                    memcpy(x, iv + 2, 32);
                                    memcpy(y, iv + 34, 32);
                                    havePub = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (ok && p256 && !havePub) havePub = public_from_pkcs8(der, x, y);
    crypto::wipe(der.data(), der.size());
    if (!ok || !p256 || !havePub) {
        crypto::wipe(d, 32);
        return false;
    }
    BCRYPT_ECCKEY_BLOB h{ BCRYPT_ECDSA_PRIVATE_P256_MAGIC, 32 };
    priv.assign((const uint8_t*)&h, (const uint8_t*)&h + sizeof h);
    priv.insert(priv.end(), x, x + 32);
    priv.insert(priv.end(), y, y + 32);
    priv.insert(priv.end(), d, d + 32);
    crypto::wipe(d, 32);
    return true;
}

// ------------------------------------------------------------------ merging
void merge(kdbx::Database& into, const kdbx::Database& from) {
    prepare(into);
    const Node* fr = from.xml.child("Root");
    const Node* rb = fr ? fr->child("Group") : nullptr;
    if (!rb) return;
    int maxHist = history_max(into.meta());
    auto root = [&]() -> Node& { return into.root_group(); };

    // what `into` deleted, and when
    std::map<std::string, uint64_t> deleted;
    for (auto& d : into.xml.need("Root").need("DeletedObjects").children) {
        uint8_t u[16];
        if (kdbx::uuid_bytes(d.child_text("UUID"), u)) deleted[crypto::hex(u, 16)] = kdbx::time_to_filetime(d.child_text("DeletionTime"));
    }

    // groups `from` has that `into` hasn't (empty: their entries come next), unless `into` deleted
    // them after their last change; newer names and settings
    std::function<void(const Node&)> groups = [&](const Node& gb) {
        std::string pid = uuid_hex(gb);
        for (auto& cg : gb.children) {
            if (cg.name != "Group") continue;
            std::string id = uuid_hex(cg);
            Node* ga = find_group(root(), id);
            if (!ga) {
                auto d = deleted.find(id);
                if (d != deleted.end() && d->second >= mod_time(cg)) continue;      // (and what's in it)
                Node copy = cg;
                strip(copy, "Entry");
                strip(copy, "Group");
                Node* parent = find_group(root(), pid);
                (parent ? parent : &root())->children.push_back(std::move(copy));
            } else if (mod_time(cg) > mod_time(*ga)) {
                Node nw;
                nw.name = ga->name;
                nw.attrs = ga->attrs;
                for (auto& c : cg.children) if (c.name != "Entry" && c.name != "Group") nw.children.push_back(c);
                for (auto& c : ga->children) if (c.name == "Entry" || c.name == "Group") nw.children.push_back(std::move(c));
                *ga = std::move(nw);
            }
            groups(cg);
        }
    };
    groups(*rb);

    // the Recycle Bin: `from`'s when `into` has none (it was made there, by a deletion). Both made
    // one (deletions on two devices at once): theirs goes into ours, so what's in it stays deleted.
    std::string theirBin, ourBin, theirId;
    if (const Node* fm = from.xml.child("Meta")) {
        auto bin_id = [&](const std::string& text) -> std::string {
            uint8_t u[16];
            if (!kdbx::uuid_bytes(text, u)) return {};
            std::string id = crypto::hex(u, 16);
            return is_zero_uuid(id) || !find_group(root(), id) ? std::string() : id;
        };
        std::string theirs = fm->child_text("RecycleBinUUID");
        uint8_t tu8[16];
        if (kdbx::uuid_bytes(theirs, tu8) && !is_zero_uuid(crypto::hex(tu8, 16))) theirId = crypto::hex(tu8, 16);
        theirBin = bin_id(theirs);
        ourBin = bin_id(into.meta().child_text("RecycleBinUUID"));
        if (ourBin.empty() && !theirBin.empty()) {
            into.meta().need("RecycleBinUUID").text = theirs;
            into.meta().need("RecycleBinChanged").text = fm->child_text("RecycleBinChanged");
            ourBin = theirBin;
        } else if (!ourBin.empty() && !theirBin.empty() && ourBin != theirBin && !find_group(*find_group(root(), ourBin), theirBin)) {
            Node* parent = group_parent(root(), theirBin);
            size_t i = 0;
            while (parent && i < parent->children.size() &&
                   !(parent->children[i].name == "Group" && uuid_hex(parent->children[i]) == theirBin)) ++i;
            if (parent && i < parent->children.size()) {
                Node theirsNode = std::move(parent->children[i]);
                parent->children.erase(parent->children.begin() + (ptrdiff_t)i);
                Node* ours = find_group(root(), ourBin);
                for (auto& c : theirsNode.children)
                    if (c.name == "Entry" || c.name == "Group") ours->children.push_back(std::move(c));
                // (gone for good: a later merge with that device's file doesn't bring it back)
                Node d;
                d.name = "DeletedObject";
                d.add("UUID", theirsNode.child_text("UUID"));
                d.add("DeletionTime", kdbx::now_time());
                into.xml.need("Root").need("DeletedObjects").children.push_back(std::move(d));
            }
        }
    }

    std::vector<std::pair<const Node*, std::string>> entries;
    collect_entries(*rb, entries);
    for (auto& [eb, from_gid] : entries) {
        // (what was in their Recycle Bin is in ours)
        const std::string& gid = !theirId.empty() && !ourBin.empty() && from_gid == theirId ? ourBin : from_gid;
        std::string id = uuid_hex(*eb);
        if (id.empty()) continue;
        Node imported = *eb;
        import_refs(imported, from, into);
        EntryAt at;
        if (!find_entry(root(), id, at)) {
            auto d = deleted.find(id);
            if (d != deleted.end() && d->second >= mod_time(*eb)) continue;     // deleted here after that change
            Node* g = find_group(root(), gid);
            (g ? g : &root())->children.push_back(std::move(imported));
            continue;
        }
        Node& ea = at.node();
        uint64_t ma = mod_time(ea), mb = mod_time(*eb);
        std::vector<Node> versions;
        if (const Node* h = ea.child("History")) for (auto& x : h->children) if (x.name == "Entry") versions.push_back(x);
        if (const Node* h = imported.child("History")) for (auto& x : h->children) if (x.name == "Entry") versions.push_back(x);
        Node merged;
        if (mb > ma) {
            merged = imported;
            versions.push_back(ea);
        } else {
            merged = ea;
            if (mb < ma) versions.push_back(imported);
        }
        set_history(merged, versions, maxHist);
        uint64_t la = time_of(ea, "LocationChanged"), lb = time_of(*eb, "LocationChanged");
        std::string here = uuid_hex(*at.parent);
        std::string movedAt = eb->child("Times") ? eb->child("Times")->child_text("LocationChanged") : "";
        std::string stayedAt = ea.child("Times") ? ea.child("Times")->child_text("LocationChanged") : "";
        ea = std::move(merged);
        // moved to another group: the later move counts; the entry says when it got where it is
        if (lb > la && gid != here && find_group(root(), gid)) {
            Node moving = std::move(at.node());
            at.parent->children.erase(at.parent->children.begin() + (ptrdiff_t)at.index);
            moving.need("Times").need("LocationChanged").text = movedAt;
            find_group(root(), gid)->children.push_back(std::move(moving));
        } else if (!stayedAt.empty()) {
            // (their later move went to the same group: that time; else ours)
            ea.need("Times").need("LocationChanged").text = lb > la && gid == here && !movedAt.empty() ? movedAt : stayedAt;
        }
    }

    // what `from` deleted: gone here too, unless changed here after that
    if (const Node* dob = fr->child("DeletedObjects")) {
        for (auto& d : dob->children) {
            if (d.name != "DeletedObject") continue;
            uint8_t u[16];
            if (!kdbx::uuid_bytes(d.child_text("UUID"), u)) continue;
            std::string id = crypto::hex(u, 16);
            uint64_t t = kdbx::time_to_filetime(d.child_text("DeletionTime"));
            Node& doa = into.xml.need("Root").need("DeletedObjects");
            bool have = false;
            for (auto& x : doa.children) {
                uint8_t v[16];
                if (x.name == "DeletedObject" && kdbx::uuid_bytes(x.child_text("UUID"), v) && memcmp(u, v, 16) == 0) {
                    have = true;
                    if (kdbx::time_to_filetime(x.child_text("DeletionTime")) < t) x.need("DeletionTime").text = d.child_text("DeletionTime");
                }
            }
            if (!have) doa.children.push_back(d);
            EntryAt at;
            if (find_entry(root(), id, at) && mod_time(at.node()) <= t) at.parent->children.erase(at.parent->children.begin() + (ptrdiff_t)at.index);
            if (Node* parent = group_parent(root(), id)) {
                for (size_t i = 0; i < parent->children.size(); ++i) {
                    Node& g = parent->children[i];
                    if (g.name == "Group" && uuid_hex(g) == id && !g.child("Entry") && !g.child("Group") && mod_time(g) <= t) {
                        parent->children.erase(parent->children.begin() + (ptrdiff_t)i);
                        break;
                    }
                }
            }
        }
    }
}

// ------------------------------------------------------------------ entries
uint64_t now_filetime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

void Entry::wipe() {
    for (std::wstring* s : { &password, &history, &totp, &notes }) if (!s->empty()) crypto::wipe(s->data(), s->size() * sizeof(wchar_t));
    if (!key.empty()) crypto::wipe(key.data(), key.size());
}

std::wstring sealed_key_path(const std::wstring& dbPath) { return dbPath + L".epk"; }

// ------------------------------------------------------------------ the vault
Vault::~Vault() { close(); }

void Vault::close() {
    for (auto& e : m_entries) e.wipe();
    m_entries.clear();
    m_db = kdbx::Database{};
    m_cache = kdbx::KeyCache{};
    m_composite = crypto::Key{};
    m_open = false;
    m_since.clear();
    m_unmerged.clear();
}

const Entry* Vault::find(const std::string& id) const {
    for (auto& e : m_entries) if (e.id == id) return &e;
    return nullptr;
}

bool Vault::changed_on_disk() const {
    uint64_t s = 0, t = 0;
    if (!stamp_of(m_path, s, t)) return true;
    return s != m_stampSize || t != m_stampTime;
}

Result Vault::load(const crypto::Key& composite) {
    Bytes raw;
    if (!read_file(m_path, raw))
        return exists(m_path) ? fail(Status::Fatal, L"The database couldn't be read: " + m_path) : fail(Status::NotFound, L"There's no database at " + m_path + L".");
    uint64_t size = 0, time = 0;
    stamp_of(m_path, size, time);
    kdbx::Database db;
    kdbx::Error e = kdbx::read(raw, composite, db, &m_cache);
    crypto::wipe(raw.data(), raw.size());
    if (e != kdbx::Error::None) return from_error(e);
    prepare(db);
    // what a sync conflict left: merged in, then gone. A copy under another master password stays
    // (unmerged() lists it; merge_copy() takes it with its own password), and isn't tried again
    // until it changes: each try is a key derivation. A damaged one may still be syncing: next time.
    if (!crypto::equal(composite.data(), m_composite.data(), 32)) m_unmerged.clear();
    std::vector<std::wstring> merged;
    for (auto& copy : pending_copies()) {
        Bytes b;
        kdbx::Database other;
        kdbx::KeyCache c;                   // (its own key derivation: another salt)
        kdbx::Error ce = read_file(copy, b) ? kdbx::read(b, composite, other, &c) : kdbx::Error::Damaged;
        crypto::wipe(b.data(), b.size());
        if (ce == kdbx::Error::None) {
            merge(db, other);
            merged.push_back(copy);
        } else if (ce != kdbx::Error::Damaged) {
            uint64_t s = 0, t = 0;
            stamp_of(copy, s, t);
            m_unmerged[copy] = { s, t };
        }
    }
    m_db = std::move(db);
    m_composite = composite;
    m_open = true;
    m_stampSize = size;
    m_stampTime = time;
    if (!merged.empty()) {
        if (Result r = write(); !r.ok()) return r;
        for (auto& c : merged) DeleteFileW(c.c_str());
    }
    rebuild();
    return {};
}

std::vector<std::wstring> Vault::pending_copies() const {
    std::vector<std::wstring> out;
    for (auto& c : conflict_copies(m_path)) {
        auto it = m_unmerged.find(c);
        uint64_t s = 0, t = 0;
        if (it != m_unmerged.end() && stamp_of(c, s, t) && it->second == std::make_pair(s, t)) continue;
        out.push_back(c);
    }
    return out;
}

std::vector<std::wstring> Vault::unmerged() const {
    std::vector<std::wstring> out;
    for (auto& [path, stamp] : m_unmerged) if (exists(path)) out.push_back(path);
    return out;
}

Result Vault::merge_copy(const std::wstring& copy, const crypto::Key& composite) {
    if (Result r = refresh(); !r.ok()) return r;
    Bytes b;
    if (!read_file(copy, b)) return fail(Status::NotFound, L"The copy isn't there any more: " + copy);
    kdbx::Database other;
    kdbx::KeyCache c;
    kdbx::Error e = kdbx::read(b, composite, other, &c);
    crypto::wipe(b.data(), b.size());
    if (e != kdbx::Error::None) return from_error(e);
    kdbx::Database was = m_db;
    merge(m_db, other);
    if (Result r = write(); !r.ok()) {
        m_db = std::move(was);
        return r;
    }
    DeleteFileW(copy.c_str());
    m_unmerged.erase(copy);
    rebuild();
    return {};
}

Result Vault::write() {
    Bytes out;
    if (!kdbx::write(m_db, m_composite, out, &m_cache)) return fail(Status::Fatal, L"The database couldn't be encrypted.");
    if (!write_file(m_path, out)) return fail(Status::Fatal, L"The database couldn't be written: " + m_path);
    stamp_of(m_path, m_stampSize, m_stampTime);
    return {};
}

Result Vault::refresh() {
    if (!m_open) return fail(Status::Locked, L"The passwords aren't open.");
    if (!changed_on_disk() && pending_copies().empty()) return {};
    Result r = load(m_composite);
    if (r.st == Status::Locked)
        return fail(Status::Locked, L"The database's master password was changed (on another device). Open Passwords again and type the new one.");
    return r;
}

Result Vault::reload() { return refresh(); }

bool Vault::stale() const { return m_open && (changed_on_disk() || !pending_copies().empty()); }

Result Vault::move_to(const std::wstring& to) {
    if (!m_open) return fail(Status::Locked, L"The passwords aren't open.");
    if (Result r = refresh(); !r.ok()) return r;
    if (lower(to) == lower(m_path)) return {};
    if (exists(to)) return fail(Status::Rejected, to + L" is there already.");
    std::wstring from = m_path;
    m_path = to;
    if (Result r = write(); !r.ok()) { DeleteFileW(to.c_str()); m_path = from; return r; }
    std::string since = m_since;
    remember(false);                        // (the key under the new name, sealed beside it)
    m_since = since;
    m_ks->erase_secret(secret_name(from));
    DeleteFileW(sealed_key_path(from).c_str());
    DeleteFileW(from.c_str());
    return {};
}

bool Vault::has_sync_keys() const {
    synckeys::Ring ring;
    return m_ks && m_ks->load_ring(ring) && !ring.empty();
}

bool Vault::key_predates_sync_keys() const {
    synckeys::Ring ring;
    if (!m_ks || !m_ks->load_ring(ring) || ring.empty() || m_since.empty()) return false;
    const synckeys::Ring::Gen* g = ring.find(m_since);
    return !g || g->gen < ring.current().gen;
}

void Vault::remember(bool newKey) {
    Bytes k(m_composite.data(), m_composite.data() + 32);
    m_ks->save_secret(secret_name(m_path), k);
    crypto::wipe(k.data(), k.size());
    synckeys::Ring ring;
    if (!m_ks->load_ring(ring) || ring.empty()) return;
    std::string cur = synckeys::umk_id(ring.current().umk);
    std::wstring file = sealed_key_path(m_path);
    crypto::Key have;
    std::string haveUmk, haveSince;
    bool had = open_sealed(file, ring, have, haveUmk, haveSince);
    bool same = had && have == m_composite;
    if (newKey || (!same && m_since.empty())) m_since = cur;
    else if (same && m_since.empty()) m_since = haveSince.empty() ? cur : haveSince;
    // the copies a sync conflict left of it
    for (auto& c : conflict_copies(file)) DeleteFileW(c.c_str());
    if (same && haveUmk == cur && haveSince == m_since) return;
    Bytes sealed = crypto::seal(crypto::kdf(ring.current().umk, "ep kdbx key"), "ep kdbx key " + cur, m_composite.data(), 32);
    std::string text = "EPK1\numk=" + cur + "\nsince=" + m_since + "\nkey=" + crypto::base64(sealed) + "\n";
    write_file(file, Bytes(text.begin(), text.end()));
}

bool has_key_for(const std::wstring& path, synckeys::KeyStore& ks) {
    if (!exists(path)) return false;
    Bytes b;
    bool have = ks.load_secret(secret_name(path), b) && b.size() == 32;
    crypto::wipe(b.data(), b.size());
    if (have) return true;
    synckeys::Ring ring;
    if (!ks.load_ring(ring) || ring.empty()) return false;
    crypto::Key k;
    std::string umk, since;
    bool ok = open_sealed(sealed_key_path(path), ring, k, umk, since);
    return ok;
}

Result Vault::open(const std::wstring& path, synckeys::KeyStore& ks) {
    close();
    m_path = path;
    m_ks = &ks;
    if (!exists(path)) return fail(Status::NotFound, L"There's no database at " + path + L".");
    struct Try { crypto::Key k; std::string since; };
    std::vector<Try> tries;
    Bytes b;
    if (ks.load_secret(secret_name(path), b) && b.size() == 32) {
        Try t;
        memcpy(t.k.data(), b.data(), 32);
        tries.push_back(t);
    }
    crypto::wipe(b.data(), b.size());
    synckeys::Ring ring;
    if (ks.load_ring(ring) && !ring.empty()) {
        std::vector<std::wstring> files = { sealed_key_path(path) };
        for (auto& c : conflict_copies(sealed_key_path(path))) files.push_back(c);
        for (auto& f : files) {
            Try t;
            std::string umk;
            if (!open_sealed(f, ring, t.k, umk, t.since)) continue;
            bool dup = false;
            for (auto& x : tries) if (x.k == t.k) { dup = true; if (x.since.empty()) x.since = t.since; }
            if (!dup) tries.push_back(t);
        }
    }
    for (auto& t : tries) {
        Result r = load(t.k);
        if (r.ok()) {
            m_since = t.since;
            remember(false);
            return r;
        }
        if (r.st != Status::Locked) return r;
    }
    return fail(Status::Locked, tries.empty() ? L"Type the database's master password." : L"The remembered key doesn't open the database any more "
                                                L"(its master password was changed?): type the master password.");
}

Result Vault::open_with(const std::wstring& path, synckeys::KeyStore& ks, const crypto::Key& composite) {
    close();
    m_path = path;
    m_ks = &ks;
    Result r = load(composite);
    if (!r.ok()) return r;
    remember(false);
    return r;
}

Result Vault::create(const std::wstring& path, synckeys::KeyStore& ks, const crypto::Key& composite) {
    close();
    if (exists(path)) return fail(Status::Rejected, L"There's a file at " + path + L" already.");
    m_path = path;
    m_ks = &ks;
    std::wstring name = name_of(path);
    if (size_t dot = name.find_last_of(L'.'); dot != std::wstring::npos && dot > 0) name.resize(dot);
    m_db = kdbx::create(u8(name));
    // (tests: a cheaper key derivation, as the sync's)
    crypto::Argon2Params a = crypto::argon2_default();
    if (a.memKiB < 64 * 1024) {
        m_db.kdf.set_u64("M", (uint64_t)std::max<uint32_t>(a.memKiB, 64) * 1024);
        m_db.kdf.set_u64("I", 2);
    }
    prepare(m_db);
    m_composite = composite;
    m_open = true;
    SHCreateDirectoryExW(nullptr, folder_of(path).c_str(), nullptr);
    if (Result r = write(); !r.ok()) { close(); return r; }
    remember(true);
    rebuild();
    return {};
}

Result Vault::change_key(const crypto::Key& composite) {
    if (Result r = refresh(); !r.ok()) return r;
    crypto::Key old = m_composite;
    kdbx::Database was = m_db;
    Bytes salt(32);
    crypto::random(salt.data(), salt.size());
    m_db.kdf.set(kdbx::VarDict::ByteArray, "S", salt);
    m_db.meta().need("MasterKeyChanged").text = kdbx::now_time();
    m_composite = composite;
    if (Result r = write(); !r.ok()) {
        m_composite = old;
        m_db = std::move(was);
        return r;
    }
    remember(true);
    return {};
}

void Vault::rebuild() {
    for (auto& e : m_entries) e.wipe();
    m_entries.clear();
    std::string bin = m_db.meta().child_text("RecycleBinUUID");
    uint8_t u[16];
    std::string binId = kdbx::uuid_bytes(bin, u) ? crypto::hex(u, 16) : "";
    std::function<void(const Node&, const std::wstring&)> walk = [&](const Node& g, const std::wstring& path) {
        for (auto& c : g.children) {
            if (c.name == "Entry") m_entries.push_back(view_of(c, path));
            else if (c.name == "Group") {
                if (!is_zero_uuid(binId) && uuid_hex(c) == binId) continue;
                std::wstring name = w16(c.child_text("Name"));
                walk(c, path.empty() ? name : path + L" / " + name);
            }
        }
    };
    walk(m_db.root_group(), L"");
    std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) {
        int c = CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS,
                                a.title.c_str(), (int)a.title.size(), b.title.c_str(), (int)b.title.size(), nullptr, nullptr, 0);
        return c == CSTR_LESS_THAN || (c == CSTR_EQUAL && a.id < b.id);
    });
}

Result Vault::save(Entry& e) {
    if (Result r = refresh(); !r.ok()) return r;
    kdbx::Database was = m_db;              // (back to this when the file can't be written)
    Node& meta = m_db.meta();
    Node& root = m_db.root_group();
    uint64_t nowFt = now_filetime();
    EntryAt at;
    bool isNew = e.id.empty() || !find_entry(root, e.id, at);
    if (isNew) {
        std::string uuid = e.id.empty() ? kdbx::new_uuid() : uuid_text_of(e.id);
        if (uuid.empty()) uuid = kdbx::new_uuid();
        root.children.push_back(new_entry_node(uuid, kdbx::filetime_to_time(nowFt)));
        at = { &root, root.children.size() - 1 };
        Entry before = view_of(at.node(), L"");
        apply(at.node(), e, before, meta, true);
    } else {
        Node& n = at.node();
        Entry before = view_of(n, L"");
        Node snapshot = n;
        strip(snapshot, "History");
        bool changed = apply(n, e, before, meta, false);
        before.wipe();
        if (!changed) return {};
        std::vector<Node> versions;
        if (const Node* h = n.child("History")) versions = h->children;
        versions.push_back(std::move(snapshot));
        // (always later than the version it replaces: the merge goes by these times)
        uint64_t t = std::max(nowFt, mod_time(n) + 10000000ull);
        n.need("Times").need("LastModificationTime").text = kdbx::filetime_to_time(t);
        n.need("Times").need("LastAccessTime").text = kdbx::filetime_to_time(t);
        set_history(n, versions, history_max(meta));
    }
    e.id = uuid_hex(at.node());
    if (Result r = write(); !r.ok()) {
        // the change isn't kept here either, so trying again writes it again
        m_db = std::move(was);
        return r;
    }
    rebuild();
    // as saved: its times, its earlier passwords
    if (const Entry* now = find(e.id)) {
        e.wipe();
        e = *now;
    }
    return {};
}

Result Vault::remove(const std::string& id) {
    if (Result r = refresh(); !r.ok()) return r;
    kdbx::Database was = m_db;
    Node& meta = m_db.meta();
    std::string now = kdbx::now_time();
    EntryAt at;
    if (!find_entry(m_db.root_group(), id, at)) return {};
    std::string binText = meta.child_text("RecycleBinUUID");
    uint8_t u[16];
    std::string binId = kdbx::uuid_bytes(binText, u) ? crypto::hex(u, 16) : "";
    std::string enabled = meta.child_text("RecycleBinEnabled");
    bool recycles = enabled.empty() || kdbx::is_true(enabled);
    Node* bin = is_zero_uuid(binId) ? nullptr : find_group(m_db.root_group(), binId);
    EntryAt inBin;
    bool alreadyThere = bin && find_entry(*bin, id, inBin);
    if (recycles && !alreadyThere) {
        Node moving = std::move(at.node());
        at.parent->children.erase(at.parent->children.begin() + (ptrdiff_t)at.index);
        moving.need("Times").need("LocationChanged").text = now;
        Node& root = m_db.root_group();
        bin = is_zero_uuid(binId) ? nullptr : find_group(root, binId);
        if (!bin) {
            Node g;
            g.name = "Group";
            std::string uuid = kdbx::new_uuid();
            g.add("UUID", uuid);
            g.add("Name", "Recycle Bin");
            g.add("Notes");
            g.add("IconID", "43");
            add_times(g, now);
            g.add("IsExpanded", "False");
            g.add("DefaultAutoTypeSequence");
            g.add("EnableAutoType", "false");
            g.add("EnableSearching", "false");
            g.add("LastTopVisibleEntry", std::string(22, 'A') + "==");
            root.children.push_back(std::move(g));
            meta.need("RecycleBinUUID").text = uuid;
            meta.need("RecycleBinChanged").text = now;
            uint8_t b[16];
            kdbx::uuid_bytes(uuid, b);
            bin = find_group(root, crypto::hex(b, 16));
        }
        bin->children.push_back(std::move(moving));
    } else {
        std::string uuid = at.node().child_text("UUID");
        at.parent->children.erase(at.parent->children.begin() + (ptrdiff_t)at.index);
        Node d;
        d.name = "DeletedObject";
        d.add("UUID", uuid);
        d.add("DeletionTime", now);
        m_db.xml.need("Root").need("DeletedObjects").children.push_back(std::move(d));
    }
    if (Result r = write(); !r.ok()) {
        m_db = std::move(was);
        return r;
    }
    rebuild();
    return {};
}

// ------------------------------------------------------------------ where
static std::wstring setting_file() {
    std::wstring ini = sync_settings_file();
    size_t slash = ini.find_last_of(L"\\/");
    if (ini.empty() || slash == std::wstring::npos) return {};
    return ini.substr(0, slash) + L"\\Passwords.ini";
}

std::wstring vault_file_setting() {
    std::wstring f = setting_file();
    Bytes b;
    if (f.empty() || !read_file(f, b)) return {};
    std::string s(b.begin(), b.end());
    size_t at = s.find("\nfile=");
    if (at == std::string::npos) return {};
    at += 6;
    size_t end = s.find_first_of("\r\n", at);
    return w16(s.substr(at, end == std::string::npos ? std::string::npos : end - at));
}

bool set_vault_file_setting(const std::wstring& path) {
    std::wstring f = setting_file();
    if (f.empty()) return false;
    std::string s = "[passwords]\nfile=" + u8(path) + "\n";
    return write_file(f, Bytes(s.begin(), s.end()));
}

} // namespace pw
