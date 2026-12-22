#include "update.h"
#include "crypto.h"
#include "http.h"
#include "json.h"
#include "proc.h"
#include <algorithm>

namespace update {

static const wchar_t kExe[] = L"explorer-plus.exe";
static const wchar_t kPackage[] = L"explorer-plus-passkeys.msix";      // (pw_passkey.h: kSignedPackage; signed releases only)
static const wchar_t kAside[] = L".before-update";                    // + a digit
static constexpr uint64_t kMaxZip = 256ull << 20;

static bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// ------------------------------------------------------------------ versions
bool parse_version(std::string_view s, Version& out) {
    out = {};
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.remove_prefix(1);
    size_t part = 0, digits = 0;
    uint64_t n = 0;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            n = n * 10 + (uint64_t)(c - '0');
            if (++digits > 9) return false;
        } else if (c == '.' && digits && part < 3) {
            out[part++] = (uint32_t)n;
            n = 0;
            digits = 0;
        } else return false;
    }
    if (!digits) return false;
    out[part] = (uint32_t)n;
    return true;
}

std::wstring version_text(const Version& v) {
    std::wstring s = std::to_wstring(v[0]);
    for (int i = 1; i < 4; ++i) s += L"." + std::to_wstring(v[i]);
    return s;
}

bool file_version(const std::wstring& file, Version& out) {
    DWORD ignored = 0, n = GetFileVersionInfoSizeW(file.c_str(), &ignored);
    if (!n) return false;
    std::vector<BYTE> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(file.c_str(), 0, n, buf.data()) || !VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) || len < sizeof(*fi)) return false;
    out = { HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS) };
    return true;
}

// ------------------------------------------------------------------ the release
Source source_for(const std::wstring& repo) {
    wchar_t test[4], url[128];
    if (GetEnvironmentVariableW(L"EXPLORERPLUS_TEST", test, 4) == 1 && test[0] == L'1') {
        DWORD n = GetEnvironmentVariableW(L"EXPLORERPLUS_UPDATE_URL", url, 128);
        // (this PC only: never a way to get an exe from elsewhere)
        if (n && n < 128 && wcsncmp(url, L"http://127.0.0.1:", 17) == 0 && !wcschr(url + 17, L'@'))
            return { std::wstring(url) + L"/api", std::wstring(url) + L"/web", std::wstring(url) };
    }
    return { L"https://api.github.com/repos/" + repo, L"https://github.com/" + repo, {} };
}

bool url_allowed(const Source& s, const std::wstring& url) {
    if (!s.test.empty() && url.compare(0, s.test.size() + 1, s.test + L"/") == 0) return true;
    if (url.compare(0, 8, L"https://") != 0) return false;
    size_t e = url.find_first_of(L"/?#\\", 8);
    if (e == std::wstring::npos || url[e] != L'/') return false;
    std::wstring host = url.substr(8, e - 8);
    static const std::wstring kFiles = L".githubusercontent.com";       // (where a download is redirected to)
    return host == L"github.com" || host == L"api.github.com" ||
           (host.size() > kFiles.size() && host.compare(host.size() - kFiles.size(), std::wstring::npos, kFiles) == 0 &&
            host.find_first_of(L"@:") == std::wstring::npos);
}

static bool is_sha256(const std::string& s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}
static std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

bool parse_release(const std::string& text, Release& out) {
    out = {};
    json::Value j;
    if (!json::parse(text, j) || !parse_version(j["tag_name"].str(), out.version)) return false;
    out.page = sync::from_utf8(j["html_url"].str());
    const json::Value& assets = j["assets"];
    static const std::string kStart = "explorer-plus-", kEnd = "-win-x64.zip";
    for (size_t i = 0; i < assets.size(); ++i) {
        const std::string& name = assets[i]["name"].str();
        std::wstring url = sync::from_utf8(assets[i]["browser_download_url"].str());
        if (name == "SHA256SUMS.txt") out.sums = url;
        if (name.size() <= kStart.size() + kEnd.size() || name.compare(0, kStart.size(), kStart) != 0 ||
            name.compare(name.size() - kEnd.size(), std::string::npos, kEnd) != 0) continue;      // (not "...-win-x64-symbols.zip")
        out.zip = url;
        out.size = assets[i]["size"].u64();
        std::string d = lower(assets[i]["digest"].str());
        if (d.compare(0, 7, "sha256:") == 0 && is_sha256(d.substr(7))) out.sha256 = d.substr(7);
    }
    const std::string& notes = j["body"].str();
    for (size_t i = 0; i < notes.size();) {
        size_t e = std::min(notes.find('\n', i), notes.size());
        std::string line = notes.substr(i, e - i);
        i = e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() > 4 && line.compare(0, 4, "### ") == 0) out.changes.push_back(sync::from_utf8(line.substr(4)));
    }
    return !out.zip.empty() && (!out.sha256.empty() || !out.sums.empty());
}

std::string sum_for(const std::string& sums, const std::string& file) {
    for (size_t i = 0; i < sums.size();) {
        size_t e = std::min(sums.find('\n', i), sums.size());
        std::string line = sums.substr(i, e - i);
        i = e + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 66 && line[64] == ' ' && line.substr(66) == file) {
            std::string h = lower(line.substr(0, 64));
            return is_sha256(h) ? h : std::string();
        }
    }
    return {};
}

// a GET that follows redirects, among GitHub's own hosts only
static http::Response get(const Source& s, std::wstring url, sync::ByteSink* sink, sync::Progress* prog, bool follow = true) {
    http::Response r;
    for (int hop = 0; hop < 6; ++hop) {
        r = {};
        if (!url_allowed(s, url)) { r.error = ERROR_ACCESS_DENIED; return r; }
        http::Request q;
        q.url = url;
        q.sink = sink;
        q.progress = prog;
        q.timeoutMs = 30000;
        if (url.compare(0, s.api.size(), s.api) == 0) q.headers = { { "Accept", "application/vnd.github+json" }, { "X-GitHub-Api-Version", "2022-11-28" } };
        r = http::send(q);
        if (!follow || r.status < 300 || r.status > 399) return r;
        std::wstring to = sync::from_utf8(r.header("Location"));
        if (to.empty()) return r;
        url = to;
    }
    return r;
}

static std::wstring why(const http::Response& r) {
    if (r.error == ERROR_CANCELLED) return L"Cancelled.";
    if (!r.status) return L"GitHub couldn't be reached (error " + std::to_wstring(r.error) + L"). Check the internet connection and try again.";
    if (r.status == 407) return L"The network's proxy server asks for a sign-in, so GitHub couldn't be reached.";
    if (r.status == 404) return L"There is no release to download on GitHub.";
    return L"GitHub answered with error " + std::to_wstring(r.status) + L". Try again later.";
}

bool latest(const Source& s, Release& out, std::wstring& error) {
    http::Response r = get(s, s.api + L"/releases/latest", nullptr, nullptr);
    if (r.status == 200) {
        if (parse_release(r.body, out)) return true;
        error = L"The newest release on GitHub has no download for this PC.";
        return false;
    }
    if (r.status != 403 && r.status != 429) { error = why(r); return false; }
    // GitHub's API takes 60 requests an hour from one address, which a company's proxy shares:
    // the "latest" page has no such limit, and its redirect names the release
    r = get(s, s.web + L"/releases/latest", nullptr, nullptr, false);
    std::string to = r.header("Location");
    size_t slash = to.find_last_of('/');
    std::string tag = slash == std::string::npos ? std::string() : to.substr(slash + 1);
    out = {};
    if (r.status < 300 || r.status > 399 || !parse_version(tag, out.version)) { error = why(r); return false; }
    std::wstring base = s.web + L"/releases/download/" + sync::from_utf8(tag) + L"/";
    out.page = s.web + L"/releases/tag/" + sync::from_utf8(tag);
    out.zip = base + L"explorer-plus-" + version_text(out.version) + L"-win-x64.zip";
    out.sums = base + L"SHA256SUMS.txt";
    return true;
}

// ------------------------------------------------------------------ download
namespace {
struct HashingFile : sync::ByteSink {
    HANDLE h;
    crypto::Sha256 sha;
    uint64_t n = 0;
    explicit HashingFile(HANDLE f) : h(f) {}
    bool write(const void* buf, size_t len) override {
        n += len;
        if (n > kMaxZip) return false;
        sha.update(buf, len);
        for (const char* p = (const char*)buf; len;) {
            DWORD w = 0;
            if (!WriteFile(h, p, (DWORD)len, &w, nullptr) || !w) return false;
            p += w;
            len -= w;
        }
        return true;
    }
};
}

bool fetch(const Source& s, Release r, const std::wstring& stage, sync::Progress& prog, std::wstring& error) {
    if (r.sha256.empty()) {
        http::Response sums = get(s, r.sums, nullptr, &prog);
        if (sums.status != 200) { error = why(sums); return false; }
        r.sha256 = sum_for(sums.body, sync::to_utf8(r.zip.substr(r.zip.find_last_of(L'/') + 1)));
        if (r.sha256.empty()) { error = L"The release has no checksum for its download, so it wasn't installed."; return false; }
    }
    if (!CreateDirectoryW(stage.c_str(), nullptr)) { error = L"The temporary folder couldn't be made:\n" + stage; return false; }
    std::wstring zip = stage + L"\\update.zip";
    HANDLE h = CreateFileW(zip.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = L"The download couldn't be written:\n" + zip; return false; }
    HashingFile file(h);
    http::Response d = get(s, r.zip, &file, &prog);
    CloseHandle(h);
    if (d.sinkStopped) { error = L"The download couldn't be written:\n" + zip; return false; }
    if (d.status != 200) { error = why(d); return false; }
    if (crypto::hex(file.sha.final()) != r.sha256) {
        error = L"The download doesn't match the checksum GitHub publishes for it, so it wasn't installed. Try again.";
        return false;
    }
    // Windows' own tar reads zips (Windows 10 1803 on); names relative to the folder, so no
    // path of the user's goes through its command line
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    proc::Options o;
    o.cwd = stage;
    o.timeoutMs = 60000;
    o.cancelled = [&] { return prog.cancelled(); };
    proc::Result x = proc::run(std::wstring(sys) + L"\\tar.exe", { L"-xf", L"update.zip" }, o);
    Version v{};
    if (x.cancelled) { error = L"Cancelled."; return false; }
    if (!x.ok() || !file_version(stage + L"\\" + kExe, v)) { error = L"The download couldn't be unpacked."; return false; }
    if (v != r.version) { error = L"The download holds another version (" + version_text(v) + L") than the release says, so it wasn't installed."; return false; }
    return true;
}

// ------------------------------------------------------------------ install
// (a virus scanner or the search index may hold a file just written for a moment)
static bool move_file(const std::wstring& from, const std::wstring& to) {
    for (int i = 0;; ++i) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
        DWORD e = GetLastError();
        if ((e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED) || i == 9) { SetLastError(e); return false; }
        Sleep(200);
    }
}

bool install(const std::wstring& stage, const std::wstring& exe, std::wstring& error) {
    struct One { std::wstring from, to, fresh, aside; bool moved = false, placed = false; };
    std::wstring dir = exe.substr(0, exe.find_last_of(L'\\') + 1);
    std::vector<One> files;
    if (exists(stage + L"\\" + kPackage)) files.push_back({ stage + L"\\" + kPackage, dir + kPackage, {}, {} });
    files.push_back({ stage + L"\\" + kExe, exe, {}, {} });                // (last: the one that counts)

    DWORD err = 0;
    auto undo = [&] {
        for (auto f = files.rbegin(); f != files.rend(); ++f) {
            if (f->placed) DeleteFileW(f->to.c_str());
            if (f->moved) move_file(f->aside, f->to);
            if (!f->fresh.empty()) DeleteFileW(f->fresh.c_str());
        }
        error = err == ERROR_ACCESS_DENIED
            ? L"Explorer Plus can't change the files in its folder:\n" + dir + L"\n\nDownload the new version from its release page and put it there yourself."
            : L"The new version couldn't be put in place (error " + std::to_wstring(err) + L"). Nothing was changed.";
        return false;
    };
    // copied beside the old ones first (the slow part, and the one that can run out of space),
    // so that the swap itself is renames on one drive
    for (One& f : files) {
        std::wstring fresh = f.to + L".update-new";
        DeleteFileW(fresh.c_str());
        if (!CopyFileW(f.from.c_str(), fresh.c_str(), TRUE)) { err = GetLastError(); f.fresh = fresh; return undo(); }
        f.fresh = fresh;
    }
    for (One& f : files) {
        if (exists(f.to)) {
            for (int i = 0; i < 10 && f.aside.empty(); ++i) {
                std::wstring a = f.to + kAside + std::to_wstring(i);
                if (DeleteFileW(a.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) f.aside = a;    // (one still running stays)
            }
            if (f.aside.empty()) { err = ERROR_ALREADY_EXISTS; return undo(); }
            if (!move_file(f.to, f.aside)) { err = GetLastError(); return undo(); }
            f.moved = true;
        }
        if (!move_file(f.fresh, f.to)) { err = GetLastError(); return undo(); }
        f.fresh.clear();
        f.placed = true;
    }
    return true;
}

void remove_replaced(const std::wstring& exe) {
    std::wstring dir = exe.substr(0, exe.find_last_of(L'\\') + 1);
    for (const std::wstring& f : { exe, dir + kPackage })
        for (int i = 0; i < 10; ++i) DeleteFileW((f + kAside + std::to_wstring(i)).c_str());
}

std::wstring new_stage_dir() {
    wchar_t tmp[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
    uint8_t id[8];
    crypto::random(id, sizeof(id));
    return std::wstring(tmp, n) + L"explorer-plus-update-" + sync::from_utf8(crypto::hex(id, sizeof(id)));
}

void remove_stage(const std::wstring& stage) {
    // (the files of a release, by name: nothing recursive)
    for (const wchar_t* f : { L"update.zip", kExe, kPackage, L"README.md", L"LICENSE" }) DeleteFileW((stage + L"\\" + f).c_str());
    RemoveDirectoryW(stage.c_str());
}

} // namespace update
