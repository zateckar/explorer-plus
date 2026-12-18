#include "contextmenu.h"
#include "navigation.h"
#include "listview.h"
#include "fileops.h"
#include "tabs.h"
#include "enumerate.h"
#include "tree.h"
#include "cmdbar.h"
#include "flyout.h"
#include "menucustom.h"
#include "settings.h"
#include "theme.h"
#include "perf.h"
#include "detailspane.h"
#include "searchbox.h"
#include "player.h"
#include "imageview.h"
#include "imageedit.h"
#include "notepad.h"
#include "sync_ui.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

// ------------------------------------------------------------------
// Shell context-menu hosting (classic IContextMenu, which is what Explorer's
// "Show more options" menu is; here Shift+right-click shows it). Shell items get ids [kIdFirst, kIdLast]; the app's
// own entries use IDM_* command ids, which all lie above kIdLast.
// ------------------------------------------------------------------

#ifndef CMF_EXTENDED
#define CMF_EXTENDED 0x00000100
#endif

static const UINT kIdFirst = 1;
static const UINT kIdLast  = 0x7FFF;

// handler of the menu currently being tracked (for message forwarding)
static IContextMenu2* s_cm2 = nullptr;
static IContextMenu3* s_cm3 = nullptr;

// an item menu built on the menu thread (below)
static bool job_active();
static bool job_menu_msg(UINT msg, WPARAM wp, LPARAM lp, LRESULT* result);

bool contextmenu_active() { return s_cm2 || s_cm3 || job_active(); }

static bool forward_menu_msg(IContextMenu3* cm3, IContextMenu2* cm2, UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    LRESULT r = 0;
    if (cm3) {
        if (SUCCEEDED(cm3->HandleMenuMsg2(msg, wp, lp, &r))) { *result = r; return true; }
        return false;
    }
    if (!cm2 || msg == WM_MENUCHAR) return false;    // IContextMenu2 can't answer it
    if (SUCCEEDED(cm2->HandleMenuMsg(msg, wp, lp))) {
        *result = msg == WM_INITMENUPOPUP ? 0 : TRUE;
        return true;
    }
    return false;
}

bool contextmenu_handle_menu_msg(UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    if (!contextmenu_active()) return false;
    // WM_DRAWITEM/WM_MEASUREITEM for controls (wParam != 0) are not menu messages
    if ((msg == WM_DRAWITEM || msg == WM_MEASUREITEM) && wp != 0) return false;
    if (s_cm2 || s_cm3) return forward_menu_msg(s_cm3, s_cm2, msg, wp, lp, result);
    return job_menu_msg(msg, wp, lp, result);
}

// RAII: publish the handler for message forwarding while its menu is up
struct ActiveMenu {
    ActiveMenu(IContextMenu* cm) {
        if (!cm) return;
        cm->QueryInterface(IID_PPV_ARGS(&s_cm3));
        if (!s_cm3) cm->QueryInterface(IID_PPV_ARGS(&s_cm2));
    }
    ~ActiveMenu() {
        if (s_cm3) { s_cm3->Release(); s_cm3 = nullptr; }
        if (s_cm2) { s_cm2->Release(); s_cm2 = nullptr; }
    }
};

// While it builds a menu (and fills a submenu), the shell's own menu puts up the wait cursor -
// a spinning wheel on every right-click, longer on a slow PC - unless the menu's site has a
// wait cursor manager (IWaitCursorManager: not in the SDK, registered with a proxy since
// Windows 7; File Explorer's view is one). Ours says nothing: the menu shows when it is built.
// (Seen with SetCursor hooked: shell32 asks the site's service first, SetCursor(IDC_WAIT)
// only without one.)
enum CURSORID { CID_WAIT = 0, CID_APPSTARTING = 1 };
struct IWaitCursorManager : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Start(CURSORID id) = 0;
    virtual HRESULT STDMETHODCALLTYPE Restore() = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop(CURSORID id) = 0;
};
static const GUID kIIDWaitCursorManager = { 0xfc992f1f, 0xdebb, 0x4596, { 0xb3, 0x55, 0x50, 0xc7, 0xa6, 0xdd, 0x12, 0x22 } };

struct NoWaitCursor : IWaitCursorManager {
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == kIIDWaitCursorManager) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }     // static instance
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP Start(CURSORID) override { return S_OK; }
    STDMETHODIMP Restore() override { return S_OK; }
    STDMETHODIMP Stop(CURSORID) override { return S_OK; }
};

struct MenuSite : IServiceProvider {
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IServiceProvider) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }     // static instance
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP QueryService(REFGUID service, REFIID riid, void** ppv) override {
        static NoWaitCursor none;
        if (service == kIIDWaitCursorManager) return none.QueryInterface(riid, ppv);
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
};

// RAII: the menu's site while it is built and shown (let go of before a command runs: a
// program it starts gets Windows' usual starting cursor)
struct QuietMenu {
    com_ptr<IObjectWithSite> ows;
    QuietMenu(IContextMenu* cm) {
        static MenuSite site;
        if (cm && SUCCEEDED(cm->QueryInterface(IID_PPV_ARGS(ows.put()))) && ows) ows->SetSite(&site);
    }
    ~QuietMenu() { done(); }
    void done() {
        if (ows) ows->SetSite(nullptr);
        ows.reset();
    }
};

// Building a file's menu opens its property store several times (the pin handlers look
// for an app ID), and for audio / video every open runs a Media Foundation parser:
// ~50 ms each for MPEG-TS, 7 opens per menu. No menu verb uses media metadata, so while
// a menu is built those property handlers are shadowed by an in-process class object
// that declines; the shell then falls back to the plain file-system properties.
struct DeclineFactory : IClassFactory {
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }     // static instance
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown*, REFIID, void** ppv) override {
        *ppv = nullptr;
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    STDMETHODIMP LockServer(BOOL) override { return S_OK; }
};

// the property handler of an extension when it is a media one (Media Foundation parsers)
// (asked on the menu threads and the window's)
static std::optional<CLSID> media_property_handler(const std::wstring& ext) {
    static std::mutex mx;
    static std::map<std::wstring, std::optional<CLSID>> cache;
    std::wstring key = ext;
    for (auto& c : key) c = (wchar_t)towlower(c);
    {
        std::lock_guard<std::mutex> lk(mx);
        if (auto it = cache.find(key); it != cache.end()) return it->second;
    }
    std::optional<CLSID> out;
    WCHAR clsid[64]{}, dll[MAX_PATH]{};
    DWORD cb = sizeof(clsid);
    std::wstring sub = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\PropertySystem\\PropertyHandlers\\" + key;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, sub.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, clsid, &cb) == ERROR_SUCCESS) {
        cb = sizeof(dll);
        std::wstring srv = std::wstring(L"CLSID\\") + clsid + L"\\InprocServer32";
        CLSID id;
        if (RegGetValueW(HKEY_CLASSES_ROOT, srv.c_str(), nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, dll, &cb) == ERROR_SUCCESS &&
            SUCCEEDED(CLSIDFromString(clsid, &id))) {
            std::wstring name = PathFindFileNameW(dll);
            for (auto& c : name) c = (wchar_t)towlower(c);
            if (name.rfind(L"mf", 0) == 0 || name == L"msflacdecoder.dll" || name == L"sbe.dll") out = id;
        }
    }
    std::lock_guard<std::mutex> lk(mx);
    cache[key] = out;
    return out;
}

struct MediaPropsOff {
    std::vector<DWORD> cookies;
    MediaPropsOff(IShellFolder* parent, PCUITEMID_CHILD_ARRAY apidl, UINT cidl) {
        static DeclineFactory factory;
        std::vector<CLSID> done;
        for (UINT i = 0; i < cidl && i < 256; ++i) {
            std::wstring name = child_name(parent, apidl[i], SHGDN_INFOLDER | SHGDN_FORPARSING);
            const wchar_t* ext = PathFindExtensionW(name.c_str());
            if (!*ext) continue;
            auto id = media_property_handler(ext);
            if (!id || std::find(done.begin(), done.end(), *id) != done.end()) continue;
            done.push_back(*id);
            DWORD cookie = 0;
            if (SUCCEEDED(CoRegisterClassObject(*id, &factory, CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie)))
                cookies.push_back(cookie);
        }
    }
    ~MediaPropsOff() { for (DWORD c : cookies) CoRevokeClassObject(c); }
};

static std::wstring verb_of(IContextMenu* cm, UINT id) {
    WCHAR verb[128]{};
    if (id < kIdFirst || id > kIdLast) return {};
    if (FAILED(cm->GetCommandString(id - kIdFirst, GCS_VERBW, nullptr,
                                    reinterpret_cast<LPSTR>(verb), ARRAYSIZE(verb))))
        return {};
    return verb;
}

static bool key_down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }

// Ctrl / Shift as the window's thread sees them (GetKeyState is per thread)
static DWORD key_mask() {
    return (key_down(VK_CONTROL) ? CMIC_MASK_CONTROL_DOWN : 0) | (key_down(VK_SHIFT) ? CMIC_MASK_SHIFT_DOWN : 0);
}

static void invoke_id(HWND hwnd, IContextMenu* cm, UINT id, POINT pt, PCIDLIST_ABSOLUTE folder,
                      bool async = true, DWORD keys = key_mask()) {
    // a working directory only where the folder is one on disk (Home's "shell:::{...}" or
    // a search's "search-ms:..." would make a launched program fail to start)
    WCHAR dirBuf[MAX_PATH]{};
    bool haveDir = folder && SHGetPathFromIDListEx(folder, dirBuf, MAX_PATH, GPFIDL_DEFAULT) && dirBuf[0];
    char dirA[MAX_PATH]{};
    if (haveDir) WideCharToMultiByte(CP_ACP, 0, dirBuf, -1, dirA, MAX_PATH, nullptr, nullptr);

    CMINVOKECOMMANDINFOEX ici{};
    ici.cbSize = sizeof(ici);
    ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE | (async ? CMIC_MASK_ASYNCOK : 0) | keys;
    ici.hwnd = hwnd;
    ici.lpVerb  = MAKEINTRESOURCEA(id - kIdFirst);
    ici.lpVerbW = MAKEINTRESOURCEW(id - kIdFirst);
    ici.lpDirectory  = haveDir ? dirA : nullptr;
    ici.lpDirectoryW = haveDir ? dirBuf : nullptr;
    ici.nShow = SW_SHOWNORMAL;
    ici.ptInvoke = pt;
    cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
}

// ------------------------------------------------------------------
// Win11 compact menu: a flyout built from the classic menu's items. Its own
// entries use ids above kIdLast and below the IDM_* range.
// ------------------------------------------------------------------
static const UINT kFlyMore = 0x8001, kFlyNewTab = 0x8002, kFlyNewWindow = 0x8003;
static const UINT kFlyPlay = 0x8004, kFlyEnqueue = 0x8005, kFlyPlaylist = 0x8006, kFlyEditPicture = 0x8007;
static const UINT kFlyNotepad = 0x8008, kFlySyncNow = 0x8009, kFlySyncExclude = 0x800A, kFlySyncVersions = 0x800B;
static const UINT kFlyCustomize = 0x800C;
// (kFlyMore: the classic menu instead - Shift held. The compact menu has no entry for it: Shift
// shows the full menu, the entries it hides included)

struct ShellEntry {
    UINT id = 0;
    std::wstring verb, text;
    HMENU sub = nullptr;            // (none on a remembered entry: see MenuCache)
    HBITMAP bmp = nullptr;          // the item's bitmap, else its check-mark one (7-Zip's logo)
    bool submenu = false;
    bool isDefault = false, disabled = false, checked = false;
};

// a real bitmap, not 0 / HBMMENU_CALLBACK (-1) / the HBMMENU_* system glyphs (1..11);
// handles are 32-bit values that may come sign-extended, so compare as signed
static bool real_bitmap(HBITMAP b) {
    INT_PTR v = (INT_PTR)b;
    return v != 0 && v != -1 && !(v >= 1 && v <= 11);
}

static std::vector<ShellEntry> menu_entries(IContextMenu* cm, HMENU m, int from = 0) {
    std::vector<ShellEntry> out;
    for (int i = from; i < GetMenuItemCount(m); ++i) {
        WCHAR text[256]{};
        MENUITEMINFOW mi{ sizeof(mi) };
        mi.fMask = MIIM_STRING | MIIM_ID | MIIM_SUBMENU | MIIM_FTYPE | MIIM_STATE | MIIM_BITMAP | MIIM_CHECKMARKS;
        mi.dwTypeData = text;
        mi.cch = ARRAYSIZE(text) - 1;
        if (!GetMenuItemInfoW(m, i, TRUE, &mi)) continue;
        if (mi.fType & MFT_SEPARATOR || !text[0]) continue;
        if (!mi.hSubMenu && (mi.wID < kIdFirst || mi.wID > kIdLast)) continue;
        ShellEntry e;
        e.id = mi.wID;
        e.text = text;
        e.sub = mi.hSubMenu;
        e.submenu = e.sub != nullptr;
        if (!e.sub) e.verb = verb_of(cm, e.id);
        if (real_bitmap(mi.hbmpItem)) e.bmp = mi.hbmpItem;
        else if (real_bitmap(mi.hbmpUnchecked)) e.bmp = mi.hbmpUnchecked;
        e.isDefault = (mi.fState & MFS_DEFAULT) != 0;
        e.disabled = (mi.fState & MFS_DISABLED) != 0;
        e.checked = (mi.fState & MFS_CHECKED) != 0;
        out.push_back(std::move(e));
    }
    return out;
}

static const ShellEntry* find_verb(const std::vector<ShellEntry>& items, const wchar_t* verb) {
    for (auto& e : items)
        if (!e.submenu && lstrcmpiW(e.verb.c_str(), verb) == 0) return &e;
    return nullptr;
}

static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

static std::wstring plain_text(const std::wstring& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size() && s[i] != L'\t'; ++i)
        if (s[i] != L'&' || (i + 1 < s.size() && s[i + 1] == L'&' && ++i)) out += s[i];
    return out;
}

static FlyEntry fly_item(UINT id, const std::wstring& text, wchar_t glyph, const wchar_t* accel = L"") {
    FlyEntry f;
    f.id = id;
    f.text = text;
    f.glyph = glyph;
    f.accel = accel;
    f.key = menu_plain_text(text);
    return f;
}

static FlyEntry fly_from(const ShellEntry& e, wchar_t glyph, const wchar_t* accel = L"", bool appIcon = false) {
    FlyEntry f = fly_item(e.id, e.text, glyph, accel);
    if (!e.verb.empty()) f.key = e.verb;
    if (f.accel.empty())
        if (size_t tab = e.text.find(L'\t'); tab != std::wstring::npos) f.accel = e.text.substr(tab + 1);
    if (e.submenu) { f.kind = FlyEntry::Submenu; f.sub = e.sub; }   // (no sub yet: opens once the menu is built)
    if (appIcon && e.bmp) { f.bitmap = e.bmp; f.glyph = 0; }   // an app's own icon
    else if (!glyph) f.bitmap = e.bmp;
    f.disabled = e.disabled;
    f.checked = e.checked;
    return f;
}

static void fly_separator(std::vector<FlyEntry>& list) {
    if (!list.empty() && list.back().kind != FlyEntry::Separator) {
        FlyEntry s;
        s.kind = FlyEntry::Separator;
        list.push_back(s);
    }
}

static void fly_finish(std::vector<FlyEntry>& list) {
    fly_separator(list);
    list.push_back(fly_item(kFlyCustomize, L"Customize this menu...", L'\xE771'));
    list.back().key.clear();                         // (never hidden: the way back)
}

// an icon-row button's name: its tooltip without the shortcut ("Cut (Ctrl+X)": "Cut")
static std::wstring button_name(const FlyButton& b) { return b.tip.substr(0, b.tip.find(L" (")); }

// the user's hidden entries (`rules`: settings' [contextmenu] hide lines, read once per menu)
// taken out; the separators left at the top or doubled go too
static void fly_hide(const std::vector<std::wstring>& rules, std::vector<FlyButton>& row, std::vector<FlyEntry>& list) {
    if (rules.empty()) return;
    row.erase(std::remove_if(row.begin(), row.end(),
                             [&](const FlyButton& b) { return !b.key.empty() && menu_rule_hides(rules, b.key, button_name(b)); }),
              row.end());
    std::vector<FlyEntry> kept;
    for (auto& e : list) {
        if (e.kind == FlyEntry::Separator) {
            if (!kept.empty() && kept.back().kind != FlyEntry::Separator) kept.push_back(e);
        } else if (e.key.empty() || !menu_rule_hides(rules, e.key, e.text)) {
            kept.push_back(e);
        }
    }
    while (!kept.empty() && kept.back().kind == FlyEntry::Separator) kept.pop_back();
    list.swap(kept);
}

// the user's order (settings' [contextmenu] row / order lines) applied to a menu as built
// (before fly_finish): the buttons and entries moved, the dividing lines theirs
static void fly_order(const MenuLayout& layout, std::vector<FlyButton>& row, std::vector<FlyEntry>& list) {
    if (!layout.row.empty()) {
        std::vector<MenuChoice> items;
        for (auto& b : row) items.push_back({ b.key, button_name(b) });
        std::vector<FlyButton> out;
        for (auto& p : menu_layout_apply(layout.row, items)) out.push_back(row[p.index]);
        row.swap(out);
    }
    if (layout.entries.empty()) return;
    std::vector<MenuChoice> items;
    std::vector<const FlyEntry*> entries;
    bool line = false;
    for (auto& e : list) {
        if (e.kind == FlyEntry::Separator) { line = true; continue; }
        items.push_back({ e.key, menu_plain_text(e.text), true, line && !entries.empty() });
        entries.push_back(&e);
        line = false;
    }
    std::vector<FlyEntry> out;
    for (auto& p : menu_layout_apply(layout.entries, items)) {
        if (p.divider) fly_separator(out);           // (none at the top)
        out.push_back(*entries[p.index]);
    }
    list.swap(out);
}

// what the user made of the compact menu: its hidden entries and its order (read once per menu)
struct MenuPrefs {
    std::vector<std::wstring> hidden;
    MenuLayout layout;
};
static MenuPrefs menu_prefs() { return { settings_menu_hidden(), settings_menu_layout() }; }

// "Customize this menu...": the checklist of everything the menu has (`row`, `list`: as
// built - in the built-in order, nothing hidden; the checklist puts the user's order on it);
// true when the choices changed
static bool fly_customize(HWND hwnd, const std::vector<FlyButton>& row, const std::vector<FlyEntry>& list) {
    std::vector<std::wstring> rules = settings_menu_hidden();
    std::vector<MenuChoice> buttons, entries;
    for (auto& b : row)
        if (!b.key.empty()) buttons.push_back({ b.key, button_name(b), !menu_rule_hides(rules, b.key, button_name(b)) });
    bool line = false;
    for (auto& e : list) {
        if (e.kind == FlyEntry::Separator) { line = true; continue; }
        if (!e.key.empty())
            entries.push_back({ e.key, menu_plain_text(e.text), !menu_rule_hides(rules, e.key, e.text), line && !entries.empty() });
        line = false;
    }
    return menu_customize(hwnd, buttons, entries);
}

// settings' [contextmenu] promotions: "<text or verb>[|<icon file>[,<index>]]"
struct Promotion { std::wstring match, iconFile; int iconIndex = 0; };

static std::vector<Promotion> promotions() {
    std::vector<Promotion> out;
    for (const std::wstring& line : settings_menu_promotions()) {
        Promotion p;
        size_t bar = line.find(L'|');
        p.match = lower(plain_text(line.substr(0, bar)));
        if (bar != std::wstring::npos) {
            std::wstring icon = line.substr(bar + 1);
            size_t comma = icon.rfind(L',');
            if (comma != std::wstring::npos && comma + 1 < icon.size() &&
                (iswdigit(icon[comma + 1]) || icon[comma + 1] == L'-')) {
                p.iconIndex = _wtoi(icon.c_str() + comma + 1);
                icon.resize(comma);
            }
            WCHAR exp[MAX_PATH]{};
            if (ExpandEnvironmentStringsW(icon.c_str(), exp, MAX_PATH)) icon = exp;
            p.iconFile = icon;
        }
        if (!p.match.empty()) out.push_back(std::move(p));
    }
    return out;
}

static bool promoted(const ShellEntry& e, const Promotion& p) {
    return lower(plain_text(e.text)).find(p.match) != std::wstring::npos ||
           (!e.verb.empty() && lower(e.verb) == p.match);
}

// The user's promoted items (settings' [contextmenu]), in menu order: they head the
// compact menu, right under the icon row. Icons loaded for them land in `icons` (caller
// frees); the entries taken go to `used` so the app verbs below don't list them again.
static void fly_promoted(std::vector<FlyEntry>& list, const std::vector<ShellEntry>& items,
                         std::vector<HICON>& icons, std::vector<const ShellEntry*>& used) {
    std::vector<Promotion> promo = promotions();
    for (auto& e : items) {
        auto p = std::find_if(promo.begin(), promo.end(), [&](const Promotion& p) { return promoted(e, p); });
        if (p == promo.end()) continue;
        FlyEntry f = fly_from(e, 0);
        if (!p->iconFile.empty()) {
            HICON ic = nullptr;
            UINT got = PrivateExtractIconsW(p->iconFile.c_str(), p->iconIndex, S(16), S(16), &ic, nullptr, 1, 0);
            if (got && got != 0xFFFFFFFF && ic) {
                icons.push_back(ic);
                f.icon = ic;
                f.bitmap = nullptr;
            }
        }
        list.push_back(f);
        used.push_back(&e);
    }
    // Windows Terminal's "Open in Terminal" (folders, backgrounds) joins them, with its icon
    for (auto& e : items)
        if (!e.submenu && lower(e.verb).find(L"terminal") != std::wstring::npos &&
            std::find(used.begin(), used.end(), &e) == used.end()) {
            list.push_back(fly_from(e, L'\xE756', L"", true));
            used.push_back(&e);
        }
    fly_separator(list);
}

// verbs from installed apps that Win11 lists in the compact menu
static void fly_app_verbs(std::vector<FlyEntry>& list, const std::vector<ShellEntry>& items,
                          std::vector<const ShellEntry*>& used) {
    fly_separator(list);
    auto taken = [&](const ShellEntry* e) { return std::find(used.begin(), used.end(), e) != used.end(); };
    static const struct { const wchar_t* verb; wchar_t glyph; } kApp[] = {
        { L"edit", L'\xE70F' }, { L"print", L'\xE749' }, { L"setdesktopwallpaper", L'\xE91B' },
        { L"rotate90", L'\xE7AD' }, { L"rotate270", L'\xE7AD' },
    };
    for (auto& a : kApp)
        if (auto e = find_verb(items, a.verb); e && !taken(e)) {
            list.push_back(fly_from(*e, a.glyph));
            used.push_back(e);
        }
    for (auto& e : items)
        if (!taken(&e) && lower(e.verb) == L"runas" && lower(e.text).find(L"administrator") != std::wstring::npos) {
            list.push_back(fly_from(e, L'\xE7EF'));
            used.push_back(&e);
        }
}

// Shell handlers supply localized labels and command IDs, and may omit canonical verbs.
// Keep every remaining named action, including namespace-specific verbs and native submenus.
static void fly_other_commands(std::vector<FlyEntry>& list, const std::vector<ShellEntry>& items,
                               const std::vector<const ShellEntry*>& used) {
    bool first = true;
    for (auto& e : items) {
        if (std::find(used.begin(), used.end(), &e) != used.end()) continue;
        if (first) { fly_separator(list); first = false; }
        list.push_back(fly_from(e, 0));
    }
}

// what the app adds to an item menu: `folder` (Open in new tab / window), `media` (Play...),
// `picture`: one picture chosen (Edit picture); `text`: files (Edit in Explorer Plus);
// `sync`: the sync entries (items inside a sync folder)
struct AppEntries {
    bool folder = false, picture = false, text = false;
    PlayerOffer media = PlayerOffer::None;
    SyncMenu sync;
};

// The compact menu's row and entries, from the shell menu's `items`, in the user's order with
// those they hid left out (`prefs`; null: as built, all kept - the checklist's). Icons loaded
// for it land in `icons` (caller frees).
static void item_flyout(const std::vector<ShellEntry>& items, const AppEntries& app, std::vector<HICON>& icons,
                        std::vector<FlyButton>& row, std::vector<FlyEntry>& list, const MenuPrefs* prefs) {
    bool folder = app.folder, picture = app.picture, text = app.text;
    PlayerOffer media = app.media;
    const SyncMenu& sync = app.sync;
    static const struct { const wchar_t* verb; wchar_t glyph; const wchar_t* tip; } kRow[] = {
        { L"cut", L'\xE8C6', L"Cut (Ctrl+X)" }, { L"copy", L'\xE8C8', L"Copy (Ctrl+C)" },
        { L"rename", L'\xE8AC', L"Rename (F2)" }, { L"Windows.ModernShare", L'\xE72D', L"Share" },
        { L"delete", L'\xE74D', L"Delete (Delete)" },
    };
    for (auto& b : kRow)
        if (auto e = find_verb(items, b.verb)) row.push_back({ e->id, b.glyph, b.tip, e->disabled, e->verb });

    std::vector<const ShellEntry*> used;
    fly_promoted(list, items, icons, used);
    // (an item the user promoted is listed up there only)
    auto taken = [&](const ShellEntry* e) { return std::find(used.begin(), used.end(), e) != used.end(); };
    for (auto& e : items)
        if (e.isDefault && !e.submenu) {
            if (taken(&e)) break;
            list.push_back(fly_from(e, L'\xE8E5'));
            list.back().bold = true;
            used.push_back(&e);
            break;
        }
    if (folder) {
        list.push_back(fly_item(kFlyNewTab, L"Open in new tab", L'\xE7C3'));
        list.push_back(fly_item(kFlyNewWindow, L"Open in new window", L'\xE8A7'));
    }
    if (media != PlayerOffer::None) {      // (named apart from a media app's own Play / Add to play queue verbs)
        if (media == PlayerOffer::View) list.push_back(fly_item(kFlyPlay, L"View in Explorer Plus", L'\xE8B9'));
        else list.push_back(fly_item(kFlyPlay, L"Play in Explorer Plus", L'\xE768'));
        list.push_back(fly_item(kFlyEnqueue, L"Queue in Explorer Plus", L'\xE710'));
        if (media == PlayerOffer::Play) list.push_back(fly_item(kFlyPlaylist, L"Create playlist...", L'\xEA37'));
    }
    if (picture) list.push_back(fly_item(kFlyEditPicture, L"Edit picture", L'\xE70F'));
    if (text) list.push_back(fly_item(kFlyNotepad, L"Edit in Explorer Plus", L'\xE70B'));
    if (sync.syncNow) list.push_back(fly_item(kFlySyncNow, L"Sync now", L'\xE895'));
    if (sync.versions) list.push_back(fly_item(kFlySyncVersions, L"Version history...", L'\xE81C'));
    if (sync.exclude) list.push_back(fly_item(kFlySyncExclude, L"Exclude from sync", L'\xE8D8'));
    if (sync.include) list.push_back(fly_item(kFlySyncExclude, L"Include in sync", L'\xE895'));
    for (auto& e : items)
        if (e.submenu && plain_text(lower(e.text)).rfind(L"open with", 0) == 0) {
            if (!taken(&e)) { list.push_back(fly_from(e, L'\xE7AC')); used.push_back(&e); }
            break;
        }
    static const struct { const wchar_t* verb; wchar_t glyph; const wchar_t* accel; } kCore[] = {
        { L"empty", L'\xE74D', L"" }, { L"manage", L'\xE713', L"" },
        { L"pintohome", L'\xE718', L"" }, { L"unpinfromhome", L'\xE77A', L"" },
        { L"pintohomefile", L'\xE734', L"" }, { L"unpinfromhomefile", L'\xE8D9', L"" },
        { L"PinToStartScreen", L'\xE718', L"" }, { L"copyaspath", L'\xE71B', L"Ctrl+Shift+C" },
        { L"properties", L'\xE90F', L"Alt+Enter" },
    };
    for (auto& c : kCore)
        if (auto e = find_verb(items, c.verb); e && !taken(e)) {
            list.push_back(fly_from(*e, c.glyph, c.accel));
            used.push_back(e);
        }
    fly_app_verbs(list, items, used);
    for (auto& b : kRow)
        if (auto e = find_verb(items, b.verb)) used.push_back(e);
    if (folder) {
        if (auto e = find_verb(items, L"opennewtab")) used.push_back(e);
        if (auto e = find_verb(items, L"opennewwindow")) used.push_back(e);
    }
    fly_other_commands(list, items, used);
    if (prefs) fly_order(prefs->layout, row, list);
    fly_finish(list);
    if (prefs) fly_hide(prefs->hidden, row, list);
}

// The compact flyout (`flyout` builds and tracks it), or with `classic` (Shift held:
// Shift+right-click, Shift+F10) the classic menu `m` - built with CMF_EXTENDED then, the full
// one. (`classic`: the Shift read once, the one `m` was built by - read again here it could
// have changed meanwhile, and the menu shown wouldn't be the one built.)
template <class Flyout>
static UINT track(HWND hwnd, IContextMenu* cm, HMENU m, POINT pt, bool classic, Flyout&& flyout) {
    ActiveMenu active(cm);
    if (!classic) return flyout();
    return TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr);
}

static UINT track(HWND hwnd, IContextMenu* cm, HMENU m, POINT pt) {
    return track(hwnd, cm, m, pt, true, [] { return 0u; });
}

static HRESULT item_menu(HWND hwnd, IShellFolder* parent, PCIDLIST_ABSOLUTE folderAbs,
                         PCUITEMID_CHILD_ARRAY apidl, UINT cidl, com_ptr<IContextMenu>& cm) {
    HRESULT hr = parent->GetUIObjectOf(hwnd, cidl, apidl, IID_IContextMenu, nullptr, (void**)cm.put());
    if (SUCCEEDED(hr) && cm) return hr;
    DEFCONTEXTMENU dcm{};
    dcm.hwnd = hwnd;
    dcm.psf = parent;
    dcm.pidlFolder = folderAbs;
    dcm.cidl = cidl;
    dcm.apidl = apidl;
    return SHCreateDefaultContextMenu(&dcm, IID_PPV_ARGS(cm.put()));
}

// is the single item a browsable folder (not an archive)?
static bool is_plain_folder(IShellFolder* parent, PCUITEMID_CHILD child) {
    SFGAOF a = SFGAO_FOLDER | SFGAO_STREAM;
    if (FAILED(parent->GetAttributesOf(1, &child, &a))) return false;
    return (a & SFGAO_FOLDER) && !(a & SFGAO_STREAM);
}

enum class MenuSource { List, Tree };

// verbs that never touch the files themselves (the preview can stay)
static bool verb_keeps_files(const std::wstring& verb) {
    static const wchar_t* const kKeep[] = {
        L"properties", L"copyaspath", L"pintohome", L"unpinfromhome", L"pintohomefile",
        L"unpinfromhomefile", L"PinToStartScreen", L"Windows.ModernShare", L"Windows.Share",
    };
    for (auto k : kKeep)
        if (lstrcmpiW(verb.c_str(), k) == 0) return true;
    return false;
}

// ------------------------------------------------------------------
// The menu thread. Building an item's menu (QueryContextMenu: the file type's verbs and
// every shell extension's handler) reads the registry thousands of times: ~4,800 calls for
// one file's menu. Where security software checks each registry access that takes long, and
// on the window's thread it froze the window and held the menu back. So the menu is built on
// a thread of its own while the compact menu shows (with the entries the same kind of
// selection had last time) and takes the real ones when they come. The shell's menu is that
// thread's COM object: everything that touches it runs there.
// ------------------------------------------------------------------
static const UINT kRunSent = WM_APP + 1, kRunPosted = WM_APP + 2;   // lp: std::function<void()>*

// A menu thread. One a handler holds up (hung, or a dialog it shows still open) is left to it:
// the next menus are built on another (a few at most), not queued behind it for good.
struct MenuThread {
    HWND wnd = nullptr;
    std::atomic<ULONGLONG> busySince{ 0 };          // what runs there began then (0: idle)
    int depth = 0;                                  // (its own thread's: runs within runs)
};
static std::vector<MenuThread*> s_menuThreads;      // (the window's thread's; never freed)
// (busy this long: not waited behind - as long as the first wait for a menu. A menu builds in
// well under it, and a new thread builds its first as fast (the warm-up is the process's); one
// queued behind a hung handler wouldn't come at all)
static const ULONGLONG kStuckMs = 250;
static const size_t kMaxMenuThreads = 6;

static LRESULT CALLBACK menu_thread_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg != kRunSent && msg != kRunPosted) return DefWindowProcW(h, msg, wp, lp);
    auto* t = (MenuThread*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (t && t->depth++ == 0) t->busySince = GetTickCount64() | 1;
    if (msg == kRunSent) {
        (*(std::function<void()>*)lp)();
    } else {
        std::unique_ptr<std::function<void()>> fn((std::function<void()>*)lp);
        (*fn)();
    }
    if (t && --t->depth == 0) t->busySince = 0;
    return 0;
}

static MenuThread* start_menu_thread() {
    HANDLE up = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!up) return nullptr;
    auto* t = new MenuThread;
    try {
        std::thread([up, t] {
            OleInit ole;                 // (the shell's Cut / Copy put a data object on the clipboard from here)
            HWND wnd = nullptr;
            if (ole.ok()) {
                WNDCLASSW wc{};
                wc.lpfnWndProc = menu_thread_proc;
                wc.hInstance = g_hinst;
                wc.lpszClassName = L"ExplorerPlusMenuThread";
                RegisterClassW(&wc);         // (the second thread's: already there)
                wnd = CreateWindowExW(0, wc.lpszClassName, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_hinst, nullptr);
                if (wnd) SetWindowLongPtrW(wnd, GWLP_USERDATA, (LONG_PTR)t);
            }
            t->wnd = wnd;
            SetEvent(up);
            if (!wnd) return;
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }).detach();
    } catch (...) {
        CloseHandle(up);
        delete t;
        return nullptr;
    }
    WaitForSingleObject(up, INFINITE);
    CloseHandle(up);
    if (!t->wnd) { delete t; return nullptr; }      // (its thread has ended)
    return t;
}

// a menu thread's window for the next menu: an idle one, else one busy only a moment (it
// is queued behind that), else a new one (the threads start on first use); nullptr: none
static HWND menu_thread() {
    ULONGLONG now = GetTickCount64();
    HWND busy = nullptr;
    for (MenuThread* t : s_menuThreads) {
        ULONGLONG since = t->busySince;
        if (!since) return t->wnd;
        if (!busy && now - since < kStuckMs) busy = t->wnd;
    }
    if (busy) return busy;
    if (s_menuThreads.size() < kMaxMenuThreads) {
        if (MenuThread* t = start_menu_thread()) {
            if (!s_menuThreads.empty()) perf_event("menu.thread_stuck", -1, (long long)s_menuThreads.size());
            s_menuThreads.push_back(t);
            return t->wnd;
        }
    }
    return s_menuThreads.empty() ? nullptr : s_menuThreads.back()->wnd;
}

// One item menu: built, tracked, invoked and let go of on the menu thread - or, `local`, on
// the window's (search results: their items belong to the search's own folder object).
struct MenuJob {
    bool local = false;
    HWND thread = nullptr;                           // its menu thread's window (not local)
    HWND owner = nullptr;
    PIDLIST_ABSOLUTE folder = nullptr;               // owned
    std::vector<PITEMID_CHILD> items;                // owned
    UINT flags = 0;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // built (or failed)
    // set before `ready`, read after it
    HMENU menu = nullptr;                            // nullptr: there is no menu
    std::vector<ShellEntry> entries;
    // the menu thread's
    com_ptr<IContextMenu> cm;
    com_ptr<IContextMenu2> cm2;
    com_ptr<IContextMenu3> cm3;
    std::unique_ptr<QuietMenu> quiet;
    // (the menu thread's) the handler in use: building, a message, a command. Let go of
    // meanwhile (a handler's dialog runs a message loop, which runs what was posted): once done
    int busy = 0;
    bool releasePending = false;
    ~MenuJob() {
        if (menu) DestroyMenu(menu);
        for (auto c : items) CoTaskMemFree(c);
        CoTaskMemFree(folder);
        if (ready) CloseHandle(ready);
    }
};

// the item menu being shown: its menu messages go to the handler
static std::shared_ptr<MenuJob> s_job;

// on the menu's thread, waited for
static void run_sent(MenuJob& j, std::function<void()> fn) {
    if (j.local) fn();
    else SendMessageW(j.thread, kRunSent, 0, (LPARAM)&fn);
}

// on the menu's thread, in order, the caller going on
static bool run_posted(MenuJob& j, std::function<void()> fn) {
    if (j.local) { fn(); return true; }
    auto* p = new std::function<void()>(std::move(fn));
    if (PostMessageW(j.thread, kRunPosted, 0, (LPARAM)p)) return true;
    delete p;
    return false;
}

static void release_handler(MenuJob& j) {
    j.quiet.reset();
    j.cm3.reset();
    j.cm2.reset();
    j.cm.reset();
}

struct JobBusy {
    MenuJob& j;
    explicit JobBusy(MenuJob& job) : j(job) { ++j.busy; }
    ~JobBusy() {
        if (--j.busy == 0 && j.releasePending) {
            j.releasePending = false;
            release_handler(j);
        }
    }
};

static void build_menu(MenuJob& j, IShellFolder* parentHere = nullptr) {
    JobBusy busy(j);
    double t0 = perf_now();
    com_ptr<IShellFolder> parent;
    if (parentHere) {
        parentHere->AddRef();
        parent.attach(parentHere);
    } else {
        bind_list(j.folder, IID_PPV_ARGS(parent.put()));
    }
    auto apidl = (PCUITEMID_CHILD_ARRAY)j.items.data();
    UINT cidl = (UINT)j.items.size();
    if (parent && SUCCEEDED(item_menu(j.owner, parent.get(), j.folder, apidl, cidl, j.cm)) && j.cm) {
        perf_event("menu.create", perf_now() - t0);
        j.quiet = std::make_unique<QuietMenu>(j.cm.get());
        HMENU m = CreatePopupMenu();
        HRESULT hr = E_OUTOFMEMORY;
        t0 = perf_now();
        if (m) {
            MediaPropsOff fast(parent.get(), apidl, cidl);
            hr = j.cm->QueryContextMenu(m, 0, kIdFirst, kIdLast, j.flags);
        }
        // (tests: EXPLORERPLUS_MENU_DELAY=<ms> makes this PC as slow as one that checks each registry access)
        static const DWORD delay = [] {
            WCHAR test[4]{}, v[16]{};
            if (GetEnvironmentVariableW(L"EXPLORERPLUS_TEST", test, 4) != 1 || test[0] != L'1') return (DWORD)0;
            return GetEnvironmentVariableW(L"EXPLORERPLUS_MENU_DELAY", v, 16) ? (DWORD)_wtoi(v) : 0;
        }();
        if (delay) Sleep(delay);
        if (SUCCEEDED(hr)) {
            perf_event("menu.query", perf_now() - t0, GetMenuItemCount(m));
            t0 = perf_now();
            j.entries = menu_entries(j.cm.get(), m);
            if (perf_on()) {      // (which handlers a PC adds: "7-Zip|...|properties")
                std::wstring verbs;
                for (auto& e : j.entries) verbs += (e.verb.empty() ? plain_text(e.text) : e.verb) + L"|";
                perf_event("menu.entries", perf_now() - t0, (long long)j.entries.size(), verbs.c_str());
            }
            if (FAILED(j.cm->QueryInterface(IID_PPV_ARGS(j.cm3.put()))) || !j.cm3)
                j.cm->QueryInterface(IID_PPV_ARGS(j.cm2.put()));
            j.menu = m;
        } else if (m) {
            DestroyMenu(m);
        }
    }
    if (j.ready) SetEvent(j.ready);
}

static bool menu_built(const MenuJob& j) { return !j.ready || WaitForSingleObject(j.ready, 0) == WAIT_OBJECT_0; }

static const DWORD kWaitRemembered = 50;   // a menu built this soon shows complete (no entries change)...
static const DWORD kWaitFirst = 250;       // ... else what the kind of selection had, or the app's entries
static const DWORD kWaitChosen = 60000;    // an entry chosen before its menu was built

// waits up to `ms` for the menu, answering messages sent meanwhile (the handlers on the menu
// thread may send the window some). A long wait: the windows are painted, the window isn't
// marked "not responding" (Windows does that to one that looks at no message for 5 s), and
// the pointer says it's working. Nothing else is handled meanwhile (input, timers).
static bool wait_menu(MenuJob& j, DWORD ms) {
    ULONGLONG start = GetTickCount64(), end = start + ms;
    bool busyCursor = false;
    HCURSOR old = nullptr;
    bool built = true;
    while (!menu_built(j)) {
        ULONGLONG now = GetTickCount64();
        if (now >= end) { built = false; break; }
        if (!busyCursor && ms > kWaitFirst && now - start >= 300) {
            busyCursor = true;
            old = SetCursor(LoadCursorW(nullptr, IDC_APPSTARTING));
        }
        DWORD slice = (DWORD)std::min<ULONGLONG>(end - now, 100);
        MsgWaitForMultipleObjectsEx(1, &j.ready, slice, QS_SENDMESSAGE | QS_PAINT, 0);
        MSG m;
        PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        for (int n = 0; n < 32 && PeekMessageW(&m, nullptr, WM_PAINT, WM_PAINT, PM_REMOVE); ++n) DispatchMessageW(&m);
    }
    if (busyCursor) SetCursor(old);
    return built;
}

static bool job_active() { return s_job != nullptr; }

// `m` is the item menu or one of its submenus (not the app's own, nor the system menu)
static bool in_menu(HMENU root, HMENU m, int depth = 0) {
    if (!root || !m) return false;
    if (root == m) return true;
    if (depth > 8) return false;
    int n = GetMenuItemCount(root);
    for (int i = 0; i < n && i < 512; ++i)
        if (HMENU sub = GetSubMenu(root, i); sub && in_menu(sub, m, depth + 1)) return true;
    return false;
}

static bool job_menu_msg(UINT msg, WPARAM wp, LPARAM lp, LRESULT* result) {
    MenuJob& j = *s_job;
    if (!menu_built(j) || !j.menu) return false;
    // only what is about the item menu goes to its handler (each one a call to its thread)
    switch (msg) {
        case WM_INITMENUPOPUP: if (!in_menu(j.menu, (HMENU)wp)) return false; break;
        case WM_MENUCHAR: if (!in_menu(j.menu, (HMENU)lp)) return false; break;
        case WM_DRAWITEM: {
            auto* d = (const DRAWITEMSTRUCT*)lp;
            if (!d || d->CtlType != ODT_MENU || !in_menu(j.menu, (HMENU)d->hwndItem)) return false;
            break;
        }
        case WM_MEASUREITEM: {
            auto* mi = (const MEASUREITEMSTRUCT*)lp;
            if (!mi || mi->CtlType != ODT_MENU || mi->itemID < kIdFirst || mi->itemID > kIdLast) return false;
            break;
        }
    }
    bool done = false;
    run_sent(j, [&] {
        JobBusy busy(j);
        done = forward_menu_msg(j.cm3.get(), j.cm2.get(), msg, wp, lp, result);
    });
    return done;
}

static std::wstring job_verb(MenuJob& j, UINT id) {
    for (auto& e : j.entries)
        if (e.id == id && !e.submenu) return e.verb;
    std::wstring verb;                               // (one from a submenu)
    run_sent(j, [&] {
        JobBusy busy(j);
        if (j.cm) verb = verb_of(j.cm.get(), id);
    });
    return verb;
}

// runs the menu's command `id` on the menu thread; `after` then runs on the window's
static void invoke_job(const std::shared_ptr<MenuJob>& j, UINT id, POINT pt, PCIDLIST_ABSOLUTE folder,
                       AsyncHandler after = nullptr) {
    std::shared_ptr<std::remove_pointer_t<PIDLIST_ABSOLUTE>> dir(folder ? pidl_clone(folder) : nullptr, [](PIDLIST_ABSOLUTE p) { CoTaskMemFree(p); });
    DWORD keys = key_mask();
    run_posted(*j, [j, id, pt, dir, keys, after] {
        JobBusy busy(*j);
        j->quiet.reset();                            // (a program it starts gets Windows' usual starting cursor)
        if (j->cm) invoke_id(j->owner, j->cm.get(), id, pt, dir.get(), true, keys);
        if (after) post_async(after, nullptr);
    });
}

// the handler let go of on its thread, once the menu is done with (after a command it runs)
struct JobScope {
    std::shared_ptr<MenuJob> j;
    ~JobScope() {
        if (s_job == j) s_job.reset();
        bool posted = run_posted(*j, [j = j] {
            if (j->busy) j->releasePending = true;  // (in use further up this thread: once done)
            else release_handler(*j);
        });
        // (its thread takes no more: the handler's objects aren't let go of here, on a thread
        // that isn't theirs - left as they are)
        if (!posted) new std::shared_ptr<MenuJob>(j);
    }
};

// The entries each kind of selection had (its file types; one item or several; list or
// tree): the next such menu shows them at once, until its own are built. The bitmaps are
// copies (a handler's own go with its menu); a submenu has no handle (it opens once built).
static std::map<std::wstring, std::vector<ShellEntry>> s_menuCache;

static void free_entries(std::vector<ShellEntry>& v) {
    for (auto& e : v)
        if (e.bmp) DeleteObject(e.bmp);
    v.clear();
}

static void remember_entries(const std::wstring& kind, const std::vector<ShellEntry>& entries) {
    if (s_menuCache.size() >= 64 && !s_menuCache.count(kind)) {
        for (auto& [k, v] : s_menuCache) free_entries(v);
        s_menuCache.clear();
    }
    std::vector<ShellEntry> copy = entries;
    for (auto& e : copy) {
        e.id = 0;
        e.sub = nullptr;
        if (e.bmp) e.bmp = (HBITMAP)CopyImage(e.bmp, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    }
    auto& slot = s_menuCache[kind];
    free_entries(slot);
    slot = std::move(copy);
}

static std::wstring selection_kind(IShellFolder* parent, PCUITEMID_CHILD_ARRAY apidl, UINT cidl, MenuSource src, UINT flags) {
    std::vector<std::wstring> kinds;
    for (UINT i = 0; i < cidl && kinds.size() < 32; ++i) {
        SFGAOF a = SFGAO_FOLDER | SFGAO_STREAM | SFGAO_FILESYSTEM;
        if (FAILED(parent->GetAttributesOf(1, &apidl[i], &a))) a = 0;
        std::wstring k;
        if (!(a & SFGAO_FILESYSTEM)) k = L"?" + child_name(parent, apidl[i], SHGDN_INFOLDER | SHGDN_FORPARSING);  // (This PC, ...)
        else if ((a & SFGAO_FOLDER) && !(a & SFGAO_STREAM)) k = L"<folder>";
        else k = lower(PathFindExtensionW(child_name(parent, apidl[i], SHGDN_INFOLDER | SHGDN_FORPARSING).c_str()));
        if (std::find(kinds.begin(), kinds.end(), k) == kinds.end()) kinds.push_back(k);
    }
    std::sort(kinds.begin(), kinds.end());
    std::wstring s = (src == MenuSource::Tree ? L"tree " : L"list ") + std::to_wstring(flags) + (cidl > 1 ? L" many" : L" one");
    for (auto& k : kinds) s += L"|" + k;
    return s;
}

// The compact menu's shell entries carry ids of their own (an entry shown before its menu
// was built has none there yet): kFlyShell + their index in what it shows.
static const UINT kFlyShell = 0x8100, kFlyShellEnd = 0x8F00;

static std::vector<ShellEntry> numbered(const std::vector<ShellEntry>& entries) {
    std::vector<ShellEntry> out;
    for (auto& e : entries) {
        if (kFlyShell + out.size() >= kFlyShellEnd) break;
        out.push_back(e);
        out.back().id = kFlyShell + (UINT)(out.size() - 1);
    }
    return out;
}

// the built menu's id for an entry the compact menu showed (0: it has no such entry)
static UINT built_id(const MenuJob& j, const ShellEntry& shown) {
    UINT id = 0;
    for (auto& e : j.entries) {
        if (e.submenu || e.text != shown.text || lstrcmpiW(e.verb.c_str(), shown.verb.c_str()) != 0) continue;
        if (id || e.disabled) return 0;    // a remembered choice must still be enabled and unambiguous
        id = e.id;
    }
    return id;
}

// the list's selection is still the items the menu was built for (in any order): the verbs that
// act on the selection itself only run then, not on whatever is picked by now
static bool selection_is_menus_items(IShellFolder* parent, PCUITEMID_CHILD_ARRAY apidl, UINT cidl) {
    auto live = list_selected_pidls();
    if (live.size() != cidl) return false;
    auto same = [&](PCUITEMID_CHILD a, PCUITEMID_CHILD b) {
        HRESULT r = parent->CompareIDs(SHCIDS_CANONICALONLY, reinterpret_cast<PCIDLIST_ABSOLUTE>(a), reinterpret_cast<PCIDLIST_ABSOLUTE>(b));
        return SUCCEEDED(r) && (SHORT)HRESULT_CODE(r) == 0;
    };
    for (UINT i = 0; i < cidl; ++i)
        if (std::none_of(live.begin(), live.end(), [&](PCITEMID_CHILD c) { return same(c, apidl[i]); })) return false;
    return true;
}

static void show_cm(HWND hwnd, POINT pt, IShellFolder* parent, PCIDLIST_ABSOLUTE folderAbs,
                    PCUITEMID_CHILD_ARRAY apidl, UINT cidl, MenuSource src) {
    auto job = std::make_shared<MenuJob>();
    job->owner = hwnd;
    job->folder = pidl_clone(folderAbs);
    for (UINT i = 0; i < cidl; ++i) job->items.push_back(pidl_clone_child(apidl[i]));
    job->flags = CMF_NORMAL | CMF_EXPLORE | CMF_CANRENAME;
    bool classic = key_down(VK_SHIFT);               // Shift+right-click: the classic menu, its extended verbs too
    if (classic) job->flags |= CMF_EXTENDED;
    job->local = !job->ready || search_is_results(folderAbs) || !(job->thread = menu_thread());
    JobScope scope{ job };
    if (job->local) build_menu(*job, parent);
    else if (!run_posted(*job, [job] { build_menu(*job); })) SetEvent(job->ready);
    double t0 = perf_now();

    // (meanwhile) what the app adds
    AppEntries app;
    app.folder = cidl == 1 && is_plain_folder(parent, apidl[0]);
    // the folder itself; one found by a search at its real location (as double-click does)
    auto full = [&]() {
        PIDLIST_ABSOLUTE f = ILCombine(folderAbs, apidl[0]);
        if (f && search_is_results(folderAbs))
            if (PIDLIST_ABSOLUTE real = search_real_location(f)) { CoTaskMemFree(f); f = real; }
        return f;
    };
    // files (and folders) the media player plays: Play / Add to play queue
    std::vector<MediaItem> media;
    if (src == MenuSource::List && cidl <= 1000) {
        for (UINT i = 0; i < cidl; ++i) {
            SFGAOF a = SFGAO_FOLDER | SFGAO_STREAM | SFGAO_FILESYSTEM;
            if (FAILED(parent->GetAttributesOf(1, &apidl[i], &a)) || !(a & SFGAO_FILESYSTEM)) continue;
            bool dir = (a & SFGAO_FOLDER) && !(a & SFGAO_STREAM);
            PIDLIST_ABSOLUTE f = ILCombine(folderAbs, apidl[i]);
            if (f && search_is_results(folderAbs))
                if (PIDLIST_ABSOLUTE real = search_real_location(f)) { CoTaskMemFree(f); f = real; }
            PWSTR path = nullptr;
            if (f && SUCCEEDED(SHGetNameFromIDList(f, SIGDN_FILESYSPATH, &path)) && path) {
                media.push_back({ path, dir });
                CoTaskMemFree(path);
            }
            CoTaskMemFree(f);
        }
        app.media = player_offer(media);
    }
    // (a picture: drawn on and written, by the picture editor)
    app.picture = media.size() == 1 && cidl == 1 && !media[0].folder && image_file(media[0].path);
    // (files, any type, as Notepad++ offers itself: each in a tab of the Notepad, which says so
    // of one that isn't text. Nothing read to find out: that took a disk read per menu.)
    app.text = !media.empty() && media.size() == cidl && media.size() <= 100 &&
               std::none_of(media.begin(), media.end(), [](const MediaItem& i) { return i.folder; });
    std::vector<std::wstring> paths;
    std::vector<bool> dirs;
    for (auto& i : media) { paths.push_back(i.path); dirs.push_back(i.folder); }
    app.sync = sync_menu_for(paths, dirs);
    std::wstring kind = selection_kind(parent, apidl, cidl, src, job->flags);
    perf_event("menu.checks", perf_now() - t0, (long long)cidl);

    s_job = job;
    std::vector<ShellEntry> shown;                   // the shell entries the compact menu shows
    std::vector<HICON> icons;
    UINT id = 0;
    if (!classic) {
        auto known = s_menuCache.find(kind);
        bool have = known != s_menuCache.end();
        // (the hide rules and order: read once, while the menu thread builds - not again for the late fill)
        MenuPrefs prefs = menu_prefs();
        t0 = perf_now();
        bool built = wait_menu(*job, have ? kWaitRemembered : kWaitFirst);
        perf_event("menu.wait", perf_now() - t0, built ? 1 : have ? 2 : 0);
        if (built && !job->menu) return;             // (no menu for these items)
        if (!built && have) shown = numbered(known->second);
        std::vector<FlyButton> row;
        std::vector<FlyEntry> list;
        item_flyout(built ? job->entries : shown, app, icons, row, list, &prefs);
        FlyUpdate later;
        later.ready = job->ready;
        later.fill = [&](std::vector<FlyButton>& r, std::vector<FlyEntry>& l) {
            // (no menu after all: the remembered entries go, they would do nothing)
            item_flyout(job->menu ? job->entries : std::vector<ShellEntry>(), app, icons, r, l, &prefs);
            return true;
        };
        id = flyout_track(hwnd, pt, row, list, built ? nullptr : &later);
        if (id >= kFlyShell && id < kFlyShell + shown.size()) {
            ShellEntry chosen = shown[id - kFlyShell];
            // (not built in time: its thread may still be filling it in - not looked at)
            id = wait_menu(*job, kWaitChosen) && job->menu ? built_id(*job, chosen) : 0;
            if (!id) MessageBeep(MB_ICONASTERISK);
        }
        if (id == kFlyCustomize) {
            // (the checklist: the menu as built, all of it - not the remembered entries)
            if (wait_menu(*job, kWaitChosen)) {
                std::vector<FlyButton> r;
                std::vector<FlyEntry> l;
                std::vector<HICON> more;
                item_flyout(job->menu ? job->entries : std::vector<ShellEntry>(), app, more, r, l, nullptr);
                fly_customize(hwnd, r, l);
                for (HICON ic : more) DestroyIcon(ic);
            } else {
                MessageBeep(MB_ICONASTERISK);
            }
            id = 0;
        }
    }
    if (classic) {
        bool built = wait_menu(*job, kWaitChosen);
        id = built && job->menu ? TrackPopupMenuEx(job->menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr) : 0;
        if (!built) MessageBeep(MB_ICONASTERISK);
    }
    for (HICON ic : icons) DestroyIcon(ic);
    if (menu_built(*job) && job->menu) remember_entries(kind, job->entries);

    bool folder = app.folder;
    if (id == kFlySyncNow) {
        sync_now_for(paths);
    } else if (id == kFlySyncExclude) {
        sync_exclude(paths[0], app.sync.exclude);
    } else if (id == kFlySyncVersions) {
        sync_version_history(hwnd, paths[0]);
    } else if (id == kFlyNotepad) {
        std::vector<std::wstring> files;
        for (auto& i : media) files.push_back(i.path);
        notepad_open(files);
    } else if (id == kFlyPlay || id == kFlyEnqueue) {
        player_open(media, id == kFlyEnqueue);
    } else if (id == kFlyPlaylist) {
        player_save_playlist(hwnd, media);
    } else if (id == kFlyEditPicture) {
        imageedit_open_file(media[0].path);
    } else if (id == kFlyNewTab) {
        PIDLIST_ABSOLUTE f = full();
        tabmodel_new_tab();
        navigate_owned(f);
    } else if (id == kFlyNewWindow) {
        PIDLIST_ABSOLUTE f = full();
        navigation_open_new_window(f);
        CoTaskMemFree(f);
    } else if (id >= kIdFirst && id <= kIdLast) {
        std::wstring verb = job_verb(*job, id);
        // rename / delete / cut / copy act on the list's selection: not if it has changed since the
        // menu was opened (other files would be hit)
        bool onSelection = src == MenuSource::List &&
                           (verb == L"rename" || verb == L"delete" || verb == L"cut" || verb == L"copy");
        if (onSelection && !selection_is_menus_items(parent, apidl, cidl)) { MessageBeep(MB_ICONASTERISK); return; }
        // verbs the app handles itself so they act inside this window
        if ((verb == L"open" || verb == L"explore") && folder) {
            PIDLIST_ABSOLUTE f = full();
            navigate_owned(f);
        } else if (verb == L"opennewtab" && folder) {
            PIDLIST_ABSOLUTE f = full();
            tabmodel_new_tab();
            navigate_owned(f);
        } else if (verb == L"paste" && folder) {
            PIDLIST_ABSOLUTE f = full();                   // (the shell's paste copies on this thread)
            fileops_paste_into(f);
            CoTaskMemFree(f);
        } else if (verb == L"rename") {
            if (src == MenuSource::List) list_rename_selected();
            else tree_rename_menu_node();
        } else if (verb == L"delete" && src == MenuSource::Tree) {
            tree_delete_menu_node(key_down(VK_SHIFT));     // moves on to the next folder
        } else if (verb == L"delete") {
            list_delete_selection(key_down(VK_SHIFT));     // as the Delete key (preview, watcher)
        } else if ((verb == L"cut" || verb == L"copy") && src == MenuSource::List) {
            list_copy_selection(verb == L"cut");
        } else if (verb == L"copyaspath") {
            // (Windows' own gives up when the clipboard is busy for a moment: this asks again)
            std::vector<PIDLIST_ABSOLUTE> own;
            for (UINT i = 0; i < cidl; ++i) {
                PIDLIST_ABSOLUTE f = ILCombine(folderAbs, apidl[i]);
                if (f && search_is_results(folderAbs))
                    if (PIDLIST_ABSOLUTE real = search_real_location(f)) { CoTaskMemFree(f); f = real; }
                if (f) own.push_back(f);
            }
            fileops_copy_paths(std::vector<PCIDLIST_ABSOLUTE>(own.begin(), own.end()));
            for (auto p : own) CoTaskMemFree(p);
        } else {
            // a verb may move, compress or open the file for writing: the preview handler
            // lets go of it first (it comes back with the next selection change)
            if (src == MenuSource::List && !verb_keeps_files(verb)) detailspane_release_files();
            // Pin to / Unpin from Quick access changes the navigation pane
            AsyncHandler after = nullptr;
            if (verb == L"pintohome" || verb == L"unpinfromhome") after = [](void*) { tree_reread_pins(); };
            invoke_job(job, id, pt, folderAbs, after);
        }
    }
}

// ------------------------------------------------------------------
// entry points
// ------------------------------------------------------------------
void show_items_context_menu(HWND hwnd, POINT pt) {
    auto sel = list_selected_pidls();
    if (sel.empty()) { show_bg_context_menu(hwnd, pt); return; }
    com_ptr<IShellFolder> parent;
    if (FAILED(bind_list(g_pane->current, IID_PPV_ARGS(parent.put()))) || !parent) return;
    // clone: a refresh while the menu is up would free the rows' pidls
    std::vector<PITEMID_CHILD> own;
    for (auto c : sel) own.push_back(pidl_clone_child(c));
    PIDLIST_ABSOLUTE folder = current_clone();
    show_cm(hwnd, pt, parent.get(), folder,
            (PCUITEMID_CHILD_ARRAY)own.data(), (UINT)own.size(), MenuSource::List);
    for (auto c : own) CoTaskMemFree(c);
    CoTaskMemFree(folder);
}

void show_tree_context_menu(HWND hwnd, POINT pt, PCIDLIST_ABSOLUTE abs) {
    if (pidl_is_desktop(abs)) {
        // the namespace root has no parent: use the Desktop's background menu
        com_ptr<IShellFolder> desk;
        com_ptr<IContextMenu> cm;
        if (FAILED(SHGetDesktopFolder(desk.put())) ||
            FAILED(desk->CreateViewObject(hwnd, IID_PPV_ARGS(cm.put()))) || !cm) return;
        QuietMenu quiet(cm.get());
        HMENU m = CreatePopupMenu();
        if (SUCCEEDED(cm->QueryContextMenu(m, 0, kIdFirst, kIdLast, CMF_NORMAL | (key_down(VK_SHIFT) ? CMF_EXTENDED : 0)))) {
            UINT id = track(hwnd, cm.get(), m, pt);
            quiet.done();
            if (id >= kIdFirst && id <= kIdLast) invoke_id(hwnd, cm.get(), id, pt, abs);
        }
        DestroyMenu(m);
        return;
    }
    com_ptr<IShellFolder> parent;
    PCUITEMID_CHILD child = nullptr;
    if (FAILED(bind_parent(abs, parent.put(), &child)) || !parent || !child) return;
    PIDLIST_ABSOLUTE parentAbs = pidl_clone(abs);
    ILRemoveLastID(parentAbs);
    show_cm(hwnd, pt, parent.get(), parentAbs, &child, 1, MenuSource::Tree);
    CoTaskMemFree(parentAbs);
}

static std::vector<std::wstring> folder_names(PCIDLIST_ABSOLUTE folder);

// The background menu's "New" submenu: the one whose (lazily filled) items include
// the "NewFolder" verb. Call while the handler is active (ActiveMenu).
static HMENU find_new_submenu(HWND hwnd, IContextMenu* cm, HMENU m, int from) {
    for (int i = from; i < GetMenuItemCount(m); ++i) {
        HMENU s = GetSubMenu(m, i);
        if (!s) continue;
        SendMessageW(hwnd, WM_INITMENUPOPUP, (WPARAM)s, i);
        for (int j = 0; j < GetMenuItemCount(s); ++j)
            if (verb_of(cm, GetMenuItemID(s, j)) == L"NewFolder") return s;
    }
    return nullptr;
}

static bool menu_has_id(HMENU m, UINT id) {
    if (!m) return false;
    for (int i = 0; i < GetMenuItemCount(m); ++i)
        if (GetMenuItemID(m, i) == id) return true;
    return false;
}

// runs a New item and selects the created item in rename mode, like Explorer
static void invoke_new_item(HWND hwnd, IContextMenu* cm, UINT id, POINT pt) {
    // (the folder's own copy: the command can pump messages, and a navigation meanwhile
    // frees g_pane->current)
    PIDLIST_ABSOLUTE folder = pidl_clone(g_pane->current);
    if (!folder) return;
    std::vector<std::wstring> was = folder_names(folder);
    std::unordered_set<std::wstring> before;
    for (auto& n : was) { CharLowerBuffW(n.data(), (DWORD)n.size()); before.insert(std::move(n)); }
    invoke_id(hwnd, cm, id, pt, folder, false);
    for (auto& n : folder_names(folder)) {
        std::wstring k = n;
        CharLowerBuffW(k.data(), (DWORD)k.size());
        if (!before.count(k)) {
            if (pidl_equal(folder, g_pane->current)) enum_set_pending_select(n, true);
            break;
        }
    }
    CoTaskMemFree(folder);
    navigation_refresh();
}

static UINT bg_flyout(HWND hwnd, IContextMenu* cm, HMENU m, POINT pt, HMENU view, HMENU sort,
                      HMENU group, int shellFrom, HMENU newSub) {
    std::vector<FlyButton> row;
    std::vector<FlyEntry> list;
    auto sub = [&](HMENU h, const wchar_t* text, wchar_t glyph) {
        FlyEntry e = fly_item(0, text, glyph);
        e.kind = FlyEntry::Submenu;
        e.sub = h;
        list.push_back(e);
    };
    std::vector<ShellEntry> items;
    if (cm) items = menu_entries(cm, m, shellFrom);
    auto paste = find_verb(items, L"paste");
    if (paste) row.push_back({ paste->id, L'\xE77F', L"Paste (Ctrl+V)", paste->disabled, paste->verb });
    else if (clipboard_has_files()) row.push_back({ IDM_EDIT_PASTE, L'\xE77F', L"Paste (Ctrl+V)", false, L"paste" });
    std::vector<HICON> icons;
    std::vector<const ShellEntry*> used;
    fly_promoted(list, items, icons, used);
    sub(view, L"&View", L'\xE8A9');
    sub(sort, L"&Sort by", L'\xE8CB');
    sub(group, L"Group &by", L'\xE8FD');
    list.push_back(fly_item(IDM_NAV_REFRESH, L"R&efresh", L'\xE72C'));
    if (newSub) {
        fly_separator(list);
        auto e = std::find_if(items.begin(), items.end(), [&](const ShellEntry& e) { return e.sub == newSub; });
        if (e != items.end()) {
            if (std::find(used.begin(), used.end(), &*e) == used.end()) {
                list.push_back(fly_from(*e, L'\xE710'));
                used.push_back(&*e);
            }
        } else sub(newSub, L"Ne&w", L'\xE710');
    }
    fly_separator(list);
    if (auto e = find_verb(items, L"properties"); e && std::find(used.begin(), used.end(), e) == used.end()) {
        list.push_back(fly_from(*e, L'\xE90F', L"Alt+Enter"));
        used.push_back(e);
    }
    fly_app_verbs(list, items, used);
    if (paste) used.push_back(paste);
    fly_other_commands(list, items, used);
    std::vector<FlyButton> shownRow = row;
    std::vector<FlyEntry> shown = list;
    MenuPrefs prefs = menu_prefs();
    fly_order(prefs.layout, shownRow, shown);
    fly_finish(shown);
    fly_hide(prefs.hidden, shownRow, shown);
    fly_finish(list);                                // (the checklist's: as built)
    UINT id = flyout_track(hwnd, pt, shownRow, shown);
    if (id == kFlyCustomize) {
        fly_customize(hwnd, row, list);
        id = 0;
    }
    for (HICON ic : icons) DestroyIcon(ic);
    return id;
}

// background: app's View / Sort by / Group by / Refresh, then the folder's own
// background menu (Paste, New, Open in Terminal, Properties, ...)
void show_bg_context_menu(HWND hwnd, POINT pt) {
    HMENU m = CreatePopupMenu();
    if (!m) return;
    HMENU view = menu_view_modes(), sort = menu_sort_by(), group = menu_group_by();
    AppendMenuW(m, MF_POPUP, (UINT_PTR)view, L"View");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)sort, L"Sort by");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)group, L"Group by");
    AppendMenuW(m, MF_STRING, IDM_NAV_REFRESH, L"Refresh");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (clipboard_has_files() ? 0 : MF_GRAYED), IDM_EDIT_PASTE, L"Paste");
    UINT fixed = (UINT)GetMenuItemCount(m);

    com_ptr<IShellFolder> psf;
    com_ptr<IContextMenu> cm;
    if (SUCCEEDED(bind_list(g_pane->current, IID_PPV_ARGS(psf.put()))) && psf)
        psf->CreateViewObject(hwnd, IID_PPV_ARGS(cm.put()));
    QuietMenu quiet(cm.get());
    // (Shift: the classic menu, the full one - read once, for both)
    bool classic = key_down(VK_SHIFT);
    UINT flags = CMF_NORMAL | (classic ? CMF_EXTENDED : 0);
    if (cm && FAILED(cm->QueryContextMenu(m, fixed, kIdFirst, kIdLast, flags))) {
        quiet.done();
        cm.reset();
    }
    // the folder menu brings its own Paste on most folders: drop ours then
    if (cm) {
        for (int i = (int)fixed; i < GetMenuItemCount(m); ++i) {
            if (verb_of(cm.get(), GetMenuItemID(m, i)) == L"paste") {
                // (ours sits right before the shell's items: they now start one earlier)
                if (DeleteMenu(m, IDM_EDIT_PASTE, MF_BYCOMMAND)) --fixed;
                break;
            }
        }
    }

    HMENU newSub = nullptr;
    UINT id = track(hwnd, cm.get(), m, pt, classic, [&] {
        if (cm) newSub = find_new_submenu(hwnd, cm.get(), m, (int)fixed);
        return bg_flyout(hwnd, cm.get(), m, pt, view, sort, group, (int)fixed, newSub);
    });
    quiet.done();
    if (id >= kIdFirst && id <= kIdLast && cm) {
        std::wstring verb = verb_of(cm.get(), id);
        if (verb == L"paste") fileops_paste_into_current();
        else if (menu_has_id(newSub, id)) invoke_new_item(hwnd, cm.get(), id, pt);
        else invoke_id(hwnd, cm.get(), id, pt, g_pane->current);
    } else if (id) {
        SendMessageW(g_main, WM_COMMAND, MAKEWPARAM(id, 0), 0);
    }
    DestroyMenu(m);    // destroys the View / Sort by submenus too
}

// in-folder names of the current folder, straight from the shell (not the list,
// which may be stale right after a create)
static std::vector<std::wstring> folder_names(PCIDLIST_ABSOLUTE folder) {
    std::vector<std::wstring> out;
    // a folder on disk: its names straight from the file system (the shell reads each item;
    // a folder of 50,000 files took seconds, twice per New)
    WCHAR path[MAX_PATH * 4]{};
    if (SHGetPathFromIDListEx(folder, path, ARRAYSIZE(path), GPFIDL_DEFAULT) && path[0]) {
        std::wstring pattern = std::wstring(path) + (path[wcslen(path) - 1] == L'\\' ? L"*" : L"\\*");
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) out.push_back(fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            return out;
        }
    }
    com_ptr<IShellFolder> psf;
    if (FAILED(bind_list(folder, IID_PPV_ARGS(psf.put()))) || !psf) return out;
    com_ptr<IEnumIDList> en;
    SHCONTF f = SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN;
    if (psf->EnumObjects(g_main, f, en.put()) != S_OK || !en) return out;
    PITEMID_CHILD c = nullptr;
    while (en->Next(1, &c, nullptr) == S_OK) {
        out.push_back(child_name(psf.get(), c, SHGDN_INFOLDER | SHGDN_FORPARSING));   // file names
        CoTaskMemFree(c);
    }
    return out;
}

// Explorer's "New" menu (Folder, Shortcut, Text Document, ... from ShellNew), taken
// from the folder's background menu, which hosts the NewMenu handler the way
// Explorer does (a bare CLSID_NewMenu only offers Folder and Shortcut).
// The created item is selected and put into rename mode, like Explorer does.
void show_new_menu(HWND hwnd, POINT pt, UINT tpmAlign) {
    com_ptr<IShellFolder> psf;
    com_ptr<IContextMenu> cm;
    if (FAILED(bind_list(g_pane->current, IID_PPV_ARGS(psf.put()))) || !psf ||
        FAILED(psf->CreateViewObject(hwnd, IID_PPV_ARGS(cm.put()))) || !cm)
        return;
    QuietMenu quiet(cm.get());
    HMENU host = CreatePopupMenu();
    if (FAILED(cm->QueryContextMenu(host, 0, kIdFirst, kIdLast, CMF_NORMAL))) { DestroyMenu(host); return; }
    UINT id = 0;
    {
        ActiveMenu active(cm.get());
        HMENU sub = find_new_submenu(hwnd, cm.get(), host, 0);
        if (sub) id = TrackPopupMenuEx(sub, TPM_RETURNCMD | TPM_LEFTBUTTON | tpmAlign, pt.x, pt.y, hwnd, nullptr);
        else MessageBeep(MB_ICONASTERISK);      // nothing can be created here (This PC, ...)
    }
    quiet.done();
    if (id >= kIdFirst && id <= kIdLast) invoke_new_item(hwnd, cm.get(), id, pt);
    DestroyMenu(host);
}
static bool invoke_verb_with(HWND hwnd, IShellFolder* parent, PIDLIST_ABSOLUTE folderAbs /*adopted*/,
                             std::vector<PITEMID_CHILD>& own /*adopted*/, const char* verb);

// invoke a canonical verb ("properties", "Windows.ModernShare", ...) on the
// selection, or on the current folder itself when nothing is selected
bool contextmenu_invoke_verb(HWND hwnd, const char* verb) {
    auto sel = list_selected_pidls();
    if (sel.empty()) return contextmenu_invoke_verb_on(hwnd, g_pane->current, verb);
    com_ptr<IShellFolder> parent;
    if (FAILED(bind_list(g_pane->current, IID_PPV_ARGS(parent.put())))) return false;
    std::vector<PITEMID_CHILD> own;
    for (auto c : sel) own.push_back(pidl_clone_child(c));
    return invoke_verb_with(hwnd, parent.get(), current_clone(), own, verb);
}

bool contextmenu_invoke_verb_on(HWND hwnd, PCIDLIST_ABSOLUTE item, const char* verb) {
    com_ptr<IShellFolder> parent;
    PCUITEMID_CHILD child = nullptr;
    if (FAILED(bind_parent(item, parent.put(), &child)) || !child) return false;
    std::vector<PITEMID_CHILD> own{ pidl_clone_child(child) };
    PIDLIST_ABSOLUTE folderAbs = pidl_clone(item);
    ILRemoveLastID(folderAbs);
    return invoke_verb_with(hwnd, parent.get(), folderAbs, own, verb);
}

static bool invoke_verb_with(HWND hwnd, IShellFolder* parent, PIDLIST_ABSOLUTE folderAbs,
                             std::vector<PITEMID_CHILD>& own, const char* verb) {
    bool ok = false;
    com_ptr<IContextMenu> cm;
    if (SUCCEEDED(item_menu(hwnd, parent, folderAbs,
                            (PCUITEMID_CHILD_ARRAY)own.data(), (UINT)own.size(), cm)) && cm) {
        HMENU m = CreatePopupMenu();
        HRESULT hr;
        {
            MediaPropsOff fast(parent, (PCUITEMID_CHILD_ARRAY)own.data(), (UINT)own.size());
            QuietMenu quiet(cm.get());
            hr = cm->QueryContextMenu(m, 0, kIdFirst, kIdLast, CMF_NORMAL);
        }
        if (SUCCEEDED(hr)) {
            WCHAR verbW[64]{};
            MultiByteToWideChar(CP_ACP, 0, verb, -1, verbW, 64);
            CMINVOKECOMMANDINFOEX ici{};
            ici.cbSize = sizeof(ici);
            ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_ASYNCOK;
            ici.hwnd = hwnd;
            ici.lpVerb = verb;
            ici.lpVerbW = verbW;
            ici.nShow = SW_SHOWNORMAL;
            ok = SUCCEEDED(cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici)));
        }
        DestroyMenu(m);
    }
    for (auto c : own) CoTaskMemFree(c);
    CoTaskMemFree(folderAbs);
    return ok;
}

// The first menu a process builds starts the shell's menu handlers up (loads them; Open with's
// and Pin to Start's app lists, the sharing service): ~5 times what a later menu takes, and
// each window is a process of its own - on a slow PC a spinning cursor on its first right-click
// (and its first double-click, ShellExecute's default verb is a menu too). A file's menu and a
// folder's built once on a thread here (this exe's, its folder's), the first one shown costs
// about what any later one does: measured 107 ms down to 33 (a later one: 15 - 30).
void contextmenu_warm_up() {
    menu_thread();
    std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        Sleep(1000);                                // (after the window's first listing and icons)
        ComInit ci;
        if (!ci.ok()) return;
        double t0 = perf_now();
        std::wstring exe = module_file();
        size_t slash = exe.find_last_of(L'\\');
        if (slash == std::wstring::npos) return;
        int items = 0;
        for (const std::wstring& path : { exe, exe.substr(0, slash) }) {
            PIDLIST_ABSOLUTE abs = nullptr;
            if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &abs, 0, nullptr)) || !abs) continue;
            com_ptr<IShellFolder> parent;
            PCUITEMID_CHILD child = nullptr;
            com_ptr<IContextMenu> cm;
            if (SUCCEEDED(bind_parent(abs, parent.put(), &child)) && parent &&
                SUCCEEDED(parent->GetUIObjectOf(nullptr, 1, &child, IID_IContextMenu, nullptr, (void**)cm.put())) && cm) {
                if (HMENU m = CreatePopupMenu()) {
                    if (SUCCEEDED(cm->QueryContextMenu(m, 0, kIdFirst, kIdLast, CMF_NORMAL | CMF_EXPLORE | CMF_CANRENAME)))
                        items += GetMenuItemCount(m);
                    DestroyMenu(m);
                }
            }
            CoTaskMemFree(abs);
        }
        perf_event("menu.warm_up", perf_now() - t0, items);
    }).detach();
}

void contextmenu_properties(HWND hwnd) {
    if (contextmenu_invoke_verb(hwnd, "properties")) return;
    // virtual roots without a parent item
    if (pidl_is_desktop(g_pane->current) || list_selected_pidls().empty())
        SHObjectProperties(hwnd, SHOP_FILEPATH, pidl_folder_path(g_pane->current).c_str(), nullptr);
}

void contextmenu_properties_of(HWND hwnd, PCIDLIST_ABSOLUTE item) {
    if (!contextmenu_invoke_verb_on(hwnd, item, "properties"))
        SHObjectProperties(hwnd, SHOP_FILEPATH, pidl_folder_path(item).c_str(), nullptr);
}
