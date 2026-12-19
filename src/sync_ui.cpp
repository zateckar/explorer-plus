#include "sync_ui.h"
#include "credstore.h"
#include "crypto.h"
#include "form.h"
#include "resource.h"
#include "shell_utils.h"
#include "sync_agent.h"
#include "sync_config.h"
#include "sync_engine.h"
#include "sync_ipc.h"
#include "sync_keys.h"
#include "theme.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace {

using syncipc::Msg;
std::string u8(const std::wstring& w) { return sync::to_utf8(w); }
std::wstring w16(const std::string& s) { return sync::from_utf8(s); }
std::wstring lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}
size_t num(const std::string& s) { return (size_t)strtoull(s.c_str(), nullptr, 10); }

std::wstring exe_path() {
    WCHAR b[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, b, ARRAYSIZE(b));
    return b;
}

// tests run with their own settings folder: nothing of theirs goes into the user's Run key
bool settings_isolated() { return GetEnvironmentVariableW(L"EXPLORERPLUS_SETTINGS", nullptr, 0) != 0; }

const wchar_t kRun[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kRunValue[] = L"ExplorerPlusSync";
bool autostart_on() {
    return RegGetValueW(HKEY_CURRENT_USER, kRun, kRunValue, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}
void autostart_set(bool on) {
    if (settings_isolated()) return;
    if (on) {
        std::wstring cmd = L"\"" + exe_path() + L"\" --sync";
        RegSetKeyValueW(HKEY_CURRENT_USER, kRun, kRunValue, REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRun, kRunValue);
    }
}

using namespace uiform;


// ------------------------------------------------------------------
// talking to the agent
// ------------------------------------------------------------------
// one request with the form kept alive (and deaf to input) until the reply; the agent is
// started first if it isn't running
bool agent_call(Form& f, const Msg& q, Msg& r, DWORD timeout = 120000) {
    std::atomic<bool> fin{ false };
    bool ok = false;
    HWND w = f.wnd;
    std::thread t([&] {
        ok = sync_agent_start() && syncipc::call(q, r, timeout);
        fin = true;
        PostMessageW(w, WM_NULL, 0, 0);
    });
    f.busy = true;
    SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    bool quit = false;
    WPARAM code = 0;
    while (!fin) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { quit = true; code = m.wParam; continue; }
            bool input = (m.message >= WM_KEYFIRST && m.message <= WM_KEYLAST) || (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) ||
                         (m.message >= WM_NCMOUSEMOVE && m.message <= WM_NCXBUTTONDBLCLK);
            if (input) continue;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    t.join();
    f.busy = false;
    SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    if (quit) PostQuitMessage((int)code);
    return ok;
}

// the reply was "ok", else the reason is shown
bool agent_ok(Form& f, const Msg& q, Msg& r, const wchar_t* what, DWORD timeout = 120000) {
    if (!agent_call(f, q, r, timeout)) {
        MessageBoxW(f.wnd, L"The sync agent didn't answer (explorer-plus.exe --sync). Try again in a moment.", what, MB_OK | MB_ICONWARNING);
        return false;
    }
    if (syncipc::get(r, "ok") == "1") return true;
    MessageBoxW(f.wnd, w16(syncipc::get(r, "error", "It didn't work.")).c_str(), what, MB_OK | MB_ICONWARNING);
    return false;
}

// ------------------------------------------------------------------
// the pages
// ------------------------------------------------------------------
enum { ID_COPY = 10, ID_TEST, ID_ADD, ID_REMOVE, ID_PAUSE, ID_SYNCNOW, ID_DEVICES, ID_ADDDEV, ID_REMOVEDEV, ID_PASSWORD, ID_EDIT, ID_REENC };

// What earlier versions kept of the generated recovery key (for "Show recovery key"): the
// sync password took its place and is kept nowhere, so it goes once a password is set.
const wchar_t* kOldRecoveryCred = L"recovery-key";

const wchar_t* kPasswordRules = L"12 characters or more, with lower and upper case letters and digits, and not easy to guess "
                                L"(no common words, 1234 or qwer).";

// The sync password, typed twice (and the current one first when `current`). send: hands it
// to the agent; false keeps the form open (it said why). True once a password was taken.
bool password_form(HWND owner, const std::wstring& title, const std::wstring& heading, const std::wstring& text, bool current,
                   const std::function<bool(Form&, const std::string& old, const std::string& pw)>& send) {
    Form f;
    f.title = title;
    f.heading = heading;
    f.text = text;
    if (current) {
        FField o;
        o.key = L"old";
        o.label = L"Current sync password";
        o.kind = F_SECRET;
        f.fields.push_back(o);
    }
    FField n;
    n.key = L"pw";
    n.label = current ? L"New sync password" : L"Sync password";
    n.kind = F_SECRET;
    n.help = std::wstring(kPasswordRules) + L" Nobody can reset it - Explorer Plus included - so keep it somewhere safe.";
    FField a;
    a.key = L"again";
    a.label = L"Type it again";
    a.kind = F_SECRET;
    f.fields.push_back(n);
    f.fields.push_back(a);
    f.buttons = { { IDOK, L"OK" }, { IDCANCEL, L"Cancel" } };
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        std::string pw = u8(f.get(L"pw"));
        std::wstring why = synckeys::password_problem(pw);
        if (!why.empty()) {
            MessageBoxW(f.wnd, why.c_str(), f.title.c_str(), MB_OK | MB_ICONWARNING);
            return false;
        }
        if (f.get(L"again") != f.get(L"pw")) {
            MessageBoxW(f.wnd, L"The two passwords aren't the same.", f.title.c_str(), MB_OK | MB_ICONWARNING);
            return false;
        }
        if (!send(f, u8(f.get(L"old")), pw)) return false;
        credstore::erase(kOldRecoveryCred);
        return true;
    };
    return run_form(owner, f) == IDOK;
}

// a pairing code for the other device, to type there
void show_code(HWND owner, const std::string& code) {
    Form f;
    std::wstring shown = w16(crypto::format_code(code));
    f.title = L"Add a device";
    f.heading = L"Code for your other device";
    f.text = L"On the other PC, open Sync folders in Explorer Plus, add a folder with this same storage location and "
             L"type this code when it asks. It works once, within 15 minutes. (Your sync password unlocks it too.)";
    FField c;
    c.key = L"code";
    c.kind = F_CODE;
    c.value = shown;
    f.fields.push_back(c);
    f.buttons = { { ID_COPY, L"Copy", true }, { IDOK, L"Close" } };
    f.onButton = [&](Form& f, int id) {
        if (id == ID_COPY) { copy_text(f.wnd, shown); return false; }
        return true;
    };
    run_form(owner, f);
}

// a pair this device has no key for yet: the sync password, or a code from another device
bool unlock_form(HWND owner, const std::string& pairId, const std::wstring& name) {
    Form f;
    f.title = L"Unlock " + name;
    f.heading = L"Unlock " + name;
    f.text = L"Its storage was set up on another device, encrypted with your keys. Type your sync password - or, on that "
             L"device, open Sync folders > Devices and keys > Add a device and type the code it shows here.";
    // the secret's field follows the choice: a hidden password, or a code to read back
    auto fields = [](const std::wstring& mode) {
        FField m;
        m.key = L"mode";
        m.label = L"Unlock with";
        m.kind = F_CHOICE;
        m.choices = { L"My sync password", L"A code from my other device" };
        m.values = { L"password", L"code" };
        m.value = mode;
        FField s;
        s.key = L"secret";
        if (mode == L"code") {
            s.label = L"Code";
            s.help = L"15 letters and digits; dashes and spaces don't matter.";
        } else {
            s.label = L"Sync password";
            s.kind = F_SECRET;
            s.help = L"The one chosen when the first sync folder was set up (or a recovery key from an earlier version).";
        }
        return std::vector<FField>{ m, s };
    };
    f.fields = fields(L"password");
    f.onChange = [&](Form& f, size_t i) {
        if (f.fields[i].key != L"mode") return;
        f.later = [&](Form& f) {
            set_fields(f, fields(f.get(L"mode")));
            if (FField* m = f.field(L"mode")) SetFocus(m->ctl);
        };
        PostMessageW(f.wnd, WM_FORM_LATER, 0, 0);
    };
    f.buttons = { { IDOK, L"Unlock" }, { IDCANCEL, L"Cancel" } };
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        bool code = f.get(L"mode") == L"code";
        std::string secret = u8(f.get(L"secret"));
        if (code && crypto::normalize_code(secret).empty()) {
            MessageBoxW(f.wnd, L"That isn't a code: 15 letters and digits.", f.title.c_str(), MB_OK | MB_ICONWARNING);
            return false;
        }
        if (!code && secret.empty()) return false;
        Msg q = syncipc::request("unlock"), r;
        q.push_back({ "pair", pairId });
        q.push_back({ "mode", code ? "code" : "password" });
        q.push_back({ "code", secret });
        return agent_ok(f, q, r, f.title.c_str());
    };
    return run_form(owner, f) == IDOK;
}

std::vector<FField> type_fields(const std::wstring& type, bool secretsOnly = false) {
    std::vector<FField> out;
    const sync::BackendType* t = sync::find_backend(type);
    if (!t) return out;
    for (auto& c : t->fields) {
        if (secretsOnly && c.kind != sync::ConfigField::Secret) continue;
        FField f;
        f.key = L"cfg." + c.key;
        f.label = c.label + (c.required || c.kind == sync::ConfigField::Bool ? L"" : L" (optional)");
        f.help = c.help;
        f.value = c.def;
        switch (c.kind) {
            case sync::ConfigField::Secret: f.kind = F_SECRET; break;
            case sync::ConfigField::Bool: f.kind = F_BOOL; break;
            case sync::ConfigField::Choice: f.kind = F_CHOICE; f.choices = f.values = c.choices; break;
            case sync::ConfigField::Folder: f.kind = F_FOLDER; break;
            default: f.kind = F_TEXT; break;
        }
        out.push_back(f);
    }
    return out;
}

// a new token, key... for a pair the storage refused
void secrets_form(HWND owner, const syncconf::Pair& p) {
    Form f;
    f.title = L"Sign in again";
    f.heading = L"Sign in to " + p.name + L"'s storage";
    f.text = L"The storage refused the saved sign-in (an expired or revoked token, a changed key). Type the new one: "
             L"it's kept in Windows' Credential Manager for this user.";
    f.fields = type_fields(p.type, true);
    if (f.fields.empty()) {
        MessageBoxW(owner, L"This storage has no sign-in to change here. Check its settings and the server.", f.title.c_str(), MB_OK | MB_ICONINFORMATION);
        return;
    }
    f.buttons = { { IDOK, L"Save" }, { IDCANCEL, L"Cancel" } };
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        for (auto& fl : f.fields) {
            std::wstring v = f.get(fl.key);
            if (v.empty()) continue;
            Msg q = syncipc::request("set-secret"), r;
            q.push_back({ "pair", p.id });
            q.push_back({ "key", u8(fl.key.substr(4)) });
            q.push_back({ "value", u8(v) });
            if (!agent_ok(f, q, r, f.title.c_str())) return false;
        }
        return true;
    };
    run_form(owner, f);
}

// Add a sync folder: where, which storage, its settings; then the keys (first time: made
// here, under the sync password chosen; a storage made by another device: unlocked)
bool add_form(HWND owner) {
    sync::register_builtin_backends();
    Form f;
    f.title = L"Add a sync folder";
    f.heading = L"Add a sync folder";
    f.text = L"A folder on this PC kept the same as a storage location. Files and their names are encrypted on this PC "
             L"before they're sent: the storage holds only scrambled data.";
    f.width = 600;
    std::vector<std::wstring> names, ids;
    for (auto* t : sync::backend_types()) { names.push_back(t->name); ids.push_back(t->id); }
    auto base = [&](const std::wstring& root, const std::wstring& type, const std::wstring& autostart) {
        FField r;
        r.key = L"root";
        r.label = L"Folder on this PC";
        r.kind = F_FOLDER;
        r.value = root;
        r.help = L"Made if it isn't there. Files already in it are added to the storage.";
        FField t;
        t.key = L"type";
        t.label = L"Storage";
        t.kind = F_CHOICE;
        t.choices = names;
        t.values = ids;
        t.value = type;
        std::vector<FField> v = { r, t };
        for (auto& x : type_fields(type)) v.push_back(x);
        if (!settings_isolated()) {
            FField a;
            a.key = L"autostart";
            a.label = L"Start sync when I sign in to Windows";
            a.kind = F_BOOL;
            a.value = autostart;
            v.push_back(a);
        }
        return v;
    };
    std::wstring first = std::find(ids.begin(), ids.end(), L"azdo") != ids.end() ? L"azdo" : ids.empty() ? L"" : ids[0];
    f.fields = base(L"", first, L"1");
    f.buttons = { { ID_TEST, L"Test connection", true }, { IDOK, L"Add" }, { IDCANCEL, L"Cancel" } };
    f.onChange = [&](Form& f, size_t i) {
        if (f.fields[i].key != L"type") return;
        // (not inside the combo box's own notification: it's destroyed)
        f.later = [&](Form& f) {
            std::wstring root = f.get(L"root"), type = f.get(L"type"), as = f.get(L"autostart");
            set_fields(f, base(root, type, as.empty() ? L"1" : as));
            if (FField* t = f.field(L"type")) SetFocus(t->ctl);
        };
        PostMessageW(f.wnd, WM_FORM_LATER, 0, 0);
    };
    auto request = [&](Form& f) {
        Msg q = syncipc::request("test-connection");
        q.push_back({ "type", u8(f.get(L"type")) });
        for (auto& fl : f.fields) if (fl.key.compare(0, 4, L"cfg.") == 0) q.push_back({ u8(fl.key), u8(f.get(fl.key)) });
        return q;
    };
    // the storage's vault: "exists", "none" (empty: a new one), "plaintext"; "" failed (shown)
    auto test = [&](Form& f) -> std::string {
        Msg r;
        if (!agent_ok(f, request(f), r, L"Test connection", 300000)) return {};
        return syncipc::get(r, "vault");
    };
    f.onButton = [&](Form& f, int id) {
        if (id == IDCANCEL) return true;
        if (id == ID_TEST) {
            std::string v = test(f);
            if (v == "exists") MessageBoxW(f.wnd, L"Connected. The location holds Explorer Plus sync data: this PC joins it.", L"Test connection", MB_OK | MB_ICONINFORMATION);
            else if (v == "none") MessageBoxW(f.wnd, L"Connected. The location is empty: Add sets it up.", L"Test connection", MB_OK | MB_ICONINFORMATION);
            else if (v == "plaintext") MessageBoxW(f.wnd, L"Connected, but the location already holds other files. Sync folders need an empty location (or one another PC of yours set up).", L"Test connection", MB_OK | MB_ICONWARNING);
            return false;
        }
        std::wstring root = f.get(L"root");
        while (root.size() > 3 && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
        if (root.size() < 3 || root[1] != L':' || root[2] != L'\\') {
            MessageBoxW(f.wnd, L"Choose the folder on this PC (a full path, like D:\\Sync\\Documents).", f.title.c_str(), MB_OK | MB_ICONWARNING);
            return false;
        }
        auto pairs = syncconf::load();
        for (auto& p : pairs) {
            std::wstring a = lower(root) + L"\\", b = lower(p.root) + L"\\";
            if (a.compare(0, b.size(), b) == 0 || b.compare(0, a.size(), a) == 0) {
                MessageBoxW(f.wnd, (L"That folder overlaps the sync folder " + p.name + L" (" + p.root + L").").c_str(), f.title.c_str(), MB_OK | MB_ICONWARNING);
                return false;
            }
        }
        std::string vault = test(f);
        if (vault.empty()) return false;
        if (vault == "plaintext") {
            MessageBoxW(f.wnd, L"The location already holds other files. Sync folders need an empty location (or one another PC of yours set up), "
                               L"so nothing is ever sent unencrypted next to them.", f.title.c_str(), MB_OK | MB_ICONWARNING);
            return false;
        }
        Msg ks = syncipc::request("keys-status"), kr;
        if (!agent_ok(f, ks, kr, f.title.c_str())) return false;
        bool haveRing = syncipc::get(kr, "ring") == "1";
        if (!haveRing && vault == "none") {
            // the first sync folder ever: the user's keys, under the sync password
            bool made = password_form(f.wnd, L"Sync password", L"Choose your sync password",
                L"This is your first sync folder, so Explorer Plus makes your encryption keys now. Your files are encrypted "
                L"before they leave this PC; the sync password unlocks them on a new PC when no other device of yours is at hand.",
                false, [](Form& pf, const std::string&, const std::string& pw) {
                    Msg sq = syncipc::request("setup-keys"), sr;
                    sq.push_back({ "password", pw });
                    return agent_ok(pf, sq, sr, pf.title.c_str());
                });
            if (!made) return false;
        }
        syncconf::Pair p;
        p.id = syncconf::new_id();
        p.root = root;
        p.name = root.size() > 3 ? root.substr(root.find_last_of(L'\\') + 1) : root;
        p.type = f.get(L"type");
        p.create = vault == "none";
        sync::BackendConfig cfg, secrets;
        for (auto& fl : f.fields) if (fl.key.compare(0, 4, L"cfg.") == 0) cfg.push_back({ fl.key.substr(4), f.get(fl.key) });
        syncconf::split_secrets(p.type, cfg, secrets);
        p.cfg = cfg;
        for (auto& [k, v] : secrets) syncconf::set_secret(p.id, k, v);
        if (!syncconf::update([&](std::vector<syncconf::Pair>& now) { now.push_back(p); })) {
            MessageBoxW(f.wnd, L"The sync settings couldn't be read or written.", f.title.c_str(), MB_OK | MB_ICONERROR);
            syncconf::forget_secrets(p.id);
            return false;
        }
        CreateDirectoryW(root.c_str(), nullptr);
        if (f.field(L"autostart")) autostart_set(f.get(L"autostart") == L"1");
        Msg rq = syncipc::request("reload"), rr;
        agent_call(f, rq, rr, 30000);
        if (!haveRing && vault == "exists") unlock_form(f.wnd, p.id, p.name);
        return true;
    };
    return run_form(owner, f) == IDOK;
}

struct DeviceRow {
    std::string id;
    std::wstring name;
    bool self = false;
};

void devices_form(HWND owner, const syncconf::Pair& pair) {
    Form f;
    f.title = L"Devices and keys";
    f.heading = L"Devices and keys";
    f.text = L"The devices that hold your sync keys. Add a device shows a one-time code for a new PC; removing one makes "
             L"new keys it never gets (and asks for a new sync password). Listed from " + pair.name + L"'s storage.";
    f.width = 720;
    f.listHeight = 200;
    f.columns = { L"Device", L"Added", L"" };
    f.widths = { 500, 300, 200 };
    f.buttons = { { ID_ADDDEV, L"Add a device...", true }, { ID_REMOVEDEV, L"Remove device...", true },
                  { ID_PASSWORD, L"Change password...", true }, { ID_REENC, L"Re-encrypt files", true }, { IDCANCEL, L"Close" } };
    std::vector<DeviceRow> devs;
    // every synced file uploaded again under the current keys, sync folder by sync folder
    auto reencrypt = [&](Form& f) {
        size_t files = 0, skipped = 0;
        for (auto& p : syncconf::load()) {
            Msg q = syncipc::request("reencrypt"), r;
            q.push_back({ "pair", p.id });
            if (!agent_ok(f, q, r, (L"Re-encrypt " + p.name).c_str(), 24 * 3600 * 1000)) return;
            files += num(syncipc::get(r, "files", "0"));
            skipped += num(syncipc::get(r, "skipped", "0"));
        }
        std::wstring s = std::to_wstring(files) + (files == 1 ? L" file" : L" files") + L" re-encrypted.";
        if (skipped) s += L"\n\n" + std::to_wstring(skipped) + L" changed meanwhile: they're sent under the new keys with their next sync.";
        MessageBoxW(f.wnd, s.c_str(), f.title.c_str(), MB_OK | MB_ICONINFORMATION);
    };
    auto reload = [&](Form& f) {
        Msg q = syncipc::request("devices"), r;
        q.push_back({ "pair", pair.id });
        if (!agent_ok(f, q, r, f.title.c_str())) return;
        devs.clear();
        std::vector<std::vector<std::wstring>> rows;
        for (auto& line : syncipc::all(r, "device")) {
            std::vector<std::string> part;
            size_t at = 0;
            for (size_t t; (t = line.find('\t', at)) != std::string::npos; at = t + 1) part.push_back(line.substr(at, t - at));
            part.push_back(line.substr(at));
            if (part.size() < 4) continue;
            DeviceRow d{ part[0], w16(part[1]), part[3] == "1" };
            uint64_t t = std::stoull(part[2]);
            FILETIME ft{ (DWORD)t, (DWORD)(t >> 32) }, lt;
            SYSTEMTIME st{};
            wchar_t date[64] = L"";
            if (t && FileTimeToLocalFileTime(&ft, &lt) && FileTimeToSystemTime(&lt, &st))
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, date, ARRAYSIZE(date), nullptr);
            rows.push_back({ d.name, date, d.self ? L"This PC" : L"" });
            devs.push_back(d);
        }
        f.set_rows(rows);
    };
    f.onShown = reload;
    f.onButton = [&](Form& f, int id) {
        if (id == IDCANCEL) return true;
        if (id == ID_ADDDEV) {
            Msg q = syncipc::request("pair-offer"), r;
            q.push_back({ "pair", pair.id });
            if (agent_ok(f, q, r, f.title.c_str())) show_code(f.wnd, syncipc::get(r, "code"));
            reload(f);
        } else if (id == ID_REMOVEDEV) {
            int i = f.selected();
            if (i < 0 || i >= (int)devs.size()) return false;
            if (devs[i].self) {
                MessageBoxW(f.wnd, L"That's this PC. Remove it from another of your devices (or remove the sync folders here).", f.title.c_str(), MB_OK | MB_ICONINFORMATION);
                return false;
            }
            std::wstring ask = L"Remove " + devs[i].name + L"?\n\nIt can't read anything synced from now on: new keys are made and passed to your "
                               L"other devices, and you choose a new sync password (the old one may be known to it). "
                               L"Files it already has stay on it.\n\nRevoke its access to the storage first (its S3 key, its token): "
                               L"a device that can still write there can get around the removal.";
            if (MessageBoxW(f.wnd, ask.c_str(), f.title.c_str(), MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return false;
            std::string dev = devs[i].id;
            bool removed = password_form(f.wnd, L"Remove " + devs[i].name, L"A new sync password",
                L"The removed device may know the current sync password, so the new keys get a new one. Type the current "
                L"password first.",
                true, [&](Form& pf, const std::string& old, const std::string& pw) {
                    Msg q = syncipc::request("remove-device"), r;
                    q.push_back({ "pair", pair.id });
                    q.push_back({ "device", dev });
                    q.push_back({ "old", old });
                    q.push_back({ "password", pw });
                    return agent_ok(pf, q, r, pf.title.c_str(), 600000);
                });
            if (removed) {
                if (MessageBoxW(f.wnd, L"Re-encrypt the synced files now?\n\nThe removed device can't read anything new, but it still holds the keys "
                                       L"of what's already on the storage. Re-encrypting uploads every file again under the new keys "
                                       L"(it takes as long as the first sync did).",
                                f.title.c_str(), MB_YESNO | MB_ICONQUESTION) == IDYES)
                    reencrypt(f);
            }
            reload(f);
        } else if (id == ID_PASSWORD) {
            bool changed = password_form(f.wnd, L"Change password", L"Change your sync password",
                L"New keys are made too and passed to your other devices. The old password can still open what was synced "
                L"before - nothing from now on.",
                true, [](Form& pf, const std::string& old, const std::string& pw) {
                    Msg q = syncipc::request("change-password"), r;
                    q.push_back({ "old", old });
                    q.push_back({ "password", pw });
                    return agent_ok(pf, q, r, pf.title.c_str(), 600000);
                });
            if (changed) MessageBoxW(f.wnd, L"Your sync password is changed. Your other devices take the new keys with their next sync.",
                                     f.title.c_str(), MB_OK | MB_ICONINFORMATION);
        } else if (id == ID_REENC) {
            if (MessageBoxW(f.wnd, L"Upload every synced file again under the current keys?\n\nUse it after removing a device: what's on the "
                                   L"storage from before stays readable with that device's old keys until then.",
                            f.title.c_str(), MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
                return false;
            reencrypt(f);
        }
        return false;
    };
    run_form(owner, f);
}

// ------------------------------------------------------------------
// Sync folders
// ------------------------------------------------------------------
struct PairRow {
    syncconf::Pair p;
    bool live = false;
    std::string state, message;
    size_t pending = 0, conflicts = 0, problems = 0, deletes = 0;
};

std::wstring storage_text(const syncconf::Pair& p) {
    const sync::BackendType* t = sync::find_backend(p.type);
    std::wstring s = t ? t->name : p.type;
    if (size_t paren = s.find(L" ("); paren != std::wstring::npos) s.erase(paren);
    for (const wchar_t* k : { L"url", L"bucket", L"path", L"folder" }) {
        std::wstring v = sync::config_get(p.cfg, k);
        if (!v.empty()) return s + L": " + v;
    }
    return s;
}

std::wstring status_text(const PairRow& r, bool agentUp) {
    if (!r.live) return agentUp ? L"Starting" : L"Not running";
    std::wstring s;
    if (r.state == "locked") s = L"Locked - double-click to unlock";
    else if (r.state == "sign-in needed") s = L"Sign-in needed - double-click";
    else if (r.state == "waiting to delete") s = std::to_wstring(r.deletes) + L" deletions wait - double-click";
    else if (r.state == "error") s = L"Error: " + w16(r.message);
    else if (r.state == "folder missing") s = L"Folder missing";
    else if (r.state == "paused") s = L"Paused";
    else if (r.state == "offline") s = L"Offline" + (r.message.empty() ? std::wstring() : L": " + w16(r.message));
    else if (r.pending) s = L"Syncing " + std::to_wstring(r.pending) + (r.pending == 1 ? L" file" : L" files");
    else if (r.state == "syncing") s = L"Syncing";
    else s = L"Up to date";
    if (r.conflicts) s += L", " + std::to_wstring(r.conflicts) + (r.conflicts == 1 ? L" conflict" : L" conflicts");
    if (r.problems) s += L", " + std::to_wstring(r.problems) + (r.problems == 1 ? L" problem" : L" problems");
    return s;
}

// Edit a sync folder: its name, left-out folders, the storage's settings and sign-in. A
// changed location makes it a new pair (a new id, so a first sync against that storage);
// a blank secret keeps the saved one.
bool edit_form(HWND owner, const syncconf::Pair& old) {
    Form f;
    f.title = L"Edit " + old.name;
    f.heading = L"Edit " + old.name;
    f.text = L"Files stay where they are. Pointing it at another storage location syncs this folder with that one from scratch "
             L"(nothing is deleted on either side).";
    f.width = 600;
    FField name;
    name.key = L"name";
    name.label = L"Name";
    name.value = old.name;
    FField ex;
    ex.key = L"excluded";
    ex.label = L"Left out (optional)";
    ex.help = L"Folders inside it that aren't synced, separated by semicolons (like Videos; Projects/Build).";
    for (auto& x : old.excluded) ex.value += (ex.value.empty() ? L"" : L"; ") + x;
    f.fields = { name, ex };
    for (auto& fl : type_fields(old.type)) {
        if (fl.kind == F_SECRET) fl.help = L"Leave empty to keep the saved one." + (fl.help.empty() ? L"" : L" " + fl.help);
        else if (std::wstring v = sync::config_get(old.cfg, fl.key.substr(4)); !v.empty()) fl.value = v;
        f.fields.push_back(fl);
    }
    f.buttons = { { ID_TEST, L"Test connection", true }, { IDOK, L"Save" }, { IDCANCEL, L"Cancel" } };
    sync::BackendConfig saved = syncconf::full_config(old);
    // the typed settings, blank secrets filled in from the saved ones
    auto typed = [&](Form& f) {
        sync::BackendConfig cfg;
        for (auto& fl : f.fields) {
            if (fl.key.compare(0, 4, L"cfg.") != 0) continue;
            std::wstring v = f.get(fl.key);
            if (fl.kind == F_SECRET && v.empty()) v = sync::config_get(saved, fl.key.substr(4));
            cfg.push_back({ fl.key.substr(4), v });
        }
        return cfg;
    };
    auto test = [&](Form& f) -> std::string {
        Msg q = syncipc::request("test-connection"), r;
        q.push_back({ "type", u8(old.type) });
        for (auto& [k, v] : typed(f)) q.push_back({ "cfg." + u8(k), u8(v) });
        if (!agent_ok(f, q, r, L"Test connection", 300000)) return {};
        return syncipc::get(r, "vault");
    };
    f.onButton = [&](Form& f, int id) {
        if (id == IDCANCEL) return true;
        std::string vault;
        if (id == ID_TEST) {
            vault = test(f);
            if (vault == "exists") MessageBoxW(f.wnd, L"Connected. The location holds Explorer Plus sync data.", L"Test connection", MB_OK | MB_ICONINFORMATION);
            else if (vault == "none") MessageBoxW(f.wnd, L"Connected. The location is empty: it's set up when you save.", L"Test connection", MB_OK | MB_ICONINFORMATION);
            else if (vault == "plaintext") MessageBoxW(f.wnd, L"Connected, but the location already holds other files. Sync folders need an empty location (or one another PC of yours set up).", L"Test connection", MB_OK | MB_ICONWARNING);
            return false;
        }
        syncconf::Pair p = old;
        p.name = f.get(L"name");
        if (p.name.empty()) p.name = old.name;
        p.excluded.clear();
        std::wstring list = f.get(L"excluded") + L";";
        for (size_t at = 0, e; (e = list.find(L';', at)) != std::wstring::npos; at = e + 1) {
            std::wstring x = list.substr(at, e - at);
            std::replace(x.begin(), x.end(), L'\\', L'/');
            while (!x.empty() && (x.front() == L' ' || x.front() == L'/')) x.erase(0, 1);
            while (!x.empty() && (x.back() == L' ' || x.back() == L'/')) x.pop_back();
            if (!x.empty()) p.excluded.push_back(x);
        }
        sync::BackendConfig cfg = typed(f), secrets;
        syncconf::split_secrets(p.type, cfg, secrets);
        // only the settings that say where the data is make it another storage (not "Connect through")
        auto location = [&](const std::wstring& k) {
            if (const sync::BackendType* t = sync::find_backend(old.type))
                for (auto& fd : t->fields) if (_wcsicmp(fd.key.c_str(), k.c_str()) == 0) return fd.location;
            return true;
        };
        bool moved = false;
        for (auto& [k, v] : cfg)
            if (location(k) && sync::config_get(old.cfg, k) != v) moved = true;
        for (auto& [k, v] : old.cfg)
            if (location(k) && sync::config_get(cfg, k) != v) moved = true;
        if (moved) {
            vault = test(f);
            if (vault.empty()) return false;
            if (vault == "plaintext") {
                MessageBoxW(f.wnd, L"The location already holds other files. Sync folders need an empty location (or one another PC of yours set up).", f.title.c_str(), MB_OK | MB_ICONWARNING);
                return false;
            }
            p.id = syncconf::new_id();
            p.create = vault == "none";
        }
        p.cfg = cfg;
        {
            bool there = false;
            for (auto& x : syncconf::load()) if (x.id == old.id) there = true;
            if (!there) return true;
        }
        // secrets first: the agent opens the pair as soon as it reloads
        for (auto& [k, v] : secrets)
            if (moved || v != sync::config_get(saved, k)) syncconf::set_secret(p.id, k, v);
        if (!syncconf::update([&](std::vector<syncconf::Pair>& pairs) {
                for (auto& x : pairs) if (x.id == old.id) x = p;
            })) {
            MessageBoxW(f.wnd, L"The sync settings couldn't be read or written.", f.title.c_str(), MB_OK | MB_ICONERROR);
            if (moved) syncconf::forget_secrets(p.id);
            return false;
        }
        Msg q = syncipc::request("reload"), r;
        if (syncipc::agent_running()) agent_call(f, q, r, 60000);
        if (moved) {
            syncconf::forget_secrets(old.id);
            syncconf::remove_state_dir(old.id);
        }
        return true;
    };
    return run_form(owner, f) == IDOK;
}

} // namespace

void sync_folders_dialog(HWND owner) {
    static bool open = false;
    if (open) return;
    open = true;
    sync::register_builtin_backends();
    std::thread([] { sync_agent_ensure_running(); }).detach();
    Form f;
    f.title = L"Sync folders";
    f.heading = L"Sync folders";
    f.text = L"Folders kept the same on this PC, your other PCs and a storage location: an S3 bucket, a Git repository "
             L"(Azure DevOps too) or a shared folder. Everything is encrypted on this PC before it leaves.";
    f.width = 820;
    f.listHeight = 220;
    f.timerMs = 1500;
    f.columns = { L"Folder", L"On this PC", L"Storage", L"Status" };
    f.widths = { 160, 290, 270, 280 };
    if (!settings_isolated()) {
        FField a;
        a.key = L"autostart";
        a.label = L"Start sync when I sign in to Windows";
        a.kind = F_BOOL;
        a.value = autostart_on() ? L"1" : L"0";
        f.fields.push_back(a);
    }
    f.buttons = { { ID_ADD, L"Add...", true }, { ID_EDIT, L"Edit...", true }, { ID_REMOVE, L"Remove", true }, { ID_PAUSE, L"Pause", true },
                  { ID_SYNCNOW, L"Sync now", true }, { ID_DEVICES, L"Devices and keys...", false }, { IDCANCEL, L"Close", false } };
    std::vector<PairRow> rows;
    bool polling = false, agentUp = false;

    auto show = [&](Form& f) {
        std::vector<std::vector<std::wstring>> t;
        for (auto& r : rows) t.push_back({ r.p.name, r.p.root, storage_text(r.p), status_text(r, agentUp) });
        f.set_rows(t);
        int i = f.selected();
        bool sel = i >= 0 && i < (int)rows.size();
        EnableWindow(f.button(ID_EDIT), sel);
        EnableWindow(f.button(ID_REMOVE), sel);
        EnableWindow(f.button(ID_PAUSE), sel);
        EnableWindow(f.button(ID_SYNCNOW), sel);
        SetWindowTextW(f.button(ID_PAUSE), sel && rows[i].p.paused ? L"Resume" : L"Pause");
    };
    auto poll = [&](Form& f) {
        if (polling) return;
        polling = true;
        HWND w = f.wnd;
        std::thread([w] {
            auto* r = new Msg;
            bool ok = syncipc::call(syncipc::request("pairs"), *r, 5000);
            if (!PostMessageW(w, WM_FORM_REPLY, ok ? 1 : 0, (LPARAM)r)) delete r;
        }).detach();
    };
    f.onReply = [&](Form& f, Msg& r, int ok) {
        polling = false;
        agentUp = ok || syncipc::agent_running();
        std::vector<PairRow> now;
        for (auto& p : syncconf::load()) {
            PairRow row;
            row.p = p;
            int n = (int)num(syncipc::get(r, "count", "0"));
            for (int i = 0; ok && i < n; ++i) {
                std::string k = "p" + std::to_string(i) + ".";
                if (syncipc::get(r, k + "id") != p.id) continue;
                row.live = true;
                row.state = syncipc::get(r, k + "state");
                row.message = syncipc::get(r, k + "message");
                row.pending = num(syncipc::get(r, k + "pendingFiles"));
                row.conflicts = num(syncipc::get(r, k + "conflicts"));
                row.problems = num(syncipc::get(r, k + "problems"));
                row.deletes = num(syncipc::get(r, k + "pendingDeletes"));
            }
            now.push_back(row);
        }
        rows = std::move(now);
        show(f);
    };
    f.onShown = poll;
    f.onTimer = poll;
    f.onSelect = show;
    f.onChange = [&](Form& f, size_t i) {
        if (f.fields[i].key == L"autostart") autostart_set(f.get(L"autostart") == L"1");
    };
    auto simple = [&](Form& f, const char* cmd, const std::string& id) {
        Msg q = syncipc::request(cmd), r;
        q.push_back({ "pair", id });
        agent_ok(f, q, r, f.title.c_str());
        poll(f);
    };
    f.onActivate = [&](Form& f) {
        int i = f.selected();
        if (i < 0 || i >= (int)rows.size()) return;
        PairRow r = rows[i];
        if (r.state == "locked") unlock_form(f.wnd, r.p.id, r.p.name);
        else if (r.state == "sign-in needed") secrets_form(f.wnd, r.p);
        else if (r.state == "waiting to delete") {
            std::wstring ask = std::to_wstring(r.deletes) + L" files of " + r.p.name + L" were deleted - more at once than sync goes ahead with by itself.\n\n"
                               L"Yes: delete them everywhere (on the storage and your other devices).\nNo: bring them back.";
            int a = MessageBoxW(f.wnd, ask.c_str(), f.title.c_str(), MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON3);
            if (a == IDCANCEL) return;
            Msg q = syncipc::request("confirm-deletes"), rr;
            q.push_back({ "pair", r.p.id });
            q.push_back({ "yes", a == IDYES ? "1" : "0" });
            agent_ok(f, q, rr, f.title.c_str());
        } else {
            ShellExecuteW(f.wnd, nullptr, exe_path().c_str(), (L"\"" + r.p.root + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        }
        poll(f);
    };
    f.onButton = [&](Form& f, int id) {
        int i = f.selected();
        bool sel = i >= 0 && i < (int)rows.size();
        switch (id) {
            case IDCANCEL: return true;
            case ID_ADD:
                if (add_form(f.wnd)) { if (f.field(L"autostart")) SendMessageW(f.field(L"autostart")->ctl, BM_SETCHECK, autostart_on() ? BST_CHECKED : BST_UNCHECKED, 0); }
                poll(f);
                break;
            case ID_EDIT:
                if (sel) edit_form(f.wnd, rows[i].p);
                poll(f);
                break;
            case ID_REMOVE: {
                if (!sel) break;
                syncconf::Pair p = rows[i].p;
                std::wstring ask = L"Stop syncing " + p.name + L"?\n\nIts files stay in " + p.root + L" and on the storage; nothing is deleted.";
                if (MessageBoxW(f.wnd, ask.c_str(), f.title.c_str(), MB_OKCANCEL | MB_ICONQUESTION) != IDOK) break;
                if (!syncconf::update([&](std::vector<syncconf::Pair>& pairs) {
                        std::erase_if(pairs, [&](const syncconf::Pair& x) { return x.id == p.id; });
                    })) {
                    MessageBoxW(f.wnd, L"The sync settings couldn't be read or written.", f.title.c_str(), MB_OK | MB_ICONERROR);
                    break;
                }
                syncconf::forget_secrets(p.id);
                Msg q = syncipc::request("reload"), r;
                if (syncipc::agent_running()) agent_call(f, q, r, 60000);
                syncconf::remove_state_dir(p.id);
                poll(f);
                break;
            }
            case ID_PAUSE:
                if (sel) simple(f, rows[i].p.paused ? "resume" : "pause", rows[i].p.id);
                break;
            case ID_SYNCNOW:
                if (sel) simple(f, "sync-now", rows[i].p.id);
                break;
            case ID_DEVICES:
                if (rows.empty()) {
                    MessageBoxW(f.wnd, L"Add a sync folder first: the devices and keys are kept with its storage.", f.title.c_str(), MB_OK | MB_ICONINFORMATION);
                    break;
                }
                devices_form(f.wnd, rows[sel ? i : 0].p);
                break;
        }
        return false;
    };
    run_form(owner, f);
    open = false;
}

void sync_version_history(HWND owner, const std::wstring& file) {
    struct Ver {
        std::string rev;
        std::wstring when;
    };
    std::vector<Ver> vers;
    std::wstring name = file.substr(file.find_last_of(L'\\') + 1);
    Form f;
    f.title = L"Version history";
    f.heading = name;
    f.text = L"The versions the storage keeps, newest first. Restoring one puts it back here as the newest version "
             L"(and syncs it); the file as it is now goes to the Recycle Bin.";
    f.width = 600;
    f.listHeight = 240;
    f.columns = { L"Saved", L"Size" };
    f.widths = { 650, 350 };
    f.buttons = { { IDOK, L"Restore" }, { IDCANCEL, L"Close" } };
    f.onShown = [&](Form& f) {
        Msg q = syncipc::request("versions"), r;
        q.push_back({ "path", u8(file) });
        if (!agent_ok(f, q, r, f.title.c_str(), 300000)) return;
        std::vector<std::vector<std::wstring>> rows;
        for (auto& line : syncipc::all(r, "version")) {
            std::vector<std::string> part;
            size_t at = 0;
            for (size_t t; part.size() < 3 && (t = line.find('\t', at)) != std::string::npos; at = t + 1) part.push_back(line.substr(at, t - at));
            part.push_back(line.substr(at));
            if (part.size() < 3) continue;
            uint64_t t = strtoull(part[1].c_str(), nullptr, 10);
            FILETIME ft{ (DWORD)t, (DWORD)(t >> 32) }, lt;
            SYSTEMTIME st{};
            wchar_t d[64] = L"", tm[64] = L"";
            if (t && FileTimeToLocalFileTime(&ft, &lt) && FileTimeToSystemTime(&lt, &st)) {
                GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, d, ARRAYSIZE(d), nullptr);
                GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, nullptr, tm, ARRAYSIZE(tm));
            }
            std::wstring when = std::wstring(d) + L" " + tm;
            uint64_t size = strtoull(part[2].c_str(), nullptr, 10);
            wchar_t sz[64];
            StrFormatByteSizeEx(size, SFBS_FLAGS_ROUND_TO_NEAREST_DISPLAYED_DIGIT, sz, ARRAYSIZE(sz));
            rows.push_back({ when, sz });
            vers.push_back({ part[0], when });
        }
        f.set_rows(rows);
    };
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        int i = f.selected();
        if (i < 0 || i >= (int)vers.size()) return false;
        std::wstring ask = L"Restore the version saved " + vers[i].when + L"?\n\nThe file as it is now goes to the Recycle Bin.";
        if (MessageBoxW(f.wnd, ask.c_str(), f.title.c_str(), MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return false;
        Msg q = syncipc::request("restore"), r;
        q.push_back({ "path", u8(file) });
        q.push_back({ "rev", vers[i].rev });
        return agent_ok(f, q, r, f.title.c_str(), 600000);
    };
    run_form(owner, f);
}

// ------------------------------------------------------------------
// the lists' view: status bar text and badges
// ------------------------------------------------------------------
namespace {

struct PaneView {
    std::wstring path;
    std::wstring status;
    std::map<std::wstring, int> items;      // lowercased name -> ItemState
};
PaneView s_views[kPanes];

std::vector<syncconf::Pair> s_pairs;
FILETIME s_pairsTime{};
ULONGLONG s_pairsChecked = 0;

const std::vector<syncconf::Pair>& pairs_cached() {
    ULONGLONG now = GetTickCount64();
    if (s_pairsChecked && now - s_pairsChecked < 2000) return s_pairs;
    s_pairsChecked = now;
    std::wstring file = syncconf::pairs_file();
    WIN32_FILE_ATTRIBUTE_DATA a{};
    FILETIME t{};
    if (!file.empty() && GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) t = a.ftLastWriteTime;
    if (CompareFileTime(&t, &s_pairsTime) != 0 || (!t.dwLowDateTime && !t.dwHighDateTime)) {
        s_pairsTime = t;
        s_pairs = t.dwLowDateTime || t.dwHighDateTime ? syncconf::load() : std::vector<syncconf::Pair>{};
    }
    return s_pairs;
}

// each pane's watch: a thread per folder shown, ended by the next navigation (its generation)
std::atomic<unsigned> s_watchGen[kPanes];

struct ViewResult {
    int pane;
    std::wstring path;
    bool ok;
    Msg reply;
};

int item_state_of(const std::string& name) {
    for (int s = 0; s <= (int)sync::ItemState::Excluded; ++s)
        if (u8(sync::item_state_name((sync::ItemState)s)) == name) return s;
    return 0;
}

std::wstring view_status(const Msg& r) {
    if (syncipc::get(r, "ok") != "1") return L"Sync: starting";
    PairRow row;
    row.live = true;
    row.state = syncipc::get(r, "state");
    row.message = syncipc::get(r, "message");
    row.pending = num(syncipc::get(r, "pendingFiles"));
    row.conflicts = num(syncipc::get(r, "conflicts"));
    row.problems = num(syncipc::get(r, "problems"));
    row.deletes = num(syncipc::get(r, "pendingDeletes"));
    std::wstring s = status_text(row, true);
    size_t dash = s.find(L" - double-click");
    if (dash != std::wstring::npos) s.erase(dash);
    return L"Sync: " + s;
}

void apply_view(void* p) {
    std::unique_ptr<ViewResult> res((ViewResult*)p);
    PaneView& v = s_views[res->pane];
    if (v.path != res->path) return;
    v.items.clear();
    v.status = res->ok ? view_status(res->reply) : L"Sync: not running";
    if (res->ok)
        for (auto& line : syncipc::all(res->reply, "item")) {
            size_t t = line.rfind('\t');
            if (t != std::string::npos) v.items[lower(w16(line.substr(0, t)))] = item_state_of(line.substr(t + 1));
        }
    Pane& pane = g_panes[res->pane];
    if (pane.list) InvalidateRect(pane.list, nullptr, FALSE);
    PaneScope ps(&pane);
    status_update();
}

// The agent tells a pane what changed in its folder: a long poll ("watch") answered as soon
// as the folder's states differ from the last answer. Without an agent: asked again every 5 s.
void watch_view(int pane, std::wstring path, unsigned gen) {
    std::string since;
    bool wasOk = true;
    while (s_watchGen[pane] == gen) {
        Msg q = syncipc::request("watch"), r;
        q.push_back({ "folder", u8(path) });
        q.push_back({ "since", since });
        q.push_back({ "wait", "20000" });
        bool ok = syncipc::call(q, r, 30000);
        if (s_watchGen[pane] != gen) break;
        std::string h = ok ? syncipc::get(r, "hash") : std::string();
        if (h != since || ok != wasOk) post_async(apply_view, new ViewResult{ pane, path, ok, r });
        wasOk = ok;
        since = h;
        if (!ok)
            for (int i = 0; i < 50 && s_watchGen[pane] == gen; ++i) Sleep(100);
    }
}

// The sync folders' own states, for their roots' badges where the folder above lists them
// and in the navigation pane: one watch over every pair (the UI thread's copy).
std::map<std::wstring, int> s_roots;            // lowercased root -> ItemState
unsigned s_rootsGen = 0;
std::wstring s_paneFolder[kPanes];              // the folder each pane shows: lowercased, with a "\" at the end
bool s_rootWatch = false;

std::wstring folder_key(std::wstring p) {
    p = lower(p);
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    return p;
}

void apply_roots(void* p) {
    std::unique_ptr<std::map<std::wstring, int>> states((std::map<std::wstring, int>*)p);
    if (*states == s_roots) return;
    s_roots = std::move(*states);
    ++s_rootsGen;
    for (Pane& pane : g_panes)
        if (pane.list) InvalidateRect(pane.list, nullptr, FALSE);
    if (g_tree) InvalidateRect(g_tree, nullptr, FALSE);
}

void watch_roots() {
    std::string since;
    for (;;) {
        Msg q = syncipc::request("watch"), r;
        q.push_back({ "since", since });
        q.push_back({ "wait", "20000" });
        bool ok = syncipc::call(q, r, 30000);
        std::string h = ok ? syncipc::get(r, "hash") : std::string();
        if (h != since || !ok) {
            auto* states = new std::map<std::wstring, int>;
            size_t n = ok ? num(syncipc::get(r, "count")) : 0;
            for (size_t i = 0; i < n; ++i) {
                std::string at = "p" + std::to_string(i) + ".";
                std::wstring root = w16(syncipc::get(r, at + "root"));
                if (!root.empty()) (*states)[folder_key(root)] = item_state_of(syncipc::get(r, at + "rootState"));
            }
            post_async(apply_roots, states);           // (no agent: no badges)
        }
        since = h;
        if (!ok) Sleep(5000);
    }
}

// (UI thread) the watch runs while there are sync folders to show
void watch_roots_once() {
    if (s_rootWatch || pairs_cached().empty()) return;
    s_rootWatch = true;
    std::thread(watch_roots).detach();
}

// a pane's item that is a sync folder's root: its state (0: it isn't one)
int root_item(int pane, const std::wstring& fileName) {
    if (s_roots.empty() || s_paneFolder[pane].empty() || fileName.empty()) return 0;
    auto f = s_roots.find(s_paneFolder[pane] + lower(fileName));
    return f == s_roots.end() ? 0 : f->second;
}

} // namespace

void sync_view_folder(int pane, const std::wstring& fsPath) {
    if (pane < 0 || pane >= kPanes) return;
    s_paneFolder[pane] = fsPath.empty() ? std::wstring() : folder_key(fsPath);
    if (!s_paneFolder[pane].empty() && s_paneFolder[pane].back() != L'\\') s_paneFolder[pane] += L'\\';
    watch_roots_once();
    std::wstring p = fsPath;
    if (!p.empty() && !syncconf::pair_of(pairs_cached(), p)) p.clear();
    if (p == s_views[pane].path) return;
    s_views[pane] = PaneView{ p, {}, {} };
    unsigned gen = ++s_watchGen[pane];
    if (!p.empty()) std::thread(watch_view, pane, p, gen).detach();
}

std::wstring sync_view_status(int pane) { return pane >= 0 && pane < kPanes ? s_views[pane].status : std::wstring(); }

int sync_view_item(int pane, const std::wstring& fileName) {
    if (pane < 0 || pane >= kPanes || fileName.empty()) return 0;
    if (s_views[pane].items.empty()) return root_item(pane, fileName);    // (a sync folder in the folder above it)
    auto f = s_views[pane].items.find(lower(fileName));
    return f == s_views[pane].items.end() ? 0 : f->second;
}

std::vector<std::pair<std::wstring, int>> sync_root_states(unsigned* gen) {
    if (gen) *gen = s_rootsGen;
    return { s_roots.begin(), s_roots.end() };
}

// The badges are drawn by tools/make_icon.py, as the app's own icons (the same symbols, the
// same set), each with a ring in the list's background round it: a light and a dark one, at
// every size from 8 pixels. This part of the item's icon: the set's list_scale (the tool's).
const double kBadgeScale = 0.75;

void sync_draw_badge(HDC dc, const RECT& icon, int state) {
    using S = sync::ItemState;
    S s = (S)state;
    if (s == S::None) return;
    int k = s == S::Synced ? 0 : s == S::Syncing || s == S::Pending ? 1 : s == S::Excluded ? 3 : 2;
    int id = IDI_BADGE + 2 * k + (g_dark ? 1 : 0);
    int size = std::max(8, (int)std::lround((icon.right - icon.left) * kBadgeScale));
    static std::map<int, HICON> loaded;     // (id, size: never many)
    HICON& h = loaded[id << 10 | size];
    if (!h) h = (HICON)LoadImageW(g_hinst, MAKEINTRESOURCEW(id), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    if (!h) return;
    int o = size / 6;                       // (a little past the icon's bottom left corner)
    DrawIconEx(dc, icon.left - o, icon.bottom - size + o, h, size, size, 0, nullptr, DI_NORMAL);
}

SyncMenu sync_menu_for(const std::vector<std::wstring>& paths, const std::vector<bool>& folders) {
    SyncMenu m;
    const auto& pairs = pairs_cached();
    if (pairs.empty()) return m;
    for (auto& p : paths) if (syncconf::pair_of(pairs, p)) m.syncNow = true;
    if (paths.size() != 1 || folders.size() != 1) return m;
    sync::RelPath rel;
    const syncconf::Pair* p = syncconf::pair_of(pairs, paths[0], &rel);
    if (!p || rel.empty()) return m;
    if (folders[0]) {
        // left out: itself or a folder above it
        std::wstring k = lower(rel);
        bool out = false;
        for (auto& x : p->excluded) {
            std::wstring xk = lower(x);
            if (k == xk || (k.size() > xk.size() && k.compare(0, xk.size(), xk) == 0 && k[xk.size()] == L'/')) out = true;
        }
        m.include = out;
        m.exclude = !out;
    } else {
        m.versions = p->type == L"git" || p->type == L"azdo";
    }
    return m;
}

void sync_exclude(const std::wstring& folder, bool exclude) {
    std::thread([folder, exclude] {
        if (!sync_agent_start()) return;
        Msg q = syncipc::request("exclude"), r;
        q.push_back({ "path", u8(folder) });
        q.push_back({ "on", exclude ? "1" : "0" });
        syncipc::call(q, r, 30000);
    }).detach();
}

bool sync_in_sync_folder(const std::wstring& path) {
    static std::mutex mx;
    static std::vector<syncconf::Pair> pairs;
    static FILETIME seen{};
    std::wstring file = syncconf::pairs_file();
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (file.empty() || !GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &a)) return false;
    std::lock_guard<std::mutex> lk(mx);
    if (CompareFileTime(&a.ftLastWriteTime, &seen) != 0) {
        seen = a.ftLastWriteTime;
        pairs = syncconf::load();
    }
    return syncconf::pair_of(pairs, path) != nullptr;
}

std::wstring sync_status_text(int pane, const std::wstring& fileName) {
    if (pane >= 0 && pane < kPanes && s_views[pane].items.empty() && root_item(pane, fileName) == (int)sync::ItemState::Excluded)
        return L"Paused";                       // (a sync folder's root is grey while it's paused)
    switch ((sync::ItemState)sync_view_item(pane, fileName)) {
        case sync::ItemState::Synced: return L"Up to date";
        case sync::ItemState::Syncing: return L"Syncing";
        case sync::ItemState::Pending: return L"Waiting";
        case sync::ItemState::Conflict: return L"Conflict";
        case sync::ItemState::Error: return L"Error";
        case sync::ItemState::Excluded: return L"Not synced";
        default: return {};
    }
}

void sync_now_for(const std::vector<std::wstring>& paths) {
    std::vector<std::string> ids;
    for (auto& p : paths)
        if (const syncconf::Pair* pr = syncconf::pair_of(pairs_cached(), p))
            if (std::find(ids.begin(), ids.end(), pr->id) == ids.end()) ids.push_back(pr->id);
    if (ids.empty()) return;
    std::thread([ids] {
        if (!sync_agent_start()) return;
        for (auto& id : ids) {
            Msg q = syncipc::request("sync-now"), r;
            q.push_back({ "pair", id });
            syncipc::call(q, r, 10000);
        }
    }).detach();
}

std::vector<std::pair<std::wstring, std::wstring>> sync_roots() {
    watch_roots_once();
    std::vector<std::pair<std::wstring, std::wstring>> out;
    for (auto& p : pairs_cached()) out.push_back({ p.name, p.root });
    return out;
}
