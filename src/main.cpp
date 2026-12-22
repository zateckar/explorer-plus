// Explorer Plus — main window: Win11 frame with tabs in the caption, navigation
// row (buttons, breadcrumb, search), command bar, tree / list / details, status bar.
#include <algorithm>
#include <cstdlib>
#include <thread>
using std::max;
using std::min;
#include "appstate.h"
#include "cmdline.h"
#include "enumerate.h"
#include "groups.h"
#include "tree.h"
#include "crash.h"
#include "navigation.h"
#include "listview.h"
#include "columns.h"
#include "layout.h"
#include "settings.h"
#include "watcher.h"
#include "thumbs.h"
#include "dnd.h"
#include "contextmenu.h"
#include "searchbox.h"
#include "fileops.h"
#include "tabs.h"
#include "detailspane.h"
#include "navbar.h"
#include "theme.h"
#include "chrome.h"
#include "cmdbar.h"
#include "perf.h"
#include "workers.h"
#include "statusbar.h"
#include "breadcrumb.h"
#include "foldersizes.h"
#include "preview.h"
#include "player.h"
#include "imageedit.h"
#include "screenshot.h"
#include "pw_passkey.h"
#include "pw_ui.h"
#include "assoc.h"
#include "notepad.h"
#include "sync_agent.h"
#include "sync_ui.h"
#include "update_ui.h"
#include <uxtheme.h>
#include <dwmapi.h>
#include <oleacc.h>

static WNDPROC s_searchProc = nullptr;
static HBRUSH s_searchBrush = nullptr;
static COLORREF s_searchBrushColor = CLR_INVALID;
static DragKind s_dragKind = DragKind::None;
static bool s_mainOpen = false;             // the main window is there (not: closed, or --play)
static HANDLE s_tabsOwner = nullptr;        // held while this window owns the saved tab set

// A folder opened (from Windows, as the default file manager, or "explorer-plus.exe <folder>")
// while the window with the saved tabs is open: a tab there, not another window. That window
// carries its settings file's key (the tests' windows have their own).
static const wchar_t kTabsProp[] = L"ExplorerPlus.Tabs";
static const ULONG_PTR kCopyOpenPath = 0x45504F50;     // WM_COPYDATA: a path to open ('EPOP')

static uint32_t tabs_key() {
    std::wstring ini = settings_file_path();
    CharLowerBuffW(ini.data(), (DWORD)ini.size());
    uint32_t h = 2166136261u;
    for (wchar_t c : ini) { h ^= (uint32_t)c; h *= 16777619u; }
    return h ? h : 1;
}

// true: the window that owns the tabs took the path
static bool open_in_tabs_window(const std::wstring& path, uint32_t key) {
    struct Find { uint32_t key; HWND wnd; } f{ key, nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* f = (Find*)lp;
        WCHAR c[64];
        if (GetClassNameW(h, c, ARRAYSIZE(c)) && lstrcmpW(c, APP_CLASS) == 0 && (uint32_t)(UINT_PTR)GetPropW(h, kTabsProp) == f->key) {
            f->wnd = h;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&f);
    if (!f.wnd) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(f.wnd, &pid);
    AllowSetForegroundWindow(pid);              // (it comes forward: this process was allowed to)
    COPYDATASTRUCT cd{ kCopyOpenPath, (DWORD)((path.size() + 1) * sizeof(wchar_t)), (void*)path.c_str() };
    DWORD_PTR took = 0;
    return SendMessageTimeoutW(f.wnd, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &took) && took == TRUE;
}

void exit_app() { DestroyWindow(g_main); }

void app_window_closed() {
    // (a copy or delete still running ends first: WM_FILEOPS_ENDED asks again)
    if (!s_mainOpen && !player_window() && !imageedit_any() && !notepad_window() && !fileops_running())
        PostQuitMessage(0);
}

// the windows that keep their keys (no main window shortcuts for them): the player, the
// picture editors, the Notepad, the screenshot picker. True: the message was taken care of
static bool tool_window_message(MSG& m) {
    bool key = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN;
    if (player_owns(m.hwnd)) {
        if (key && player_translate(&m)) return true;
    } else if (notepad_owns(m.hwnd)) {
        if (notepad_translate(&m)) return true;
    } else if (!imageedit_owns(m.hwnd) && !screenshot_owns(m.hwnd)) {
        return false;
    }
    TranslateMessage(&m);
    DispatchMessageW(&m);
    return true;
}

// ------------------------------------------------------------------
// view mode plumbing (model lives in TabState::view)
void set_view_mode(const View& v, bool persist) {
    PerfScope ps("view.apply");
    bool same = (g_pane->view.lvView == v.lvView && g_pane->view.thumbsExtra == v.thumbsExtra);
    bool thumbSizeChanged = g_pane->view.thumbsExtra != v.thumbsExtra;
    bool regroup = g_pane->view.groupBy != v.groupBy;
    g_pane->view = v;
    TabState* t = tabmodel_active();
    if (t) t->nav().view = v;
    // remembered for this folder; other folders change only with "Apply to all folders"
    if (persist) settings_set_view_for(folder_settings_key(g_pane->current), v);
    if (pane_is_active()) statusbar_refresh();
    // (navigation re-groups when its listing arrives; only a live change re-sorts here)
    if (regroup && persist) enum_sort_items();
    if (same) return;
    if (thumbSizeChanged) thumb_reset_for_new_folder();   // cached thumbs are per size
    list_apply_view();
    InvalidateRect(g_pane->list, nullptr, TRUE);
}

// ------------------------------------------------------------------
// status bar
void status_update() {
    if (!g_status || !g_pane->list || !pane_is_active()) return;    // (the bar shows the active list)
    int count = 0;
    ULONGLONG selBytes = 0;
    {
        std::lock_guard<std::mutex> lk(g_pane->itemsMx);
        count = (int)g_pane->items.size();
        int idx = -1;
        while ((idx = ListView_GetNextItem(g_pane->list, idx, LVNI_SELECTED)) != -1)
            if (idx < (int)g_pane->items.size() && !g_pane->items[idx]->isFolder)
                selBytes += g_pane->items[idx]->bytes;
    }
    int sel = ListView_GetSelectedCount(g_pane->list);
    std::wstring a = std::to_wstring(count) + (count == 1 ? L" item" : L" items");
    std::wstring b;
    if (sel) {
        b = std::to_wstring(sel) + (sel == 1 ? L" item selected" : L" items selected");
        if (selBytes) b += L"  " + fmt_size(selBytes);
    }
    const std::wstring& err = enum_last_error();
    if (!err.empty()) {
        // nothing listed, or a listing that stopped part way (some items are missing)
        a = count ? a + L" (listing stopped)" : L"Can't open this location";
        b = err;
    }
    std::wstring sync = sync_view_status(g_pane->index);      // (inside a sync folder)
    if (!sync.empty()) a += L"     " + sync;

    statusbar_set(a, b);
    cmdbar_refresh();
}

// ------------------------------------------------------------------
// search box (borderless edit inside a painted Win11 frame)
static void search_frame_invalidate() {
    RECT r = layout_search_frame();
    InvalidateRect(g_main, &r, FALSE);
}

static LRESULT CALLBACK search_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN) {
        if (wp == VK_RETURN) { search_submit(); return 0; }
        if (wp == VK_ESCAPE) {
            if (search_is_results(g_pane->current)) search_cancel();     // back to the searched folder
            else SetWindowTextW(h, L"");
            SetFocus(g_pane->list);
            return 0;
        }
    }
    if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
    return CallWindowProcW(s_searchProc, h, msg, wp, lp);
}

static void build_search() {
    g_search = CreateWindowExW(0, WC_EDITW, L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
                               0, 0, 100, 20, g_main, (HMENU)IDC_SEARCH, g_hinst, nullptr);
    fix_font(g_search);
    s_searchProc = (WNDPROC)SetWindowLongPtrW(g_search, GWLP_WNDPROC, (LONG_PTR)search_proc);
}

// a screen reader's name for a control without a label (the edits: their placeholder
// isn't one)
static void set_accessible_name(HWND h, const std::wstring& name) {
    // (the GUIDs here: oleacc.h only declares them)
    static const CLSID kAccPropServices = { 0xb5f8350b, 0x0548, 0x48b1, { 0xa6, 0xee, 0x88, 0xbd, 0x00, 0xb4, 0xa5, 0xe7 } };
    static const GUID kAccName = { 0x608d3df8, 0x8128, 0x4aa7, { 0xa4, 0x28, 0xf5, 0x5e, 0x49, 0x26, 0x72, 0x91 } };
    static const IID kIAccPropServices = { 0x6e26e776, 0x04f0, 0x495d, { 0x80, 0xe4, 0x33, 0x30, 0x35, 0x2e, 0x31, 0x69 } };
    static com_ptr<IAccPropServices> s_props;
    if (!s_props && FAILED(CoCreateInstance(kAccPropServices, nullptr, CLSCTX_INPROC_SERVER, kIAccPropServices, (void**)s_props.put())))
        return;
    if (s_props) s_props->SetHwndPropStr(h, (DWORD)OBJID_CLIENT, CHILDID_SELF, kAccName, name.c_str());
}

// "Search <folder>" placeholder, like Explorer
void search_update_cue() {
    if (!g_search) return;
    TabState* t = tabmodel_active();
    PCIDLIST_ABSOLUTE scope = search_scope_of(g_pane->current);
    std::wstring cue = L"Search " + (scope ? pidl_abs_dispname(scope) : t ? t->nav().name : std::wstring());
    SendMessageW(g_search, EM_SETCUEBANNER, TRUE, (LPARAM)cue.c_str());
    set_accessible_name(g_search, cue);
}

// ------------------------------------------------------------------
// commands that need a little glue

// selected items' paths, or the folder's
static void copy_path_to_clipboard() {
    std::vector<PIDLIST_ABSOLUTE> own;
    for (auto c : list_selected_pidls())
        if (PIDLIST_ABSOLUTE abs = ILCombine(g_pane->current, c)) own.push_back(abs);
    std::vector<PCIDLIST_ABSOLUTE> items(own.begin(), own.end());
    if (items.empty()) items.push_back(g_pane->current);
    fileops_copy_paths(items);
    for (auto p : own) CoTaskMemFree(p);
}

// Edit shortcuts typed in the navigation pane act on its folder, not on the list's
// selection, which can't be seen from there (Ctrl+X would cut files the user isn't
// looking at). True when the command was the tree's.
static bool tree_key_command(WORD id) {
    switch (id) {
        case IDM_EDIT_CUT: case IDM_EDIT_COPY: case IDM_EDIT_PASTE:
        case IDM_FILE_PROPERTIES: case IDM_COPY_PATH:
            break;
        case IDM_EDIT_SELALL: return true;      // nothing to select there
        default: return false;
    }
    PIDLIST_ABSOLUTE abs = tree_get_pidl_of_item(TreeView_GetSelection(g_tree));
    if (!abs) { MessageBeep(MB_ICONASTERISK); return true; }
    switch (id) {
        case IDM_EDIT_CUT:
        case IDM_EDIT_COPY: {
            com_ptr<IShellFolder> parent;
            PCUITEMID_CHILD child = nullptr;
            if (SUCCEEDED(bind_parent(abs, parent.put(), &child)) && child)
                fileops_set_clipboard(parent.get(), { child }, id == IDM_EDIT_CUT);
            else
                MessageBeep(MB_ICONASTERISK);      // a root (Home, This PC) can't be copied
            break;
        }
        case IDM_EDIT_PASTE:      fileops_paste_into(abs); break;
        case IDM_FILE_PROPERTIES: contextmenu_properties_of(g_main, abs); break;
        case IDM_COPY_PATH:       fileops_copy_paths({ abs }); break;
    }
    CoTaskMemFree(abs);
    return true;
}

static void set_nav_pane_visible(bool v) {
    g_treeVisible = v;
    ShowWindow(g_tree, v ? SW_SHOWNA : SW_HIDE);
    layout_relayout();
    layout_save_soon();
    if (v) tree_sync_to_current();      // (not followed while hidden)
}

// text size of the navigation pane, the list and the details pane (remembered)
static void set_text_scale(int pct) {
    theme_set_text_scale(pct);
    settings_set_pref(L"textSize", text_scale());
    tree_apply_metrics();
    for_each_pane([] {
        list_apply_view();               // row spacing, tile size
        columns_rescale();
        InvalidateRect(g_pane->list, nullptr, TRUE);
    });
    InvalidateRect(g_tree, nullptr, TRUE);
    if (HWND pane = detailspane_hwnd()) InvalidateRect(pane, nullptr, FALSE);
}

// ------------------------------------------------------------------
// accelerator table
static HACCEL s_accel = nullptr;
static UINT s_accelCount = 0;

HACCEL app_accelerators(UINT* count) {
    if (count) *count = s_accelCount;
    return s_accel;
}

static HACCEL make_accels() {
    ACCEL a[] = {
        { FVIRTKEY | FALT,               VK_LEFT,   IDM_NAV_BACK },
        { FVIRTKEY | FALT,               VK_RIGHT,  IDM_NAV_FORWARD },
        { FVIRTKEY | FALT,               VK_UP,     IDM_NAV_UP },
        { FVIRTKEY,                      VK_BROWSER_BACK,    IDM_NAV_BACK },
        { FVIRTKEY,                      VK_BROWSER_FORWARD, IDM_NAV_FORWARD },
        { FVIRTKEY,                      VK_F5,     IDM_NAV_REFRESH },
        { FVIRTKEY | FCONTROL,           'R',       IDM_NAV_REFRESH },
        { FVIRTKEY,                      VK_F2,     IDM_EDIT_RENAME },
        { FVIRTKEY | FCONTROL,           'A',       IDM_EDIT_SELALL },
        { FVIRTKEY | FCONTROL,           'X',       IDM_EDIT_CUT },
        { FVIRTKEY | FCONTROL,           'C',       IDM_EDIT_COPY },
        { FVIRTKEY | FCONTROL,           'V',       IDM_EDIT_PASTE },
        { FVIRTKEY | FCONTROL | FSHIFT,  'N',       IDM_FILE_NEWFOLDER },
        { FVIRTKEY | FALT,               VK_RETURN, IDM_FILE_PROPERTIES },
        { FVIRTKEY | FCONTROL,           'T',       IDM_FILE_NEWTAB },
        { FVIRTKEY | FCONTROL,           'W',       IDM_FILE_CLOSETAB },
        { FVIRTKEY | FCONTROL,           VK_TAB,    IDM_TABNEXT },
        { FVIRTKEY | FCONTROL | FSHIFT,  VK_TAB,    IDM_TABPREV },
        { FVIRTKEY | FCONTROL,           VK_NEXT,   IDM_TABNEXT },
        { FVIRTKEY | FCONTROL,           VK_PRIOR,  IDM_TABPREV },
        { FVIRTKEY | FCONTROL,           'L',       IDM_FOCUS_ADDRESS },
        { FVIRTKEY | FALT,               'D',       IDM_FOCUS_ADDRESS },
        { FVIRTKEY,                      VK_F4,     IDM_FOCUS_ADDRESS },
        { FVIRTKEY | FCONTROL,           'E',       IDM_FOCUS_SEARCH },
        { FVIRTKEY | FCONTROL,           'F',       IDM_FOCUS_SEARCH },
        { FVIRTKEY,                      VK_F3,     IDM_FOCUS_SEARCH },
        { FVIRTKEY | FCONTROL,           'N',       IDM_NEW_WINDOW },
        { FVIRTKEY | FCONTROL | FSHIFT,  'C',       IDM_COPY_PATH },
        { FVIRTKEY | FALT | FSHIFT,      'P',       IDM_VIEW_DETAILSPANE },
        { FVIRTKEY | FALT,               'P',       IDM_VIEW_PREVIEWPANE },
        { FVIRTKEY | FCONTROL | FSHIFT,  'D',       IDM_VIEW_DUALPANE },
        // Explorer's view shortcuts
        { FVIRTKEY | FCONTROL | FSHIFT,  '1',       IDM_VIEW_XLARGE },
        { FVIRTKEY | FCONTROL | FSHIFT,  '2',       IDM_VIEW_LARGE },
        { FVIRTKEY | FCONTROL | FSHIFT,  '3',       IDM_VIEW_MEDIUM },
        { FVIRTKEY | FCONTROL | FSHIFT,  '4',       IDM_VIEW_SMALL },
        { FVIRTKEY | FCONTROL | FSHIFT,  '5',       IDM_VIEW_LIST },
        { FVIRTKEY | FCONTROL | FSHIFT,  '6',       IDM_VIEW_DETAILS },
        { FVIRTKEY | FCONTROL | FSHIFT,  '7',       IDM_VIEW_TILES },
        { FVIRTKEY | FCONTROL,           '1',       IDM_TABSEL1 },
        { FVIRTKEY | FCONTROL,           '2',       IDM_TABSEL2 },
        { FVIRTKEY | FCONTROL,           '3',       IDM_TABSEL3 },
        { FVIRTKEY | FCONTROL,           '4',       IDM_TABSEL4 },
        { FVIRTKEY | FCONTROL,           '5',       IDM_TABSEL5 },
        { FVIRTKEY | FCONTROL,           '6',       IDM_TABSEL6 },
        { FVIRTKEY | FCONTROL,           '7',       IDM_TABSEL7 },
        { FVIRTKEY | FCONTROL,           '8',       IDM_TABSEL8 },
        { FVIRTKEY | FCONTROL,           '9',       IDM_TABSEL9 },
        // text size, like a browser's zoom
        { FVIRTKEY | FCONTROL,           VK_OEM_PLUS,  IDM_TEXT_LARGER },
        { FVIRTKEY | FCONTROL | FSHIFT,  VK_OEM_PLUS,  IDM_TEXT_LARGER },     // Ctrl++ on US layouts
        { FVIRTKEY | FCONTROL,           VK_ADD,       IDM_TEXT_LARGER },
        { FVIRTKEY | FCONTROL,           VK_OEM_MINUS, IDM_TEXT_SMALLER },
        { FVIRTKEY | FCONTROL,           VK_SUBTRACT,  IDM_TEXT_SMALLER },
        { FVIRTKEY | FCONTROL,           '0',          IDM_TEXT_RESET },
        { FVIRTKEY | FCONTROL,           VK_NUMPAD0,   IDM_TEXT_RESET },
    };
    s_accelCount = ARRAYSIZE(a);
    return CreateAcceleratorTableW(a, ARRAYSIZE(a));
}

// Ctrl with the key that types "+" or "-" on the user's layout (German, Nordic, Japanese,
// ... have them on other keys than US): text size. The digit keys stay Ctrl+1..9 (tabs),
// as in browsers, also where a digit key types "+" unshifted (Czech, Slovak).
static bool text_size_key(const MSG& m) {
    if (m.message != WM_KEYDOWN || GetKeyState(VK_CONTROL) >= 0 || GetKeyState(VK_MENU) < 0) return false;
    UINT vk = (UINT)m.wParam;
    if ((vk >= '0' && vk <= '9') || (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE)) return false;   // (the table has the numpad)
    BYTE state[256];
    if (!GetKeyboardState(state)) return false;
    state[VK_CONTROL] = state[VK_LCONTROL] = state[VK_RCONTROL] = 0;    // the character without Ctrl
    WCHAR ch[4]{};
    UINT scan = (UINT)((m.lParam >> 16) & 0xFF);
    // (flag 4: leaves the keyboard's dead-key state alone)
    if (ToUnicodeEx(vk, scan, state, ch, ARRAYSIZE(ch), 4, GetKeyboardLayout(0)) != 1) return false;
    UINT cmd = ch[0] == L'+' ? IDM_TEXT_LARGER : ch[0] == L'-' ? IDM_TEXT_SMALLER : 0;
    if (!cmd) return false;
    PostMessageW(g_main, WM_COMMAND, MAKEWPARAM(cmd, 1), 0);
    return true;
}

// Keys an edit control needs for itself (text clipboard, select-all, F2 does nothing
// harmful there): while the address bar, search box or a rename box has focus these
// must not become file commands.
static bool is_edit_focus() {
    HWND f = GetFocus();
    if (!f) return false;
    WCHAR cls[32]{};
    GetClassNameW(f, cls, 32);
    return lstrcmpiW(cls, WC_EDITW) == 0;
}
static bool edit_owns_key(const MSG& m) {
    if ((m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN) || !is_edit_focus()) return false;
    // renaming in the list or the pane: every key is the edit's (a refresh, navigation or
    // Alt+Enter would end the rename)
    HWND parent = GetParent(GetFocus());
    if (is_pane_list(parent) || parent == g_tree) return true;
    if (m.message != WM_KEYDOWN) return false;
    bool ctrl = GetKeyState(VK_CONTROL) & 0x8000;
    switch (m.wParam) {
        case 'A': case 'C': case 'X': case 'V': case 'Z': case 'Y': return ctrl;
        case VK_F2: case VK_DELETE: case VK_BACK: case VK_RETURN: return true;
        default: return false;
    }
}

// Tab / F6 (Shift: backwards) move the keyboard focus around the panes like Explorer:
// tabs, navigation buttons, address bar, search box, command bar, navigation pane, file
// list, preview. A rename box keeps its keys.
static bool cycle_focus(const MSG& m) {
    if (m.message != WM_KEYDOWN || (m.wParam != VK_TAB && m.wParam != VK_F6)) return false;
    if ((GetKeyState(VK_CONTROL) & 0x8000) || (GetKeyState(VK_MENU) & 0x8000)) return false;   // Ctrl+Tab: tabs
    HWND focus = GetFocus();
    if (!focus || GetAncestor(focus, GA_ROOT) != g_main) return false;
    HWND parent = GetParent(focus);
    if (is_edit_focus() && (is_pane_list(parent) || parent == g_tree)) return false;
    // (the preview pane, while a handler shows a file: the handler takes the focus itself)
    HWND preview = preview_active() ? detailspane_hwnd() : nullptr;
    // (in the order they are on screen, as in Explorer; the painted rows take arrow keys)
    HWND panes[] = { tabstrip_hwnd(), g_navbar, g_address, g_search, cmdbar_hwnd(), g_tree, g_panes[0].list, g_panes[1].list, preview };
    constexpr int n = (int)(sizeof(panes) / sizeof(panes[0]));
    int cur = -1;
    for (HWND h = focus; h && h != g_main && cur < 0; h = GetParent(h))
        for (int i = 0; i < n; ++i)
            if (panes[i] == h) cur = i;
    int dir = (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
    for (int k = 1; k <= n; ++k) {
        int i = cur < 0 ? (dir > 0 ? k - 1 : n - k) : ((cur + dir * k) % n + n) % n;
        if (!panes[i] || !IsWindowVisible(panes[i]) || !IsWindowEnabled(panes[i])) continue;
        if (panes[i] == preview) {
            if (preview_focus()) return true;
            continue;
        }
        SetFocus(panes[i]);                    // (the address bar starts editing)
        return true;
    }
    return false;
}

// ------------------------------------------------------------------
// commands
static void set_sort(int column, int asc /* -1 keep */) {
    if (column >= 0) g_pane->sortColumn = column;
    if (asc >= 0) g_pane->sortAsc = asc != 0;
    columns_save_sort();
    enum_sort_items();
}

static void on_command(WORD id) {
    switch (id) {
        case IDM_NAV_BACK:    navigation_go_back(); break;
        case IDM_NAV_FORWARD: navigation_go_forward(); break;
        case IDM_NAV_UP:      navigation_go_up(); break;
        case IDM_NAV_REFRESH:
        case IDM_VIEW_REFRESH:
            foldersizes_forget_shown();         // a refresh asked for: sizes too, not the ones kept
            navigation_refresh();
            tree_refresh_shown();               // (the navigation pane too)
            break;

        case IDM_VIEW_DETAILS: set_view_mode({ LV_VIEW_DETAILS, 0, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_TILES:   set_view_mode({ LV_VIEW_TILE, 0, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_XLARGE:  set_view_mode({ LV_VIEW_ICON, 2, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_LARGE:   set_view_mode({ LV_VIEW_ICON, 1, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_MEDIUM:  set_view_mode({ LV_VIEW_ICON, 3, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_SMALL:   set_view_mode({ LV_VIEW_SMALLICON, 0, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_LIST:    set_view_mode({ LV_VIEW_LIST, 0, g_pane->view.groupBy }, true); break;
        case IDM_VIEW_HIDDEN:
            g_showHidden = !g_showHidden;
            settings_set_show_hidden(g_showHidden);
            for_each_pane(navigation_refresh, true);
            tree_refresh_all();
            break;
        case IDM_VIEW_DETAILSPANE:
        case IDM_VIEW_PREVIEWPANE:
            // one right-hand pane: Details or Preview (the other's command switches it)
            detailspane_toggle(id == IDM_VIEW_PREVIEWPANE ? PANE_PREVIEW : PANE_DETAILS);
            settings_set_details_pane(detailspane_visible());
            settings_set_pref(L"paneMode", detailspane_mode());
            layout_relayout();
            cmdbar_refresh();
            break;
        case IDM_VIEW_NAVPANE: set_nav_pane_visible(!g_treeVisible); break;
        case IDM_VIEW_CHECKBOXES:
            g_checkBoxes = !g_checkBoxes;
            settings_set_pref(L"checkBoxes", g_checkBoxes);
            for_each_pane([] {
                list_apply_view();
                InvalidateRect(g_pane->list, nullptr, TRUE);
            });
            break;
        case IDM_TOOLS_MENU: cmdbar_show_tools(); break;
        case IDM_PERF_MARK: perf_flush(); perf_event("mark"); break;   // tools/perf.py: end of a scenario
        case IDM_VIEW_CMDBAR:
            g_cmdBarVisible = !g_cmdBarVisible;
            settings_set_pref(L"commandBar", g_cmdBarVisible);
            if (g_cmdBarVisible) cmdbar_create(g_main);
            navbar_refresh();
            layout_relayout();
            break;
        case IDM_VIEW_COMPACT:
            g_compactView = !g_compactView;
            settings_set_pref(L"compactView", g_compactView);
            for_each_pane([] {
                list_apply_view();
                InvalidateRect(g_pane->list, nullptr, TRUE);
            });
            tree_apply_metrics();
            InvalidateRect(g_tree, nullptr, TRUE);
            break;
        case IDM_VIEW_DUALPANE: navigation_toggle_dual(); break;
        case IDM_VIEW_FOLDERSIZES:
            foldersizes_set_enabled(!foldersizes_enabled());
            settings_set_pref(L"folderSizes", foldersizes_enabled());
            break;
        case IDM_VIEW_EXTENSIONS:
            // our own choice from now on; Windows' setting stays as it is
            g_showExtensions = show_extensions_effective() ? 0 : 1;
            settings_set_pref(L"showExtensions", g_showExtensions);
            for_each_pane(navigation_refresh, true);
            break;
        case IDM_TEXT_LARGER:  set_text_scale(text_scale_step(text_scale(), +1)); break;
        case IDM_TEXT_SMALLER: set_text_scale(text_scale_step(text_scale(), -1)); break;
        case IDM_TEXT_RESET:   set_text_scale(100); break;
        case IDM_VIEW_APPLY_ALL: views_apply_to_all(); break;
        case IDM_VIEW_RESET_ALL: views_reset_all(); break;
        case IDM_TREE_DELETE:      tree_delete_selected(false); break;
        case IDM_TREE_DELETE_PERM: tree_delete_selected(true); break;

        case IDM_NEW_MENU: case IDM_SORT_MENU: case IDM_VIEW_MENU: case IDM_MORE_MENU:
            cmdbar_show_menu(id);
            break;
        case IDM_SHARE:
            if (!contextmenu_invoke_verb(g_main, "Windows.ModernShare"))
                contextmenu_invoke_verb(g_main, "Windows.Share");
            break;
        case IDM_COPY_PATH: copy_path_to_clipboard(); break;
        case IDM_NEW_WINDOW: navigation_open_new_window(g_pane->current); break;
        case IDM_OPTIONS:
            ShellExecuteW(g_main, nullptr, L"rundll32.exe", L"shell32.dll,Options_RunDLL 0", nullptr, SW_SHOWNORMAL);
            break;
        case IDM_SCREENSHOT: screenshot_start(300); break;     // (the menu's fade first)
        case IDM_MEDIA_TYPES: assoc_dialog(g_main); break;
        case IDM_DEFAULT_FOLDERS: assoc_folders_toggle(g_main); break;
        case IDM_SYNC_FOLDERS: sync_folders_dialog(g_main); break;
        case IDM_PASSWORDS: passwords_dialog(g_main); break;
        case IDM_UPDATE: update_dialog(g_main); break;
        case IDM_NOTEPAD: notepad_open({}); break;
        case IDM_PLAYER: player_show(); break;

        case IDM_SORT_NAME: set_sort(0, -1); break;
        case IDM_SORT_DATE: set_sort(3, -1); break;
        case IDM_SORT_TYPE: set_sort(2, -1); break;
        case IDM_SORT_SIZE: set_sort(1, -1); break;
        case IDM_SORT_ASC:  set_sort(-1, 1); break;
        case IDM_SORT_DESC: set_sort(-1, 0); break;
        case IDM_SORT_COL_BASE ... IDM_SORT_COL_LAST: columns_sort_by(id - IDM_SORT_COL_BASE); break;
        case IDM_GROUP_BASE + GB_NONE: case IDM_GROUP_BASE + GB_NAME: case IDM_GROUP_BASE + GB_DATE:
        case IDM_GROUP_BASE + GB_TYPE: case IDM_GROUP_BASE + GB_SIZE: {
            View v = g_pane->view;
            v.groupBy = id - IDM_GROUP_BASE;
            set_view_mode(v, true);
            break;
        }

        case IDM_EDIT_CUT:      list_copy_selection(true); break;
        case IDM_EDIT_COPY:     list_copy_selection(false); break;
        case IDM_EDIT_PASTE:    fileops_paste_into_current(); break;
        case IDM_EDIT_DELETE:   list_delete_selection(false); break;
        case IDM_EDIT_RENAME:
            if (GetFocus() == g_tree) tree_rename_selected(); else list_rename_selected();
            break;
        case IDM_EDIT_SELALL:   list_select_all(); break;
        case IDM_EDIT_SELNONE:  list_select_none(); break;
        case IDM_EDIT_INVERT:   list_invert_selection(); break;

        case IDM_FILE_NEWFOLDER:   fileops_new_folder(); break;
        case IDM_FILE_NEWTAB:      tabmodel_new_tab(); break;
        case IDM_FILE_CLOSETAB:    tabmodel_close_tab(-1); break;
        case IDM_FILE_OPEN:        navigation_open_selected(); break;
        case IDM_FILE_RENAME:      list_rename_selected(); break;
        case IDM_FILE_DELETE:      list_delete_selection(false); break;
        case IDM_FILE_PROPERTIES:  list_show_properties(); break;
        case IDM_FILE_EXIT:        exit_app(); break;

        case IDM_FOCUS_ADDRESS: address_begin_edit(); break;
        case IDM_FOCUS_SEARCH:
            SetFocus(g_search);
            SendMessageW(g_search, EM_SETSEL, 0, -1);
            break;
        case IDM_FOCUS_LIST: SetFocus(active_pane()->list); break;

        case IDM_TABNEXT: tabmodel_next_tab(+1); break;
        case IDM_TABPREV: tabmodel_next_tab(-1); break;
        case IDM_TABSEL1: case IDM_TABSEL2: case IDM_TABSEL3: case IDM_TABSEL4:
        case IDM_TABSEL5: case IDM_TABSEL6: case IDM_TABSEL7: case IDM_TABSEL8:
        case IDM_TABSEL9:
            tabmodel_switch_index_1_based(id - IDM_TABSEL1 + 1);
            break;

        default: break;
    }
}

static void on_command_ex(WPARAM wp, LPARAM) {
    WORD id = LOWORD(wp);
    WORD code = HIWORD(wp);
    if (id == IDC_SEARCH) {                    // EN_* notifications
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) search_frame_invalidate();
        else if (code == EN_CHANGE) search_text_changed();
        return;
    }
    // (code 1: an accelerator, typed where the focus is; menus keep acting on the list)
    if (code == 1 && GetFocus() == g_tree && tree_key_command(id)) return;
    on_command(id);
}
static void tree_context_menu(HWND hwnd, POINT pt) {
    HTREEITEM h = nullptr;
    if (pt.x == -1 && pt.y == -1) {
        // keyboard context menu: at the selected node
        h = TreeView_GetSelection(g_tree);
        RECT ir{};
        if (h && TreeView_GetItemRect(g_tree, h, &ir, TRUE)) pt = { ir.left, ir.bottom };
        else pt = { 8, 8 };
        ClientToScreen(g_tree, &pt);
    } else {
        POINT c = pt; ScreenToClient(g_tree, &c);
        TVHITTESTINFO ht{}; ht.pt = c;
        h = TreeView_HitTest(g_tree, &ht);
        if (!(ht.flags & TVHT_ONITEM)) h = nullptr;
    }
    if (!h) return;
    // highlight the node for the menu's lifetime without navigating to it
    TreeView_SelectDropTarget(g_tree, h);
    PIDLIST_ABSOLUTE p = tree_get_pidl_of_item(h);
    if (p) { show_tree_context_menu(hwnd, pt, p); CoTaskMemFree(p); }
    TreeView_SelectDropTarget(g_tree, nullptr);
}

// ------------------------------------------------------------------
// window proc

// the window's place and the panes' sizes into the settings (not written yet)
static void collect_window_state(HWND hwnd) {
    SplitMode s = settings_splitter();
    s.width = g_splitterX;
    s.widthRight = g_splitterRight;
    s.detailsVisible = detailspane_visible();
    s.treeVisible = g_treeVisible;
    settings_set_pref(L"dualSplitFine", g_dualSplit);
    settings_set_pref(L"dualSplit", (g_dualSplit + 5) / 10);
    WINDOWPLACEMENT wpl{ sizeof(wpl) };
    if (GetWindowPlacement(hwnd, &wpl)) {
        // the normal position is in workspace coordinates (relative to the work area);
        // the restore at startup works in screen coordinates
        RECT r = wpl.rcNormalPosition;
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi))
            OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
        // (minimized from maximized: it comes back maximized)
        s.maximized = wpl.showCmd == SW_SHOWMAXIMIZED ||
                      (wpl.showCmd == SW_SHOWMINIMIZED && (wpl.flags & WPF_RESTORETOMAXIMIZED));
        s.x = (int)r.left;
        s.y = (int)r.top;
        s.winW = (int)(r.right - r.left);
        s.winH = (int)(r.bottom - r.top);
    }
    settings_set_splitter(s);
}

// ------------------------------------------------------------------
// saved soon after every change (a crash or a killed process loses at most the last
// moments): the settings tell of each change kept (settings_set_change_hook), the window
// of its own (a splitter let go, the window moved or sized); one write when it all settles

static const UINT kSaveSoonMs = 1500;
static DWORD s_uiThread = 0;
static UINT_PTR s_saveSoonTimer = 0;     // (a thread timer: the player alone, no main window, too)
static bool s_collecting = false;
static bool s_windowShown = false;       // (its sizes and moves while being made aren't the user's)

static void CALLBACK save_soon_fire(HWND, UINT, UINT_PTR, DWORD) {
    if (s_saveSoonTimer) { KillTimer(nullptr, s_saveSoonTimer); s_saveSoonTimer = 0; }
    if (g_main && IsWindow(g_main)) {
        s_collecting = true;             // (its own changes don't start the wait again)
        collect_window_state(g_main);
        s_collecting = false;
    }
    // not written (the file held by a scanner a moment): the next change, or the periodic
    // save, tries again
    if (settings_dirty()) settings_save_all();
}

void layout_save_soon() {
    if (s_collecting || !s_uiThread || GetCurrentThreadId() != s_uiThread) return;
    if (s_saveSoonTimer) KillTimer(nullptr, s_saveSoonTimer);
    s_saveSoonTimer = SetTimer(nullptr, 0, kSaveSoonMs, save_soon_fire);
}

// persist the window's place, the panes, the tabs and the settings (closing, or the session ends)
static void save_window_state(HWND hwnd) {
    if (s_saveSoonTimer) { KillTimer(nullptr, s_saveSoonTimer); s_saveSoonTimer = 0; }
    s_collecting = true;
    collect_window_state(hwnd);
    s_collecting = false;
    tabs_persist_now();
    // a scanner or sync client can hold the file a moment: a few tries, not the session's changes lost
    for (int attempt = 0; attempt < 5 && !settings_save_all(true); ++attempt) Sleep(200);
}

// the theme this window shows (the media player's window may read a change first)
static unsigned s_themeSeen = 1;

static void on_theme_changed(HWND hwnd) {
    s_themeSeen = theme_generation();
    theme_apply_controls();
    for_each_pane([] {
        groups_theme_changed();
        list_apply_view();           // check box images follow the theme
    });
    detailspane_theme_changed();
    chrome_theme_changed(hwnd);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
}

static LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg >= 0xC000) {                     // (registered messages: a list's change notifications)
        int pane = watcher_pane_of_msg(msg);
        if (pane >= 0) {
            PaneScope ps(&g_panes[pane]);
            watcher_on_message(wp, lp);
            return 0;
        }
    }
    // owner-drawn items and lazily-built submenus of a tracked shell menu
    if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM || msg == WM_MENUCHAR) {
        LRESULT r = 0;
        if (contextmenu_handle_menu_msg(msg, wp, lp, &r)) return r;
    }
    {   // custom frame: caption row, caption buttons, resize borders
        LRESULT r = 0;
        if (chrome_handle(hwnd, msg, wp, lp, &r)) return r;
    }
    switch (msg) {
        case WM_CREATE: {
            g_main = hwnd;
            theme_set_dpi((int)GetDpiForWindow(hwnd));
            chrome_init(hwnd);
            layout_create_splitters();
            if (!g_treeVisible) ShowWindow(g_tree, SW_HIDE);   // hidden when the app was closed
            address_create(hwnd);
            build_search();
            update_start(hwnd);             // (a newer version known: its button in the row)
            g_navbar = navbar_create(hwnd);
            tabstrip_create(hwnd);
            if (g_cmdBarVisible) cmdbar_create(hwnd);   // (hidden: made once it shows)
            statusbar_create(hwnd);
            list_create();                  // (the second list: made once a dual-pane tab shows)
            detailspane_create(hwnd);
            theme_apply_controls();
            perf_event("create.controls");
            tabmodel_init();                // (their folders parsed meanwhile)
            if (TabState* t = tabmodel_active()) {
                // its folders listed while the rest is built (taken over by its navigation)
                int lists = t->dual && t->side[1].current ? kPanes : 1;
                for (int i = 0; i < lists; ++i) enum_start_early(&g_panes[i], t->side[i].current);
                if (g_treeVisible) tree_prefetch(t->side[t->dual ? t->activeSide : 0].current);
            }
            perf_event("tabs");
            initialize_tree(g_tree);
            perf_event("create.tree");
            watcher_init(hwnd);
            AddClipboardFormatListener(hwnd);       // Paste button state
            SetTimer(hwnd, TIMER_SETTINGS_SAVE, 3 * 60 * 1000, nullptr);
            perf_event("create.watcher+dnd");
            // apply active tab (its own folders + views)
            tabmodel_show_active();
            tree_sync_to_current();     // starts the tree's listings now (the posted sync would wait for ShowWindow)
            perf_event("create.navigate");
            address_history_add(current_display_path());
            layout_relayout();
            status_update();
            SetFocus(active_pane()->list);
            return 0;
        }

        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            double t0 = perf_on() ? perf_now() : 0;
            {
                BufferedPaint bp(hwnd);
                chrome_paint(bp.dc, bp.rc);
                layout_paint(bp.dc, bp.rc);
            }
            if (perf_on()) {
                static bool first = true;
                if (first) { first = false; perf_event("main.first_paint", perf_now() - t0); }
                perf_paint("main", perf_now() - t0);
            }
            return 0;
        }
        case WM_CTLCOLOREDIT:
            if ((HWND)lp == g_search) {
                const Palette& p = pal();
                if (s_searchBrushColor != p.boxFill) {
                    if (s_searchBrush) DeleteObject(s_searchBrush);
                    s_searchBrush = CreateSolidBrush(p.boxFill);
                    s_searchBrushColor = p.boxFill;
                }
                SetTextColor((HDC)wp, p.text);
                SetBkColor((HDC)wp, p.boxFill);
                return (LRESULT)s_searchBrush;
            }
            break;

        case WM_SIZE:
            layout_resize(hwnd, LOWORD(lp), HIWORD(lp));
            InvalidateRect(hwnd, nullptr, FALSE);
            status_update();
            if (s_windowShown) layout_save_soon();     // (maximized, restored, snapped: the place to come back to)
            return 0;
        case WM_MOVE:
        case WM_EXITSIZEMOVE:
            if (s_windowShown) layout_save_soon();
            break;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = { S(500), S(360) };
            return 0;
        }
        case WM_COMMAND: on_command_ex(wp, lp); return 0;
        case WM_CLIPBOARDUPDATE: cmdbar_refresh(); return 0;
        case WM_TREE_SYNC: tree_sync_to_current(); return 0;
        case WM_SELECTION_CHANGED: {
            if (wp >= (WPARAM)kPanes) return 0;
            PaneScope ps(&g_panes[wp]);
            list_on_selection_changed();
            cmdbar_refresh();
            return 0;
        }
        case WM_ASYNC_WAKE: drain_async(); return 0;
        case WM_RUN_LATER: if (wp) ((AsyncHandler)wp)((void*)lp); return 0;
        case WM_ENUM_DONE: {
            auto* op = (HeapEnumOp*)lp;
            PaneScope ps(op && op->pane >= 0 && op->pane < kPanes ? &g_panes[op->pane] : nullptr);
            enum_apply_op(op);
            return 0;
        }
        case WM_TIMER: {
            if (wp == TIMER_SEARCH) { search_on_timer(); return 0; }
            if (wp == TIMER_TABS_PERSIST) { tabs_persist_now(); return 0; }
            if (wp == TIMER_SETTINGS_SAVE) { if (settings_dirty()) settings_save_all(); return 0; }
            if (wp == TIMER_UPDATE) { update_on_timer(hwnd); return 0; }
            // a list's own timers: the base id + 100 * its index (pane_timer)
            if (wp / 100 >= (WPARAM)kPanes) break;
            PaneScope ps(&g_panes[wp / 100]);
            switch (wp % 100) {
                case TIMER_WATCH_REFRESH: watcher_on_timer(); return 0;
                case TIMER_ENUM_STREAM:   enum_on_stream_timer(); return 0;
                case TIMER_ENUM_HELD:     enum_on_held_timer(); return 0;
                case TIMER_FOLDER_SIZES:  foldersizes_on_timer(); return 0;
            }
            break;
        }
        case WM_SETTINGCHANGE:
            if (!((lp && lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST)) break;
            [[fallthrough]];
        case WM_SYSCOLORCHANGE:          // (High Contrast themes: the palette is these colours)
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            theme_reload();
            if (s_themeSeen != theme_generation()) on_theme_changed(hwnd);
            break;

        case WM_SETCURSOR: {
            if (s_dragKind != DragKind::None) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            DWORD mp = GetMessagePos();
            POINT pt{ GET_X_LPARAM(mp), GET_Y_LPARAM(mp) };
            ScreenToClient(hwnd, &pt);
            if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT && layout_splitter_kind(hwnd, pt) != DragKind::None) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            RECT sf = layout_search_frame();
            if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT && g_search && PtInRect(&sf, pt)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            DragKind k = layout_splitter_kind(hwnd, pt);
            if (k != DragKind::None) { s_dragKind = k; layout_splitter_begin(pt, k); SetCapture(hwnd); return 0; }
            // a list's caption (two lists): that list
            if (int i = layout_caption_pane_at(pt); i >= 0) {
                SetFocus(g_panes[i].list);
                navigation_activate_pane(&g_panes[i]);
                return 0;
            }
            // the search box's frame (around the edit) is the box too
            RECT sf = layout_search_frame();
            if (g_search && PtInRect(&sf, pt)) {
                if (GetFocus() != g_search) {
                    SetFocus(g_search);
                    int n = GetWindowTextLengthW(g_search);
                    SendMessageW(g_search, EM_SETSEL, n, n);
                }
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP:
            if (s_dragKind != DragKind::None) {
                s_dragKind = DragKind::None;
                ReleaseCapture();
                layout_save_soon();         // (the splitter let go where the user wants it)
            }
            break;
        case WM_CAPTURECHANGED:
            if (s_dragKind != DragKind::None) layout_save_soon();   // (a drag cut short: kept where it got to)
            s_dragKind = DragKind::None;
            break;
        case WM_MOUSEMOVE:
            if (s_dragKind != DragKind::None) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                layout_splitter_drag(hwnd, pt, s_dragKind);     // (repaints the panes' row)
                return 0;
            }
            break;
        case WM_XBUTTONUP:   // mouse back/forward buttons
            if (GET_XBUTTON_WPARAM(wp) == XBUTTON1) navigation_go_back();
            else if (GET_XBUTTON_WPARAM(wp) == XBUTTON2) navigation_go_forward();
            return TRUE;
        case WM_APPCOMMAND:  // the same buttons over a child window (list, tree, ...) arrive as this
            switch (GET_APPCOMMAND_LPARAM(lp)) {
                case APPCOMMAND_BROWSER_BACKWARD: navigation_go_back(); return TRUE;
                case APPCOMMAND_BROWSER_FORWARD:  navigation_go_forward(); return TRUE;
                case APPCOMMAND_BROWSER_REFRESH:  on_command(IDM_NAV_REFRESH); return TRUE;
            }
            if (player_app_command(GET_APPCOMMAND_LPARAM(lp))) return TRUE;   // media keys: the player's
            break;

        case WM_NOTIFY: {
            NMHDR* hdr = (NMHDR*)lp;
            if (hdr->idFrom == IDC_TREE) return tree_notify(hwnd, wp, lp);
            if (hdr->idFrom == IDC_LIST || hdr->idFrom == IDC_LIST2) {
                Pane* p = pane_of_list(hdr->hwndFrom);
                if (!p) break;
                PaneScope ps(p);
                if (hdr->code == NM_SETFOCUS) navigation_activate_pane(p);   // commands go to this list now
                return list_notify(hwnd, wp, lp);
            }
            break;
        }

        case WM_CONTEXTMENU: {
            HWND child = (HWND)wp;
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            // mouse right-clicks on the list are handled by NM_RCLICK (which suppresses
            // this message); what arrives here is Shift+F10 / the Apps key
            if (Pane* p = pane_of_list(child)) {
                PaneScope ps(p);
                list_context_menu(pt);
                return 0;
            }
            if (child == g_tree) { tree_context_menu(hwnd, pt); return 0; }
            break;
        }

        case WM_DPICHANGED: {
            theme_set_dpi(HIWORD(wp));
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            tree_apply_metrics();
            for_each_pane([] {
                list_apply_view();       // row heights, tile size
                columns_rescale();
            });
            layout_relayout();
            return 0;
        }

        case WM_CLOSE: DestroyWindow(hwnd); return 0;

        case WM_COPYDATA: {
            // another start's folder (open_in_tabs_window): its tab, brought forward
            auto* cd = (const COPYDATASTRUCT*)lp;
            if (cd->dwData != kCopyOpenPath || !cd->lpData || cd->cbData < sizeof(wchar_t)) break;
            std::wstring path((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
            path.resize(wcsnlen(path.c_str(), path.size()));
            if (path.empty() || !tabmodel_open_path(path)) return FALSE;
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(GetLastActivePopup(hwnd));      // (a dialog open over it: that)
            return TRUE;
        }

        case WM_ENDSESSION:
            // Windows is shutting down / logging off: the process ends without WM_DESTROY
            if (wp) save_window_state(hwnd);
            return 0;

        case WM_DESTROY: {
            perf_flush();
            workers_shutdown();             // no new background work, results dropped
            RemoveClipboardFormatListener(hwnd);
            save_window_state(hwnd);
            // the tabs are saved: the next window started gets them, though an editor or the
            // player still open keeps this process (it opened as an extra window without them)
            bool ownedTabs = s_tabsOwner != nullptr;
            if (s_tabsOwner) { CloseHandle(s_tabsOwner); s_tabsOwner = nullptr; }
            RemovePropW(hwnd, kTabsProp);
            update_restart(ownedTabs);      // (updated: the new exe takes the tabs)
            // gone from the screen now (saved first: the placement says whether it is
            // maximized): destroying the children takes a while with a big navigation pane,
            // the tree control spends ~50 us on each node it deletes
            ShowWindow(hwnd, SW_HIDE);
            dnd_unregister_all();
            for_each_pane(deregister_current_watch);
            if (s_searchBrush) { DeleteObject(s_searchBrush); s_searchBrush = nullptr; }
            // (a media player or picture editor still open keeps the process: it ends when they close)
            s_mainOpen = false;
            app_window_closed();
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------
// init & run

static ATOM register_class(HICON hIcon, HICON hIconSm) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.hInstance = g_hinst;
    wc.lpfnWndProc = main_proc;
    wc.lpszClassName = APP_CLASS;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = hIcon;
    wc.hIconSm = hIconSm;
    wc.style = CS_DBLCLKS;
    return RegisterClassExW(&wc);
}

int APIENTRY wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    crash_init();
    perf_init();
    perf_event("winmain");
    g_hinst = hInst;
    OleInit ole;            // also initializes COM (STA) for this thread
    if (!ole.ok()) return 1;
    {
        // the sync agent and its command line: no windows of the app's own
        CommandLine sc = parse_command_line(GetCommandLineW());
        if (sc.sync || sc.syncCli) crash_lean_dumps();
        if (sc.sync) std::_Exit(sync_agent_main(sc.headless));
        if (sc.syncCli) std::_Exit(sync_cli_main(sc.syncArgs));
        // Windows' passkey provider (pw_passkey.h): helpers that run with the package's identity
        if (sc.passkey == L"--passkey-package") std::_Exit(passkey_package_main(sc.path));
        if (!sc.passkey.empty() && sc.passkey != L"--passkey-server") std::_Exit(passkey_helper_main(sc.passkey));
    }

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES | ICC_TREEVIEW_CLASSES |
                              ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    perf_event("ole+commctrl");
    theme_init();
    theme_set_dpi(theme_dpi());     // fonts for the primary monitor; WM_CREATE adjusts
    perf_event("theme");

    settings_load_all();
    s_uiThread = GetCurrentThreadId();
    settings_set_change_hook(layout_save_soon);     // (every change written soon: a crash loses none)
    for (Pane& p : g_panes) {
        PaneScope ps(&p);
        p.view = settings_default_view();
        columns_load_sort();             // the order chosen last
    }
    // (per 10000; "dualSplit", per mille, from before, and for an older version: the fine
    // one counts while it still agrees with it, else an older version moved the split since)
    int coarseSplit = std::clamp(settings_pref(L"dualSplit", 500), 150, 850);
    int fineSplit = settings_pref(L"dualSplitFine", -1);
    g_dualSplit = fineSplit >= 1500 && fineSplit <= 8500 && (fineSplit + 5) / 10 == coarseSplit
                ? fineSplit : coarseSplit * 10;
    g_showHidden = settings_show_hidden();
    g_checkBoxes = settings_pref(L"checkBoxes", 0) != 0;
    g_cmdBarVisible = settings_pref(L"commandBar", 0) != 0;
    // like Explorer until chosen here
    int compact = settings_pref(L"compactView", -1);
    g_compactView = compact < 0 ? windows_compact_view() : compact != 0;
    g_showExtensions = std::clamp(settings_pref(L"showExtensions", -1), -1, 1);
    foldersizes_set_enabled(settings_pref(L"folderSizes", 1) != 0);
    theme_set_text_scale(settings_pref(L"textSize", 100));
    SplitMode sp = settings_splitter();
    if (sp.width >= 120 && sp.width <= 1200) g_splitterX = sp.width;
    if (sp.widthRight >= 140 && sp.widthRight <= 480) g_splitterRight = sp.widthRight;
    g_treeVisible = sp.treeVisible;

    // explorer-plus.exe [--new-window] [folder or file]
    CommandLine cl = parse_command_line(GetCommandLineW());
    std::wstring openPath = cl.path;
    bool newWindow = cl.newWindow;
    {
        // "explorer-plus.exe ..\docs": relative to the working directory
        if (!openPath.empty() && PathIsRelativeW(openPath.c_str()) && openPath.find(L':') == std::wstring::npos &&
            openPath.rfind(L"\\\\", 0) != 0) {
            WCHAR full[MAX_PATH * 4]{};
            DWORD n = GetFullPathNameW(openPath.c_str(), ARRAYSIZE(full), full, nullptr);
            if (n && n < ARRAYSIZE(full) && PathFileExistsW(full)) openPath = full;   // (a file: its folder)
        }
    }
    if (cl.play || cl.notepad) {
        // a media file opened by its type (assoc.cpp): the player alone, or the one running;
        // --notepad: the Notepad alone, or the one running
        int code = 0;
        if (cl.notepad ? notepad_open_file(openPath) : player_open_file(openPath)) {
            screenshot_init();
            MSG pm{};
            while (GetMessageW(&pm, nullptr, 0, 0) > 0)
                if (!tool_window_message(pm)) {
                    TranslateMessage(&pm);
                    DispatchMessageW(&pm);
                }
            code = (int)pm.wParam;
        }
        perf_flush();
        theme_shutdown();
        std::_Exit(code);                   // (as below: detached workers may still run)
    }
    if (cl.screenshot) {
        // Alt+Q held by the sync agent, no Explorer Plus running: the region picker alone, then
        // its picture editor (ends with the last of them; cancelled: at once)
        screenshot_start(0);
        MSG pm{};
        while (GetMessageW(&pm, nullptr, 0, 0) > 0)
            if (!tool_window_message(pm)) {
                TranslateMessage(&pm);
                DispatchMessageW(&pm);
            }
        perf_flush();
        theme_shutdown();
        std::_Exit((int)pm.wParam);
    }
    if (!cl.passkey.empty()) {
        // started by COM for Windows' passkey dialog: its own windows only (which passkey)
        int code = passkey_server_main();
        theme_shutdown();
        std::_Exit(code);
    }
    if (cl.passwords) {
        passwords_dialog(nullptr);
        theme_shutdown();
        std::_Exit(0);
    }
    if (cl.syncFolders) {
        // from the sync agent's tray icon: the Sync folders window alone
        sync_folders_dialog(nullptr);
        theme_shutdown();
        std::_Exit(0);
    }
    perf_event("settings");
    uint32_t tabsKey = tabs_key();
    if (!newWindow) {
        // the saved tab set belongs to one window: a second one started meanwhile opens as a
        // new window (both saving it, the last to write won and the other's tabs were lost);
        // started with a folder, it is a tab in that window instead
        WCHAR name[64];
        swprintf(name, ARRAYSIZE(name), L"Local\\ExplorerPlus.Tabs.%08x", tabsKey);
        HANDLE owner = CreateMutexW(nullptr, FALSE, name);       // (held while the window is open)
        if (owner && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(owner);
            if (!openPath.empty() && open_in_tabs_window(openPath, tabsKey)) {
                perf_flush();
                theme_shutdown();
                std::_Exit(0);
            }
            newWindow = true;
        } else {
            s_tabsOwner = owner;
        }
    }
    // the system image list is set up here, once, before any worker asks for icons (those
    // asking while it is still being initialized get no index: the tree showed "unknown
    // file" icons) — on a thread while the tabs are read
    std::thread icons;
    try { icons = std::thread([] { ComInit ci; sys_imagelist_init(); }); } catch (...) { sys_imagelist_init(); }
    // restored tabs (+ command-line folder): their folders parsed on a thread while the window
    // and its controls are made (WM_CREATE makes the tabs)
    tabmodel_prepare(openPath, !newWindow);
    detailspane_set_mode(settings_pref(L"paneMode", PANE_DETAILS) == PANE_PREVIEW ? PANE_PREVIEW : PANE_DETAILS);
    detailspane_set_visible(sp.detailsVisible);   // sets flags only (window created later)

    // the exe's own icon (taskbar, Alt+Tab, title bar), at the sizes the system uses
    HICON appIcon = nullptr, appIconSm = nullptr;
    LoadIconMetric(hInst, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &appIcon);
    LoadIconMetric(hInst, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &appIconSm);
    if (!appIcon) appIcon = LoadIconW(nullptr, IDI_APPLICATION);
    register_class(appIcon, appIconSm ? appIconSm : appIcon);
    s_accel = make_accels();        // (before the window: a preview handler may ask for it)

    // restore window rect, clamped to the work area of the monitor nearest the saved rect
    // (no saved rect: 1200 x 760 at 96 dpi, centered on the primary monitor and within it)
    int wx = CW_USEDEFAULT, wy = CW_USEDEFAULT;
    UINT sysDpi = GetDpiForSystem();
    int defW = MulDiv(1200, (int)sysDpi, 96), defH = MulDiv(760, (int)sysDpi, 96);
    int ww = defW, wh = defH;
    bool haveRect = (sp.winW > 500 && sp.winH > 350 && sp.x != INT_MIN && sp.y != INT_MIN);
    if (newWindow && haveRect) { sp.x += 32; sp.y += 32; }      // cascade
    if (haveRect) {
        RECT saved{ sp.x, sp.y, sp.x + sp.winW, sp.y + sp.winH };
        HMONITOR hm = MonitorFromRect(&saved, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (hm && GetMonitorInfoW(hm, &mi)) {
            RECT work = mi.rcWork;
            ww = min((int)sp.winW, (int)(work.right - work.left));
            wh = min((int)sp.winH, (int)(work.bottom - work.top));
            wx = max((int)work.left, min((int)sp.x, (int)(work.right  - 60)));
            wy = max((int)work.top,  min((int)sp.y, (int)(work.bottom - 60)));
            if (wx + ww > work.right)  ww = work.right - wx;
            if (wy + wh > work.bottom) wh = work.bottom - wy;
            if (ww < 500 || wh < 350) {  // fallback centered on that monitor
                ww = min(defW, (int)(work.right - work.left));
                wh = min(defH, (int)(work.bottom - work.top));
                wx = work.left + (work.right - work.left - ww) / 2;
                wy = work.top  + (work.bottom - work.top - wh) / 2;
            }
        }
    } else {
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            RECT work = mi.rcWork;
            ww = min(defW, (int)(work.right - work.left));
            wh = min(defH, (int)(work.bottom - work.top));
            wx = work.left + (work.right - work.left - ww) / 2;
            wy = work.top  + (work.bottom - work.top - wh) / 2;
        }
    }
    if (icons.joinable()) icons.join();
    HWND wnd = CreateWindowExW(0, APP_CLASS, L"Explorer Plus",
                               WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                               wx, wy, ww, wh, nullptr, nullptr, g_hinst, nullptr);
    if (!wnd) { tabmodel_init(); return 2; }        // (its thread joined)
    s_mainOpen = true;
    if (s_tabsOwner) SetPropW(wnd, kTabsProp, (HANDLE)(UINT_PTR)tabsKey);
    perf_event("window.created");
    enum_early_done();
    // the folder's listing is usually done by now (it started before the window): its rows
    // and icons go into the first paint, not into an empty list a moment after it. A slow
    // folder isn't waited for long.
    // (30 ms by a high-resolution timer: the system tick that timeouts go by is ~15.6 ms, and
    // a big folder held the window up to 46)
    HANDLE cap = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_MANUAL_RESET |
                                        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due{};
    due.QuadPart = -30 * 10000LL;                   // (relative, in 100 ns)
    if (cap && !SetWaitableTimer(cap, &due, 0, nullptr, nullptr, FALSE)) { CloseHandle(cap); cap = nullptr; }
    for (ULONGLONG until = GetTickCount64() + 30; !enum_startup_settled();) {
        MSG em;
        if (PeekMessageW(&em, wnd, WM_ENUM_DONE, WM_ENUM_DONE, PM_REMOVE) ||
            PeekMessageW(&em, wnd, WM_ASYNC_WAKE, WM_ASYNC_WAKE, PM_REMOVE)) {    // (the icons read)
            DispatchMessageW(&em);
            continue;
        }
        ULONGLONG now = GetTickCount64();
        if (cap ? WaitForSingleObject(cap, 0) == WAIT_OBJECT_0 : now >= until) break;
        MsgWaitForMultipleObjects(cap ? 1 : 0, &cap, FALSE, cap ? 100 : (DWORD)(until - now), QS_POSTMESSAGE);
    }
    if (cap) CloseHandle(cap);
    perf_event("window.listing");

    // shown cloaked until it is all painted: DWM would now and then put up a frame of the
    // controls before their first paint, white over the dark theme
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(wnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    ShowWindow(wnd, sp.maximized && !newWindow ? SW_SHOWMAXIMIZED : nCmdShow);
    RedrawWindow(wnd, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
    cloak = FALSE;
    DwmSetWindowAttribute(wnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
    perf_event("window.shown");
    s_windowShown = true;
    dnd_register_sources();        // (~4 ms: once the window is on screen)
    screenshot_init();              // Alt+Q
    std::thread(assoc_follow_exe).detach();     // (the media types registered: by an exe since moved?)
    std::thread(sync_agent_ensure_running).detach();    // (sync folders: their agent, when it isn't running)
    contextmenu_warm_up();

    HACCEL acc = s_accel;
    MSG m{};
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!m.hwnd && m.message == WM_FILEOPS_ENDED) { app_window_closed(); continue; }
        bool key = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN;
        if (tool_window_message(m)) continue;  // the player's, an editor's: their keys, not the main window's
        if (key && preview_translate_accelerator(&m)) continue;     // (an in-process handler's keys)
        if (cycle_focus(m)) continue;
        if (key && !edit_owns_key(m) && (text_size_key(m) || TranslateAcceleratorW(g_main, acc, &m)))
            continue;
        TranslateMessage(&m);
        if (!perf_on()) {
            DispatchMessageW(&m);
            continue;
        }
        // profiling: report messages that stall the UI for more than a frame
        double t0 = perf_now();
        DispatchMessageW(&m);
        double dur = perf_now() - t0;
        if (dur > 16) {
            WCHAR cls[64]{}, detail[160]{};
            if (m.hwnd) GetClassNameW(m.hwnd, cls, 64);
            swprintf_s(detail, L"msg=0x%04X wp=0x%llX %ls", m.message, (unsigned long long)m.wParam, cls);
            perf_event("slow.msg", dur, -1, detail);
        }
    }
    DestroyAcceleratorTable(acc);
    theme_shutdown();
    if (g_font) DeleteObject(g_font);
    if (g_iconFont) DeleteObject(g_iconFont);
    if (g_mdl2Font) DeleteObject(g_mdl2Font);
    if (appIcon) DestroyIcon(appIcon);
    if (appIconSm) DestroyIcon(appIconSm);
    // Detached workers (listing, thumbnails, icons, previews) may still be running:
    // returning would run the static destructors under them. Everything is saved by
    // now and the clipboard is flushed at copy time, so end the process here.
    std::_Exit((int)m.wParam);
}