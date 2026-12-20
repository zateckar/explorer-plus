#include "settings.h"
#include "ini.h"
#include "menurules.h"
#include <algorithm>
#include <functional>
#include <map>
#include <set>

// %APPDATA%\ExplorerPlus\settings.ini — a UTF-16 INI file, read and written here (not
// through the Win32 profile APIs: those rewrite the whole file for every key, can't
// write big sections, and write ANSI unless the file already has a BOM).
//
// Several windows (processes) share the file. Each keeps the settings in memory and
// remembers which keys it changed; saving re-reads the file and writes back only
// those, so one window doesn't undo another's changes. Writes go to a temporary file
// that then replaces the old one, under a mutex shared by all instances.

static std::wstring s_iniPath;
static bool s_iniPathKnown = false;

static std::wstring ini_path() {
    if (s_iniPathKnown) return s_iniPath;
    s_iniPathKnown = true;
    // tests point this at a scratch file so they never touch the user's settings; set
    // but unusable means no settings at all, never the real file
    DWORD need = GetEnvironmentVariableW(L"EXPLORERPLUS_SETTINGS", nullptr, 0);
    if (need) {
        std::wstring over(need, L'\0');
        DWORD n = GetEnvironmentVariableW(L"EXPLORERPLUS_SETTINGS", over.data(), need);
        over.resize(n < need ? n : 0);
        s_iniPath = over;
        return s_iniPath;
    }
    WCHAR dir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir))) return s_iniPath;
    std::wstring p = dir;
    p += L"\\ExplorerPlus";
    CreateDirectoryW(p.c_str(), nullptr);
    p += L"\\settings.ini";
    // first start after the rename: carry the settings over (the old file stays as it was)
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring old = std::wstring(dir) + L"\\ExplorerClone\\settings.ini";
        CopyFileW(old.c_str(), p.c_str(), TRUE);
    }
    s_iniPath = p;
    return s_iniPath;
}

std::wstring settings_file_path() { return ini_path(); }

// ------------------------------------------------------------------
// the file (the INI document itself: ini.h)

// the file as it is now (empty when there is none). False: it is there but couldn't be
// read (locked, no access, too big) — not the same as empty: it must not be written over
static bool read_doc(const std::wstring& p, IniDoc& out) {
    out = ini_parse(L"");
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    LARGE_INTEGER size{};
    std::string raw;
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && size.QuadPart < (64LL << 20);
    if (ok && size.QuadPart > 0) {
        raw.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(h, raw.data(), (DWORD)raw.size(), &got, nullptr) && got == raw.size();
    }
    CloseHandle(h);
    if (ok) out = ini_parse(ini_decode(raw));
    return ok;
}

static IniDoc read_doc(const std::wstring& p) {       // for reading only: what could be read
    IniDoc d;
    read_doc(p, d);
    return d;
}

// replace the file in one step: a crash mid-write leaves the old file, never half a one
static bool write_doc(const std::wstring& p, const IniDoc& d) {
    std::wstring tmp = p + L".tmp" + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::wstring text = ini_serialize(d);
    WCHAR bom = 0xFEFF;
    DWORD wr = 0;
    bool ok = WriteFile(h, &bom, sizeof(bom), &wr, nullptr) &&
              WriteFile(h, text.data(), (DWORD)(text.size() * sizeof(WCHAR)), &wr, nullptr) &&
              wr == text.size() * sizeof(WCHAR);
    FlushFileBuffers(h);
    CloseHandle(h);
    for (int attempt = 0; ok && attempt < 10; ++attempt) {     // (a virus scanner may hold it a moment)
        if (MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        Sleep(20);
    }
    DeleteFileW(tmp.c_str());
    return false;
}

// the mutex all instances write the file under; owned() only once acquired (released and
// closed however the write ends)
struct SettingsLock {
    HANDLE mx = CreateMutexW(nullptr, FALSE, L"Local\\ExplorerPlus.Settings");
    DWORD w = mx ? WaitForSingleObject(mx, 3000) : WAIT_FAILED;
    bool owned() const { return w == WAIT_OBJECT_0 || w == WAIT_ABANDONED; }
    ~SettingsLock() {
        if (owned()) ReleaseMutex(mx);
        if (mx) CloseHandle(mx);
    }
};

// read-modify-write of the file, one instance at a time. False: not written (another
// instance kept the lock, or the file couldn't be read or replaced)
static bool update_file(const std::function<void(IniDoc&)>& change) {
    std::wstring p = ini_path();
    if (p.empty()) return false;
    SettingsLock lock;
    if (!lock.owned()) return false;   // (writing anyway could undo another instance's save)
    IniDoc d;
    if (!read_doc(p, d)) return false; // (a file that couldn't be read isn't written over: all else in it would go)
    change(d);
    return write_doc(p, d);
}

// ------------------------------------------------------------------
// keys

// keys of file-system folders ("C:\...", "\\server\share\..."), not virtual ones
// ("::{...}", "::search-results")
static bool fs_key(const std::wstring& k) {
    return (k.size() >= 2 && iswalpha(k[0]) && k[1] == L':') || k.rfind(L"\\\\", 0) == 0;
}

// ------------------------------------------------------------------
// state

static View s_defaultView{ LV_VIEW_DETAILS, 0 };
static bool s_showHidden = false;
static bool s_detailsPane = true;
static SplitMode s_split{};
static std::map<std::wstring, View> s_byFolder;
static std::map<std::wstring, std::wstring> s_columns;     // folder -> serialized column set
static std::vector<std::wstring> s_tabLines;
static int s_activeTab = 0;
static bool s_tabsDirty = false;         // the tab set isn't in the file yet
static std::map<std::wstring, std::wstring> s_prefs;

// what this process changed since loading / its last save
static std::set<std::wstring> s_viewsDirty, s_columnsDirty, s_prefsDirty;
static bool s_forgetFs = false;          // "Apply to all" / "Reset": every folder's own entry goes
struct MainValues {
    View defaultView;
    bool showHidden, detailsPane;
    SplitMode split;
};
static MainValues s_mainLoaded{};        // [main] as loaded / last saved

// told of every change kept here (the window saves soon after: a crash loses nothing)
static void (*s_onChange)() = nullptr;
void settings_set_change_hook(void (*f)()) { s_onChange = f; }
static void changed() { if (s_onChange) s_onChange(); }

static bool same_place(const SplitMode& a, const SplitMode& b) {
    return a.winW == b.winW && a.winH == b.winH && a.x == b.x && a.y == b.y && a.maximized == b.maximized;
}

// per-folder entries kept (least recently written go first)
static constexpr size_t kMaxViews = 1500, kMaxColumns = 500;

// groupBy * 100 + lvView * 10 + thumbsExtra (codes below 100 predate grouping = AUTO)
int view_to_int(const View& v) {
    return v.groupBy * 100 + (int)v.lvView * 10 + v.thumbsExtra;
}
View int_to_view(int x) {
    View v;
    if (x < 0) return v;
    v.groupBy = x / 100;
    v.lvView = (UINT)(x % 100 / 10);
    v.thumbsExtra = x % 10;
    // LV_VIEW_ICON is 0 — a valid value (Medium/Large icons), not "unset"
    if (v.lvView > LV_VIEW_MAX || v.thumbsExtra > 3) { v.lvView = LV_VIEW_DETAILS; v.thumbsExtra = 0; }
    if (v.groupBy > GB_MAX) v.groupBy = GB_AUTO;
    return v;
}

static int get_int(const IniDoc& d, const wchar_t* sec, const wchar_t* key, int def) {
    const std::wstring* v = d.get(sec, key);
    return v && !v->empty() ? _wtoi(v->c_str()) : def;
}

static MainValues main_now() { return { s_defaultView, s_showHidden, s_detailsPane, s_split }; }

// the file was there but couldn't be read at the start: this window began with no tabs of
// its own, so its tab set must not replace the one saved
static bool s_loadFailed = false;

void settings_load_all() {
    std::wstring p = ini_path();
    if (p.empty()) return;
    IniDoc d;
    bool ok = read_doc(p, d);
    for (int attempt = 0; !ok && attempt < 20; ++attempt) {   // (a virus scanner or a backup may hold it a moment)
        Sleep(50);
        ok = read_doc(p, d);
    }
    s_loadFailed = !ok;
    s_defaultView = int_to_view(get_int(d, L"main", L"defaultView", 10));   // Details
    s_showHidden = get_int(d, L"main", L"showHidden", 0) != 0;
    s_detailsPane = get_int(d, L"main", L"detailsPane", 1) != 0;
    s_split.width = get_int(d, L"main", L"splitter", 280);
    s_split.winW = get_int(d, L"main", L"winW", 0);
    s_split.winH = get_int(d, L"main", L"winH", 0);
    s_split.x = get_int(d, L"main", L"winX", INT_MIN);
    s_split.y = get_int(d, L"main", L"winY", INT_MIN);
    s_split.maximized = get_int(d, L"main", L"maximized", 0) != 0;
    s_split.treeVisible = get_int(d, L"main", L"treeVisible", 1) != 0;
    s_split.widthRight = get_int(d, L"main", L"splitterRight", 260);
    s_split.detailsVisible = s_detailsPane;
    // tabs: [tabs] section with keys tab0..tabN, values "parse \x01 name \x01 viewcode \x01 pinned"
    s_activeTab = get_int(d, L"tabs", L"active", 0);
    s_tabLines.clear();
    for (int i = 0; i < 100000; ++i) {                  // (every tab saved is read back)
        const std::wstring* v = d.get(L"tabs", L"tab" + std::to_wstring(i));
        if (!v || v->empty()) break;
        s_tabLines.push_back(*v);
    }
    // per-folder views and columns ("escaped-key=value"), small integer preferences
    for (auto& [k, v] : d.entries(L"views")) s_byFolder[ini_unescape_key(k)] = int_to_view(_wtoi(v.c_str()));
    for (auto& [k, v] : d.entries(L"columns")) s_columns[ini_unescape_key(k)] = v;
    for (auto& [k, v] : d.entries(L"prefs")) s_prefs[k] = v;
    s_mainLoaded = main_now();
}

// an over-full per-folder section: first the folders on local disks that are gone, then
// the entries written longest ago
static void prune(IniDoc& d, const wchar_t* sec, size_t cap) {
    IniSection* s = d.find(sec);
    if (!s) return;
    auto count = [&] { return (size_t)std::count_if(s->lines.begin(), s->lines.end(), [](const IniLine& l) { return l.entry; }); };
    if (count() <= cap) return;
    auto gone = [](const IniLine& l) {
        if (!l.entry) return false;
        std::wstring k = ini_unescape_key(l.key);
        if (k.size() < 3 || !iswalpha(k[0]) || k[1] != L':' || k[2] != L'\\') return false;
        WCHAR root[4] = { k[0], L':', L'\\', 0 };
        if (GetDriveTypeW(root) != DRIVE_FIXED) return false;       // (never wait for a network drive)
        return GetFileAttributesW(k.c_str()) == INVALID_FILE_ATTRIBUTES &&
               (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
    };
    s->lines.erase(std::remove_if(s->lines.begin(), s->lines.end(), gone), s->lines.end());
    for (size_t n = count(); n > cap;) {
        // the oldest folder's (never the app's own: "::fs-default", "::widths", virtual folders)
        auto it = std::find_if(s->lines.begin(), s->lines.end(),
                               [](const IniLine& l) { return l.entry && fs_key(ini_unescape_key(l.key)); });
        if (it == s->lines.end()) break;
        s->lines.erase(it);
        --n;
    }
}

// [tabs]: active=<index>, tab0..tabN
static void put_tabs(IniDoc& d) {
    KeyValues kv{ { L"active", std::to_wstring(s_activeTab) } };
    for (size_t i = 0; i < s_tabLines.size(); ++i) kv.push_back({ L"tab" + std::to_wstring(i), s_tabLines[i] });
    d.replace(L"tabs", kv);
}

bool settings_dirty() {
    MainValues now = main_now();
    const MainValues& was = s_mainLoaded;
    bool mainChanged = view_to_int(now.defaultView) != view_to_int(was.defaultView) || now.showHidden != was.showHidden ||
                       now.detailsPane != was.detailsPane || now.split.width != was.split.width ||
                       now.split.widthRight != was.split.widthRight || now.split.treeVisible != was.split.treeVisible ||
                       !same_place(now.split, was.split);
    return mainChanged || s_tabsDirty || s_forgetFs || !s_viewsDirty.empty() || !s_columnsDirty.empty() || !s_prefsDirty.empty();
}

bool settings_save_all(bool closing) {
    MainValues now = main_now();
    const MainValues& was = s_mainLoaded;
    bool saved = update_file([&](IniDoc& d) {
        auto put = [&](const wchar_t* key, int v) { d.set(L"main", key, std::to_wstring(v)); };
        // [main]: only what changed here (another window may have saved its own since)
        if (view_to_int(now.defaultView) != view_to_int(was.defaultView)) put(L"defaultView", view_to_int(now.defaultView));
        if (now.showHidden != was.showHidden) put(L"showHidden", now.showHidden);
        if (now.detailsPane != was.detailsPane) put(L"detailsPane", now.detailsPane);
        if (now.split.width != was.split.width) put(L"splitter", now.split.width);
        if (now.split.widthRight != was.split.widthRight) put(L"splitterRight", now.split.widthRight);
        if (now.split.treeVisible != was.split.treeVisible) put(L"treeVisible", now.split.treeVisible);
        // the window's place: the last window closed is where the next one opens (written
        // when it closes even if saved before: another window may have written its own since)
        if (closing || !same_place(now.split, was.split)) {
            put(L"winW", now.split.winW); put(L"winH", now.split.winH);
            put(L"winX", now.split.x);    put(L"winY", now.split.y);
            put(L"maximized", now.split.maximized);
        }
        if (s_forgetFs)
            for (const wchar_t* sec : { L"views", L"columns" })
                for (auto& [k, v] : d.entries(sec))
                    if (fs_key(ini_unescape_key(k))) d.erase(sec, k);
        for (auto& k : s_viewsDirty) {
            auto it = s_byFolder.find(k);
            if (it == s_byFolder.end()) d.erase(L"views", ini_escape_key(k));
            else d.set(L"views", ini_escape_key(k), std::to_wstring(view_to_int(it->second)));
        }
        for (auto& k : s_columnsDirty) {
            auto it = s_columns.find(k);
            if (it == s_columns.end()) d.erase(L"columns", ini_escape_key(k));
            else d.set(L"columns", ini_escape_key(k), it->second);
        }
        for (auto& k : s_prefsDirty) {
            auto it = s_prefs.find(k);
            if (it == s_prefs.end()) d.erase(L"prefs", k);
            else d.set(L"prefs", k, it->second);
        }
        prune(d, L"views", kMaxViews);
        prune(d, L"columns", kMaxColumns);
        if (s_tabsDirty) put_tabs(d);    // a tab set whose own save failed
    });
    if (!saved) return false;            // (not saved: still to do, the next save tries again)
    s_tabsDirty = false;
    s_viewsDirty.clear();
    s_columnsDirty.clear();
    s_prefsDirty.clear();
    s_forgetFs = false;
    s_mainLoaded = now;
    return true;
}

// [contextmenu] promoteN=<item text or verb>[|<icon file>[,<index>]]: classic menu
// items the compact menu lists too. Written with defaults when the section doesn't
// exist yet, so the file shows the format; an emptied section stays empty.
std::vector<std::wstring> settings_menu_promotions() {
    std::wstring p = ini_path();       // read each time: edits apply to the next menu
    std::vector<std::wstring> out;
    if (p.empty()) return out;
    IniDoc d = read_doc(p);
    if (const IniSection* s = d.find(std::wstring(L"contextmenu"))) {
        for (auto& l : s->lines)
            if (l.entry && _wcsnicmp(l.key.c_str(), L"promote", 7) == 0 && !l.value.empty()) out.push_back(l.value);
        return out;
    }
    out = { L"7-Zip", L"NotepadNext" };
    update_file([&](IniDoc& f) {
        if (f.find(std::wstring(L"contextmenu"))) return;      // another window wrote it meanwhile
        IniSection* s = f.find(L"contextmenu", true);
        IniLine c;
        c.raw = L"; items from the full menu (Shift+right-click) to list in the compact menu: text or verb, optional |icon file,index";
        s->lines.push_back(c);
        for (size_t i = 0; i < out.size(); ++i) {
            IniLine l;
            l.entry = true; l.key = L"promote" + std::to_wstring(i + 1); l.value = out[i];
            s->lines.push_back(std::move(l));
        }
    });
    return out;
}

std::vector<std::wstring> settings_menu_hidden() {
    std::wstring p = ini_path();       // (read each time, as the promotions)
    if (p.empty()) return {};
    return menu_rules_read(read_doc(p));
}

MenuLayout settings_menu_layout() {
    std::wstring p = ini_path();       // (read each time, as the promotions)
    if (p.empty()) return {};
    return menu_layout_read(read_doc(p));
}

int settings_update_menu(const std::vector<MenuChoice>& choices, const MenuLayout* order, bool fresh) {
    if (ini_path().empty()) return -1;
    settings_menu_promotions();        // (the section's defaults first: written only to a file without it)
    // (the rules as read under the lock: not a copy read before, which a locked file or another
    // instance's save would make stale - and then the rules of every other menu would go)
    bool changed = false;
    if (!update_file([&](IniDoc& d) {
            std::vector<std::wstring> before = menu_rules_read(d), after = menu_rules_update(before, choices);
            if (after != before) {
                menu_rules_write(d, after);
                changed = true;
            }
            if (!order) return;
            MenuLayout was = menu_layout_read(d), now = *order;
            if (!fresh) {                // (a part left out: as it was)
                now.row = order->row.empty() ? was.row : menu_layout_update(was.row, order->row);
                now.entries = order->entries.empty() ? was.entries : menu_layout_update(was.entries, order->entries);
            }
            if (now.row == was.row && now.entries == was.entries) return;
            menu_layout_write(d, now);
            changed = true;
        }))
        return -1;
    return changed ? 1 : 0;
}

std::vector<std::wstring> settings_tree_pins() {
    std::vector<std::wstring> out;
    std::wstring p = ini_path();
    if (p.empty()) return out;
    IniDoc d = read_doc(p);
    for (int i = 0; i < 100; ++i) {
        const std::wstring* v = d.get(L"tree", L"pin" + std::to_wstring(i));
        if (!v || v->empty()) break;
        out.push_back(*v);
    }
    return out;
}

void settings_set_tree_pins(const std::vector<std::wstring>& pins) {
    KeyValues kv;
    for (size_t i = 0; i < pins.size() && i < 100; ++i) kv.push_back({ L"pin" + std::to_wstring(i), pins[i] });
    update_file([&](IniDoc& d) { d.replace(L"tree", kv); });
}

int settings_pref(const wchar_t* key, int def) {
    auto it = s_prefs.find(key);
    return it == s_prefs.end() || it->second.empty() ? def : _wtoi(it->second.c_str());
}
void settings_set_pref(const wchar_t* key, int v) { settings_set_pref_text(key, std::to_wstring(v)); }

std::wstring settings_pref_text(const wchar_t* key) {
    auto it = s_prefs.find(key);
    return it == s_prefs.end() ? std::wstring() : it->second;
}
void settings_set_pref_text(const wchar_t* key, const std::wstring& v) {
    auto it = s_prefs.find(key);
    if (it != s_prefs.end() && it->second == v) return;
    s_prefs[key] = v;
    s_prefsDirty.insert(key);
    changed();
}

const std::wstring* settings_columns_for(const std::wstring& folderKey) {
    auto it = s_columns.find(folderKey);
    return it == s_columns.end() ? nullptr : &it->second;
}
void settings_set_columns_for(const std::wstring& folderKey, const std::wstring& cols) {
    auto it = s_columns.find(folderKey);
    if (it == s_columns.end() ? cols.empty() : it->second == cols) return;
    if (cols.empty()) s_columns.erase(folderKey);
    else s_columns[folderKey] = cols;
    s_columnsDirty.insert(folderKey);
    changed();
}

View settings_default_view() { return s_defaultView; }
void settings_set_default_view(const View& v) {
    if (view_to_int(v) == view_to_int(s_defaultView)) return;
    s_defaultView = v;
    changed();
}

void settings_forget_fs_folders() {
    for (auto it = s_byFolder.begin(); it != s_byFolder.end();) it = fs_key(it->first) ? s_byFolder.erase(it) : std::next(it);
    for (auto it = s_columns.begin(); it != s_columns.end();) it = fs_key(it->first) ? s_columns.erase(it) : std::next(it);
    s_forgetFs = true;
    changed();
}
const View* settings_view_for(const std::wstring& folderKey) {
    auto it = s_byFolder.find(folderKey);
    return it == s_byFolder.end() ? nullptr : &it->second;
}
void settings_set_view_for(const std::wstring& folderKey, const View& v) {
    auto it = s_byFolder.find(folderKey);
    if (it != s_byFolder.end() && view_to_int(it->second) == view_to_int(v)) return;
    s_byFolder[folderKey] = v;
    s_viewsDirty.insert(folderKey);
    changed();
}
bool settings_show_hidden() { return s_showHidden; }
void settings_set_show_hidden(bool b) {
    if (b == s_showHidden) return;
    s_showHidden = b;
    changed();
}
SplitMode settings_splitter() { return s_split; }
void settings_set_splitter(const SplitMode& s) {
    bool same = same_place(s, s_split) && s.width == s_split.width && s.widthRight == s_split.widthRight &&
                s.treeVisible == s_split.treeVisible && s.detailsVisible == s_split.detailsVisible;
    s_split = s;
    if (!same) changed();
}

void settings_tabs(std::wstring& out, int& active) {
    out.clear();
    for (auto& l : s_tabLines) { out += l; out += L'\n'; }
    active = s_activeTab;
}

bool settings_set_tabs(const std::vector<std::wstring>& lines, int active) {
    s_tabLines = lines;
    s_activeTab = active;
    if (s_loadFailed) return true;                  // (kept in memory only: see s_loadFailed)
    s_tabsDirty = true;
    if (!update_file(put_tabs)) return false;      // (still to do: a retry, or the next save, writes it)
    s_tabsDirty = false;
    return true;
}

bool settings_details_pane() { return s_detailsPane; }
void settings_set_details_pane(bool v) {
    if (v == s_detailsPane && v == s_split.detailsVisible) return;
    s_detailsPane = v;
    s_split.detailsVisible = v;
    changed();
}
