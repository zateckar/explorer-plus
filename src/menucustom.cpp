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

enum { ID_LIST = 100, ID_ALL = 101, ID_UP = 102, ID_DOWN = 103, ID_ADDLINE = 104, ID_DELLINE = 105, ID_RESET = 106 };
enum Group { G_BUTTONS, G_ENTRIES };
constexpr int kLine = -1;                // a row that is a dividing line

struct Dlg {
    HWND wnd = nullptr, list = nullptr, all = nullptr, ok = nullptr, cancel = nullptr;
    HWND up = nullptr, down = nullptr, addLine = nullptr, delLine = nullptr, reset = nullptr;
    int dpi = 96;
    HFONT font = nullptr, bold = nullptr;
    std::vector<MenuChoice> choices;     // the buttons, then the entries (as built)
    size_t buttons = 0;
    // the list's rows, top down: a choice's index, or kLine (the entries' only). The list view's
    // item i is rows[i] (inserted in this order: the buttons' group first)
    std::vector<int> rows, initial, builtIn;
    bool ordered = false;                // the settings have an order (for any menu)
    bool fresh = false;                  // "Reset order": the order made anew, every menu's
    bool filling = false;                // (the rows being put in: their state images too)
    bool done = false, saved = false;
    RECT text{};
};
Dlg* s_dlg = nullptr;

int px(const Dlg& d, int v) { return MulDiv(v, d.dpi, 96); }

const wchar_t kHeading[] = L"Customize the context menu";
const wchar_t kExplain[] =
    L"Untick what the menu shouldn't show. Move entries to change their order (Alt+Up, Alt+Down), and add "
    L"dividing lines where you want them. The choices hold wherever an entry appears, for every file type.\n"
    L"Hidden entries stay in the full menu: Shift+right-click, or Shift+F10.";

bool is_button(const Dlg& d, int row) { return d.rows[row] != kLine && (size_t)d.rows[row] < d.buttons; }
bool is_line(const Dlg& d, int row) { return row >= 0 && row < (int)d.rows.size() && d.rows[row] == kLine; }

// the rows as built: the buttons, then the entries with their lines
std::vector<int> built_rows(const Dlg& d) {
    std::vector<int> out;
    for (size_t i = 0; i < d.choices.size(); ++i) {
        if (i > d.buttons && d.choices[i].divider) out.push_back(kLine);
        out.push_back((int)i);
    }
    return out;
}

// the rows in the user's order (settings' [contextmenu] row / order lines)
std::vector<int> ordered_rows(const Dlg& d, const MenuLayout& layout) {
    std::vector<int> out;
    std::vector<MenuChoice> b(d.choices.begin(), d.choices.begin() + (ptrdiff_t)d.buttons);
    std::vector<MenuChoice> e(d.choices.begin() + (ptrdiff_t)d.buttons, d.choices.end());
    for (auto& p : menu_layout_apply(layout.row, b)) out.push_back((int)p.index);
    bool first = true;
    for (auto& p : menu_layout_apply(layout.entries, e)) {
        if (p.divider && !first) out.push_back(kLine);
        out.push_back((int)(d.buttons + p.index));
        first = false;
    }
    return out;
}

// the order the rows give (a line belongs to the entry below it; at the top or doubled: one or none)
MenuLayout layout_of(const Dlg& d, const std::vector<int>& rows) {
    MenuLayout l;
    bool line = false;
    for (int r : rows) {
        if (r == kLine) { line = true; continue; }
        if ((size_t)r < d.buttons) l.row.push_back({ d.choices[(size_t)r].key });
        else l.entries.push_back({ d.choices[(size_t)r].key, line && !l.entries.empty() });
        line = false;
    }
    return l;
}

int selected(const Dlg& d) { return ListView_GetNextItem(d.list, -1, LVNI_SELECTED); }

void make_fonts(Dlg& d) {
    if (d.font) DeleteObject(d.font);
    if (d.bold) DeleteObject(d.bold);
    d.font = theme_create_font(d.dpi, FW_REGULAR);
    d.bold = theme_create_font(d.dpi, FW_SEMIBOLD, 140);
    for (HWND h : { d.list, d.all, d.ok, d.cancel, d.up, d.down, d.addLine, d.delLine, d.reset })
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
    int bh = px(d, 32), bw = px(d, 110), gap = px(d, 8), by = rc.bottom - m - bh;
    int side = px(d, 130);                           // the order buttons, right of the list
    int listTop = t.bottom + px(d, 16);
    int listW = std::max(px(d, 120), (int)rc.right - 2 * m - side - gap);
    MoveWindow(d.list, m, listTop, listW, std::max(px(d, 60), by - px(d, 16) - listTop), TRUE);
    int sx = m + listW + gap, sy = listTop;
    for (HWND b : { d.up, d.down }) { MoveWindow(b, sx, sy, side, bh, TRUE); sy += bh + gap; }
    sy += gap * 2;
    for (HWND b : { d.addLine, d.delLine }) { MoveWindow(b, sx, sy, side, bh, TRUE); sy += bh + gap; }
    MoveWindow(d.all, m, by, bw, bh, TRUE);
    MoveWindow(d.reset, m + bw + gap, by, bw, bh, TRUE);
    MoveWindow(d.cancel, rc.right - m - bw, by, bw, bh, TRUE);
    MoveWindow(d.ok, rc.right - m - 2 * bw - gap, by, bw, bh, TRUE);
    ListView_SetColumnWidth(d.list, 0, listW - GetSystemMetricsForDpi(SM_CXVSCROLL, d.dpi) - px(d, 4));
    InvalidateRect(d.wnd, nullptr, FALSE);
}

void apply_theme(Dlg& d) {
    BOOL dark = g_dark;
    DwmSetWindowAttribute(d.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    theme_style_list(d.list);
    for (HWND h : { d.all, d.ok, d.cancel, d.up, d.down, d.addLine, d.delLine, d.reset }) theme_style_control(h);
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

// a dividing line's row: the line as the menu draws it, across where the entries' text starts
void draw_line_row(Dlg& d, NMLVCUSTOMDRAW* cd) {
    const Palette& c = pal();
    HDC dc = cd->nmcd.hdc;
    int i = (int)cd->nmcd.dwItemSpec;
    RECT r{};
    ListView_GetItemRect(d.list, i, &r, LVIR_BOUNDS);
    bool sel = ListView_GetItemState(d.list, i, LVIS_SELECTED) & LVIS_SELECTED;
    bool focus = sel && GetFocus() == d.list;
    fill_rect(dc, r, sel ? blend(c.content, c.accent, focus ? 0.30 : 0.15) : c.content);
    if (focus) {
        RECT f = r;
        fill_rect(dc, RECT{ f.left, f.top, f.right, f.top + 1 }, c.accent);
        fill_rect(dc, RECT{ f.left, f.bottom - 1, f.right, f.bottom }, c.accent);
        fill_rect(dc, RECT{ f.left, f.top, f.left + 1, f.bottom }, c.accent);
        fill_rect(dc, RECT{ f.right - 1, f.top, f.right, f.bottom }, c.accent);
    }
    int y = (r.top + r.bottom) / 2;
    RECT line{ r.left + px(d, 12), y, r.right - px(d, 12), y + std::max(1, px(d, 1)) };
    fill_rect(dc, line, sel ? c.text : c.textSecondary);
}

// the rows into the list view (the ticks read back first: they live in the choices meanwhile)
void read_ticks(Dlg& d) {
    int n = ListView_GetItemCount(d.list);
    for (int i = 0; i < n && i < (int)d.rows.size(); ++i)
        if (d.rows[i] != kLine) d.choices[(size_t)d.rows[i]].shown = ListView_GetCheckState(d.list, i) != 0;
}

void update_buttons(Dlg& d);

void fill(Dlg& d, int select) {
    d.filling = true;
    SendMessageW(d.list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(d.list);
    for (int i = 0; i < (int)d.rows.size(); ++i) {
        int r = d.rows[i];
        LVITEMW it{};
        it.mask = LVIF_TEXT | LVIF_GROUPID | LVIF_PARAM;
        it.iItem = i;
        it.iGroupId = r != kLine && (size_t)r < d.buttons ? G_BUTTONS : G_ENTRIES;
        it.lParam = r;
        it.pszText = const_cast<wchar_t*>(r == kLine ? L"Dividing line" : d.choices[(size_t)r].text.c_str());
        int at = ListView_InsertItem(d.list, &it);
        if (r == kLine) {
            ListView_SetItemState(d.list, at, INDEXTOSTATEIMAGEMASK(0), LVIS_STATEIMAGEMASK);   // (no tick box)
        } else {
            ListView_SetCheckState(d.list, at, d.choices[(size_t)r].shown);
        }
    }
    if (select >= 0 && select < (int)d.rows.size()) {
        ListView_SetItemState(d.list, select, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
        ListView_EnsureVisible(d.list, select, FALSE);
    }
    SendMessageW(d.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(d.list, nullptr, TRUE);
    d.filling = false;
    update_buttons(d);
}

// the rows a move may cross: the row's own group (the buttons stay in the icon row)
void group_span(const Dlg& d, int row, int& first, int& last) {
    bool b = is_button(d, row);
    first = 0;
    last = (int)d.rows.size() - 1;
    for (int i = 0; i < (int)d.rows.size(); ++i)
        if (is_button(d, i) != b) {
            if (i < row) first = i + 1;
            else { last = i - 1; break; }
        }
}

void update_buttons(Dlg& d) {
    int s = selected(d), first = 0, last = -1;
    if (s >= 0) group_span(d, s, first, last);
    bool entry = s >= 0 && !is_line(d, s) && !is_button(d, s);
    EnableWindow(d.up, s > first);
    EnableWindow(d.down, s >= 0 && s < last);
    // (a line parts two entries: not above the first, nor right under another)
    EnableWindow(d.addLine, entry && s > first && !is_line(d, s - 1));
    EnableWindow(d.delLine, is_line(d, s));
    // (also when only other menus' entries were ordered: it resets them too)
    EnableWindow(d.reset, d.rows != d.builtIn || (d.ordered && !d.fresh));
}

void move(Dlg& d, int by) {
    int s = selected(d), first = 0, last = -1;
    if (s < 0) return;
    group_span(d, s, first, last);
    int to = s + by;
    if (to < first || to > last) { MessageBeep(MB_OK); return; }
    read_ticks(d);
    std::swap(d.rows[s], d.rows[to]);
    fill(d, to);
}

void add_line(Dlg& d) {
    int s = selected(d);
    if (!IsWindowEnabled(d.addLine)) { MessageBeep(MB_OK); return; }
    read_ticks(d);
    d.rows.insert(d.rows.begin() + s, kLine);
    fill(d, s + 1);                              // (the entry stays selected: a line is above it now)
}

void remove_line(Dlg& d) {
    int s = selected(d);
    if (!is_line(d, s)) { MessageBeep(MB_OK); return; }
    read_ticks(d);
    d.rows.erase(d.rows.begin() + s);
    fill(d, std::min(s, (int)d.rows.size() - 1));
}

void reset_order(Dlg& d) {
    int s = selected(d);
    int keep = s >= 0 ? d.rows[s] : kLine;
    read_ticks(d);
    d.rows = d.builtIn;
    d.fresh = true;
    auto at = keep == kLine ? d.rows.end() : std::find(d.rows.begin(), d.rows.end(), keep);
    fill(d, at == d.rows.end() ? 0 : (int)(at - d.rows.begin()));
}

// the list's keys: Alt+Up / Alt+Down move, Insert adds a line above, Delete takes one away
LRESULT CALLBACK list_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
    Dlg& d = *(Dlg*)ref;
    if (msg == WM_SYSKEYDOWN && (wp == VK_UP || wp == VK_DOWN)) { move(d, wp == VK_UP ? -1 : 1); return 0; }
    if (msg == WM_KEYDOWN && wp == VK_INSERT) { add_line(d); return 0; }
    if (msg == WM_KEYDOWN && wp == VK_DELETE) { remove_line(d); return 0; }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, list_proc, 1);
    return DefSubclassProc(h, msg, wp, lp);
}

void on_create(Dlg& d, HWND hwnd) {
    d.wnd = hwnd;
    d.dpi = (int)GetDpiForWindow(hwnd);
    d.list = CreateWindowExW(0, WC_LISTVIEWW, L"Menu entries",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS |
                                 LVS_SINGLESEL | LVS_NOCOLUMNHEADER,
                             0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)ID_LIST, g_hinst, nullptr);
    ListView_SetExtendedListViewStyle(d.list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowSubclass(d.list, list_proc, 1, (DWORD_PTR)&d);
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
    auto button = [&](const wchar_t* text, int id, bool def = false) {
        return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                               0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)id, g_hinst, nullptr);
    };
    d.up = button(L"Move up", ID_UP);
    d.down = button(L"Move down", ID_DOWN);
    d.addLine = button(L"Add divider", ID_ADDLINE);
    d.delLine = button(L"Remove divider", ID_DELLINE);
    d.all = button(L"Show all", ID_ALL);
    d.reset = button(L"Reset order", ID_RESET);
    d.ok = button(L"OK", IDOK, true);
    d.cancel = button(L"Cancel", IDCANCEL);
    make_fonts(d);
    apply_theme(d);
    layout(d);
    fill(d, 0);
}

void save(Dlg& d) {
    read_ticks(d);
    // the order: the part (icon row, entries) that changed (the other stays as it is, for every
    // menu); after "Reset order" in place of all of it - a part left as built: none
    auto part = [&](const std::vector<int>& rows, bool buttons) {
        std::vector<int> out;
        for (int r : rows)
            if ((r != kLine && (size_t)r < d.buttons) == buttons) out.push_back(r);
        return out;
    };
    const std::vector<int>& from = d.fresh ? d.builtIn : d.initial;
    MenuLayout now = layout_of(d, d.rows);
    if (part(d.rows, true) == part(from, true)) now.row.clear();
    if (part(d.rows, false) == part(from, false)) now.entries.clear();
    const MenuLayout* order = d.fresh || !now.empty() ? &now : nullptr;
    int r = settings_update_menu(d.choices, order, d.fresh);
    if (r < 0) {
        MessageBoxW(d.wnd, L"The settings file couldn't be written: nothing was changed.", kHeading, MB_OK | MB_ICONWARNING);
        return;
    }
    d.saved = r > 0;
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
            mm->ptMinTrackSize = { px(d, 520), px(d, 420) };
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
        case WM_COMMAND: {
            int id = LOWORD(wp);
            bool back = id >= ID_UP && id <= ID_RESET;   // (focus back to the list: the keys go on working there)
            switch (id) {
                case ID_ALL:
                    for (int i = 0; i < (int)d.rows.size(); ++i)
                        if (!is_line(d, i)) ListView_SetCheckState(d.list, i, TRUE);
                    return 0;
                case ID_UP: move(d, -1); break;
                case ID_DOWN: move(d, 1); break;
                case ID_ADDLINE: add_line(d); break;
                case ID_DELLINE: remove_line(d); break;
                case ID_RESET: reset_order(d); break;
                case IDOK: save(d); return 0;
                case IDCANCEL: d.done = true; return 0;
            }
            if (back) {
                // (a button disabled by the move had the focus: the list takes it, not nothing)
                if (!IsWindowEnabled(GetFocus())) SetFocus(d.list);
                return 0;
            }
            break;
        }
        case WM_NOTIFY: {
            auto* hdr = (NMHDR*)lp;
            if (hdr->hwndFrom != d.list) break;
            if (hdr->code == NM_CUSTOMDRAW) {
                auto* cd = (NMLVCUSTOMDRAW*)lp;
                if (cd->dwItemType == LVCDI_GROUP) {
                    if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) { draw_group(d, cd); return CDRF_SKIPDEFAULT; }
                    return CDRF_DODEFAULT;
                }
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT && is_line(d, (int)cd->nmcd.dwItemSpec)) {
                    draw_line_row(d, cd);
                    return CDRF_SKIPDEFAULT;
                }
                return CDRF_DODEFAULT;
            }
            if (hdr->code == LVN_ITEMCHANGING) {
                // a line has no tick box: Space or "Show all" don't give it one
                auto* nm = (NMLISTVIEW*)lp;
                if (!d.filling && is_line(d, nm->iItem) && (nm->uChanged & LVIF_STATE) &&
                    ((nm->uNewState ^ nm->uOldState) & LVIS_STATEIMAGEMASK))
                    return TRUE;
                return FALSE;
            }
            if (hdr->code == LVN_ITEMCHANGED) {
                auto* nm = (NMLISTVIEW*)lp;
                if (!d.filling && (nm->uChanged & LVIF_STATE) && ((nm->uNewState ^ nm->uOldState) & LVIS_SELECTED))
                    update_buttons(d);
                return 0;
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
    d.builtIn = built_rows(d);
    MenuLayout saved = settings_menu_layout();
    d.ordered = !saved.empty();
    d.rows = d.initial = ordered_rows(d, saved);
    s_dlg = &d;
    // centred on the owner, at its DPI
    HWND top = owner ? GetAncestor(owner, GA_ROOT) : nullptr;
    RECT orc{};
    if (top) GetWindowRect(top, &orc);
    int dpi = top ? (int)GetDpiForWindow(top) : 96;
    int w = MulDiv(560, dpi, 96), h = MulDiv(620, dpi, 96);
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
