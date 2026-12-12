#include "menucustom.h"
#include "notepad.h"
#include "player.h"
#include "resource.h"
#include "settings.h"
#include "theme.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <string>

namespace {

enum { ID_LIST = 100, ID_ALL = 101 };
enum Group { G_BUTTONS, G_ENTRIES };

struct Dlg {
    HWND wnd = nullptr, list = nullptr, all = nullptr, ok = nullptr, cancel = nullptr;
    int dpi = 96;
    HFONT font = nullptr, bold = nullptr;
    std::vector<MenuChoice> choices;     // the buttons, then the entries
    size_t buttons = 0;
    bool done = false, saved = false;
    RECT text{};
};
Dlg* s_dlg = nullptr;

int px(const Dlg& d, int v) { return MulDiv(v, d.dpi, 96); }

const wchar_t kHeading[] = L"Customize the context menu";
const wchar_t kExplain[] =
    L"Untick what the menu shouldn't show. The choice holds wherever the entry appears, for every file type.\n"
    L"Hidden entries stay in the full menu: Shift+right-click, or Shift+F10.";

void make_fonts(Dlg& d) {
    if (d.font) DeleteObject(d.font);
    if (d.bold) DeleteObject(d.bold);
    d.font = theme_create_font(d.dpi, FW_REGULAR);
    d.bold = theme_create_font(d.dpi, FW_SEMIBOLD, 140);
    for (HWND h : { d.list, d.all, d.ok, d.cancel })
        if (h) SendMessageW(h, WM_SETFONT, (WPARAM)d.font, TRUE);
}

void layout(Dlg& d) {
    RECT rc{};
    GetClientRect(d.wnd, &rc);
    int m = px(d, 24);
    HDC dc = GetDC(d.wnd);
    HGDIOBJ of = SelectObject(dc, d.bold);
    RECT h{ m, m, rc.right - m, m };
    DrawTextW(dc, kHeading, -1, &h, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, d.font);
    RECT t{ m, h.bottom + px(d, 10), rc.right - m, 0 };
    DrawTextW(dc, kExplain, -1, &t, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, of);
    ReleaseDC(d.wnd, dc);
    t.right = rc.right - m;
    d.text = t;
    int bh = px(d, 32), bw = px(d, 110), by = rc.bottom - m - bh;
    int listTop = t.bottom + px(d, 16);
    MoveWindow(d.list, m, listTop, rc.right - 2 * m, std::max(px(d, 60), by - px(d, 16) - listTop), TRUE);
    MoveWindow(d.all, m, by, bw, bh, TRUE);
    MoveWindow(d.cancel, rc.right - m - bw, by, bw, bh, TRUE);
    MoveWindow(d.ok, rc.right - m - 2 * bw - px(d, 8), by, bw, bh, TRUE);
    ListView_SetColumnWidth(d.list, 0, rc.right - 2 * m - GetSystemMetricsForDpi(SM_CXVSCROLL, d.dpi) - px(d, 4));
    InvalidateRect(d.wnd, nullptr, FALSE);
}

void apply_theme(Dlg& d) {
    BOOL dark = g_dark;
    DwmSetWindowAttribute(d.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    theme_style_list(d.list);
    for (HWND h : { d.all, d.ok, d.cancel }) theme_style_control(h);
    RedrawWindow(d.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
}

HBRUSH s_bg = nullptr;
COLORREF s_bgColor = CLR_INVALID;
HBRUSH bg_brush() {
    COLORREF c = pal().content;
    if (!s_bg || s_bgColor != c) {
        if (s_bg) DeleteObject(s_bg);
        s_bg = CreateSolidBrush(c);
        s_bgColor = c;
    }
    return s_bg;
}

// a group's title: drawn here, legible on both themes (the list's own is dark blue on dark)
void draw_group(Dlg& d, NMLVCUSTOMDRAW* cd) {
    const Palette& c = pal();
    HDC dc = cd->nmcd.hdc;
    RECT r{ cd->nmcd.rc.left, cd->rcText.top, cd->nmcd.rc.right, cd->rcText.bottom };
    fill_rect(dc, r, c.content);
    const wchar_t* title = cd->nmcd.dwItemSpec == G_BUTTONS ? L"Icon row" : L"Entries";
    HGDIOBJ of = SelectObject(dc, (HFONT)SendMessageW(d.list, WM_GETFONT, 0, 0));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c.text);
    RECT t{ r.left + px(d, 10), r.top, r.right, r.bottom };
    DrawTextW(dc, title, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_CALCRECT);
    t.top = r.top;
    t.bottom = r.bottom;
    DrawTextW(dc, title, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, of);
    int y = (r.top + r.bottom) / 2;
    RECT line{ t.right + px(d, 10), y, r.right - px(d, 10), y + 1 };
    if (line.right > line.left) fill_rect(dc, line, c.divider);
}

void on_create(Dlg& d, HWND hwnd) {
    d.wnd = hwnd;
    d.dpi = (int)GetDpiForWindow(hwnd);
    d.list = CreateWindowExW(0, WC_LISTVIEWW, L"Menu entries",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS |
                                 LVS_SINGLESEL | LVS_NOCOLUMNHEADER,
                             0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)ID_LIST, g_hinst, nullptr);
    ListView_SetExtendedListViewStyle(d.list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    LVCOLUMNW col{};
    col.mask = LVCF_WIDTH;
    col.cx = 100;
    ListView_InsertColumn(d.list, 0, &col);
    ListView_EnableGroupView(d.list, TRUE);
    for (int g : { G_BUTTONS, G_ENTRIES }) {
        if (g == G_BUTTONS && !d.buttons) continue;
        LVGROUP lg{ sizeof(lg) };
        lg.mask = LVGF_HEADER | LVGF_GROUPID;
        lg.pszHeader = const_cast<wchar_t*>(g == G_BUTTONS ? L"Icon row" : L"Entries");
        lg.iGroupId = g;
        ListView_InsertGroup(d.list, -1, &lg);
    }
    for (int i = 0; i < (int)d.choices.size(); ++i) {
        LVITEMW it{};
        it.mask = LVIF_TEXT | LVIF_GROUPID | LVIF_PARAM;
        it.iItem = i;
        it.iGroupId = (size_t)i < d.buttons ? G_BUTTONS : G_ENTRIES;
        it.lParam = i;
        it.pszText = const_cast<wchar_t*>(d.choices[i].text.c_str());
        int at = ListView_InsertItem(d.list, &it);
        ListView_SetCheckState(d.list, at, d.choices[i].shown);
    }
    auto button = [&](const wchar_t* text, int id, bool def = false) {
        return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                               0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)id, g_hinst, nullptr);
    };
    d.all = button(L"Show all", ID_ALL);
    d.ok = button(L"OK", IDOK, true);
    d.cancel = button(L"Cancel", IDCANCEL);
    make_fonts(d);
    apply_theme(d);
    layout(d);
    ListView_SetItemState(d.list, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
}

void save(Dlg& d) {
    int n = ListView_GetItemCount(d.list);
    for (int i = 0; i < n; ++i) {
        LVITEMW it{};
        it.mask = LVIF_PARAM;
        it.iItem = i;
        if (ListView_GetItem(d.list, &it) && it.lParam >= 0 && (size_t)it.lParam < d.choices.size())
            d.choices[(size_t)it.lParam].shown = ListView_GetCheckState(d.list, i) != 0;
    }
    std::vector<std::wstring> before = settings_menu_hidden();
    std::vector<std::wstring> after = menu_rules_update(before, d.choices);
    if (after != before) {
        if (!settings_set_menu_hidden(after)) {
            MessageBoxW(d.wnd, L"The settings file couldn't be written: nothing was changed.", kHeading, MB_OK | MB_ICONWARNING);
            return;
        }
        d.saved = true;
    }
    d.done = true;
}

LRESULT CALLBACK dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Dlg* pd = s_dlg;
    if (msg == WM_CREATE && pd) { on_create(*pd, hwnd); return 0; }
    if (!pd || pd->wnd != hwnd) return DefWindowProcW(hwnd, msg, wp, lp);
    Dlg& d = *pd;
    switch (msg) {
        case WM_SIZE: layout(d); return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = { px(d, 420), px(d, 380) };
            return 0;
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, bg_brush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            const Palette& c = pal();
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, c.text);
            int m = px(d, 24);
            RECT h{ m, m, d.text.right, d.text.top };
            HGDIOBJ of = SelectObject(dc, d.bold);
            DrawTextW(dc, kHeading, -1, &h, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, d.font);
            SetTextColor(dc, c.textSecondary);
            RECT t = d.text;
            DrawTextW(dc, kExplain, -1, &t, DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, of);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORBTN:
            SetBkColor((HDC)wp, pal().content);
            return (LRESULT)bg_brush();
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_ALL: ListView_SetCheckState(d.list, -1, TRUE); return 0;
                case IDOK: save(d); return 0;
                case IDCANCEL: d.done = true; return 0;
            }
            break;
        case WM_NOTIFY: {
            auto* hdr = (NMHDR*)lp;
            if (hdr->hwndFrom == d.list && hdr->code == NM_CUSTOMDRAW) {
                auto* cd = (NMLVCUSTOMDRAW*)lp;
                if (cd->dwItemType == LVCDI_GROUP) {
                    if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) { draw_group(d, cd); return CDRF_SKIPDEFAULT; }
                    return CDRF_DODEFAULT;
                }
                return cd->nmcd.dwDrawStage == CDDS_PREPAINT ? CDRF_NOTIFYITEMDRAW : CDRF_DODEFAULT;
            }
            break;
        }
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE) SetFocus(d.list);
            return 0;
        case WM_SETTINGCHANGE:
            if (!((lp && lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST)) break;
            [[fallthrough]];
        case WM_SYSCOLORCHANGE:
            theme_reload();
            apply_theme(d);
            break;
        case WM_DPICHANGED: {
            d.dpi = HIWORD(wp);
            make_fonts(d);
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout(d);
            return 0;
        }
        case WM_CLOSE: d.done = true; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool menu_customize(HWND owner, const std::vector<MenuChoice>& buttons, const std::vector<MenuChoice>& entries) {
    if (s_dlg) {
        SetForegroundWindow(s_dlg->wnd);
        return false;
    }
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = g_hinst;
        wc.lpfnWndProc = dlg_proc;
        wc.lpszClassName = L"ExplorerPlusMenuCustomize";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &wc.hIconSm);
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &wc.hIcon);
        RegisterClassExW(&wc);
    }
    Dlg d;
    // (one row per key: an entry listed twice in the menu is one choice)
    auto add = [&](const MenuChoice& c) {
        for (auto& x : d.choices)
            if (ini_ieq(x.key, c.key) && ini_ieq(x.text, c.text)) return;
        d.choices.push_back(c);
    };
    for (auto& c : buttons) add(c);
    d.buttons = d.choices.size();
    for (auto& c : entries) add(c);
    s_dlg = &d;
    // centred on the owner, at its DPI
    HWND top = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    RECT orc{};
    if (top) GetWindowRect(top, &orc);
    int dpi = top ? (int)GetDpiForWindow(top) : 96;
    int w = MulDiv(460, dpi, 96), h = MulDiv(560, dpi, 96);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(top, MONITOR_DEFAULTTONEAREST), &mi);
    w = std::min(w, (int)(mi.rcWork.right - mi.rcWork.left));
    h = std::min(h, (int)(mi.rcWork.bottom - mi.rcWork.top));
    int x = std::clamp((int)(orc.left + orc.right - w) / 2, (int)mi.rcWork.left, (int)mi.rcWork.right - w);
    int y = std::clamp((int)(orc.top + orc.bottom - h) / 2, (int)mi.rcWork.top, (int)mi.rcWork.bottom - h);
    HWND wnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, L"ExplorerPlusMenuCustomize", L"Context menu",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN, x, y, w, h, top,
                               nullptr, g_hinst, nullptr);
    if (!wnd) { s_dlg = nullptr; return false; }
    if (top) EnableWindow(top, FALSE);
    ShowWindow(wnd, SW_SHOW);
    SetForegroundWindow(wnd);
    // modal: its own loop until closed (a WM_QUIT is passed on)
    MSG m{};
    bool quit = false;
    while (!d.done) {
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) { quit = true; break; }
        if (player_owns(m.hwnd)) {
            if ((m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) && player_translate(&m)) continue;
        } else if (notepad_owns(m.hwnd)) {
            if (notepad_translate(&m)) continue;
        } else if (IsDialogMessageW(wnd, &m)) {
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (top) {
        EnableWindow(top, TRUE);
        SetForegroundWindow(top);
    }
    DestroyWindow(wnd);
    if (d.font) DeleteObject(d.font);
    if (d.bold) DeleteObject(d.bold);
    s_dlg = nullptr;
    if (quit) PostQuitMessage((int)m.wParam);
    return d.saved;
}
