#include "tabs.h"
#include <algorithm>
#include <numeric>
using std::max;
using std::min;
#include "navigation.h"
#include "navbar.h"
#include "enumerate.h"
#include "settings.h"
#include "theme.h"
#include "chrome.h"
#include "layout.h"
#include "searchbox.h"
#include <unordered_map>
#include <memory>
#include <atomic>
#include <thread>
#include <utility>
#include "workers.h"
#include "acc.h"
#include "kbdrow.h"
#include "perf.h"
#include <cwctype>

// ------------------------------------------------------------------
// model

static std::vector<TabState> s_tabs;
static int s_nextTabId = 1;
static bool s_persist = true;        // this window owns the saved tab set
int g_activeTab = 0;

static void free_nav(PaneNav& n) {
    if (n.current) { CoTaskMemFree(n.current); n.current = nullptr; }
    for (auto p : n.back) CoTaskMemFree(p);
    for (auto p : n.fwd) CoTaskMemFree(p);
    n.back.clear(); n.fwd.clear();
}

static void free_tab(TabState& t) {
    for (auto& n : t.side) free_nav(n);
}

static std::wstring name_of(PCIDLIST_ABSOLUTE p) {
    std::wstring n = pidl_abs_dispname(p);
    if (n.empty()) n = pidl_folder_path(p);
    if (n.empty()) n = L"?";
    return n;
}

static TabState make_tab(PIDLIST_ABSOLUTE adoptCurrent) {
    TabState t;
    t.id = s_nextTabId++;
    t.side[0].current = adoptCurrent ? adoptCurrent : pidl_desktop();
    t.side[0].name = name_of(t.side[0].current);
    return t;
}

static TabState make_tab_named(PIDLIST_ABSOLUTE adoptCurrent, const std::wstring& name) {
    TabState t;
    t.id = s_nextTabId++;
    t.side[0].current = adoptCurrent ? adoptCurrent : pidl_desktop();
    t.side[0].name = name;
    return t;
}

static int index_of_id(int id) {
    for (int i = 0; i < (int)s_tabs.size(); ++i) if (s_tabs[i].id == id) return i;
    return -1;
}

TabState* tabmodel_active() {
    if (s_tabs.empty()) return nullptr;
    if (g_activeTab < 0 || g_activeTab >= (int)s_tabs.size()) g_activeTab = 0;
    return &s_tabs[g_activeTab];
}

void tabmodel_on_navigate(PIDLIST_ABSOLUTE newAbs, bool pushHistory) {
    TabState* t = tabmodel_active();
    if (!t) { CoTaskMemFree(newAbs); return; }
    if (!newAbs) newAbs = pidl_desktop();
    PaneNav& n = t->nav();
    if (n.current) {
        if (pushHistory) n.back.push_back(n.current);       // adopt old
        else CoTaskMemFree(n.current);
    }
    n.current = newAbs;                                     // adopt new
    if (pushHistory) { for (auto p : n.fwd) CoTaskMemFree(p); n.fwd.clear(); }
    // in place onto the folder right behind (a deleted folder's parent): Back skips it
    if (!pushHistory && !n.back.empty() && pidl_equal(n.back.back(), newAbs)) {
        CoTaskMemFree(n.back.back());
        n.back.pop_back();
    }
    n.name = name_of(newAbs);
    if (n.back.size() > 200) { CoTaskMemFree(n.back.front()); n.back.erase(n.back.begin()); }
    tabs_persist_soon();
}

// a pinned tab stays on its folder: no Back / Forward in its first list (the history
// comes back on unpin)
static bool history_fixed(const TabState* t) { return t->pinned && g_pane->index == 0; }
bool tabmodel_can_back() { TabState* t = tabmodel_active(); return t && !history_fixed(t) && !t->nav().back.empty(); }
bool tabmodel_can_forward() { TabState* t = tabmodel_active(); return t && !history_fixed(t) && !t->nav().fwd.empty(); }

bool tabmodel_go_back() {
    TabState* t = tabmodel_active();
    if (!tabmodel_can_back()) return false;
    PaneNav& n = t->nav();
    n.fwd.push_back(n.current);
    n.current = n.back.back();
    n.back.pop_back();
    n.name = name_of(n.current);
    tabs_persist_soon();
    return true;
}
bool tabmodel_go_forward() {
    TabState* t = tabmodel_active();
    if (!tabmodel_can_forward()) return false;
    PaneNav& n = t->nav();
    n.back.push_back(n.current);
    n.current = n.fwd.back();
    n.fwd.pop_back();
    n.name = name_of(n.current);
    tabs_persist_soon();
    return true;
}

// Put the active tab on screen. The tab that was there keeps its navigation pane's state.
static int s_shownId = 0;

static void show_active() {
    TabState* t = tabmodel_active();
    if (!t) return;
    int was = index_of_id(s_shownId);
    bool another = t->id != s_shownId;
    if (another && was >= 0) tree_save_state(s_tabs[was].tree);
    s_shownId = t->id;
    navigation_show_tab(t, another);
}

void tabmodel_switch_to(int idx) {
    if (idx < 0 || idx >= (int)s_tabs.size() || idx == g_activeTab) return;
    g_activeTab = idx;
    show_active();
    tabs_persist_soon();
}

void tabmodel_new_tab() {
    TabState t = make_tab(current_clone());
    t.side[0].view = g_pane->view;
    s_tabs.push_back(std::move(t));
    g_activeTab = (int)s_tabs.size() - 1;
    show_active();
    tabs_persist_soon();
    tabstrip_refresh();
}

// a folder opened from a pinned tab: its own tab, whose Back returns to the pinned folder
void tabmodel_open_in_new_tab(PIDLIST_ABSOLUTE abs) {
    PIDLIST_ABSOLUTE from = tabmodel_active() ? pidl_clone(tabmodel_active()->nav().current) : nullptr;
    TabState t = make_tab(abs);
    if (from) t.side[0].back.push_back(from);
    t.side[0].view = view_for_folder(t.side[0].current);
    s_tabs.push_back(std::move(t));
    g_activeTab = (int)s_tabs.size() - 1;
    show_active();
    tabs_persist_soon();
}

void tabmodel_show_active() { show_active(); }

void tabmodel_all_folders(std::vector<PCIDLIST_ABSOLUTE>& out) {
    for (auto& t : s_tabs)
        for (auto& n : t.side) {
            if (n.current) out.push_back(n.current);
            for (auto p : n.back) out.push_back(p);
            for (auto p : n.fwd) out.push_back(p);
        }
}

bool tabmodel_is_pinned(int idx) {
    return idx >= 0 && idx < (int)s_tabs.size() && s_tabs[idx].pinned;
}

void tabmodel_close_tab(int idx) {
    if (idx < 0) idx = g_activeTab;
    if (idx < 0 || idx >= (int)s_tabs.size()) return;
    if (s_tabs[idx].pinned) return;              // pinned tabs can't be closed (Ctrl+W safe)
    if (s_tabs.size() <= 1) { PostMessageW(g_main, WM_CLOSE, 0, 0); return; }
    bool wasActive = idx == g_activeTab;
    free_tab(s_tabs[idx]);
    s_tabs.erase(s_tabs.begin() + idx);
    if (idx < g_activeTab) --g_activeTab;        // keep the same tab active
    if (g_activeTab >= (int)s_tabs.size()) g_activeTab = (int)s_tabs.size() - 1;
    if (wasActive) show_active();
    tabs_persist_soon();
    tabstrip_refresh();
}

// keep pinned tabs first (stable), keeping the active tab active
static void sort_pinned_first() {
    int activeId = tabmodel_active() ? tabmodel_active()->id : 0;
    std::stable_sort(s_tabs.begin(), s_tabs.end(),
                     [](const TabState& a, const TabState& b) { return a.pinned && !b.pinned; });
    g_activeTab = max(0, index_of_id(activeId));
}

void tabmodel_toggle_pin(int idx) {
    if (idx < 0 || idx >= (int)s_tabs.size()) return;
    s_tabs[idx].pinned = !s_tabs[idx].pinned;
    sort_pinned_first();
    tabstrip_refresh();
    navbar_refresh();                            // Back / Forward (off while pinned)
    tabs_persist_soon();
}

void tabmodel_duplicate_tab(int idx) {
    if (idx < 0 || idx >= (int)s_tabs.size()) return;
    // both lists' folders and views, the layout and the navigation pane as they are
    const TabState& src = s_tabs[idx];
    TabState t = make_tab(pidl_clone(src.side[0].current));
    for (int s = 0; s < kPanes; ++s) {
        if (!src.side[s].current) continue;
        if (s) t.side[s].current = pidl_clone(src.side[s].current);
        t.side[s].view = src.side[s].view;
        t.side[s].name = src.side[s].name;
    }
    t.dual = src.dual;
    t.activeSide = src.activeSide;
    if (idx == g_activeTab) tree_capture_state(s_tabs[idx].tree);   // (the one on screen: as it is now)
    t.tree = s_tabs[idx].tree;
    s_tabs.insert(s_tabs.begin() + idx + 1, std::move(t));
    g_activeTab = idx + 1;
    show_active();
    tabs_persist_soon();
    tabstrip_refresh();
}

void tabmodel_close_others(int idx) {
    if (idx < 0 || idx >= (int)s_tabs.size()) return;
    int keepId = s_tabs[idx].id;
    int activeId = tabmodel_active()->id;
    for (int i = (int)s_tabs.size() - 1; i >= 0; --i) {
        if (i != idx && !s_tabs[i].pinned) {
            free_tab(s_tabs[i]);
            s_tabs.erase(s_tabs.begin() + i);
        }
    }
    int stillActive = index_of_id(activeId);
    g_activeTab = stillActive >= 0 ? stillActive : max(0, index_of_id(keepId));
    if (stillActive < 0) show_active();
    tabs_persist_soon();
    tabstrip_refresh();
}

// move tab `from` so it lands before the tab currently at `to` (to == size: append).
// Returns the tab's new index.
int tabmodel_move_tab(int from, int to) {
    if (from < 0 || from >= (int)s_tabs.size()) return from;
    to = max(0, min(to, (int)s_tabs.size()));
    // pinned tabs stay first: a pinned tab moves among the pinned ones, others after them
    int pinnedCount = (int)std::count_if(s_tabs.begin(), s_tabs.end(), [](const TabState& t) { return t.pinned; });
    to = s_tabs[from].pinned ? min(to, pinnedCount) : max(to, pinnedCount);
    if (to == from || to == from + 1) return from;
    int activeId = tabmodel_active()->id;
    TabState t = std::move(s_tabs[from]);
    s_tabs.erase(s_tabs.begin() + from);
    if (to > from) --to;
    s_tabs.insert(s_tabs.begin() + to, std::move(t));
    g_activeTab = max(0, index_of_id(activeId));
    tabs_persist_soon();
    tabstrip_refresh();
    return to;
}

void tabmodel_next_tab(int delta) {
    if (s_tabs.size() < 2) return;
    int n = (int)s_tabs.size();
    int idx = (g_activeTab + delta + n) % n;
    tabmodel_switch_to(idx);
}

void tabmodel_switch_index_1_based(int one) {
    int idx = one - 1;
    if (one == 9 || idx >= (int)s_tabs.size()) idx = (int)s_tabs.size() - 1;   // Ctrl+9 = last
    tabmodel_switch_to(idx);
}

std::wstring tabmodel_active_name() {
    TabState* t = tabmodel_active();
    return t ? t->shown().name : L"";
}

// path used for tab persistence: prefer a plain fs path so it survives across
// runs (round-trips through SHParseDisplayName even for system folders);
// fall back to the shell parsing name for pure shell locations.
static std::wstring tab_persist_path(PCIDLIST_ABSOLUTE p) {
    if (pidl_is_desktop(p)) return L"::desktop";
    std::wstring s = pidl_folder_path(p);      // fs path when possible
    if (s.empty()) s = pidl_parsingname(p);     // shell parsing name
    if (!s.empty() && s.back() == L'\\' && s.size() > 3) s.pop_back();
    return s;
}

// the tab set changed: saved a moment later, once (a tab dragged across the strip, a few
// folders opened in a row), so it survives a crash without a write per step
static int s_persistRetries = 0;     // failed saves retried since the last change

void tabs_persist_soon() {
    s_persistRetries = 0;
    if (g_main && s_persist) SetTimer(g_main, TIMER_TABS_PERSIST, 2000, nullptr);
}

void tabs_persist_now() {
    if (g_main) KillTimer(g_main, TIMER_TABS_PERSIST);
    if (s_tabs.empty() || !s_persist) return;      // extra windows don't own the saved tab set
    PerfScope ps("tabs.persist");
    std::vector<std::wstring> lines;
    int active = 0;
    tabs_serialize_lines(lines, active);
    if (settings_set_tabs(lines, active)) { s_persistRetries = 0; return; }   // writes the ini immediately
    // not written (another window holding the file, a scanner): again after 1, 2, 4 s; then
    // the next change, or the settings saved at exit, write it
    if (g_main && s_persistRetries < 3) SetTimer(g_main, TIMER_TABS_PERSIST, 1000u << s_persistRetries++, nullptr);
}

static PIDLIST_ABSOLUTE parse_persisted(const std::wstring& path) {
    if (path.empty() || path == L"::desktop") return pidl_desktop();
    // network tabs open without asking the server (it may be offline: startup would wait
    // for its timeout); the listing, on a worker, finds out whether it is there
    if (path_is_network(path))
        if (PIDLIST_ABSOLUTE simple = SHSimpleIDListFromPath(path.c_str()))
            return simple;
    PIDLIST_ABSOLUTE p = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &p, 0, nullptr)) && p)
        return p;
    // path no longer exists: walk to parent until it parses, else Desktop
    std::wstring fb = path;
    while (!fb.empty()) {
        size_t s1 = fb.find_last_of(L"\\/");
        if (s1 == std::wstring::npos) break;
        std::wstring up = fb.substr(0, s1);
        if (!up.empty() && up.back() == L':') up += L'\\';
        // a drive's root has no parent ("X:\" -> "X:\"): a removed drive ends here
        if (up.size() >= fb.size()) break;
        fb = std::move(up);
        if (SUCCEEDED(SHParseDisplayName(fb.c_str(), nullptr, &p, 0, nullptr)) && p)
            return p;
    }
    return pidl_desktop();
}

// The saved tabs' folders: each is parsed (the disk asked, ~1.4 ms), a few at a time, so
// eight tabs don't hold the window back for 11 ms. Shares keep their saved name (it needs
// no server); the others get the shell's.
struct SavedFolder {
    std::wstring path, savedName;
    PIDLIST_ABSOLUTE pidl = nullptr;
    std::wstring name;
};

static void parse_saved(std::vector<SavedFolder>& v) {
    std::atomic<size_t> next{ 0 };
    auto run = [&] {
        ComInit ci;
        for (size_t i; (i = next++) < v.size();) {
            SavedFolder& s = v[i];
            s.pidl = parse_persisted(s.path);
            s.name = path_is_network(s.path) && !s.savedName.empty() ? s.savedName : name_of(s.pidl);
        }
    };
    std::vector<std::thread> helpers;
    try {
        for (size_t k = 1; k < std::min<size_t>(4, v.size()); ++k) helpers.emplace_back(run);
    } catch (...) {}                // (no thread now: fewer do it)
    run();
    for (auto& t : helpers) t.join();
}

using SavedLines = std::vector<std::vector<std::wstring>>;

// the saved tab set: a line per tab, its fields \x01 apart (ten of them, the missing ones empty)
static SavedLines split_saved(const std::wstring& tabs) {
    SavedLines lines;
    size_t pos = 0;
    while (pos < tabs.size()) {
        size_t nl = tabs.find(L'\n', pos);
        std::wstring line = nl == std::wstring::npos ? tabs.substr(pos) : tabs.substr(pos, nl - pos);
        pos = nl == std::wstring::npos ? tabs.size() : nl + 1;
        if (line.empty()) continue;
        std::vector<std::wstring> f;
        size_t p2 = 0;
        while (true) {
            size_t s = line.find(L'\x1', p2);   // \x01 separator
            f.push_back(s == std::wstring::npos ? line.substr(p2) : line.substr(p2, s - p2));
            if (s == std::wstring::npos) break;
            p2 = s + 1;
        }
        while (f.size() < 10) f.push_back(L"");
        lines.push_back(std::move(f));
    }
    return lines;
}

// each tab's folder, and the second list's where it had one
static std::vector<SavedFolder> saved_folders(const SavedLines& lines) {
    std::vector<SavedFolder> folders;
    for (auto& f : lines) {
        folders.push_back({ f[0], f[1] });
        if (!f[5].empty()) folders.push_back({ f[5], f[6] });
    }
    return folders;
}

// first run: Home, like Windows 11 (older systems: the user's profile)
static PIDLIST_ABSOLUTE home_folder() {
    PIDLIST_ABSOLUTE dp = nullptr;
    if (FAILED(SHParseDisplayName(L"shell:::{f874310e-b6b7-47dc-bc84-b9e6b38f5903}", nullptr, &dp, 0, nullptr)) &&
        FAILED(SHGetKnownFolderIDList(FOLDERID_Profile, 0, nullptr, &dp)))
        dp = nullptr;
    return dp;
}

// the tabs from their lines and their folders as parsed (the pidls taken); none: Home (`home`
// when it was parsed already, taken)
static void apply_saved(const SavedLines& lines, std::vector<SavedFolder>& folders, int active, PIDLIST_ABSOLUTE home) {
    for (auto& t : s_tabs) free_tab(t);
    s_tabs.clear();
    size_t k = 0;
    for (auto& f : lines) {
        SavedFolder& first = folders[k++];
        TabState t = make_tab_named(first.pidl, first.name);
        t.side[0].view = int_to_view(_wtoi(f[2].c_str()));
        t.pinned = (f[3] == L"1");
        // the second list (a tab that had two once): its folder is kept while it is off
        if (!f[5].empty()) {
            SavedFolder& second = folders[k++];
            PaneNav& n = t.side[1];
            n.current = second.pidl;
            n.name = second.name;
            n.view = int_to_view(_wtoi(f[7].c_str()));
            t.dual = f[4] == L"1";
            t.activeSide = t.dual && f[8] == L"1" ? 1 : 0;
        }
        if (!f[9].empty()) {
            const wchar_t* p = f[9].c_str();
            wchar_t* end = nullptr;
            t.tree.top = _wcstoui64(p, &end, 16);
            while (end && *end == L',') {
                ULONGLONG key = _wcstoui64(end + 1, &end, 16);
                if (key) t.tree.expanded.insert(key);
            }
            t.tree.saved = true;
        }
        s_tabs.push_back(std::move(t));
    }
    if (s_tabs.empty()) s_tabs.push_back(make_tab(home ? home : home_folder()));
    else if (home) CoTaskMemFree(home);
    // `active` indexes the saved order: pick the tab first, then let the sort keep it active
    g_activeTab = max(0, min(active, (int)s_tabs.size() - 1));
    sort_pinned_first();
    current_replace(pidl_clone(tabmodel_active()->side[0].current));
}

void tabs_deserialize(const std::wstring& tabs, int active) {
    SavedLines lines = split_saved(tabs);
    std::vector<SavedFolder> folders = saved_folders(lines);
    parse_saved(folders);
    apply_saved(lines, folders, active, nullptr);
}

void tabs_serialize_lines(std::vector<std::wstring>& lines, int& outActive) {
    lines.clear();
    // search results live only in this session: such a tab reopens on the searched folder
    auto place = [](const PaneNav& n) {
        PCIDLIST_ABSOLUTE scope = search_scope_of(n.current);
        std::wstring name = scope ? pidl_abs_dispname(scope) : n.name;
        return tab_persist_path(scope ? scope : n.current) + L"\x1" + name + L"\x1" + std::to_wstring(view_to_int(n.view));
    };
    // the navigation pane: "top,expanded,expanded..." (hex node keys); the shown tab's as it is now
    auto tree = [](const TabState& t) {
        TreeState live;
        const TreeState* s = &t.tree;
        if (t.id == s_shownId) { tree_capture_state(live); s = &live; }
        if (!s->saved) return std::wstring();
        wchar_t buf[24];
        swprintf_s(buf, L"%llx", s->top);
        std::wstring out = buf;
        for (ULONGLONG k : s->expanded) { swprintf_s(buf, L",%llx", k); out += buf; }
        return out;
    };
    for (auto& t : s_tabs) {
        std::wstring line = place(t.side[0]) + L"\x1" + (t.pinned ? L"1" : L"0");
        if (t.side[1].current)
            line += std::wstring(L"\x1") + (t.dual ? L"1" : L"0") + L"\x1" + place(t.side[1]) + L"\x1" +
                    (t.activeSide == 1 ? L"1" : L"0");
        else
            line += L"\x1\x1\x1\x1\x1";
        line += L"\x1" + tree(t);
        lines.push_back(line);
    }
    outActive = g_activeTab;
}

// The shell's part of making the tabs: their folders parsed (the process's first use of the
// shell, some 20 ms however few they are), on a thread of its own while the window's controls
// are made. Nothing of the app's state is touched there: tabmodel_init makes the tabs.
struct TabsPrepared {
    std::wstring openPath;
    bool restore = false;
    int active = 0;
    SavedLines lines;
    std::vector<SavedFolder> folders;
    PIDLIST_ABSOLUTE home = nullptr;        // Home, parsed when there is no other tab
    PIDLIST_ABSOLUTE open = nullptr;        // the command line's folder; nullptr: none, or it didn't parse
    std::wstring netName;                   // a share's tab name, known without the server
    std::wstring select;                    // the command line's file: selected in its folder
};
static TabsPrepared s_prep;
static std::thread s_prepThread;

// "explorer-plus.exe <folder>": the folder (nullptr: it didn't parse); a share's tab name,
// known without the server; a file: its folder, the file's name to select in it
static PIDLIST_ABSOLUTE parse_open_path(const std::wstring& openPath, std::wstring& netName, std::wstring& select) {
    PIDLIST_ABSOLUTE open = nullptr;
    if (openPath == L"::desktop") {
        open = pidl_desktop();
    } else if (path_is_network(openPath)) {
        // a share or mapped drive opens without asking the server: it may be offline, and
        // the window would wait for its timeout before it even shows
        std::wstring path = openPath;
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        open = SHSimpleIDListFromPath(path.c_str());
        netName = PathFindFileNameW(path.c_str());
    } else if (FAILED(parse_typed(openPath, &open))) {
        open = nullptr;
    }
    // a file: its folder, with the file selected (like "Open file location")
    if (open && netName.empty() && !pidl_is_desktop(open)) {
        com_ptr<IShellItem> si;
        SFGAOF a = 0;
        if (SUCCEEDED(SHCreateItemFromIDList(open, IID_PPV_ARGS(si.put()))) && si &&
            SUCCEEDED(si->GetAttributes(SFGAO_FOLDER, &a)) && !(a & SFGAO_FOLDER)) {
            PWSTR name = nullptr;
            if (SUCCEEDED(si->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &name)) && name) {
                ILRemoveLastID(open);
                select = name;
                CoTaskMemFree(name);
            }
        }
    }
    return open;
}

static void prepare_tabs(TabsPrepared& p) {
    ComInit ci;
    bool restoring = p.restore || p.openPath.empty();
    if (restoring) {
        p.folders = saved_folders(p.lines);
        parse_saved(p.folders);
    }
    // "explorer-plus.exe <folder>": open it in a new, active tab
    if (!p.openPath.empty()) p.open = parse_open_path(p.openPath, p.netName, p.select);
    // Home: no tab saved; or a fresh window whose path didn't parse
    if (restoring ? p.lines.empty() : !p.open) p.home = home_folder();
}

void tabmodel_prepare(const std::wstring& openPath, bool restore) {
    s_prep.openPath = openPath;
    s_prep.restore = restore;
    s_persist = restore;
    std::wstring saved;
    if (restore) settings_tabs(saved, s_prep.active);      // (the settings: read here, not on the thread)
    s_prep.lines = split_saved(saved);
    try { s_prepThread = std::thread([] { prepare_tabs(s_prep); }); } catch (...) { prepare_tabs(s_prep); }
}

void tabmodel_init() {
    static bool done = false;
    if (done) return;
    done = true;
    if (s_prepThread.joinable()) s_prepThread.join();
    TabsPrepared& prep = s_prep;
    if (prep.restore || prep.openPath.empty()) apply_saved(prep.lines, prep.folders, prep.active, std::exchange(prep.home, nullptr));
    PIDLIST_ABSOLUTE p = std::exchange(prep.open, nullptr);
    std::wstring netName = prep.netName, select = prep.select, openPath = prep.openPath;
    PIDLIST_ABSOLUTE home = std::exchange(prep.home, nullptr);
    prep = TabsPrepared{};
    if (openPath.empty()) return;
    if (!p) {
        if (s_tabs.empty()) {                           // fresh window, bad path: Home
            SavedLines none;
            std::vector<SavedFolder> noFolders;
            apply_saved(none, noFolders, 0, home);
        } else if (home) {
            CoTaskMemFree(home);
        }
        return;
    }
    if (home) CoTaskMemFree(home);
    if (!select.empty()) enum_select_on_arrival(select, p);
    // already open: just activate it (the tab that was active, if it is one of them)
    for (int k = -1; k < (int)s_tabs.size(); ++k) {
        int i = k < 0 ? g_activeTab : k;
        if (i >= 0 && i < (int)s_tabs.size() && pidl_equal(s_tabs[i].side[0].current, p)) {
            CoTaskMemFree(p);
            g_activeTab = i;
            current_replace(pidl_clone(s_tabs[i].side[0].current));
            return;
        }
    }
    TabState t = netName.empty() ? make_tab(p)
                                 : make_tab_named(p, netName);
    t.side[0].view = view_for_folder(t.side[0].current);
    s_tabs.push_back(std::move(t));
    g_activeTab = (int)s_tabs.size() - 1;
    current_replace(pidl_clone(tabmodel_active()->side[0].current));
}

bool tabmodel_open_path(const std::wstring& path) {
    std::wstring netName, select;
    PIDLIST_ABSOLUTE p = parse_open_path(path, netName, select);
    if (!p) return false;
    // already open: that tab (the active one, if it is one of them)
    int at = -1;
    for (int k = -1; k < (int)s_tabs.size() && at < 0; ++k) {
        int i = k < 0 ? g_activeTab : k;
        if (i >= 0 && i < (int)s_tabs.size() && pidl_equal(s_tabs[i].side[0].current, p)) at = i;
    }
    bool shown = at >= 0 && at == g_activeTab;
    if (at >= 0) {
        CoTaskMemFree(p);
    } else {
        TabState t = netName.empty() ? make_tab(p) : make_tab_named(p, netName);
        t.side[0].view = view_for_folder(t.side[0].current);
        s_tabs.push_back(std::move(t));
        at = (int)s_tabs.size() - 1;
    }
    if (!select.empty()) {
        PaneScope ps(&g_panes[0]);
        enum_select_on_arrival(select, s_tabs[at].side[0].current);
        if (shown) navigation_refresh();        // (listed again: the file selected as it arrives)
    }
    if (!shown) {
        g_activeTab = at;
        show_active();
        tabs_persist_soon();
        tabstrip_refresh();
    }
    return true;
}

// ------------------------------------------------------------------
// tab strip window: Win11 tabs in the caption row (custom drawn)

static HWND s_strip = nullptr;
static int s_hoverTab = -1;
static KbdRow s_kbd;                     // keyboard focus: a tab, or "+" (index = tab count)
static bool s_hoverClose = false;
static bool s_hoverPlus = false;
static int s_draggingTab = -1;   // index of tab being drag-reordered
static bool s_dragMoved = false;
static POINT s_dragDownPt{};
// a button acts on release over what was pressed: a tab's close button (left) or the tab
// itself (middle), or "+"
static int s_pressClose = -1, s_pressMiddle = -1;
static bool s_pressPlus = false;
static std::unordered_map<ULONGLONG, int> s_iconCache;   // pidl signature -> system icon

struct TabUI { RECT rect{}; RECT close{}; };

// A tab's icon is looked up on a worker (a share's icon can take the server's timeout);
// the plain folder icon stands in until it is known.
struct TabIconJob { ULONGLONG sig; PIDLIST_ABSOLUTE abs; int icon; };
static constexpr int kIconPending = -2;

static void tab_icon_apply(void* payload) {
    std::unique_ptr<TabIconJob> job(static_cast<TabIconJob*>(payload));
    auto it = s_iconCache.find(job->sig);
    if (it == s_iconCache.end() || it->second != kIconPending) return;   // cache was cleared meanwhile
    it->second = job->icon;
    if (s_strip) InvalidateRect(s_strip, nullptr, FALSE);
}

static void tab_icon_worker(TabIconJob* job) {
    ComInit ci;
    job->icon = sys_icon_index(job->abs, false, sys_folder_icon_index(false));
    CoTaskMemFree(job->abs);
    job->abs = nullptr;
    post_async(tab_icon_apply, job);
}

static int tab_icon(PCIDLIST_ABSOLUTE p) {
    ULONGLONG sig = pidl_sig(p);
    auto it = s_iconCache.find(sig);
    if (it != s_iconCache.end()) return it->second == kIconPending ? sys_folder_icon_index(false) : it->second;
    if (s_iconCache.size() > 256) s_iconCache.clear();
    if (PIDLIST_ABSOLUTE abs = pidl_clone(p)) {
        s_iconCache[sig] = kIconPending;
        auto* job = new TabIconJob{ sig, abs, -1 };
        worker_submit([job] { tab_icon_worker(job); });
    }
    return sys_folder_icon_index(false);
}

static int tab_top() { return S(8); }

static bool tab_has_close(int i) {
    return i == g_activeTab && !s_tabs[i].pinned;
}

static void fit_tab_widths(std::vector<int>& widths, int available) {
    if (widths.empty()) return;
    int total = std::accumulate(widths.begin(), widths.end(), 0);
    if (total <= available) return;         // (room for all: each as wide as its name needs)

    // Shrink the widest tabs first, leaving room for short names that already fit.
    auto used = [&](int cap) {
        return std::accumulate(widths.begin(), widths.end(), 0,
                               [cap](int sum, int w) { return sum + min(w, cap); });
    };
    int low = 0, high = *std::max_element(widths.begin(), widths.end());
    while (low < high) {
        int mid = low + (high - low + 1) / 2;
        if (used(mid) <= available) low = mid;
        else high = mid - 1;
    }
    int leftover = available - used(low);
    for (int& w : widths) {
        if (w <= low) continue;
        w = low;
        if (leftover > 0) { ++w; --leftover; }
    }
}

static void layout_tabs(int stripW, std::vector<TabUI>& out, RECT* plus) {
    out.clear();
    HDC hdc = s_strip ? GetDC(s_strip) : nullptr;
    HGDIOBJ of = hdc ? SelectObject(hdc, g_font) : nullptr;
    int h = layout_caption_h();
    int left = S(12);
    int avail = max(0, stripW - left - S(6) - S(32) - S(40));   // "+" and a drag area
    std::vector<int> widths;
    int n = (int)s_tabs.size();
    int closeSpace = n > 0 && tab_has_close(g_activeTab) ? min(S(6) + S(24) + S(4) - S(8), avail / 2) : 0;
    widths.reserve(n);
    for (int i = 0; i < n; ++i) {
        const auto& name = s_tabs[i].shown().name;
        int tw = hdc ? text_width(hdc, name.c_str(), (int)name.size()) : 0;
        int w = S(12) + S(16) + S(10) + tw + S(8);
        // (240 px at most, the close button included; a longer name ends in "...")
        int cap = S(240) - (i == g_activeTab ? closeSpace : 0);
        widths.push_back(max(min((int)S(72), cap), min(w, cap)));
    }
    if (hdc) { SelectObject(hdc, of); ReleaseDC(s_strip, hdc); }
    fit_tab_widths(widths, avail - closeSpace);
    if (closeSpace) widths[g_activeTab] += closeSpace;
    int x = left;
    for (int i = 0; i < n; ++i) {
        TabUI ui;
        ui.rect = { x, tab_top(), x + widths[i], h };
        if (tab_has_close(i) && widths[i] >= S(12)) {
            int margin = min(S(6), widths[i] / 6);
            int cs = min(S(24), widths[i] - 2 * margin);
            int cy = tab_top() + (h - tab_top() - cs) / 2;
            ui.close = { ui.rect.right - margin - cs, cy, ui.rect.right - margin, cy + cs };
        }
        out.push_back(ui);
        x += widths[i];
    }
    if (plus) {
        int ps = S(32), py = tab_top() + (h - tab_top() - ps) / 2;
        *plus = { x + S(6), py, x + S(6) + ps, py + ps };
    }
}

static int hit_tab(POINT pt, bool* onClose, bool* onPlus) {
    std::vector<TabUI> uis;
    RECT rc{}; if (s_strip) GetClientRect(s_strip, &rc);
    RECT plus{};
    layout_tabs(rc.right, uis, &plus);
    *onClose = false;
    if (onPlus) *onPlus = PtInRect(&plus, pt) != 0;
    for (size_t i = 0; i < uis.size(); ++i) {
        if (PtInRect(&uis[i].rect, pt)) {
            *onClose = PtInRect(&uis[i].close, pt) != 0;
            return (int)i;
        }
    }
    return -1;
}

static void paint_strip(HWND hwnd) {
    BufferedPaint bp(hwnd);
    const Palette& p = pal();
    bool activeWnd = chrome_active();
    COLORREF bg = activeWnd ? p.caption : p.captionInactive;
    fill_rect(bp.dc, bp.rc, bg);
    std::vector<TabUI> uis;
    RECT plus{};
    layout_tabs(bp.rc.right, uis, &plus);
    COLORREF sepColor = blend(bg, p.text, 0.22);
    HIMAGELIST il = sys_imagelist(SHIL_SMALL);
    int iconW = 0, iconH = 0;
    ImageList_GetIconSize(il, &iconW, &iconH);     // (the list's own size, not this monitor's metric)
    for (size_t i = 0; i < uis.size(); ++i) {
        const TabUI& u = uis[i];
        int width = u.rect.right - u.rect.left;
        if (width <= 0) continue;
        bool active = (int)i == g_activeTab;
        bool hover = (int)i == s_hoverTab;
        if (active) {
            if (width >= S(16)) fill_tab_shape(bp.dc, u.rect, S(8), p.layer);
            else fill_rect(bp.dc, u.rect, p.layer);
        } else if (hover && width > S(4)) {
            RECT hr{ u.rect.left + S(2), u.rect.top + S(2), u.rect.right - S(2), u.rect.bottom - S(4) };
            fill_rrect(bp.dc, hr, S(6), p.tabHover);
        }
        // separator after an inactive tab unless a highlighted tab follows
        bool nextHighlighted = (int)i + 1 == g_activeTab || (int)i + 1 == s_hoverTab;
        if (!active && !hover && !nextHighlighted && i + 1 < uis.size()) {
            int cy = (u.rect.top + u.rect.bottom) / 2;
            RECT s{ u.rect.right - 1, cy - S(8), u.rect.right, cy + S(8) };
            fill_rect(bp.dc, s, sepColor);
        }
        bool close = !IsRectEmpty(&u.close);
        int x = u.rect.left + min(S(12), width / 6);
        int textRight = close ? u.close.left - S(4) : u.rect.right - min(S(8), width / 8);
        int cy = (u.rect.top + u.rect.bottom) / 2;
        if (textRight - x >= S(46)) {
            if (s_tabs[i].pinned) {
                RECT pr{ x, u.rect.top, x + S(16), u.rect.bottom };
                draw_glyph(bp.dc, L'\xE718', pr, active ? p.accent : p.textSecondary, 12);
            } else {
                int icon = tab_icon(s_tabs[i].shown().current);
                if (icon >= 0) ImageList_Draw(il, icon, bp.dc, x, cy - iconH / 2, ILD_TRANSPARENT);
            }
            x += S(16) + S(10);
        }
        if (textRight > x) {
            RECT tr{ x, u.rect.top, textRight, u.rect.bottom };
            SetTextColor(bp.dc, activeWnd ? p.text : p.textSecondary);
            DrawTextW(bp.dc, s_tabs[i].shown().name.c_str(), -1, &tr,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        if (s_kbd.focus == (int)i && width > S(4)) {
            RECT fr{ u.rect.left + S(2), u.rect.top + S(2), u.rect.right - S(2), u.rect.bottom - S(4) };
            kbdrow_ring(bp.dc, fr, S(6));
        }
        if (close) {
            if (hover && s_hoverClose) fill_rrect(bp.dc, u.close, S(4), blend(p.layer, p.text, 0.08));
            draw_glyph(bp.dc, L'\xE711', u.close, p.text, 10);
        }
    }
    if (s_hoverPlus) fill_rrect(bp.dc, plus, S(4), blend(bg, p.text, 0.07));
    draw_glyph(bp.dc, L'\xE710', plus, p.text, 12);
    if (s_kbd.focus == (int)uis.size()) kbdrow_ring(bp.dc, plus, S(4));
}

// The tabs and "+" use the keyboard row's indices. The active close button follows them.
static const AccSource s_acc = [] {
    AccSource a;
    a.name = L"Tabs";
    a.role = ROLE_SYSTEM_PAGETABLIST;
    a.count = [] { return (int)s_tabs.size() + 1 + (!s_tabs.empty() && tab_has_close(g_activeTab)); };
    a.child = [](int i) {
        AccChild c;
        int count = (int)s_tabs.size();
        std::vector<TabUI> uis;
        RECT rc{}, plus{};
        GetClientRect(s_strip, &rc);
        layout_tabs(rc.right, uis, &plus);
        if (i == count) {
            c.name = L"New tab"; c.shortcut = L"Ctrl+T"; c.action = L"Press"; c.rc = plus;
        } else if (i > count) {
            c.name = L"Close tab " + s_tabs[g_activeTab].shown().name; c.shortcut = L"Ctrl+W"; c.action = L"Press";
            c.rc = uis[g_activeTab].close;
        } else {
            c.name = s_tabs[i].shown().name + (s_tabs[i].pinned ? L" (pinned)" : L"");
            c.role = ROLE_SYSTEM_PAGETAB;
            c.state = STATE_SYSTEM_SELECTABLE | (i == g_activeTab ? STATE_SYSTEM_SELECTED : 0);
            c.action = L"Switch";
            c.rc = uis[i].rect;
        }
        if (IsRectEmpty(&c.rc)) c.state |= STATE_SYSTEM_OFFSCREEN;
        return c;
    };
    a.focus = [] { return s_kbd.focus <= (int)s_tabs.size() ? s_kbd.focus : -1; };
    a.action = [](int i) {
        int count = (int)s_tabs.size();
        if (i == count) tabmodel_new_tab();
        else if (i > count) tabmodel_close_tab(g_activeTab);
        else tabmodel_switch_to(i);
    };
    return a;
}();

// keyboard: Left / Right through the tabs and "+", Enter / Space switches to the tab (or
// opens one), Delete closes it
static void strip_press(int i) {
    if (i >= (int)s_tabs.size()) tabmodel_new_tab();
    else if (i != g_activeTab) tabmodel_switch_to(i);
}

static LRESULT CALLBACK strip_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_SETFOCUS) s_kbd.last = g_activeTab;           // (the ring starts on the active tab)
    LRESULT kr = 0;
    if (s_kbd.handle(hwnd, msg, wp, &kr, (int)s_tabs.size() + 1, [](int) { return true; }, strip_press))
        return kr;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_DELETE && s_kbd.focus >= 0 && s_kbd.focus < (int)s_tabs.size()) {
                tabmodel_close_tab(s_kbd.focus);                // (pinned: kept)
                if (s_kbd.focus >= (int)s_tabs.size() + 1) s_kbd.focus = (int)s_tabs.size();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_GETOBJECT: return acc_get_object(hwnd, wp, lp, &s_acc);
        case WM_NCHITTEST: {
            // empty strip area belongs to the title bar (drag, double-click, snap)
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(hwnd, &pt);
            bool oc = false, op = false;
            if (s_draggingTab < 0 && hit_tab(pt, &oc, &op) < 0 && !op) return HTTRANSPARENT;
            return HTCLIENT;
        }
        case WM_SIZE: InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint_strip(hwnd); return 0;
        case WM_MOUSEMOVE: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (s_draggingTab >= 0) {
                // small threshold so a plain click doesn't reorder
                if (!s_dragMoved) {
                    if (abs(pt.x - s_dragDownPt.x) < GetSystemMetrics(SM_CXDRAG) &&
                        abs(pt.y - s_dragDownPt.y) < GetSystemMetrics(SM_CYDRAG))
                        return 0;
                    s_dragMoved = true;
                }
                RECT rc{}; GetClientRect(hwnd, &rc);
                std::vector<TabUI> uis;
                layout_tabs(rc.right, uis, nullptr);
                int to = s_draggingTab;
                for (size_t i = 0; i < uis.size(); ++i) {
                    if (pt.x < (uis[i].rect.left + uis[i].rect.right) / 2) { to = (int)i; break; }
                    to = (int)i + 1;
                }
                if (to != s_draggingTab && to != s_draggingTab + 1)
                    s_draggingTab = tabmodel_move_tab(s_draggingTab, to);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            bool oc = false, op = false;
            int t = hit_tab(pt, &oc, &op);
            if (t != s_hoverTab || oc != s_hoverClose || op != s_hoverPlus) {
                s_hoverTab = t; s_hoverClose = oc; s_hoverPlus = op;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT te{ sizeof(te), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&te);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (s_draggingTab < 0) {
                s_hoverTab = -1; s_hoverClose = false; s_hoverPlus = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool oc = false, op = false;
            int t = hit_tab(pt, &oc, &op);
            if (op || (t >= 0 && oc)) {
                s_pressPlus = op;
                s_pressClose = op ? -1 : t;
                SetCapture(hwnd);
                return 0;
            }
            if (t >= 0) {
                if (t != g_activeTab) tabmodel_switch_to(t);
                s_draggingTab = t;         // potential drag-reorder; released on LBUTTONUP without move
                s_dragMoved = false;
                s_dragDownPt = pt;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (s_draggingTab >= 0) {
                s_draggingTab = -1;
                ReleaseCapture();
                return 0;
            }
            int pc = s_pressClose;
            bool pp = s_pressPlus;
            if (pc < 0 && !pp) return 0;
            ReleaseCapture();                                   // (clears the press)
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool oc = false, op = false;
            int t = hit_tab(pt, &oc, &op);
            if (pp && op) tabmodel_new_tab();
            else if (pc >= 0 && oc && t == pc) tabmodel_close_tab(t);
            return 0;
        }
        case WM_CAPTURECHANGED:
            s_draggingTab = -1;
            s_pressClose = s_pressMiddle = -1;
            s_pressPlus = false;
            return 0;
        case WM_RBUTTONUP: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool oc = false;
            int t = hit_tab(pt, &oc, nullptr);
            if (t < 0) return 0;
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, 1, L"New tab\tCtrl+T");
            AppendMenuW(m, MF_STRING, 2, L"Duplicate tab");
            AppendMenuW(m, MF_STRING, 3, s_tabs[t].pinned ? L"Unpin tab" : L"Pin tab");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING | (s_tabs[t].pinned ? MF_GRAYED : 0), 4, L"Close tab\tCtrl+W");
            AppendMenuW(m, MF_STRING, 5, L"Close other tabs");
            POINT sp = pt; ClientToScreen(hwnd, &sp);
            UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTBUTTON, sp.x, sp.y, hwnd, nullptr);
            DestroyMenu(m);
            switch (cmd) {
                case 1: tabmodel_new_tab(); break;
                case 2: tabmodel_duplicate_tab(t); break;
                case 3: tabmodel_toggle_pin(t); break;
                case 4: tabmodel_close_tab(t); break;
                case 5: tabmodel_close_others(t); break;
            }
            return 0;
        }
        case WM_MBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool oc = false;
            int t = hit_tab(pt, &oc, nullptr);
            if (t >= 0 && s_draggingTab < 0 && s_pressClose < 0 && !s_pressPlus) {
                s_pressMiddle = t;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            int pm = s_pressMiddle;
            if (pm < 0) return 0;
            ReleaseCapture();
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool oc = false;
            int t = hit_tab(pt, &oc, nullptr);
            if (t == pm) tabmodel_close_tab(t);   // close_tab itself ignores pinned
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND tabstrip_create(HWND parent) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.hInstance = g_hinst;
    wc.lpfnWndProc = strip_proc;
    wc.lpszClassName = L"ExplorerPlusTabStrip";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    s_strip = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
                              0, 0, 100, layout_caption_h(), parent, (HMENU)IDC_TABSTRIP, g_hinst, nullptr);
    return s_strip;
}

HWND tabstrip_hwnd() { return s_strip; }

void tabstrip_refresh() {
    if (!s_strip) return;
    InvalidateRect(s_strip, nullptr, FALSE);
    // the tab list or the active tab may have changed
    acc_notify(s_strip, EVENT_OBJECT_REORDER, -1);
    if (!s_tabs.empty()) acc_notify(s_strip, EVENT_OBJECT_SELECTION, g_activeTab);
}
