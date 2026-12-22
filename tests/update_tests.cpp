// New versions (src/update.cpp): version numbers, GitHub's release answer, checksums, which
// hosts a download may come from, and the swap of the exe. The whole way, against a server
// and the real window: tools/update_test.py
#include "update.h"
#include "crypto.h"
#include "sync_tests_common.h"

using update::Version;

static bool ver(const char* s, Version want) {
    Version v;
    return update::parse_version(s, v) && v == want;
}
static bool bad(const char* s) { Version v; return !update::parse_version(s, v); }

static void versions() {
    CHECK(ver("v2026.10.10.57", { 2026, 10, 10, 57 }));
    CHECK(ver("2026.11.3.53", { 2026, 11, 3, 53 }));
    CHECK(ver("1.0.0", { 1, 0, 0, 0 }));
    for (const char* s : { "", "v", "1.", ".1", "1..2", "1.2.3.4.5", "1.2-ci.3", "9999999999", "v1 ", "latest" }) CHECK(bad(s));
    // numbers, not text: 9 October comes before 10 October
    CHECK((Version{ 2026, 10, 9, 60 } < Version{ 2026, 10, 10, 1 }));
    CHECK((Version{ 2026, 12, 31, 90 } < Version{ 2027, 1, 1, 91 }));
    CHECK((Version{ 2026, 10, 10, 57 } < Version{ 2026, 10, 10, 58 }));
    CHECK(update::version_text({ 2026, 11, 3, 53 }) == L"2026.11.3.53");
}

static std::string release_json(const std::string& digest) {
    return R"({"tag_name":"v2026.11.3.53","html_url":"https://github.com/o/r/releases/tag/v2026.11.3.53",
      "body":"### Columns: one width\n\nSome text\n### not this: a line below ###x\r\n### Passwords \u2013 fixes\r\n\n#### deeper\n**Full changes**: x",
      "assets":[
       {"name":"explorer-plus-2026.11.3.53-win-x64-symbols.zip","size":16298759,"digest":"sha256:)" + std::string(64, 'b') + R"(","browser_download_url":"https://github.com/o/r/s.zip"},
       {"name":"explorer-plus-2026.11.3.53-win-x64.zip","size":1397692,"digest":)" + digest + R"(,"browser_download_url":"https://github.com/o/r/a.zip"},
       {"name":"SHA256SUMS.txt","size":218,"browser_download_url":"https://github.com/o/r/sums"}]})";
}

static void releases() {
    update::Release r;
    std::string hash(64, 'a');
    CHECK(update::parse_release(release_json("\"sha256:" + hash + "\""), r));
    CHECK((r.version == Version{ 2026, 11, 3, 53 }));
    CHECK(r.zip == L"https://github.com/o/r/a.zip");          // (never the symbols)
    CHECK(r.size == 1397692 && r.sha256 == hash);
    CHECK(r.changes.size() == 3 && r.changes[0] == L"Columns: one width" && r.changes[2] == L"Passwords \x2013 fixes");
    // no digest, or one that isn't a SHA-256: the sums file's
    for (const char* d : { "null", "\"\"", "\"md5:abc\"", "\"sha256:xyz\"" }) {
        CHECK(update::parse_release(release_json(d), r));
        CHECK(r.sha256.empty() && r.sums == L"https://github.com/o/r/sums");
    }
    CHECK(!update::parse_release("", r));
    CHECK(!update::parse_release("[]", r));
    CHECK(!update::parse_release(R"({"tag_name":"nightly","assets":[]})", r));
    CHECK(!update::parse_release(R"({"tag_name":"v1.2.3","assets":[]})", r));                 // nothing to download

    std::string other(64, 'c'), sums = other + "  a-symbols.zip\n" + hash + "  a.zip\n";
    CHECK(update::sum_for(sums, "a.zip") == hash);
    CHECK(update::sum_for(sums, "b.zip").empty());
    CHECK(update::sum_for(std::string(64, 'A') + "  a.zip\r\n", "a.zip") == hash);
    CHECK(update::sum_for(std::string(64, 'x') + "  a.zip\n", "a.zip").empty());
}

static void hosts() {
    update::Source s = update::source_for(L"o/r");
    CHECK(s.api == L"https://api.github.com/repos/o/r" && s.test.empty());
    CHECK(update::url_allowed(s, L"https://github.com/o/r/releases/download/v1/a.zip"));
    CHECK(update::url_allowed(s, L"https://api.github.com/repos/o/r/releases/latest"));
    CHECK(update::url_allowed(s, L"https://release-assets.githubusercontent.com/x?sig=1"));
    for (const wchar_t* u : { L"http://github.com/a", L"https://github.com.evil.example/a", L"https://evil.example/github.com/a",
                              L"https://github.com@evil.example/a", L"https://evilgithubusercontent.com/a", L"https://github.com",
                              L"https://evil.example\\.githubusercontent.com/a", L"https://evil.example?.githubusercontent.com/a",
                              L"https://u@x.githubusercontent.com/a", L"http://127.0.0.1:80/a", L"file:///c:/a", L"" })
        CHECK(!update::url_allowed(s, u));
    // the tests' server: on this PC only
    SetEnvironmentVariableW(L"EXPLORERPLUS_UPDATE_URL", L"http://evil.example");
    CHECK(update::source_for(L"o/r").test.empty());
    SetEnvironmentVariableW(L"EXPLORERPLUS_UPDATE_URL", L"http://127.0.0.1:80@evil.example");
    CHECK(update::source_for(L"o/r").test.empty());
    SetEnvironmentVariableW(L"EXPLORERPLUS_UPDATE_URL", L"http://127.0.0.1:81");
    s = update::source_for(L"o/r");
    CHECK(update::url_allowed(s, L"http://127.0.0.1:81/a") && !update::url_allowed(s, L"http://127.0.0.1:8181/a"));
    SetEnvironmentVariableW(L"EXPLORERPLUS_UPDATE_URL", nullptr);
}

static void put(const std::wstring& p, const char* s) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD w = 0;
    WriteFile(h, s, (DWORD)strlen(s), &w, nullptr);
    CloseHandle(h);
}
static std::string read(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "(none)";
    char b[64];
    DWORD n = 0;
    ReadFile(h, b, sizeof(b), &n, nullptr);
    CloseHandle(h);
    return std::string(b, n);
}

static void swap() {
    std::wstring stage = update::new_stage_dir(), dir = update::new_stage_dir(), error;
    CreateDirectoryW(stage.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring exe = dir + L"\\my explorer.exe", msix = dir + L"\\explorer-plus-passkeys.msix";      // (renamed by the user)
    std::wstring readme = dir + L"\\README.md";
    put(stage + L"\\explorer-plus.exe", "new");
    put(stage + L"\\README.md", "ours");
    put(exe, "old");
    put(readme, "the user's");
    CHECK(update::install(stage, exe, error));
    CHECK(read(exe) == "new" && read(exe + L".before-update0") == "old");
    CHECK(read(readme) == "the user's");              // (the exe's folder may be anything: only our own files)
    CHECK(read(msix) == "(none)" && read(exe + L".update-new") == "(none)");

    // the last update's exe still runs (held open, not deletable): the next name
    HANDLE runs = CreateFileW((exe + L".before-update0").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    put(stage + L"\\explorer-plus.exe", "newer");
    put(stage + L"\\explorer-plus-passkeys.msix", "package");
    CHECK(update::install(stage, exe, error));
    CHECK(read(exe) == "newer" && read(exe + L".before-update1") == "new" && read(msix) == "package");
    CloseHandle(runs);

    // the exe can't be moved: the package that already was goes back too
    put(stage + L"\\explorer-plus.exe", "newest");
    put(stage + L"\\explorer-plus-passkeys.msix", "package 2");
    HANDLE held = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(!update::install(stage, exe, error) && !error.empty());
    CloseHandle(held);
    CHECK(read(exe) == "newer" && read(msix) == "package");
    CHECK(read(exe + L".update-new") == "(none)" && read(msix + L".update-new") == "(none)");

    update::remove_replaced(exe);
    CHECK(read(exe) == "newer" && read(exe + L".before-update0") == "(none)" && read(exe + L".before-update1") == "(none)");
    for (auto& f : { exe, msix, readme }) DeleteFileW(f.c_str());
    CHECK(RemoveDirectoryW(dir.c_str()));             // (nothing left behind)
    update::remove_stage(stage);
    CHECK(GetFileAttributesW(stage.c_str()) == INVALID_FILE_ATTRIBUTES);
}

void run_update_tests() {
    versions();
    releases();
    hosts();
    swap();
}
