#include "pw_vault.h"
#include "credstore.h"
#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstring>
#include <map>

namespace pw {

using sync::Result;
using sync::Status;

namespace {

std::string u8(const std::wstring& w) { return sync::to_utf8(w); }
std::wstring w16(const std::string& s) { return sync::from_utf8(s); }

void put16(Bytes& b, uint16_t v) { b.push_back((uint8_t)v); b.push_back((uint8_t)(v >> 8)); }
void put32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
void put64(Bytes& b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back((uint8_t)(v >> (8 * i))); }
uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
uint64_t get64(const uint8_t* p) { return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32); }

bool read_file(const std::wstring& path, Bytes& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart <= 4 * 1024 * 1024;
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

std::vector<std::wstring> list_files(const std::wstring& folder, const wchar_t* pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((folder + L"\\" + pattern).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(fd.cFileName);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    std::sort(out.begin(), out.end());
    return out;
}

void key_id(const crypto::Key& k, uint8_t id[8]) {
    crypto::Key d = crypto::kdf(k, "ep password key id");
    memcpy(id, d.data(), 8);
}

// the key file: the key set sealed under one user master key of the sync ring
//   EPW1
//   id=<vault id, 32 hex>
//   umk=<umk_id>
//   keys=<base64 SEAL(KDF(UMK, "ep passwords"), "ep passwords <id> <umk>", payload)>
// payload = "EPWK" | written (u64 FILETIME) | current (u32) | n (u32) | n x key (32)
struct KeyFile {
    std::string id, umk;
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
            if (first) { if (line != "EPW1") return false; first = false; continue; }
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "id") id = v;
            else if (k == "umk") umk = v;
            else if (k == "keys" && !crypto::unbase64(v, sealed)) return false;
        }
        return !first && id.size() == 32 && !umk.empty() && !sealed.empty();
    }
    std::string ad() const { return "ep passwords " + id + " " + umk; }
};

struct KeySet {
    uint64_t written = 0;
    uint32_t current = 0;
    std::vector<crypto::Key> keys;
    Bytes serialize() const {
        Bytes b{ 'E', 'P', 'W', 'K' };
        put64(b, written);
        put32(b, current);
        put32(b, (uint32_t)keys.size());
        for (auto& k : keys) b.insert(b.end(), k.data(), k.data() + 32);
        return b;
    }
    bool parse(const Bytes& b) {
        if (b.size() < 20 || memcmp(b.data(), "EPWK", 4) != 0) return false;
        written = get64(b.data() + 4);
        current = get32(b.data() + 12);
        uint32_t n = get32(b.data() + 16);
        if (n == 0 || n > 1000 || b.size() != 20 + (size_t)n * 32 || current >= n) return false;
        keys.resize(n);
        for (uint32_t i = 0; i < n; ++i) memcpy(keys[i].data(), b.data() + 20 + i * 32, 32);
        return true;
    }
};

// entry fields (tag, then the value: UTF-8 text, raw bytes or a u64)
enum Tag : uint16_t {
    T_ID = 1, T_TITLE, T_USER, T_PASSWORD, T_URLS, T_NOTES, T_TOTP, T_HISTORY, T_CREATED, T_MODIFIED,
    T_RPID = 20, T_RPNAME, T_USERNAME, T_USERDISPLAY, T_CREDID, T_USERHANDLE, T_KEY,
};

std::wstring date_text(uint64_t ft) {
    FILETIME f{ (DWORD)ft, (DWORD)(ft >> 32) };
    SYSTEMTIME st{};
    FileTimeToSystemTime(&f, &st);
    wchar_t b[32];
    swprintf(b, 32, L"%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return b;
}

// a password that was in use until `until` goes to the top of the history (unless it's there)
void push_history(Entry& e, const std::wstring& oldPassword, uint64_t until) {
    if (oldPassword.empty() || oldPassword == e.password) return;
    std::vector<std::wstring> lines;
    size_t at = 0;
    while (at < e.history.size()) {
        size_t nl = e.history.find(L'\n', at);
        lines.push_back(e.history.substr(at, nl == std::wstring::npos ? std::wstring::npos : nl - at));
        at = nl == std::wstring::npos ? e.history.size() : nl + 1;
    }
    for (auto& l : lines) {
        size_t tab = l.find(L'\t');
        if (tab != std::wstring::npos && l.substr(tab + 1) == oldPassword) return;
    }
    lines.insert(lines.begin(), date_text(until) + L"\t" + oldPassword);
    if (lines.size() > 20) lines.resize(20);
    e.history.clear();
    for (size_t i = 0; i < lines.size(); ++i) e.history += (i ? L"\n" : L"") + lines[i];
}

} // namespace

// ------------------------------------------------------------------ entries
uint64_t now_filetime() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

std::string new_entry_id() {
    uint8_t b[16];
    crypto::random(b, 16);
    return crypto::hex(b, 16);
}

std::wstring entry_file_name(const std::string& id) { return w16(id) + L".epw"; }

Bytes Entry::serialize() const {
    Bytes b{ 'E', 'P', 'E', '1' };
    auto field = [&](uint16_t tag, const void* p, size_t n) {
        if (!n) return;
        put16(b, tag);
        put32(b, (uint32_t)n);
        b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n);
    };
    auto text = [&](uint16_t tag, const std::wstring& w) { std::string s = u8(w); field(tag, s.data(), s.size()); crypto::wipe(s.data(), s.size()); };
    auto num = [&](uint16_t tag, uint64_t v) { Bytes n; put64(n, v); field(tag, n.data(), 8); };
    field(T_ID, id.data(), id.size());
    text(T_TITLE, title);
    text(T_USER, username);
    text(T_PASSWORD, password);
    text(T_URLS, urls);
    text(T_NOTES, notes);
    text(T_TOTP, totp);
    text(T_HISTORY, history);
    num(T_CREATED, created);
    num(T_MODIFIED, modified);
    text(T_RPID, rpId);
    text(T_RPNAME, rpName);
    text(T_USERNAME, userName);
    text(T_USERDISPLAY, userDisplayName);
    field(T_CREDID, credId.data(), credId.size());
    field(T_USERHANDLE, userHandle.data(), userHandle.size());
    field(T_KEY, key.data(), key.size());
    for (auto& u : unknown) field(u.first, u.second.data(), u.second.size());
    return b;
}

bool Entry::parse(const Bytes& b) {
    *this = Entry{};
    if (b.size() < 4 || memcmp(b.data(), "EPE1", 4) != 0) return false;
    size_t p = 4;
    while (p < b.size()) {
        if (p + 6 > b.size()) return false;
        uint16_t tag = (uint16_t)(b[p] | (b[p + 1] << 8));
        uint32_t n = get32(b.data() + p + 2);
        p += 6;
        if (n > b.size() - p) return false;
        const uint8_t* v = b.data() + p;
        std::string s((const char*)v, n);
        auto text = [&]() { return w16(s); };
        switch (tag) {
            case T_ID: id = s; break;
            case T_TITLE: title = text(); break;
            case T_USER: username = text(); break;
            case T_PASSWORD: password = text(); break;
            case T_URLS: urls = text(); break;
            case T_NOTES: notes = text(); break;
            case T_TOTP: totp = text(); break;
            case T_HISTORY: history = text(); break;
            case T_CREATED: if (n == 8) created = get64(v); break;
            case T_MODIFIED: if (n == 8) modified = get64(v); break;
            case T_RPID: rpId = text(); break;
            case T_RPNAME: rpName = text(); break;
            case T_USERNAME: userName = text(); break;
            case T_USERDISPLAY: userDisplayName = text(); break;
            case T_CREDID: credId.assign(v, v + n); break;
            case T_USERHANDLE: userHandle.assign(v, v + n); break;
            case T_KEY: key.assign(v, v + n); break;
            default: unknown.push_back({ tag, Bytes(v, v + n) }); break;
        }
        crypto::wipe(s.data(), s.size());
        p += n;
    }
    if (id.size() != 32) return false;
    for (char c : id) if (!isxdigit((unsigned char)c)) return false;
    return true;
}

void Entry::wipe() {
    for (std::wstring* s : { &password, &history, &totp, &notes }) if (!s->empty()) crypto::wipe(s->data(), s->size() * sizeof(wchar_t));
    if (!key.empty()) crypto::wipe(key.data(), key.size());
}

// ------------------------------------------------------------------ the vault
Vault::~Vault() { close(); }

void Vault::close() {
    for (auto& e : m_entries) e.wipe();
    m_entries.clear();
    m_keys.clear();
    m_unreadable.clear();
    m_vaultId.clear();
    m_ks = nullptr;
}

const Vault::VKey* Vault::key_by_id(const uint8_t id[8]) const {
    for (auto& k : m_keys) if (memcmp(k.id, id, 8) == 0) return &k;
    return nullptr;
}

const Entry* Vault::find(const std::string& id) const {
    for (auto& e : m_entries) if (e.id == id) return &e;
    return nullptr;
}

Result Vault::write_keys(const synckeys::Ring& ring) {
    KeySet ks;
    ks.written = now_filetime();
    ks.current = (uint32_t)m_current;
    for (auto& k : m_keys) ks.keys.push_back(k.key);
    KeyFile kf;
    kf.id = m_vaultId;
    kf.umk = synckeys::umk_id(ring.current().umk);
    Bytes payload = ks.serialize();
    crypto::Key wrap = crypto::kdf(ring.current().umk, "ep passwords");
    Bytes sealed = crypto::seal(wrap, kf.ad(), payload.data(), payload.size());
    crypto::wipe(payload.data(), payload.size());
    std::string text = "EPW1\nid=" + kf.id + "\numk=" + kf.umk + "\nkeys=" + crypto::base64(sealed) + "\n";
    if (!write_file(m_folder + L"\\" + kKeyFile, Bytes(text.begin(), text.end())))
        return Result::fail(Status::Fatal, L"The passwords' key file couldn't be written in " + m_folder + L".");
    return {};
}

// "EPW1" | key id (8) | SEAL(KDF(VK, "ep password entry"), "ep password entry <key id hex>", entry)
Result Vault::write_entry(const Entry& e) {
    const VKey& k = m_keys[m_current];
    Bytes plain = e.serialize();
    std::string ad = "ep password entry " + crypto::hex(k.id, 8);
    Bytes sealed = crypto::seal(crypto::kdf(k.key, "ep password entry"), ad, plain.data(), plain.size());
    crypto::wipe(plain.data(), plain.size());
    Bytes file{ 'E', 'P', 'W', '1' };
    file.insert(file.end(), k.id, k.id + 8);
    file.insert(file.end(), sealed.begin(), sealed.end());
    if (!write_file(m_folder + L"\\" + entry_file_name(e.id), file))
        return Result::fail(Status::Fatal, L"\"" + e.title + L"\" couldn't be saved in " + m_folder + L".");
    return {};
}

bool Vault::read_entry(const std::wstring& file, Entry& e) const {
    Bytes b;
    if (!read_file(file, b) || b.size() < 12 || memcmp(b.data(), "EPW1", 4) != 0) return false;
    const VKey* k = key_by_id(b.data() + 4);
    if (!k) return false;
    Bytes sealed(b.begin() + 12, b.end()), plain;
    std::string ad = "ep password entry " + crypto::hex(k->id, 8);
    if (!crypto::open(crypto::kdf(k->key, "ep password entry"), ad, sealed, plain)) return false;
    bool ok = e.parse(plain);
    crypto::wipe(plain.data(), plain.size());
    return ok;
}

Result Vault::open(const std::wstring& folder, synckeys::KeyStore& ks, bool create) {
    close();
    m_folder = folder;
    while (!m_folder.empty() && (m_folder.back() == L'\\' || m_folder.back() == L'/')) m_folder.pop_back();
    synckeys::Ring ring;
    if (!ks.load_ring(ring) || ring.empty())
        return Result::fail(Status::Locked, L"This PC has no sync keys yet. Set up a sync folder first (on a second PC: add the same "
                                            L"storage, which brings your keys).");
    DWORD attr = GetFileAttributesW(m_folder.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (!create) return Result::fail(Status::NotFound, L"The passwords' folder isn't there: " + m_folder);
        if (SHCreateDirectoryExW(nullptr, m_folder.c_str(), nullptr) != ERROR_SUCCESS && GetFileAttributesW(m_folder.c_str()) == INVALID_FILE_ATTRIBUTES)
            return Result::fail(Status::Fatal, L"The folder couldn't be made: " + m_folder);
    } else if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return Result::fail(Status::Rejected, m_folder + L" is a file, not a folder.");
    }

    // every key file there: keys.epk, and the copies a sync conflict left ("keys (conflicted copy ...).epk")
    std::vector<std::wstring> keyFiles = list_files(m_folder, L"keys*.epk");
    bool sealedUnderCurrent = false, sawLocked = false;
    uint64_t newest = 0;
    std::string currentUmk = synckeys::umk_id(ring.current().umk);
    std::vector<std::wstring> merged;
    for (auto& name : keyFiles) {
        Bytes b;
        KeyFile kf;
        if (!read_file(m_folder + L"\\" + name, b) || !kf.parse(b)) continue;
        const synckeys::Ring::Gen* g = ring.find(kf.umk);
        if (!g) { sawLocked = true; continue; }
        if (!m_vaultId.empty() && kf.id != m_vaultId) continue;          // (another vault's: not ours to merge)
        Bytes payload;
        KeySet set;
        if (!crypto::open(crypto::kdf(g->umk, "ep passwords"), kf.ad(), kf.sealed, payload) || !set.parse(payload)) {
            crypto::wipe(payload.data(), payload.size());
            continue;
        }
        crypto::wipe(payload.data(), payload.size());
        m_vaultId = kf.id;
        merged.push_back(name);
        for (uint32_t i = 0; i < set.keys.size(); ++i) {
            VKey k;
            k.key = set.keys[i];
            key_id(k.key, k.id);
            size_t at = m_keys.size();
            if (const VKey* have = key_by_id(k.id)) at = (size_t)(have - m_keys.data());
            else m_keys.push_back(k);
            // the current key: the newest key file's (two PCs that moved to a new key at once)
            if (i == set.current && set.written >= newest) { newest = set.written; m_current = at; }
        }
        if (kf.umk == currentUmk && name == kKeyFile) sealedUnderCurrent = true;
    }
    m_ks = &ks;
    bool fresh = false;
    if (m_keys.empty()) {
        if (sawLocked)
            return Result::fail(Status::Locked, L"These passwords were saved with sync keys this PC doesn't have (yet). Open Sync folders "
                                                L"once, so it gets the newest keys from your other PCs; then try again.");
        if (!list_files(m_folder, L"*.epw").empty())
            return Result::fail(Status::Rejected, L"There are passwords in " + m_folder + L" but their key file (keys.epk) is missing or damaged.");
        if (!create) return Result::fail(Status::NotFound, L"There are no passwords in " + m_folder + L" yet.");
        m_vaultId = new_entry_id();
        VKey k;
        k.key = crypto::random_key();
        key_id(k.key, k.id);
        m_keys.push_back(k);
        m_current = 0;
        fresh = true;
    }
    // sealed under an older generation of the ring (a device was removed, a new sync password):
    // a new key that only the current generation opens, and every entry again under it
    bool rotate = !fresh && !sealedUnderCurrent;
    if (rotate) {
        VKey k;
        k.key = crypto::random_key();
        key_id(k.key, k.id);
        m_keys.push_back(k);
        m_current = m_keys.size() - 1;
    }
    if (fresh || rotate || merged.size() > 1 || (merged.size() == 1 && merged[0] != kKeyFile)) {
        if (Result r = write_keys(ring); !r.ok()) { close(); return r; }
        for (auto& name : merged) if (name != kKeyFile) DeleteFileW((m_folder + L"\\" + name).c_str());
    }
    Result r = reload();
    if (!r.ok()) { close(); return r; }
    if (rotate) {
        // (what couldn't be read stays as it is: maybe a newer key file is still on its way)
        for (auto& e : m_entries) if (Result w = write_entry(e); !w.ok()) return w;
    }
    return {};
}

Result Vault::reload() {
    if (m_keys.empty()) return Result::fail(Status::Locked, L"The passwords aren't open.");
    for (auto& e : m_entries) e.wipe();
    m_entries.clear();
    m_unreadable.clear();
    // by entry: its files (the entry's own, and the copies a sync conflict left)
    std::map<std::string, std::vector<std::pair<std::wstring, Entry>>> byId;
    for (auto& name : list_files(m_folder, L"*.epw")) {
        Entry e;
        if (!read_entry(m_folder + L"\\" + name, e)) { m_unreadable.push_back(name); continue; }
        byId[e.id].push_back({ name, std::move(e) });
    }
    for (auto& [id, files] : byId) {
        // the newest wins (ties: the same order on every PC); the others' passwords go into its history
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
            if (a.second.modified != b.second.modified) return a.second.modified > b.second.modified;
            return a.first < b.first;
        });
        Entry win = files[0].second;
        std::wstring canonical = entry_file_name(id);
        bool rewrite = files[0].first != canonical;
        for (size_t i = 1; i < files.size(); ++i) {
            std::wstring before = win.history;
            push_history(win, files[i].second.password, files[i].second.modified);
            // (their history too, oldest last)
            size_t at = 0;
            const std::wstring& h = files[i].second.history;
            while (at < h.size()) {
                size_t nl = h.find(L'\n', at);
                std::wstring line = h.substr(at, nl == std::wstring::npos ? std::wstring::npos : nl - at);
                at = nl == std::wstring::npos ? h.size() : nl + 1;
                if (win.history.find(line) == std::wstring::npos) win.history += (win.history.empty() ? L"" : L"\n") + line;
            }
            if (win.history != before) rewrite = true;
        }
        if (files.size() > 1 || rewrite) {
            if (rewrite) if (Result r = write_entry(win); !r.ok()) return r;
            for (auto& f : files) if (f.first != canonical) DeleteFileW((m_folder + L"\\" + f.first).c_str());
        }
        for (auto& f : files) f.second.wipe();
        m_entries.push_back(std::move(win));
    }
    std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) {
        int c = CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS,
                                a.title.c_str(), (int)a.title.size(), b.title.c_str(), (int)b.title.size(), nullptr, nullptr, 0);
        return c == CSTR_LESS_THAN || (c == CSTR_EQUAL && a.id < b.id);
    });
    return {};
}

Result Vault::save(Entry& e) {
    if (m_keys.empty()) return Result::fail(Status::Locked, L"The passwords aren't open.");
    uint64_t now = now_filetime();
    Entry* have = nullptr;
    for (auto& x : m_entries) if (x.id == e.id) have = &x;
    if (e.id.empty() || !have) {
        if (e.id.empty()) e.id = new_entry_id();
        if (!e.created) e.created = now;
    } else {
        e.history = have->history;
        push_history(e, have->password, now);
        e.created = have->created;
        e.unknown = have->unknown;
    }
    e.modified = std::max(now, have ? have->modified + 1 : 0);
    if (Result r = write_entry(e); !r.ok()) return r;
    if (have) { have->wipe(); *have = e; }
    else m_entries.push_back(e);
    return {};
}

Result Vault::remove(const std::string& id) {
    std::wstring file = m_folder + L"\\" + entry_file_name(id);
    if (!DeleteFileW(file.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
        return Result::fail(Status::Fatal, L"The entry couldn't be deleted (" + file + L").");
    for (size_t i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].id == id) { m_entries[i].wipe(); m_entries.erase(m_entries.begin() + (long)i); break; }
    return {};
}

// ------------------------------------------------------------------ where
static std::wstring setting_file() {
    std::wstring ini = sync_settings_file();
    size_t slash = ini.find_last_of(L"\\/");
    if (ini.empty() || slash == std::wstring::npos) return {};
    return ini.substr(0, slash) + L"\\Passwords.ini";
}

std::wstring vault_folder_setting() {
    std::wstring f = setting_file();
    Bytes b;
    if (f.empty() || !read_file(f, b)) return {};
    std::string s(b.begin(), b.end());
    size_t at = s.find("folder=");
    if (at == std::string::npos) return {};
    size_t end = s.find_first_of("\r\n", at);
    return w16(s.substr(at + 7, end == std::string::npos ? std::string::npos : end - at - 7));
}

bool set_vault_folder_setting(const std::wstring& folder) {
    std::wstring f = setting_file();
    if (f.empty()) return false;
    std::string s = "[passwords]\nfolder=" + u8(folder) + "\n";
    return write_file(f, Bytes(s.begin(), s.end()));
}

} // namespace pw
