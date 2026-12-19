#pragma once
#include "sync_ipc.h"
#include <windows.h>
#include <commctrl.h>
#include <functional>
#include <string>
#include <vector>

// A small themed form window: heading, text, fields, an optional list, buttons. Modal, with
// its own message loop (run_form). Sync folders and Passwords are built of these.
namespace uiform {

using syncipc::Msg;

enum FKind { F_TEXT, F_SECRET, F_BOOL, F_CHOICE, F_FOLDER, F_CODE, F_MULTI, F_FILE };   // F_MULTI: several lines of text

struct FField {
    std::wstring key, label, value, help;
    FKind kind = F_TEXT;
    std::wstring filter;                           // F_FILE: "KeePass database|*.kdbx" ("": any file)
    bool saveDialog = false;                       // F_FILE: a Save dialog (a new name is fine)
    std::vector<std::wstring> choices, values;     // F_CHOICE: shown, kept
    HWND lab = nullptr, ctl = nullptr, btn = nullptr, hint = nullptr;
};

struct FButton {
    int id;
    std::wstring text;
    bool left = false;
    HWND h = nullptr;
};

constexpr UINT WM_FORM_REPLY = WM_APP + 40;       // lp = Msg* (the form deletes it)
constexpr UINT WM_FORM_LATER = WM_APP + 41;       // runs Form::later
enum { ID_LIST = 900, ID_FIELD0 = 1000 };

struct Form {
    std::wstring title, heading, text;
    std::vector<FField> fields;
    std::vector<FButton> buttons;
    std::vector<std::wstring> columns;
    std::vector<int> widths;                       // per mille of the list's width
    int width = 560;                               // DIPs
    int icon = 0;                                  // the window's icon (resource ID); 0: sync's
    const wchar_t* appId = L"RadimZatecka.ExplorerPlus.Sync";   // an unowned form's taskbar group
    int listHeight = 0;                            // DIPs; 0: no list
    UINT timerMs = 0;
    std::function<bool(Form&, int)> onButton;      // true: the form closes
    std::function<void(Form&, size_t)> onChange;   // a field changed
    std::function<void(Form&)> onShown, onTimer, onSelect, onActivate;
    std::function<void(Form&, Msg&, int)> onReply;
    std::function<void(Form&)> later;              // run on WM_FORM_LATER

    HWND wnd = nullptr, owner = nullptr, list = nullptr;
    int dpi = 96;
    HFONT font = nullptr, bold = nullptr, big = nullptr;
    bool done = false, busy = false;
    int result = IDCANCEL;
    RECT headRc{}, textRc{};

    int px(int v) const { return MulDiv(v, dpi, 96); }
    FField* field(const std::wstring& key) {
        for (auto& f : fields) if (f.key == key) return &f;
        return nullptr;
    }
    std::wstring get(const std::wstring& key) {
        FField* f = field(key);
        if (!f) return {};
        if (!f->ctl) return f->value;
        if (f->kind == F_BOOL) return SendMessageW(f->ctl, BM_GETCHECK, 0, 0) == BST_CHECKED ? L"1" : L"0";
        if (f->kind == F_CHOICE) {
            int i = (int)SendMessageW(f->ctl, CB_GETCURSEL, 0, 0);
            return i >= 0 && i < (int)f->values.size() ? f->values[i] : std::wstring();
        }
        int n = GetWindowTextLengthW(f->ctl);
        std::wstring s(n, L'\0');
        GetWindowTextW(f->ctl, s.data(), n + 1);
        return s;
    }
    void set(const std::wstring& key, const std::wstring& v) {
        FField* f = field(key);
        if (!f) return;
        f->value = v;
        if (f->ctl && (f->kind == F_TEXT || f->kind == F_SECRET || f->kind == F_FOLDER || f->kind == F_FILE || f->kind == F_CODE || f->kind == F_MULTI)) SetWindowTextW(f->ctl, v.c_str());
    }
    int selected() const { return list ? ListView_GetNextItem(list, -1, LVNI_SELECTED) : -1; }
    HWND button(int id) {
        for (auto& b : buttons) if (b.id == id) return b.h;
        return nullptr;
    }
    void set_rows(const std::vector<std::vector<std::wstring>>& rows) {
        if (!list) return;
        int sel = selected();
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        int have = ListView_GetItemCount(list);
        for (int i = 0; i < (int)rows.size(); ++i) {
            if (i >= have) {
                LVITEMW it{};
                it.mask = LVIF_TEXT;
                it.iItem = i;
                it.pszText = const_cast<wchar_t*>(L"");
                ListView_InsertItem(list, &it);
            }
            for (int c = 0; c < (int)rows[i].size() && c < (int)columns.size(); ++c) {
                wchar_t now[512] = L"";
                ListView_GetItemText(list, i, c, now, ARRAYSIZE(now));
                if (rows[i][c] != now) ListView_SetItemText(list, i, c, const_cast<wchar_t*>(rows[i][c].c_str()));
            }
        }
        for (int i = have - 1; i >= (int)rows.size(); --i) ListView_DeleteItem(list, i);
        if (sel < 0 && !rows.empty()) sel = 0;
        if (sel >= (int)rows.size()) sel = (int)rows.size() - 1;
        if (sel >= 0) ListView_SetItemState(list, sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, FALSE);
    }
};

HBRUSH bg_brush();
HBRUSH box_brush();
int text_height(Form& f, HFONT font, const std::wstring& s, int width, UINT flags = DT_WORDBREAK);
int button_width(Form& f, const std::wstring& s);
int layout(Form& f, bool move);                     // positions everything; the height the form wants
void apply_fonts(Form& f);
void apply_theme(Form& f);
void create_fields(Form& f);
void set_fields(Form& f, std::vector<FField> fields);   // the fields again; the window grows or shrinks to them
bool pick_folder(HWND owner, std::wstring& path);
bool pick_file(HWND owner, std::wstring& path, const std::wstring& filter, bool save);
void press(Form& f, int id);
int run_form(HWND owner, Form& f);                  // returns the button that closed it
// text on the clipboard; a secret (the default) is kept out of the clipboard history and its cloud sync
void copy_text(HWND owner, const std::wstring& s, bool secret = true);

} // namespace uiform
