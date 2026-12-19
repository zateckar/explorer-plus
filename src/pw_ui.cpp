#include "pw_ui.h"
#include "form.h"
#include "pw_passkey.h"
#include "pw_vault.h"
#include "resource.h"
#include "shell_utils.h"
#include "sync_config.h"
#include "sync_ui.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <thread>

using namespace uiform;

namespace {

enum { ID_ADD = 10, ID_EDIT, ID_DEL, ID_MORE, ID_CUSER, ID_CPASS, ID_CCODE, ID_SHOW, ID_GEN, ID_HISTORY, ID_SYNC, ID_REGISTER,
       ID_UNREGISTER, ID_SETTINGS, ID_DEVSETTINGS, ID_COPY };
enum { IDM_PW_PASSKEYS = 1, IDM_PW_MOVE, IDM_PW_CHANGE, IDM_PW_OTHER, IDM_PW_SHOW };

const wchar_t kTitle[] = L"Passwords";
constexpr DWORD kClipboardSeconds = 30;

std::wstring lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

void warn(HWND owner, const std::wstring& text, const wchar_t* title = kTitle) { MessageBoxW(owner, text.c_str(), title, MB_OK | MB_ICONWARNING); }

// a blocking job on a thread while the form stays painted (and deaf to input)
void run_busy(Form& f, const std::function<void()>& job) {
    std::atomic<bool> fin{ false };
    HWND w = f.wnd;
    std::thread t([&] {
        job();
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
}

// ------------------------------------------------------------------ the clipboard
// a copied password or code is taken off the clipboard again after a while, unless something
// else was copied since
DWORD s_clipSeq = 0;
ULONGLONG s_clipAt = 0;

void copy_secret(HWND owner, const std::wstring& s) {
    copy_text(owner, s, true);
    s_clipSeq = GetClipboardSequenceNumber();
    s_clipAt = GetTickCount64();
}

void clipboard_tick(HWND owner) {
    if (!s_clipAt || GetTickCount64() - s_clipAt < kClipboardSeconds * 1000) return;
    s_clipAt = 0;
    if (GetClipboardSequenceNumber() != s_clipSeq || !OpenClipboard(owner)) return;
    EmptyClipboard();
    CloseClipboard();
}

// ------------------------------------------------------------------ text helpers
std::wstring urls_shown(const std::wstring& urls) {
    std::wstring s = urls;
    std::replace(s.begin(), s.end(), L'\n', L' ');
    s.erase(std::remove(s.begin(), s.end(), L'\r'), s.end());
    return s;
}
std::wstring urls_kept(const std::wstring& typed) {
    std::wstring out, word;
    for (size_t i = 0; i <= typed.size(); ++i) {
        wchar_t c = i < typed.size() ? typed[i] : L' ';
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L',' || c == L';') {
            if (!word.empty()) out += (out.empty() ? L"" : L"\n") + word;
            word.clear();
        } else {
            word += c;
        }
    }
    return out;
}
std::wstring first_url(const std::wstring& urls) { return urls.substr(0, urls.find(L'\n')); }

// "123 456 (17 s)"; "" without a key, "?" for one that can't be read
std::wstring code_text(const std::wstring& totp, bool withTime = true) {
    if (totp.empty()) return {};
    pw::Totp t;
    if (!pw::totp_parse(sync::to_utf8(totp), t)) return L"?";
    uint64_t now = pw::unix_now();
    std::wstring c = sync::from_utf8(pw::totp_code(t, now));
    if (c.size() == 6) c.insert(3, L" ");
    else if (c.size() == 8) c.insert(4, L" ");
    if (withTime) c += L"  (" + std::to_wstring(pw::totp_remaining(t, now)) + L" s)";
    return c;
}
std::wstring code_plain(const std::wstring& totp) {
    pw::Totp t;
    if (!pw::totp_parse(sync::to_utf8(totp), t)) return {};
    return sync::from_utf8(pw::totp_code(t, pw::unix_now()));
}

// ------------------------------------------------------------------ forms
void history_form(HWND owner, const pw::Entry& e) {
    Form f;
    f.title = L"Earlier passwords";
    f.heading = L"Earlier passwords of " + e.title;
    f.text = L"The passwords this entry had before, newest first (also the ones another PC saved at the same time).";
    f.columns = { L"Until", L"Password" };
    f.widths = { 400, 600 };
    f.listHeight = 200;
    f.icon = IDI_APP;
    std::vector<std::wstring> pws;
    std::vector<std::vector<std::wstring>> rows;
    size_t at = 0;
    while (at < e.history.size()) {
        size_t nl = e.history.find(L'\n', at);
        std::wstring line = e.history.substr(at, nl == std::wstring::npos ? std::wstring::npos : nl - at);
        at = nl == std::wstring::npos ? e.history.size() : nl + 1;
        size_t tab = line.find(L'\t');
        if (tab == std::wstring::npos) continue;
        pws.push_back(line.substr(tab + 1));
        rows.push_back({ line.substr(0, tab), std::wstring(std::min<size_t>(pws.back().size(), 12), L'\x25CF') });
    }
    f.buttons = { { ID_COPY, L"Copy password", true }, { IDOK, L"Close" } };
    f.onShown = [&](Form& f) { f.set_rows(rows); };
    f.onButton = [&](Form& f, int id) {
        if (id != ID_COPY) return true;
        int i = f.selected();
        if (i >= 0 && i < (int)pws.size()) copy_secret(f.wnd, pws[(size_t)i]);
        return false;
    };
    run_form(owner, f);
}

// a new or changed entry; true when it was saved
bool entry_form(HWND owner, pw::Vault& v, pw::Entry e, std::string& savedId) {
    bool isNew = e.id.empty();
    Form f;
    f.icon = IDI_APP;
    f.width = 560;
    f.title = isNew ? L"Add a password" : e.title;
    if (e.is_passkey()) {
        f.heading = L"Passkey for " + e.rpId;
        f.text = L"For " + (e.userName.empty() ? e.userDisplayName : e.userName) +
                 L". It was made in Windows' passkey dialog and is used there: sites ask for it when you sign in.";
        FField n; n.key = L"title"; n.label = L"Name"; n.value = e.title;
        FField notes; notes.key = L"notes"; notes.label = L"Notes"; notes.kind = F_MULTI; notes.value = e.notes;
        f.fields = { n, notes };
        f.buttons = { { IDOK, L"Save" }, { IDCANCEL, L"Cancel" } };
    } else {
        f.heading = isNew ? L"Add a password" : e.title;
        FField n; n.key = L"title"; n.label = L"Name"; n.value = e.title;
        FField u; u.key = L"user"; u.label = L"User name"; u.value = e.username;
        FField p; p.key = L"password"; p.label = L"Password"; p.kind = F_SECRET; p.value = e.password;
        FField w; w.key = L"urls"; w.label = L"Website"; w.value = urls_shown(e.urls); w.help = L"Several: separate them with spaces.";
        FField t; t.key = L"totp"; t.label = L"One-time code key (optional)"; t.value = e.totp;
        t.help = L"The setup key a site shows for an authenticator app, or the otpauth:// link in its QR code.";
        FField notes; notes.key = L"notes"; notes.label = L"Notes"; notes.kind = F_MULTI; notes.value = e.notes;
        f.fields = { n, u, p, w, t, notes };
        f.buttons = { { ID_SHOW, L"Show", true }, { ID_GEN, L"Generate", true } };
        if (!e.history.empty()) f.buttons.push_back({ ID_HISTORY, L"Earlier...", true });
        f.buttons.push_back({ IDOK, L"Save" });
        f.buttons.push_back({ IDCANCEL, L"Cancel" });
    }
    bool shown = false;
    auto show = [&](Form& f, bool on) {
        shown = on;
        if (FField* p = f.field(L"password")) {
            SendMessageW(p->ctl, EM_SETPASSWORDCHAR, on ? 0 : 0x25CF, 0);
            InvalidateRect(p->ctl, nullptr, TRUE);
        }
        SetWindowTextW(f.button(ID_SHOW), on ? L"Hide" : L"Show");
    };
    bool saved = false;
    f.onButton = [&](Form& f, int id) {
        if (id == ID_SHOW) { show(f, !shown); return false; }
        if (id == ID_GEN) {
            f.set(L"password", sync::from_utf8(pw::generate_password({})));
            show(f, true);
            return false;
        }
        if (id == ID_HISTORY) { history_form(f.wnd, e); return false; }
        if (id != IDOK) return true;
        e.title = f.get(L"title");
        e.notes = f.get(L"notes");
        if (!e.is_passkey()) {
            e.username = f.get(L"user");
            e.password = f.get(L"password");
            e.urls = urls_kept(f.get(L"urls"));
            e.totp = f.get(L"totp");
            while (!e.totp.empty() && iswspace(e.totp.back())) e.totp.pop_back();
            pw::Totp t;
            if (!e.totp.empty() && !pw::totp_parse(sync::to_utf8(e.totp), t)) {
                warn(f.wnd, L"That one-time code key can't be read: it's letters A to Z and digits 2 to 7 (spaces don't matter), or "
                            L"an otpauth://totp/ link.");
                return false;
            }
            if (e.title.empty()) {
                std::wstring u = first_url(e.urls);
                if (size_t s = u.find(L"://"); s != std::wstring::npos) u = u.substr(s + 3);
                e.title = u.substr(0, u.find(L'/'));
            }
        }
        if (e.title.empty()) e.title = e.username;
        if (e.title.empty()) { warn(f.wnd, L"Give it a name (or a website)."); return false; }
        sync::Result r = v.save(e);
        if (!r.ok()) { warn(f.wnd, r.message); return false; }
        savedId = e.id;
        saved = true;
        return true;
    };
    run_form(owner, f);
    e.wipe();
    return saved;
}

void provider_form(HWND owner) {
    for (;;) {
        PasskeyProviderStatus s = passkey_provider_status();
        Form f;
        f.icon = IDI_APP;
        f.width = 580;
        f.title = L"Passkeys in Windows";
        f.heading = L"Explorer Plus as a passkey provider";
        std::wstring text;
        if (!s.api) {
            text = L"Windows takes passkey providers like Explorer Plus from Windows 11 24H2 (or 25H2) with the November 2025 update "
                   L"on. This PC has Windows build " + s.windows + L": once Windows Update brings it there, add Explorer Plus "
                   L"here.\n\nPasskeys made on your other PCs are already kept with your passwords and come along through the sync.";
            f.buttons = { { IDOK, L"Close" } };
        } else if (!s.registered) {
            text = L"Windows' passkey dialog can save new passkeys in Explorer Plus and sign in with them; they're kept with your "
                   L"passwords, so your other PCs have them too.\n\nWindows takes passkey providers only from installed apps: "
                   L"\"Add to Windows\" registers a small package for explorer-plus.exe where it is now (move the exe and add it "
                   L"again). ";
            text += s.signedPackage ? L"It's the signed package that came with Explorer Plus."
                  : s.devMode       ? L"Developer Mode is on, so the unsigned package can be registered."
                                    : L"This copy of Explorer Plus has no signed package, and an unsigned one needs Developer Mode "
                                      L"(Settings > System > For developers), which is off.";
            text += L"\n\nThen turn Explorer Plus on in Settings > Accounts > Passkeys > Advanced options.";
            f.buttons = { { ID_REGISTER, L"Add to Windows" } };
            if (!s.signedPackage && !s.devMode) f.buttons.insert(f.buttons.begin(), { ID_DEVSETTINGS, L"Developer settings...", true });
            f.buttons.push_back({ IDCANCEL, L"Close" });
        } else {
            text = s.enabled == 1 ? L"Explorer Plus is a passkey provider of Windows, and it's on: Windows' passkey dialog offers it."
                 : s.enabled == 0 ? L"Explorer Plus is added to Windows but turned off. Turn it on in Settings > Accounts > Passkeys > "
                                    L"Advanced options."
                                  : L"Explorer Plus is added to Windows. Check that it's on in Settings > Accounts > Passkeys > Advanced options.";
            f.buttons = { { ID_UNREGISTER, L"Remove from Windows", true }, { ID_SETTINGS, L"Passkey settings..." }, { IDCANCEL, L"Close" } };
        }
        f.text = text;
        bool again = false;
        f.onButton = [&](Form& f, int id) {
            if (id == ID_DEVSETTINGS) { ShellExecuteW(nullptr, nullptr, L"ms-settings:developers", nullptr, nullptr, SW_SHOWNORMAL); again = true; return true; }
            if (id == ID_SETTINGS) { passkey_open_settings(); return false; }
            if (id == ID_REGISTER || id == ID_UNREGISTER) {
                bool ok = false;
                std::wstring err;
                run_busy(f, [&] { ok = id == ID_REGISTER ? passkey_provider_register(err) : passkey_provider_unregister(err); });
                if (!ok) { warn(f.wnd, err, f.title.c_str()); return false; }
                if (id == ID_REGISTER &&
                    MessageBoxW(f.wnd, L"Explorer Plus is added. Turn it on now in Settings > Accounts > Passkeys > Advanced options?",
                                f.title.c_str(), MB_YESNO | MB_ICONINFORMATION) == IDYES)
                    passkey_open_settings();
                again = true;
                return true;
            }
            return true;
        };
        run_form(owner, f);
        if (!again) return;
    }
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::wstring folder_of(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? std::wstring() : p.substr(0, s);
}

// OneDrive, Dropbox, Google Drive: KeePass apps on a phone reach a database there
bool in_cloud_folder(const std::wstring& path) {
    std::wstring p = lower(path);
    for (const wchar_t* var : { L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial" }) {
        wchar_t v[MAX_PATH] = L"";
        DWORD n = GetEnvironmentVariableW(var, v, MAX_PATH);
        if (n && n < MAX_PATH) {
            std::wstring root = lower(v);
            if (p.size() > root.size() && p.compare(0, root.size(), root) == 0 && p[root.size()] == L'\\') return true;
        }
    }
    return p.find(L"\\dropbox\\") != std::wstring::npos || p.find(L"\\google drive\\") != std::wstring::npos ||
           p.find(L"\\my drive\\") != std::wstring::npos;
}

std::wstring default_file() {
    for (auto& p : syncconf::load()) return p.root + L"\\Passwords.kdbx";
    PWSTR docs = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) out = std::wstring(docs) + L"\\Passwords.kdbx";
    CoTaskMemFree(docs);
    return out;
}

bool read_whole(const std::wstring& path, crypto::Bytes& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart < (64ll << 20);
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(h);
    return ok;
}

enum class Where { First, Move, Other };

// a database file: where to keep a new one, or an existing one to open; "" when cancelled
std::wstring where_form(HWND owner, const std::wstring& now, Where why) {
    Form f;
    f.icon = IDI_APP;
    f.title = kTitle;
    f.width = 600;
    f.heading = why == Where::Move ? L"Move your passwords" : why == Where::Other ? L"Open another database" : L"Where to keep your passwords";
    f.text = L"Your passwords are a KeePass database (.kdbx) with a master password, so KeePass apps open them too: KeePassXC on "
             L"a PC, KeePassDX or Keepass2Android on a phone (keep it in OneDrive or Dropbox for that).\n\nIn a sync folder, the "
             L"sync takes it to your other PCs, which open it with your sync keys - no master password to type there.";
    if (why != Where::Move) f.text += L" Choose a .kdbx you have already to use it.";
    FField d;
    d.key = L"file";
    d.label = L"Database";
    d.kind = F_FILE;
    d.saveDialog = why != Where::Other;
    d.filter = L"KeePass database|*.kdbx";
    d.value = now.empty() ? default_file() : now;
    f.fields = { d };
    f.buttons = { { IDOK, why == Where::Move ? L"Move" : L"OK" }, { IDCANCEL, L"Cancel" } };
    std::wstring out;
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        std::wstring p = f.get(L"file");
        while (!p.empty() && (p.back() == L' ' || p.back() == L'\\' || p.back() == L'/')) p.pop_back();
        if (p.size() < 3 || PathIsRelativeW(p.c_str())) { warn(f.wnd, L"Choose a file (a full path)."); return false; }
        if (exists(p) && (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_DIRECTORY)) p += L"\\Passwords.kdbx";
        else if (lower(PathFindExtensionW(p.c_str())) != L".kdbx" && !exists(p)) p += L".kdbx";
        if (why == Where::Move && exists(p)) { warn(f.wnd, p + L" is there already. Choose a new name."); return false; }
        bool keep = sync_in_sync_folder(p) || in_cloud_folder(p);
        if (!keep && (why == Where::Move || !exists(p)) &&
            MessageBoxW(f.wnd, (p + L" isn't in a sync folder (or OneDrive, Dropbox): the passwords stay on this PC only. Keep them there "
                                    L"anyway?").c_str(), kTitle, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
            return false;
        out = p;
        return true;
    };
    return run_form(owner, f) == IDOK ? out : std::wstring();
}

enum class Ask { Open, New, Change };

// the master password (and key file) as a KeePass composite key; ID_MORE: "Another file..."; IDCANCEL
int master_form(HWND owner, Ask why, const std::wstring& path, const std::wstring& problem, crypto::Key& key) {
    Form f;
    f.icon = IDI_APP;
    f.title = kTitle;
    f.width = 580;
    FField p; p.key = L"pw"; p.label = why == Ask::Open ? L"Master password" : L"New master password"; p.kind = F_SECRET;
    FField c; c.key = L"again"; c.label = L"The same again"; c.kind = F_SECRET;
    FField k; k.key = L"keyfile"; k.label = L"Key file (optional)"; k.kind = F_FILE;
    k.help = why == Ask::Open ? L"Only when the database was made with one." : L"A file that's needed besides the password. Leave it empty "
                                                                               L"unless you know you want one.";
    if (why == Ask::Open) {
        f.heading = L"Type the master password";
        f.text = problem + L"\n\n" + path;
        f.fields = { p, k };
        f.buttons = { { ID_MORE, L"Another file...", true }, { IDOK, L"Open" }, { IDCANCEL, L"Cancel" } };
    } else {
        f.heading = why == Ask::New ? L"A master password for your passwords" : L"Change the master password";
        f.text = why == Ask::New
            ? L"KeePass apps ask for it when they open " + path + L". Explorer Plus asks it once on a PC without your sync keys; "
              L"PCs with them open the database by themselves.\n\nDon't lose it: without it, only your PCs with the sync keys can "
              L"open your passwords."
            : L"For every KeePass app and for PCs without your sync keys. Your PCs with the sync keys go on opening it by themselves.";
        f.fields = { p, c, k };
        f.buttons = { { IDOK, why == Ask::New ? L"Make the database" : L"Change" }, { IDCANCEL, L"Cancel" } };
    }
    f.onButton = [&](Form& f, int id) {
        if (id != IDOK) return true;
        std::wstring pw = f.get(L"pw"), kf = f.get(L"keyfile");
        while (!kf.empty() && kf.back() == L' ') kf.pop_back();
        if (why != Ask::Open) {
            if (pw != f.get(L"again")) { warn(f.wnd, L"The two passwords differ."); return false; }
            if (pw.empty() && kf.empty()) { warn(f.wnd, L"Choose a master password."); return false; }
            if (!pw.empty() && pw.size() < 8 &&
                MessageBoxW(f.wnd, L"That's a short master password: anyone who gets the file can try passwords like it quickly. Use it anyway?",
                            kTitle, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
                return false;
        }
        crypto::Key fileHash{};
        if (!kf.empty()) {
            crypto::Bytes b;
            if (!read_whole(kf, b)) { warn(f.wnd, L"The key file can't be read: " + kf); return false; }
            bool ok = kdbx::key_file_hash(b, fileHash);
            crypto::wipe(b.data(), b.size());
            if (!ok) { warn(f.wnd, L"That isn't a key file: " + kf); return false; }
        }
        std::string u = sync::to_utf8(pw);
        key = kdbx::composite_key(u, kf.empty() ? nullptr : &fileHash);
        crypto::wipe(u.data(), u.size());
        return true;
    };
    int b = run_form(owner, f);
    for (auto& fl : f.fields) if (!fl.value.empty()) crypto::wipe(fl.value.data(), fl.value.size() * sizeof(wchar_t));
    return b;
}

// a database file chosen and open; false when the user gave up
bool open_vault(HWND owner, pw::Vault& v, synckeys::KeyStore& ks) {
    bool justChosen = false;
    for (;;) {
        std::wstring file = pw::vault_file_setting();
        if (file.empty()) {
            file = where_form(owner, L"", Where::First);
            if (file.empty()) return false;
            pw::set_vault_file_setting(file);
            justChosen = true;
        }
        sync::Result r = v.open(file, ks);
        if (r.ok()) return true;
        if (r.st == sync::Status::NotFound) {
            if (!justChosen) {
                // (on a second PC, the sync may not have brought it yet: don't make a second one blindly)
                Form f;
                f.icon = IDI_APP;
                f.title = kTitle;
                f.heading = L"The passwords aren't there";
                f.text = L"There's no database at " + file + L" (yet: the sync may still be bringing it).";
                f.buttons = { { ID_MORE, L"Another file...", true }, { ID_ADD, L"Make a new one" }, { IDCANCEL, L"Close" } };
                int b = run_form(owner, f);
                if (b == ID_MORE) { pw::set_vault_file_setting(L""); continue; }
                if (b != ID_ADD) return false;
            }
            crypto::Key key{};
            int b = master_form(owner, Ask::New, file, L"", key);
            if (b != IDOK) { if (justChosen) pw::set_vault_file_setting(L""); return false; }
            SHCreateDirectoryExW(nullptr, folder_of(file).c_str(), nullptr);
            r = v.create(file, ks, key);
            if (r.ok()) return true;
        }
        std::wstring problem = r.message;
        while (r.st == sync::Status::Locked) {
            crypto::Key key{};
            int b = master_form(owner, Ask::Open, file, problem, key);
            if (b == ID_MORE) break;
            if (b != IDOK) return false;
            r = v.open_with(file, ks, key);
            if (r.ok()) return true;
            problem = r.message;
            if (r.st != sync::Status::Locked) break;
        }
        if (r.st != sync::Status::Locked) {
            Form f;
            f.icon = IDI_APP;
            f.title = kTitle;
            f.heading = L"The passwords can't be opened";
            f.text = r.message + L"\n\n" + file;
            f.buttons = { { ID_MORE, L"Another file...", true }, { IDCANCEL, L"Close" } };
            if (run_form(owner, f) != ID_MORE) return false;
        }
        std::wstring other = where_form(owner, file, Where::Other);
        if (other.empty()) return false;
        pw::set_vault_file_setting(other);
        justChosen = true;
    }
}


} // namespace

void passwords_dialog(HWND owner) {
    auto ks = synckeys::credential_key_store();
    pw::Vault v;
    if (!open_vault(owner, v, *ks)) return;

    Form f;
    f.icon = IDI_APP;
    f.appId = L"RadimZatecka.ExplorerPlus.Passwords";
    f.title = kTitle;
    f.heading = L"Passwords";
    f.width = 960;      // eight buttons in one row
    f.listHeight = 320;
    f.columns = { L"Name", L"User name", L"Website", L"One-time code" };
    f.widths = { 280, 250, 300, 170 };  // per mille of the list's width
    f.timerMs = 1000;
    FField search;
    search.key = L"search";
    search.label = L"Search";
    f.fields = { search };
    f.buttons = { { ID_ADD, L"Add...", true }, { ID_EDIT, L"Edit...", true }, { ID_DEL, L"Delete", true }, { ID_MORE, L"More...", true },
                  { ID_CUSER, L"Copy user name" }, { ID_CPASS, L"Copy password" }, { ID_CCODE, L"Copy code" }, { IDCANCEL, L"Close" } };

    std::vector<std::string> shownIds;      // the list's rows
    bool editing = false;
    ULONGLONG lastReload = GetTickCount64();
    auto describe = [&]() {
        std::wstring t = L"In " + v.path() + L", a KeePass database: KeePass apps open it with its master password.";
        if (sync_in_sync_folder(v.path()))
            t += v.has_sync_keys() ? L" Your other PCs with this sync folder open it with your sync keys." : L" It's in a sync folder.";
        else if (!in_cloud_folder(v.path()))
            t += L" It isn't in a sync folder, so it stays on this PC (More... > Move).";
        size_t pk = 0;
        for (auto& e : v.entries()) pk += e.is_passkey();
        t += L" " + std::to_wstring(v.entries().size() - pk) + L" passwords, " + std::to_wstring(pk) + L" passkeys.";
        if (v.key_predates_sync_keys())
            t += L"\nA device was removed from your sync since the master password was set: it can still open the database. "
                 L"Change the master password (More...).";
        return t;
    };
    f.text = describe();
    auto fill = [&](Form& f) {
        std::wstring q = lower(f.get(L"search"));
        std::vector<std::vector<std::wstring>> rows;
        shownIds.clear();
        for (auto& e : v.entries()) {
            if (!q.empty() && lower(e.title + L"\n" + e.username + L"\n" + e.urls + L"\n" + e.rpId + L"\n" + e.group).find(q) == std::wstring::npos)
                continue;
            shownIds.push_back(e.id);
            std::wstring name = e.title;
            if (e.is_passkey() && name.find(L"(Passkey)") == std::wstring::npos) name += L"  (passkey)";
            if (!e.group.empty()) name += L"  \x2014 " + e.group;
            rows.push_back({ name, e.username, e.is_passkey() ? e.rpId : first_url(e.urls), code_text(e.totp) });
        }
        f.set_rows(rows);
    };
    auto current = [&](Form& f) -> const pw::Entry* {
        int i = f.selected();
        return i >= 0 && i < (int)shownIds.size() ? v.find(shownIds[(size_t)i]) : nullptr;
    };
    auto select_id = [&](Form& f, const std::string& id) {
        for (size_t i = 0; i < shownIds.size(); ++i)
            if (shownIds[i] == id) {
                ListView_SetItemState(f.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_SetItemState(f.list, (int)i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(f.list, (int)i, FALSE);
            }
    };
    auto refresh_text = [&](Form& f) {
        std::wstring t = describe();
        if (t != f.text) { f.text = t; layout(f, true); }
    };
    auto edit = [&](Form& f, pw::Entry e) {
        editing = true;
        std::string id = e.id;
        bool passkey = e.is_passkey();
        // (another PC's change that came in meanwhile counts as the starting point)
        if (!id.empty()) { v.reload(); if (const pw::Entry* now = v.find(id)) e = *now; }
        std::string saved;
        if (entry_form(f.wnd, v, e, saved)) {
            fill(f);
            select_id(f, saved);
            refresh_text(f);
            if (passkey) std::thread([] { passkey_provider_refresh(); }).detach();
        }
        editing = false;
    };
    f.onShown = [&](Form& f) {
        fill(f);
        // passkeys other PCs made (or deleted) came in through the sync: Windows' list of them again
        std::thread([] { passkey_provider_refresh(); }).detach();
    };
    f.onChange = [&](Form& f, size_t) { fill(f); };
    f.onActivate = [&](Form& f) { if (const pw::Entry* e = current(f)) edit(f, *e); };
    f.onTimer = [&](Form& f) {
        clipboard_tick(f.wnd);
        if (editing) return;
        // other PCs' changes, as the sync brings them
        if (GetTickCount64() - lastReload > 15000) {
            lastReload = GetTickCount64();
            std::string sel;
            if (const pw::Entry* e = current(f)) sel = e->id;
            sync::Result rr = v.reload();
            if (rr.ok()) refresh_text(f);
            else if (rr.message != f.text) { f.text = rr.message; layout(f, true); }    // (its master password changed elsewhere)
            fill(f);
            if (!sel.empty()) select_id(f, sel);
            return;
        }
        // the codes
        for (size_t i = 0; i < shownIds.size(); ++i) {
            const pw::Entry* e = v.find(shownIds[i]);
            if (!e || e->totp.empty()) continue;
            std::wstring c = code_text(e->totp);
            ListView_SetItemText(f.list, (int)i, 3, c.data());
        }
    };
    f.onButton = [&](Form& f, int id) {
        const pw::Entry* e = current(f);
        switch (id) {
            case ID_ADD: edit(f, pw::Entry{}); return false;
            case ID_EDIT: if (e) edit(f, *e); return false;
            case ID_DEL: {
                if (!e) return false;
                std::wstring q = L"Delete \"" + e->title + L"\"? It goes into the database's Recycle Bin (KeePass apps show it there), "
                                 L"on your other PCs too, as the sync gets there." +
                                 (e->is_passkey() ? L"\n\nThe site keeps knowing this passkey: remove it in the site's account settings too." : L"");
                if (MessageBoxW(f.wnd, q.c_str(), kTitle, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return false;
                bool passkey = e->is_passkey();
                if (sync::Result r = v.remove(e->id); !r.ok()) warn(f.wnd, r.message);
                fill(f);
                refresh_text(f);
                if (passkey) std::thread([] { passkey_provider_refresh(); }).detach();
                return false;
            }
            case ID_CUSER: if (e) copy_text(f.wnd, e->is_passkey() ? e->userName : e->username, false); return false;
            case ID_CPASS:
                if (e && !e->password.empty()) copy_secret(f.wnd, e->password);
                else if (e) MessageBeep(MB_ICONWARNING);
                return false;
            case ID_CCODE: {
                std::wstring c = e ? code_plain(e->totp) : L"";
                if (!c.empty()) copy_secret(f.wnd, c);
                else MessageBeep(MB_ICONWARNING);
                return false;
            }
            case ID_MORE: {
                HMENU m = CreatePopupMenu();
                AppendMenuW(m, MF_STRING, IDM_PW_PASSKEYS, L"Passkeys in Windows...");
                AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(m, MF_STRING, IDM_PW_CHANGE, L"Change the master password...");
                AppendMenuW(m, MF_STRING, IDM_PW_MOVE, L"Move the database...");
                AppendMenuW(m, MF_STRING, IDM_PW_OTHER, L"Open another database...");
                AppendMenuW(m, MF_STRING, IDM_PW_SHOW, L"Show the database file");
                RECT r{};
                GetWindowRect(f.button(ID_MORE), &r);
                UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_BOTTOMALIGN, r.left, r.top, f.wnd, nullptr);
                DestroyMenu(m);
                if (cmd == IDM_PW_PASSKEYS) provider_form(f.wnd);
                if (cmd == IDM_PW_SHOW) {
                    if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(v.path().c_str())) { SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0); ILFree(pidl); }
                }
                if (cmd == IDM_PW_CHANGE) {
                    crypto::Key key{};
                    if (master_form(f.wnd, Ask::Change, v.path(), L"", key) == IDOK) {
                        sync::Result res;
                        run_busy(f, [&] { res = v.change_key(key); });
                        if (!res.ok()) warn(f.wnd, res.message);
                        else MessageBoxW(f.wnd, L"The master password is changed. KeePass apps on your other devices ask for the new one.",
                                         kTitle, MB_OK | MB_ICONINFORMATION);
                        refresh_text(f);
                    }
                }
                if (cmd == IDM_PW_MOVE) {
                    std::wstring to = where_form(f.wnd, v.path(), Where::Move);
                    if (!to.empty() && lower(to) != lower(v.path())) {
                        SHCreateDirectoryExW(nullptr, folder_of(to).c_str(), nullptr);
                        if (sync::Result res = v.move_to(to); !res.ok()) warn(f.wnd, res.message);
                        else pw::set_vault_file_setting(to);
                        fill(f);
                        refresh_text(f);
                    }
                }
                if (cmd == IDM_PW_OTHER) {
                    std::wstring was = v.path();
                    std::wstring to = where_form(f.wnd, L"", Where::Other);
                    if (!to.empty() && lower(to) != lower(was)) {
                        pw::set_vault_file_setting(to);
                        v.close();
                        if (!open_vault(f.wnd, v, *ks)) {
                            // (back to the one that was open)
                            pw::set_vault_file_setting(was);
                            if (!v.open(was, *ks).ok()) return true;
                        }
                        fill(f);
                        refresh_text(f);
                        std::thread([] { passkey_provider_refresh(); }).detach();
                    }
                }
                return false;
            }
        }
        return true;
    };
    run_form(owner, f);
    v.close();
}
