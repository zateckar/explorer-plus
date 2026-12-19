#include "form.h"
#include "resource.h"
#include "shell_utils.h"
#include "theme.h"
#include <dwmapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <algorithm>
#include <memory>

namespace uiform {

HBRUSH s_bg = nullptr, s_box = nullptr;
COLORREF s_bgColor = CLR_INVALID, s_boxColor = CLR_INVALID;
HBRUSH brush(HBRUSH& b, COLORREF& have, COLORREF want) {
    if (!b || have != want) {
        if (b) DeleteObject(b);
        b = CreateSolidBrush(want);
        have = want;
    }
    return b;
}
HBRUSH bg_brush() { return brush(s_bg, s_bgColor, pal().content); }
HBRUSH box_brush() { return brush(s_box, s_boxColor, pal().boxFill); }

int text_height(Form& f, HFONT font, const std::wstring& s, int width, UINT flags) {
    if (s.empty()) return 0;
    HDC dc = GetDC(f.wnd);
    HGDIOBJ of = SelectObject(dc, font);
    RECT r{ 0, 0, width, 0 };
    DrawTextW(dc, s.c_str(), -1, &r, flags | DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, of);
    ReleaseDC(f.wnd, dc);
    return r.bottom;
}

int button_width(Form& f, const std::wstring& s) {
    HDC dc = GetDC(f.wnd);
    HGDIOBJ of = SelectObject(dc, f.font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    SelectObject(dc, of);
    ReleaseDC(f.wnd, dc);
    return std::max(f.px(96), (int)sz.cx + f.px(28));
}

// positions everything for the client width; returns the height the form wants
int layout(Form& f, bool move) {
    RECT rc{};
    GetClientRect(f.wnd, &rc);
    int m = f.px(24), cw = rc.right - 2 * m, y = m;
    auto place = [&](HWND h, int x, int yy, int w, int hh) { if (h && move) MoveWindow(h, x, yy, w, hh, TRUE); };
    if (!f.heading.empty()) {
        int hh = text_height(f, f.bold, f.heading, cw, DT_SINGLELINE);
        f.headRc = { m, y, m + cw, y + hh };
        y += hh + f.px(8);
    }
    if (!f.text.empty()) {
        int th = text_height(f, f.font, f.text, cw);
        f.textRc = { m, y, m + cw, y + th };
        y += th + f.px(16);
    }
    for (auto& fl : f.fields) {
        if (fl.lab) {
            place(fl.lab, m, y, cw, f.px(20));
            y += f.px(22);
        }
        int h = fl.kind == F_CODE ? f.px(46) : fl.kind == F_BOOL ? f.px(24) : fl.kind == F_MULTI ? f.px(76) : f.px(28);
        if (fl.btn) {
            int bw = button_width(f, L"Browse...");
            place(fl.ctl, m, y, cw - bw - f.px(8), h);
            place(fl.btn, m + cw - bw, y, bw, h);
        } else if (fl.kind == F_CHOICE) {
            place(fl.ctl, m, y, cw, f.px(240));          // (a combo box's height includes its drop-down)
        } else {
            place(fl.ctl, m, y, cw, h);
        }
        y += h;
        if (fl.hint) {
            int hh = text_height(f, f.font, fl.help, cw);
            place(fl.hint, m, y + f.px(4), cw, hh);
            y += f.px(4) + hh;
        }
        y += f.px(14);
    }
    int bh = f.px(32), by = rc.bottom - m - bh;
    int want = y;
    if (f.list) {
        int bottom = by - f.px(16);
        place(f.list, m, y, cw, std::max(f.px(60), bottom - y));
        want += f.px(f.listHeight) + f.px(16);
        if (move) {
            int w = cw - GetSystemMetricsForDpi(SM_CXVSCROLL, f.dpi) - f.px(4), used = 0;
            for (size_t c = 0; c < f.columns.size(); ++c) {
                int cwid = c + 1 == f.columns.size() ? w - used : w * f.widths[c] / 1000;
                ListView_SetColumnWidth(f.list, (int)c, cwid);
                used += cwid;
            }
        }
    } else {
        by = std::max(by, y + f.px(6));
    }
    int lx = m, rx = rc.right - m;
    for (auto& b : f.buttons) if (b.left) { int w = button_width(f, b.text); place(b.h, lx, by, w, bh); lx += w + f.px(8); }
    for (auto it = f.buttons.rbegin(); it != f.buttons.rend(); ++it)
        if (!it->left) { int w = button_width(f, it->text); rx -= w; place(it->h, rx, by, w, bh); rx -= f.px(8); }
    if (move) InvalidateRect(f.wnd, nullptr, TRUE);
    return want + bh + m + f.px(6);
}

void apply_fonts(Form& f) {
    for (HFONT* h : { &f.font, &f.bold, &f.big }) if (*h) DeleteObject(*h);
    f.font = theme_create_font(f.dpi, FW_REGULAR);
    f.bold = theme_create_font(f.dpi, FW_SEMIBOLD, 140);
    f.big = theme_create_font(f.dpi, FW_SEMIBOLD, 170);
    EnumChildWindows(f.wnd, [](HWND h, LPARAM lp) { SendMessageW(h, WM_SETFONT, (WPARAM)((Form*)lp)->font, TRUE); return TRUE; }, (LPARAM)&f);
    for (auto& fl : f.fields) {
        if (fl.kind == F_CODE && fl.ctl) SendMessageW(fl.ctl, WM_SETFONT, (WPARAM)f.big, TRUE);
        if (fl.kind == F_CHOICE && fl.ctl) {
            SendMessageW(fl.ctl, CB_SETITEMHEIGHT, (WPARAM)-1, f.px(20));      // the closed box
            SendMessageW(fl.ctl, CB_SETITEMHEIGHT, 0, f.px(24));               // the list's rows
        }
    }
}

// a checkbox, drawn here (NM_CUSTOMDRAW): the dark theme's box, but its label would be black
LRESULT draw_check(Form& f, NMCUSTOMDRAW* cd) {
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND h = cd->hdr.hwndFrom;
    HDC dc = cd->hdc;
    RECT rc = cd->rc;
    FillRect(dc, &rc, bg_brush());
    bool on = SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
    bool off = (cd->uItemState & CDIS_DISABLED) || !IsWindowEnabled(h);
    int state = (on ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL) +
                (off ? 3 : (cd->uItemState & CDIS_SELECTED) ? 2 : (cd->uItemState & CDIS_HOT) ? 1 : 0);
    SIZE sz{ f.px(13), f.px(13) };
    HTHEME th = OpenThemeData(h, L"Button");
    if (th) GetThemePartSize(th, dc, BP_CHECKBOX, state, nullptr, TS_DRAW, &sz);
    RECT b{ rc.left, (rc.top + rc.bottom - sz.cy) / 2, 0, 0 };
    b.right = b.left + sz.cx;
    b.bottom = b.top + sz.cy;
    if (th) DrawThemeBackground(th, dc, BP_CHECKBOX, state, &b, nullptr);
    else DrawFrameControl(dc, &b, DFC_BUTTON, DFCS_BUTTONCHECK | (on ? DFCS_CHECKED : 0) | (off ? DFCS_INACTIVE : 0));
    if (th) CloseThemeData(th);

    wchar_t s[256] = {};
    GetWindowTextW(h, s, 256);
    HGDIOBJ of = SelectObject(dc, (HFONT)SendMessageW(h, WM_GETFONT, 0, 0));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, off ? pal().textDisabled : pal().text);
    RECT t{ b.right + f.px(6), rc.top, rc.right, rc.bottom };
    DrawTextW(dc, s, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    if ((cd->uItemState & CDIS_FOCUS) && !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) {
        RECT m = t;                         // (the focus rectangle hugs the label)
        DrawTextW(dc, s, -1, &m, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        int dy = ((t.bottom - t.top) - (m.bottom - m.top)) / 2;
        OffsetRect(&m, 0, dy);
        InflateRect(&m, f.px(2), 1);
        DrawFocusRect(dc, &m);
    }
    SelectObject(dc, of);
    return CDRF_SKIPDEFAULT;
}

// an owner-drawn choice: the box and the dropped-down rows in the theme's colours
void draw_choice(Form& f, DRAWITEMSTRUCT* di) {
    bool box = (di->itemState & ODS_COMBOBOXEDIT) != 0;
    bool sel = (di->itemState & ODS_SELECTED) && !box;
    fill_rect(di->hDC, di->rcItem, sel ? blend(pal().boxFill, pal().accent, 0.45) : pal().boxFill);
    if (di->itemID == (UINT)-1) return;
    int n = (int)SendMessageW(di->hwndItem, CB_GETLBTEXTLEN, di->itemID, 0);
    if (n <= 0) return;
    std::wstring s(n, L'\0');
    SendMessageW(di->hwndItem, CB_GETLBTEXT, di->itemID, (LPARAM)s.data());
    s.resize(wcslen(s.c_str()));
    HGDIOBJ of = SelectObject(di->hDC, f.font);
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, (di->itemState & ODS_DISABLED) ? pal().textDisabled : pal().text);
    RECT r = di->rcItem;
    r.left += f.px(4);
    r.right -= f.px(4);
    DrawTextW(di->hDC, s.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(di->hDC, of);
}

void apply_theme(Form& f) {
    BOOL dark = g_dark;
    DwmSetWindowAttribute(f.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    if (f.list) theme_style_list(f.list);
    for (auto& b : f.buttons) theme_style_control(b.h);
    for (auto& fl : f.fields) {
        if (fl.btn) theme_style_control(fl.btn);
        if (fl.kind == F_BOOL) theme_style_control(fl.ctl);
        else if (fl.ctl) SetWindowTheme(fl.ctl, g_dark ? L"DarkMode_CFD" : nullptr, nullptr);
    }
    RedrawWindow(f.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
}

void create_fields(Form& f) {
    for (size_t i = 0; i < f.fields.size(); ++i) {
        FField& fl = f.fields[i];
        int id = ID_FIELD0 + (int)i * 4;
        auto mk = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int cid, DWORD ex = 0) {
            return CreateWindowExW(ex, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, f.wnd, (HMENU)(INT_PTR)cid, g_hinst, nullptr);
        };
        if (fl.kind != F_BOOL && !fl.label.empty()) fl.lab = mk(L"STATIC", fl.label, SS_NOPREFIX, id + 3);
        switch (fl.kind) {
            case F_BOOL:
                fl.ctl = mk(L"BUTTON", fl.label, BS_AUTOCHECKBOX | WS_TABSTOP, id);
                SendMessageW(fl.ctl, BM_SETCHECK, fl.value == L"1" ? BST_CHECKED : BST_UNCHECKED, 0);
                break;
            case F_CHOICE: {
                // drawn here (WM_DRAWITEM): the theme's colours, closed and dropped down alike
                fl.ctl = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, id);
                int sel = 0;
                for (size_t c = 0; c < fl.choices.size(); ++c) {
                    SendMessageW(fl.ctl, CB_ADDSTRING, 0, (LPARAM)fl.choices[c].c_str());
                    if (c < fl.values.size() && fl.values[c] == fl.value) sel = (int)c;
                }
                SendMessageW(fl.ctl, CB_SETCURSEL, sel, 0);
                break;
            }
            case F_MULTI:
                fl.ctl = mk(L"EDIT", fl.value, ES_MULTILINE | ES_WANTRETURN | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, id, WS_EX_CLIENTEDGE);
                break;
            case F_CODE:
                fl.ctl = mk(L"EDIT", fl.value, ES_READONLY | ES_CENTER | WS_TABSTOP, id, WS_EX_CLIENTEDGE);
                break;
            default:
                fl.ctl = mk(L"EDIT", fl.value, ES_AUTOHSCROLL | WS_TABSTOP | (fl.kind == F_SECRET ? ES_PASSWORD : 0), id, WS_EX_CLIENTEDGE);
                if (fl.kind == F_FOLDER || fl.kind == F_FILE) fl.btn = mk(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, id + 1);
                break;
        }
        if (!fl.help.empty()) fl.hint = mk(L"STATIC", fl.help, SS_NOPREFIX, id + 2);
    }
}

// the fields again (a form that changes with a choice); the window grows or shrinks to them
void set_fields(Form& f, std::vector<FField> fields) {
    for (auto& fl : f.fields) for (HWND h : { fl.lab, fl.ctl, fl.btn, fl.hint }) if (h) DestroyWindow(h);
    f.fields = std::move(fields);
    create_fields(f);
    apply_fonts(f);
    apply_theme(f);
    // (tab order: the fields before the buttons)
    HWND after = HWND_TOP;
    for (auto& fl : f.fields) for (HWND h : { fl.lab, fl.ctl, fl.btn, fl.hint }) if (h) { SetWindowPos(h, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); after = h; }
    int want = layout(f, false);
    RECT wr{}, cr{};
    GetWindowRect(f.wnd, &wr);
    GetClientRect(f.wnd, &cr);
    if (!f.list) SetWindowPos(f.wnd, nullptr, 0, 0, wr.right - wr.left, (wr.bottom - wr.top) - cr.bottom + want, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    layout(f, true);
}

bool pick_folder(HWND owner, std::wstring& path) {
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (!path.empty()) {
        IShellItem* at = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&at)))) { d->SetFolder(at); at->Release(); }
    }
    bool ok = false;
    if (SUCCEEDED(d->Show(owner))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { path = p; ok = true; CoTaskMemFree(p); }
            it->Release();
        }
    }
    d->Release();
    return ok;
}

bool pick_file(HWND owner, std::wstring& path, const std::wstring& filter, bool save) {
    IFileDialog* d = nullptr;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    DWORD o = 0;
    d->GetOptions(&o);
    // (saving: an existing file is fine too, so no overwrite question)
    d->SetOptions((o & ~FOS_OVERWRITEPROMPT) | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | (save ? 0u : (DWORD)FOS_FILEMUSTEXIST));
    // "Name|*.ext"
    std::wstring name, spec;
    if (size_t bar = filter.find(L'|'); bar != std::wstring::npos) { name = filter.substr(0, bar); spec = filter.substr(bar + 1); }
    std::vector<COMDLG_FILTERSPEC> specs;
    if (!spec.empty()) specs.push_back({ name.c_str(), spec.c_str() });
    specs.push_back({ L"All files", L"*.*" });
    d->SetFileTypes((UINT)specs.size(), specs.data());
    if (!spec.empty() && spec.size() > 2 && spec.compare(0, 2, L"*.") == 0) d->SetDefaultExtension(spec.c_str() + 2);
    if (!path.empty()) {
        size_t slash = path.find_last_of(L"\\/");
        std::wstring dir = slash == std::wstring::npos ? L"" : path.substr(0, slash);
        IShellItem* at = nullptr;
        if (!dir.empty() && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&at)))) { d->SetFolder(at); at->Release(); }
        d->SetFileName(slash == std::wstring::npos ? path.c_str() : path.c_str() + slash + 1);
    }
    bool ok = false;
    if (SUCCEEDED(d->Show(owner))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { path = p; ok = true; CoTaskMemFree(p); }
            it->Release();
        }
    }
    d->Release();
    return ok;
}

void press(Form& f, int id) {
    if (f.busy) return;
    if (!f.onButton || f.onButton(f, id)) {
        f.result = id;
        f.done = true;
    }
}

LRESULT CALLBACK list_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_NOTIFY) {        // the header's text in the theme's colour
        auto* cd = (NMCUSTOMDRAW*)lp;
        if (cd->hdr.hwndFrom == ListView_GetHeader(h) && cd->hdr.code == NM_CUSTOMDRAW) {
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) SetTextColor(cd->hdc, pal().text);
            return CDRF_DODEFAULT;
        }
    }
    return DefSubclassProc(h, msg, wp, lp);
}

void on_create(Form& f, HWND hwnd) {
    f.wnd = hwnd;
    f.dpi = (int)GetDpiForWindow(hwnd);
    if (f.listHeight) {
        f.list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS |
                                 LVS_SINGLESEL, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)ID_LIST, g_hinst, nullptr);
        ListView_SetExtendedListViewStyle(f.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        SetWindowSubclass(f.list, list_proc, 1, 0);
        for (size_t c = 0; c < f.columns.size(); ++c) {
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.pszText = const_cast<wchar_t*>(f.columns[c].c_str());
            col.cx = 100;
            ListView_InsertColumn(f.list, (int)c, &col);
        }
    }
    create_fields(f);
    bool def = false;
    for (auto& b : f.buttons) {
        bool isDef = b.id == IDOK && !def;
        def |= isDef;
        b.h = CreateWindowExW(0, L"BUTTON", b.text.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | (isDef ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                              0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)b.id, g_hinst, nullptr);
    }
    apply_fonts(f);
    apply_theme(f);
    if (f.timerMs) SetTimer(hwnd, 1, f.timerMs, nullptr);
}

LRESULT CALLBACK form_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Form* pf = (Form*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        pf = (Form*)((CREATESTRUCTW*)lp)->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)pf);
    }
    if (!pf) return DefWindowProcW(hwnd, msg, wp, lp);
    Form& f = *pf;
    switch (msg) {
        case WM_CREATE: on_create(f, hwnd); return 0;
        case WM_SIZE: if (f.wnd) layout(f, true); return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = { f.px(420), f.px(f.listHeight ? 360 : 200) };
            return 0;
        }
        case WM_SETCURSOR:
            if (f.busy) { SetCursor(LoadCursorW(nullptr, IDC_WAIT)); return TRUE; }
            break;
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, bg_brush());
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            SetBkMode(dc, TRANSPARENT);
            HGDIOBJ of = SelectObject(dc, f.bold);
            SetTextColor(dc, pal().text);
            if (!f.heading.empty()) DrawTextW(dc, f.heading.c_str(), -1, &f.headRc, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, f.font);
            SetTextColor(dc, pal().textSecondary);
            if (!f.text.empty()) DrawTextW(dc, f.text.c_str(), -1, &f.textRc, DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, of);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = (HDC)wp;
            HWND c = (HWND)lp;
            for (auto& fl : f.fields)
                if (c == fl.ctl && (fl.kind == F_CODE || fl.kind == F_TEXT || fl.kind == F_SECRET || fl.kind == F_FOLDER || fl.kind == F_FILE || fl.kind == F_MULTI)) {
                    SetTextColor(dc, pal().text);       // a read-only edit
                    SetBkColor(dc, pal().boxFill);
                    return (LRESULT)box_brush();
                }
            bool hint = false;
            for (auto& fl : f.fields) hint |= c == fl.hint;
            SetTextColor(dc, hint ? pal().textSecondary : pal().text);
            SetBkColor(dc, pal().content);
            return (LRESULT)bg_brush();
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            SetTextColor((HDC)wp, pal().text);
            SetBkColor((HDC)wp, pal().boxFill);
            return (LRESULT)box_brush();
        case WM_CTLCOLORBTN:
            SetBkColor((HDC)wp, pal().content);
            return (LRESULT)bg_brush();
        case WM_MEASUREITEM: {                  // (while the combo box is made: the font comes later)
            auto* mi = (MEASUREITEMSTRUCT*)lp;
            if (mi->CtlType != ODT_COMBOBOX) break;
            mi->itemHeight = f.px(mi->itemID == (UINT)-1 ? 20 : 24);
            return TRUE;
        }
        case WM_DRAWITEM:
            if (((DRAWITEMSTRUCT*)lp)->CtlType != ODT_COMBOBOX) break;
            draw_choice(f, (DRAWITEMSTRUCT*)lp);
            return TRUE;
        case DM_GETDEFID:
            return f.button(IDOK) ? MAKELRESULT(IDOK, DC_HASDEFID) : 0;
        case WM_COMMAND: {
            int id = LOWORD(wp), code = HIWORD(wp);
            if (id >= ID_FIELD0) {
                size_t i = (size_t)(id - ID_FIELD0) / 4;
                int part = (id - ID_FIELD0) % 4;
                if (i >= f.fields.size()) return 0;
                if (part == 1 && code == BN_CLICKED) {
                    std::wstring p = f.get(f.fields[i].key);
                    const FField& fl = f.fields[i];
                    if (fl.kind == F_FILE ? pick_file(hwnd, p, fl.filter, fl.saveDialog) : pick_folder(hwnd, p)) {
                        f.set(f.fields[i].key, p);
                        if (f.onChange) f.onChange(f, i);
                    }
                } else if (part == 0 && f.onChange && (code == EN_CHANGE || code == CBN_SELCHANGE || code == BN_CLICKED)) {
                    f.onChange(f, i);
                }
                return 0;
            }
            if (id == IDCANCEL || f.button(id)) press(f, id);
            return 0;
        }
        case WM_NOTIFY: {
            auto* hdr = (NMHDR*)lp;
            if (hdr->code == NM_CUSTOMDRAW)
                for (auto& fl : f.fields)
                    if (fl.kind == F_BOOL && hdr->hwndFrom == fl.ctl) return draw_check(f, (NMCUSTOMDRAW*)lp);
            if (hdr->hwndFrom == f.list) {
                if (hdr->code == LVN_ITEMCHANGED && (((NMLISTVIEW*)lp)->uChanged & LVIF_STATE) && f.onSelect) f.onSelect(f);
                if ((hdr->code == NM_DBLCLK || hdr->code == NM_RETURN) && f.onActivate && f.selected() >= 0 && !f.busy) f.onActivate(f);
            }
            break;
        }
        case WM_TIMER:
            if (wp == 1 && f.onTimer && !f.busy) f.onTimer(f);
            return 0;
        case WM_FORM_REPLY: {
            std::unique_ptr<Msg> m((Msg*)lp);
            if (f.onReply) f.onReply(f, *m, (int)wp);
            return 0;
        }
        case WM_FORM_LATER:
            if (auto fn = std::move(f.later)) { f.later = nullptr; fn(f); }
            return 0;
        case WM_SETTINGCHANGE:
            if (!((lp && lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST)) break;
            [[fallthrough]];
        case WM_SYSCOLORCHANGE:
            theme_reload();
            apply_theme(f);
            break;
        case WM_DPICHANGED: {
            f.dpi = HIWORD(wp);
            apply_fonts(f);
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout(f, true);
            return 0;
        }
        case WM_CLOSE: press(f, IDCANCEL); return 0;
        case WM_DESTROY:
            for (HFONT* h : { &f.font, &f.bold, &f.big }) if (*h) { DeleteObject(*h); *h = nullptr; }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// modal: its own loop until closed (a WM_QUIT is passed on); returns the button that closed it
int run_form(HWND owner, Form& f) {
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = g_hinst;
        wc.lpfnWndProc = form_proc;
        wc.lpszClassName = L"ExplorerPlusSyncForm";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_SYNC), LIM_SMALL, &wc.hIconSm);
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_SYNC), LIM_LARGE, &wc.hIcon);
        RegisterClassExW(&wc);
    }
    f.owner = owner;
    POINT cursor{};
    GetCursorPos(&cursor);
    HMONITOR mon = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    int dpi = owner ? (int)GetDpiForWindow(owner) : (int)GetDpiForSystem();
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | (f.listHeight ? WS_THICKFRAME | WS_MAXIMIZEBOX : 0);
    DWORD ex = WS_EX_CONTROLPARENT | (owner ? WS_EX_DLGMODALFRAME : WS_EX_APPWINDOW);
    int w = MulDiv(f.width, dpi, 96);
    HWND wnd = CreateWindowExW(ex, L"ExplorerPlusSyncForm", f.title.c_str(), style, 0, 0, w, MulDiv(300, dpi, 96), owner, nullptr, g_hinst, &f);
    if (!wnd) return IDCANCEL;
    if (f.icon) {
        HICON sm = nullptr, lg = nullptr;
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(f.icon), LIM_SMALL, &sm);
        LoadIconMetric(g_hinst, MAKEINTRESOURCEW(f.icon), LIM_LARGE, &lg);
        if (sm) SendMessageW(wnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
        if (lg) SendMessageW(wnd, WM_SETICON, ICON_BIG, (LPARAM)lg);
    }
    if (!owner) window_app_id(wnd, f.appId);     // its own taskbar button and icon
    // the height its contents want, centred on the owner (or on the screen)
    RECT wr{}, cr{};
    GetWindowRect(wnd, &wr);
    GetClientRect(wnd, &cr);
    int h = (wr.bottom - wr.top) - cr.bottom + layout(f, false);
    w = std::min(w, (int)(mi.rcWork.right - mi.rcWork.left));
    h = std::min(h, (int)(mi.rcWork.bottom - mi.rcWork.top));
    RECT orc = mi.rcWork;
    if (owner) GetWindowRect(owner, &orc);
    int x = std::clamp((int)(orc.left + orc.right - w) / 2, (int)mi.rcWork.left, (int)mi.rcWork.right - w);
    int y = std::clamp((int)(orc.top + orc.bottom - h) / 2, (int)mi.rcWork.top, (int)mi.rcWork.bottom - h);
    SetWindowPos(wnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    layout(f, true);
    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(wnd, SW_SHOW);
    SetForegroundWindow(wnd);
    for (auto& fl : f.fields) if (fl.ctl && fl.kind != F_CODE) { SetFocus(fl.ctl); break; }
    if (f.onShown) f.onShown(f);
    MSG m{};
    bool quit = false;
    while (!f.done) {
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) { quit = true; break; }
        if (IsDialogMessageW(wnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (owner) { EnableWindow(owner, TRUE); SetForegroundWindow(owner); }
    if (!owner) window_app_id(wnd, nullptr);
    DestroyWindow(wnd);
    f.wnd = nullptr;
    if (quit) PostQuitMessage((int)m.wParam);
    return f.result;
}

void copy_text(HWND owner, const std::wstring& s, bool secret) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t))) {
        memcpy(GlobalLock(g), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        SetClipboardData(CF_UNICODETEXT, g);
    }
    // a key: kept out of the clipboard history and its cloud sync
    if (secret)
    for (const wchar_t* fmt : { L"ExcludeClipboardContentFromMonitorProcessing", L"CanIncludeInClipboardHistory", L"CanUploadToCloudClipboard" }) {
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD))) {
            *(DWORD*)GlobalLock(g) = 0;
            GlobalUnlock(g);
            SetClipboardData(RegisterClipboardFormatW(fmt), g);
        }
    }
    CloseClipboard();
}

} // namespace uiform
