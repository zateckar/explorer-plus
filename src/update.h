#pragma once
#include "sync_backend.h"
#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// New versions, from the GitHub releases of the repository this was built from (CMake's
// EXPLORERPLUS_UPDATE_REPO, by default the git remote "origin"). No UI here (update_ui.h).
//
// The exe is a single file the user put somewhere: an update downloads the release's zip,
// checks its SHA-256 against the one GitHub publishes, unpacks it in a temporary folder and
// swaps the exe. A running exe can't be overwritten, but it can be renamed: the old one steps
// aside (".before-update0") and goes at a later start, once nothing runs it any more.
namespace update {

using Version = std::array<uint32_t, 4>;
bool parse_version(std::string_view s, Version& out);        // "v2026.10.10.57", "2026.10.10.57", "1.0.0"
std::wstring version_text(const Version& v);

struct Release {
    Version version{};
    std::wstring page;                      // the release's page, for the browser
    std::wstring zip;                       // the download
    uint64_t size = 0;                      // 0: not known
    std::string sha256;                     // lowercase hex; "": in `sums`
    std::wstring sums;                      // SHA256SUMS.txt
    std::vector<std::wstring> changes;      // the notes' headings: a commit each
};

// where releases come from; tests: a server on this PC
struct Source {
    std::wstring api, web;                  // ".../repos/owner/name", "https://github.com/owner/name"
    std::wstring test;                      // "http://127.0.0.1:port": allowed besides GitHub
};
Source source_for(const std::wstring& repo);                 // "owner/name" (EXPLORERPLUS_UPDATE_URL: tests)

bool parse_release(const std::string& json, Release& out);   // GitHub's "latest release" answer
std::string sum_for(const std::string& sums, const std::string& file);   // SHA256SUMS.txt's line for a file; "" none
bool url_allowed(const Source& s, const std::wstring& url);  // GitHub's own hosts, https

// the newest release (blocks: a worker's)
bool latest(const Source& s, Release& out, std::wstring& error);
// downloads, checks and unpacks it into `stage` (a new folder, made here; the caller removes it)
bool fetch(const Source& s, Release r, const std::wstring& stage, sync::Progress& prog, std::wstring& error);
// the unpacked files over the installed ones: all of them, or none
bool install(const std::wstring& stage, const std::wstring& exe, std::wstring& error);

std::wstring new_stage_dir();                                // a name in the temporary folder
void remove_stage(const std::wstring& stage);
void remove_replaced(const std::wstring& exe);               // what earlier updates renamed (those not running)
bool file_version(const std::wstring& file, Version& out);   // an exe's version resource

} // namespace update
