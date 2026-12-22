#include "update_ui.h"
#include "appstate.h"
#include "cmdline.h"
#include "form.h"
#include "layout.h"
#include "navbar.h"
#include "settings.h"
#include "sync_agent.h"
#include "sync_ipc.h"
#include "update.h"
#include "version.h"
#include "workers.h"
#include <ctime>
#include <memory>
#include <thread>

using namespace uiform;

namespace {

const update::Version kThis = { EP_VERSION_MAJOR, EP_VERSION_MINOR, EP_VERSION_PATCH, EP_VERSION_BUILD };
constexpr bool kReleaseBuild = EP_VERSION_BUILD != 0;    // (a local build has no run number: it never asks on its own)

bool s_available = false;
bool s_checking = false;
bool s_restart = false;
std::wstring s_restartFolder;

update::Source source() { return update::source_for(EP_UPDATE_REPO); }

// tests run with a settings file of their own: they ask nobody, except a server of theirs
bool may_check() {
    if (!source().test.empty()) return true;
    return kReleaseBuild && GetEnvironmentVariableW(L"EXPLORERPLUS_SETTINGS", nullptr, 0) == 0;
}

int hours_now() { return (int)(time(nullptr) / 3600); }

void set_available(bool on) {
    if (on == s_available) return;
    s_available = on;
    if (!g_navbar) return;
    navbar_refresh();
    layout_relayout();                  // (the row is a button wider, or narrower)
}

// what a check found, kept: the next starts show it without asking again
void remember(const update::Version& newest) {
    settings_set_pref(L"updateChecked", hours_now());
    settings_set_pref_text(L"updateFound", newest > kThis ? update::version_text(newest) : L"");
    set_available(newest > kThis && settings_pref(L"updateCheck", 1) != 0);
}

} // namespace

void update_start(HWND main) {
    update::Version v;
    s_available = may_check() && settings_pref(L"updateCheck", 1) != 0 &&
                  update::parse_version(sync::to_utf8(settings_pref_text(L"updateFound")), v) && v > kThis;
    SetTimer(main, TIMER_UPDATE, 5000, nullptr);      // (not in the way of the start)
}

void update_on_timer(HWND main) {
    static bool first = true;
    if (first) {
        first = false;
        SetTimer(main, TIMER_UPDATE, 60 * 60 * 1000, nullptr);    // (a window open for days asks too)
        worker_submit([] { update::remove_replaced(module_file()); }, JobKind::Bulk);
    }
    int now = hours_now(), last = settings_pref(L"updateChecked", 0);
    if (s_checking || !may_check() || settings_pref(L"updateCheck", 1) == 0 || (now >= last && now - last < 24)) return;
    s_checking = true;
    worker_submit([] {
        auto* found = new update::Version{};
        update::Release r;
        std::wstring error;
        if (update::latest(source(), r, error)) *found = r.version;
        post_async([](void* p) {
            std::unique_ptr<update::Version> v((update::Version*)p);
            s_checking = false;
            if (*v != update::Version{}) remember(*v);        // (no answer: again in an hour, silently)
        }, found);
    });
}

bool update_available() { return s_available; }
const wchar_t* update_menu_text() { return s_available ? L"Update Explorer Plus..." : L"Chec&k for updates..."; }

// ------------------------------------------------------------------ the window
namespace {

enum { ID_PAGE = 10 };
enum { R_CHECKED = 1, R_PROGRESS, R_INSTALLING, R_DONE, R_FAILED };

// shared with the thread at work: closing the window leaves it to end by itself
struct Job {
    enum { Running, Cancelled, Installing };
    std::atomic<int> state{ Running };
    HWND wnd = nullptr;
    update::Release rel;                // written by the check, before its R_CHECKED
    void tell(int what, const std::wstring& text = {}) {
        auto* m = new Msg{ { "text", sync::to_utf8(text) } };
        if (!PostMessageW(wnd, WM_FORM_REPLY, (WPARAM)what, (LPARAM)m)) delete m;
    }
};

struct DownloadProgress : sync::Progress {
    Job& job;
    uint64_t size;
    int shown = -1;
    DownloadProgress(Job& j, uint64_t n) : job(j), size(n) {}
    void bytes(uint64_t done, uint64_t total) override {
        if (!total) total = size;
        int pct = total ? (int)std::min<uint64_t>(100, done * 100 / total) : 0;
        if (pct == shown) return;
        shown = pct;
        job.tell(R_PROGRESS, L"Downloading... " + std::to_wstring(pct) + L" %");
    }
    bool cancelled() override { return job.state == Job::Cancelled; }
};

// the sync agent is this exe too: the new one takes over
void restart_agent() {
    if (!syncipc::agent_running()) return;
    syncipc::Msg reply;
    syncipc::call(syncipc::request("quit"), reply, 5000);
    for (int i = 0; i < 150 && syncipc::agent_running(); ++i) Sleep(100);
    if (!syncipc::agent_running()) sync_agent_start();      // (one that doesn't end goes on as it is)
}

void run_update(std::shared_ptr<Job> job) {
    std::wstring error, stage = update::new_stage_dir();
    DownloadProgress prog(*job, job->rel.size);
    bool ok = update::fetch(source(), job->rel, stage, prog, error);
    if (ok) {
        int running = Job::Running;     // (from here on it isn't cancelled half-way)
        ok = job->state.compare_exchange_strong(running, Job::Installing);
        if (ok) {
            job->tell(R_INSTALLING);
            ok = update::install(stage, module_file(), error);
        }
    }
    update::remove_stage(stage);
    if (ok) restart_agent();
    job->tell(ok ? R_DONE : R_FAILED, error);
}

std::wstring offer_text(const update::Release& r) {
    std::wstring t = kReleaseBuild ? L"You have " EP_VERSION_WSTRING L"."
                                   : L"You have a build of your own (" EP_VERSION_WSTRING L"), not a release: updating replaces it.";
    if (!r.changes.empty()) {
        t += L"\n\nNew in this version:";
        size_t show = r.changes.size() > 7 ? 6 : r.changes.size();
        for (size_t i = 0; i < show; ++i) {
            const std::wstring& c = r.changes[i];
            t += L"\n\x2022  " + (c.size() > 160 ? c.substr(0, 157) + L"..." : c);
        }
        if (show < r.changes.size()) t += L"\n\x2022  and " + std::to_wstring(r.changes.size() - show) + L" more";
    }
    t += L"\n\nThe new version is downloaded from GitHub";
    if (r.size) t += L" (" + fmt_size(r.size) + L")";
    return t + L" and takes this one's place. The window then opens again with its tabs.";
}

} // namespace

void update_dialog(HWND owner) {
    auto job = std::make_shared<Job>();
    Form f;
    f.icon = IDI_APP;
    f.width = 560;
    f.title = L"Explorer Plus update";
    f.heading = L"Looking for a new version...";
    f.text = L"You have " EP_VERSION_WSTRING L".";
    f.buttons = { { ID_PAGE, L"Release page", true }, { IDOK, L"Update and restart" }, { IDCANCEL, L"Close" } };

    // heading, text and buttons for where it stands; the window's height follows
    auto show = [](Form& f, const std::wstring& heading, const std::wstring& text, bool offer) {
        f.heading = heading;
        f.text = text;
        std::vector<FField> fields;
        if (kReleaseBuild) {
            FField auto_;
            auto_.key = L"auto";
            auto_.kind = F_BOOL;
            auto_.label = L"Look for a new version once a day";
            auto_.value = settings_pref(L"updateCheck", 1) ? L"1" : L"0";
            fields.push_back(auto_);
        }
        ShowWindow(f.button(IDOK), offer ? SW_SHOW : SW_HIDE);
        EnableWindow(f.button(IDOK), offer);
        set_fields(f, fields);
        InvalidateRect(f.wnd, nullptr, TRUE);
        SetFocus(f.button(offer ? IDOK : IDCANCEL));
    };
    auto heading = [](Form& f, const std::wstring& s) {
        f.heading = s;
        InvalidateRect(f.wnd, &f.headRc, TRUE);
    };

    f.onShown = [&](Form& f) {
        job->wnd = f.wnd;
        ShowWindow(f.button(IDOK), SW_HIDE);
        ShowWindow(f.button(ID_PAGE), SW_HIDE);
        std::thread([job] {
            std::wstring error;
            update::latest(source(), job->rel, error);
            job->tell(R_CHECKED, error);
        }).detach();
    };
    f.onChange = [](Form& f, size_t) {
        bool on = f.get(L"auto") == L"1";
        settings_set_pref(L"updateCheck", on);
        update::Version v;
        set_available(on && update::parse_version(sync::to_utf8(settings_pref_text(L"updateFound")), v) && v > kThis);
    };
    f.onReply = [&](Form& f, Msg& m, int what) {
        std::wstring text = sync::from_utf8(syncipc::get(m, "text"));
        switch (what) {
            case R_CHECKED:
                if (!text.empty()) { show(f, L"No answer about new versions", text, false); break; }
                remember(job->rel.version);
                ShowWindow(f.button(ID_PAGE), SW_SHOW);
                if (job->rel.version > kThis) show(f, L"Explorer Plus " + update::version_text(job->rel.version) + L" is available", offer_text(job->rel), true);
                else show(f, L"Explorer Plus is up to date", L"You have " EP_VERSION_WSTRING L", the newest version.", false);
                break;
            case R_PROGRESS: heading(f, text); break;
            case R_INSTALLING:
                EnableWindow(f.button(IDCANCEL), FALSE);
                heading(f, L"Installing...");
                break;
            case R_DONE:
                f.result = IDOK;
                f.done = true;
                break;
            case R_FAILED:
                job->state = Job::Running;
                EnableWindow(f.button(IDCANCEL), TRUE);
                show(f, L"Explorer Plus wasn't updated", text, true);       // (Update again: another try)
                break;
        }
    };
    f.onButton = [&](Form& f, int id) {
        if (id == ID_PAGE) {
            if (update::url_allowed(source(), job->rel.page)) ShellExecuteW(f.wnd, nullptr, job->rel.page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return false;
        }
        if (id == IDOK) {
            if (!IsWindowEnabled(f.button(IDOK))) return false;
            EnableWindow(f.button(IDOK), FALSE);
            SetFocus(f.button(IDCANCEL));
            heading(f, L"Downloading...");
            std::thread(run_update, job).detach();
            return false;
        }
        int running = Job::Running;
        job->state.compare_exchange_strong(running, Job::Cancelled);
        return running != Job::Installing;          // (a moment: the window closes by itself then)
    };
    if (run_form(owner, f) != IDOK) return;
    // the tabs are saved as the window closes; WM_DESTROY then starts the new exe (update_restart)
    s_restart = true;
    s_restartFolder = pidl_fs_path(g_pane->current);
    PostMessageW(g_main, WM_CLOSE, 0, 0);
}

void update_restart(bool ownedTabs) {
    if (!s_restart) return;
    s_restart = false;
    // (a second window never kept its tabs: it comes back at its folder)
    std::wstring exe = module_file(), cmd = quote_command_arg(exe);
    if (!ownedTabs) {
        cmd += L" --new-window";
        if (!s_restartFolder.empty()) cmd += L" " + quote_command_arg(s_restartFolder);
    }
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}
