#include "pw_passkey.h"
#include "form.h"
#include "proc.h"
#include "pw_vault.h"
#include "resource.h"
#include "shell_utils.h"
#include "version.h"
#include "webauthn_plugin.h"
#include <appmodel.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <type_traits>

namespace {

using pw::Bytes;

// c5400cad-b251-497c-adac-40f1f7e5ceaf: the COM class Windows starts for Explorer Plus' passkeys
constexpr CLSID kClsid = { 0xc5400cad, 0xb251, 0x497c, { 0xad, 0xac, 0x40, 0xf1, 0xf7, 0xe5, 0xce, 0xaf } };
const wchar_t kClsidText[] = L"c5400cad-b251-497c-adac-40f1f7e5ceaf";
// the sparse package; Publisher must be the exe manifest's <msix publisher> (res/app.manifest.in)
// and, signed, the certificate's subject: both come from CMake's EXPLORERPLUS_PACKAGE_PUBLISHER
const wchar_t kPackageName[] = L"RadimZatecka.ExplorerPlus.Passkeys";
const wchar_t kPublisher[] = EP_PACKAGE_PUBLISHER;
const wchar_t kAuthenticatorName[] = L"Explorer Plus";

std::wstring w16(const std::string& s) { return sync::from_utf8(s); }
std::string u8(const std::wstring& w) { return sync::to_utf8(w); }

std::wstring exe_path() {
    WCHAR b[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, b, ARRAYSIZE(b));
    return b;
}
std::wstring exe_dir() {
    std::wstring e = exe_path();
    return e.substr(0, e.find_last_of(L'\\'));
}

std::wstring package_dir() {
    PWSTR p = nullptr;
    std::wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p) d = std::wstring(p) + L"\\ExplorerPlus\\Passkeys";
    CoTaskMemFree(p);
    return d;
}

std::wstring family_name() {
    PACKAGE_ID id{};
    id.name = const_cast<PWSTR>(kPackageName);
    id.publisher = const_cast<PWSTR>(kPublisher);
    WCHAR fam[128]{};                       // (PACKAGE_FAMILY_NAME_MAX_LENGTH: 64)
    UINT32 n = ARRAYSIZE(fam);
    if (PackageFamilyNameFromId(&id, &n, fam) != ERROR_SUCCESS) return {};
    return fam;
}

std::wstring installed_full_name() {
    std::wstring fam = family_name();
    UINT32 count = 0, len = 0;
    if (fam.empty() || GetPackagesByPackageFamily(fam.c_str(), &count, nullptr, &len, nullptr) != ERROR_INSUFFICIENT_BUFFER || !count) return {};
    std::vector<PWSTR> names(count);
    std::wstring buf(len, L'\0');
    if (GetPackagesByPackageFamily(fam.c_str(), &count, names.data(), &len, buf.data()) != ERROR_SUCCESS || !count) return {};
    return names[0];
}

bool dev_mode() {
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AppModelUnlock", L"AllowDevelopmentWithoutDevLicense",
                        RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS && v == 1;
}

std::wstring windows_build() {
    const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    WCHAR b[32]{};
    DWORD n = sizeof b, ubr = 0, un = sizeof ubr;
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, b, &n);
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &un);
    return std::wstring(b) + L"." + std::to_wstring(ubr);
}

// ------------------------------------------------------------------ the package's files
std::wstring xml_escape(const std::wstring& s) {
    std::wstring o;
    for (wchar_t c : s) {
        if (c == L'&') o += L"&amp;";
        else if (c == L'<') o += L"&lt;";
        else if (c == L'>') o += L"&gt;";
        else if (c == L'"') o += L"&quot;";
        else o += c;
    }
    return o;
}

// the exe's version (a newer release's package replaces the older one)
std::wstring package_version() {
    return std::to_wstring(EP_VERSION_MAJOR) + L"." + std::to_wstring(EP_VERSION_MINOR) + L"." + std::to_wstring(EP_VERSION_PATCH) + L"." +
           std::to_wstring(EP_VERSION_BUILD);
}

std::string manifest_text() {
    std::wstring exe = exe_path().substr(exe_dir().size() + 1);
    std::wstring m = LR"(<?xml version="1.0" encoding="utf-8"?>
<Package
  xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
  xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
  xmlns:uap10="http://schemas.microsoft.com/appx/manifest/uap/windows10/10"
  xmlns:desktop6="http://schemas.microsoft.com/appx/manifest/desktop/windows10/6"
  xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities"
  xmlns:com="http://schemas.microsoft.com/appx/manifest/com/windows10"
  IgnorableNamespaces="uap uap10 desktop6 rescap com">
  <Identity Name=")" + std::wstring(kPackageName) + LR"(" Publisher=")" + xml_escape(kPublisher) + LR"(" Version=")" + package_version() + LR"(" ProcessorArchitecture="x64" />
  <Properties>
    <DisplayName>Explorer Plus passkeys</DisplayName>
    <PublisherDisplayName>Explorer Plus</PublisherDisplayName>
    <Logo>logo50.png</Logo>
    <uap10:AllowExternalContent>true</uap10:AllowExternalContent>
    <desktop6:FileSystemWriteVirtualization>disabled</desktop6:FileSystemWriteVirtualization>
    <desktop6:RegistryWriteVirtualization>disabled</desktop6:RegistryWriteVirtualization>
  </Properties>
  <Resources>
    <Resource Language="en-us" />
  </Resources>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.26100.0" MaxVersionTested="10.0.26200.0" />
  </Dependencies>
  <Capabilities>
    <rescap:Capability Name="runFullTrust" />
    <rescap:Capability Name="unvirtualizedResources" />
  </Capabilities>
  <Applications>
    <Application Id="App" Executable=")" + xml_escape(exe) + LR"(" uap10:TrustLevel="mediumIL" uap10:RuntimeBehavior="win32App">
      <uap:VisualElements AppListEntry="none" DisplayName="Explorer Plus passkeys" Description="Passkeys kept by Explorer Plus"
        BackgroundColor="transparent" Square150x150Logo="logo150.png" Square44x44Logo="logo44.png" />
      <Extensions>
        <com:Extension Category="windows.comServer">
          <com:ComServer>
            <com:ExeServer Executable=")" + xml_escape(exe) + LR"(" Arguments="--passkey-server" DisplayName="Explorer Plus">
              <com:Class Id=")" + kClsidText + LR"(" DisplayName="Explorer Plus passkeys" />
            </com:ExeServer>
          </com:ComServer>
        </com:Extension>
      </Extensions>
    </Application>
  </Applications>
</Package>
)";
    return u8(m);
}

bool write_bytes(const std::wstring& path, const void* data, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, data, (DWORD)n, &w, nullptr) && w == n;
    CloseHandle(h);
    return ok;
}

// the app's icon as a PNG of `size` pixels (the package's logos)
bool write_logo(const std::wstring& path, int size) {
    HICON icon = nullptr;
    if (FAILED(LoadIconWithScaleDown(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), size, size, &icon)) || !icon) return false;
    bool ok = false;
    IWICImagingFactory* f = nullptr;
    IWICBitmap* bmp = nullptr;
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateBitmapFromHICON(icon, &bmp)) && SUCCEEDED(f->CreateStream(&st)) &&
        SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) && SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
        SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->WriteSource(bmp, nullptr)) && SUCCEEDED(frame->Commit()) &&
        SUCCEEDED(enc->Commit()))
        ok = true;
    for (IUnknown* u : std::initializer_list<IUnknown*>{ frame, enc, st, bmp, f }) if (u) u->Release();
    DestroyIcon(icon);
    return ok;
}

// the package's files: its manifest for this exe, and the logos
bool write_package(const std::wstring& dir) {
    std::string m = manifest_text();
    return write_bytes(dir + L"\\AppxManifest.xml", m.data(), m.size()) && write_logo(dir + L"\\logo44.png", 44) &&
           write_logo(dir + L"\\logo50.png", 50) && write_logo(dir + L"\\logo150.png", 150);
}

// the logo Windows shows beside the provider's name: a key, base64 of the SVG
std::wstring logo_svg_base64(bool dark) {
    std::string svg = std::string("<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 32 32\" width=\"32\" height=\"32\">"
                                  "<circle cx=\"11\" cy=\"16\" r=\"7\" fill=\"none\" stroke-width=\"3\" stroke=\"") +
                      (dark ? "#9fd0ff" : "#0f6cbd") +
                      "\"/><path d=\"M18 16h12v4M25 16v3\" fill=\"none\" stroke-width=\"3\" stroke-linecap=\"round\" stroke=\"" +
                      (dark ? "#9fd0ff" : "#0f6cbd") + "\"/></svg>";
    return w16(crypto::base64(svg.data(), svg.size()));
}

std::wstring ps_quote(const std::wstring& s) {
    std::wstring o = L"'";
    for (wchar_t c : s) { if (c == L'\'') o += L'\''; o += c; }
    return o + L"'";
}

std::wstring first_line(const std::string& s) {
    std::string t = s;
    // PowerShell's error record: the message is its first lines, up to the "At line:" part
    size_t at = t.find("\nAt line:");
    if (at == std::string::npos) at = t.find("\r\nAt ");
    if (at != std::string::npos) t.resize(at);
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
    return w16(t);
}

bool powershell(const std::wstring& command, std::wstring& error) {
    WCHAR sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring ps = std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    proc::Options o;
    o.timeoutMs = 180000;
    proc::Result r = proc::run(ps, { L"-NoProfile", L"-NonInteractive", L"-ExecutionPolicy", L"Bypass", L"-Command", command }, o);
    if (r.ok() && r.err.empty()) return true;
    error = !r.started ? L"PowerShell couldn't be started." : r.timedOut ? L"PowerShell took too long." : first_line(r.err.empty() ? r.out : r.err);
    if (error.empty()) error = L"PowerShell ended with code " + std::to_wstring(r.exitCode) + L".";
    return false;
}

// runs this exe with the package's identity (`verb`), waits for it; its error text comes
// back through a file in the package folder
bool run_with_identity(const std::wstring& verb, std::wstring& error) {
    std::wstring aumid = family_name() + L"!App";
    std::wstring result = package_dir() + L"\\result.txt";
    DeleteFileW(result.c_str());
    IApplicationActivationManager* am = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&am));
    DWORD pid = 0;
    if (SUCCEEDED(hr)) hr = am->ActivateApplication(aumid.c_str(), verb.c_str(), AO_NOERRORUI | AO_NOSPLASHSCREEN, &pid);
    if (am) am->Release();
    if (FAILED(hr) || !pid) {
        error = L"Windows didn't start Explorer Plus with the package (0x" + [&] { wchar_t b[16]; swprintf(b, 16, L"%08lX", (unsigned long)hr); return std::wstring(b); }() + L").";
        return false;
    }
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD code = 1;
    if (p) {
        WaitForSingleObject(p, 60000);
        GetExitCodeProcess(p, &code);
        CloseHandle(p);
    }
    if (code == 0) return true;
    std::vector<uint8_t> b;
    HANDLE h = CreateFileW(result.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char buf[2048];
        DWORD got = 0;
        if (ReadFile(h, buf, sizeof buf, &got, nullptr)) error = w16(std::string(buf, got));
        CloseHandle(h);
    }
    if (error.empty()) error = L"It didn't work (code " + std::to_wstring(code) + L").";
    return false;
}

std::wstring hr_text(HRESULT hr) {
    wchar_t b[16];
    swprintf(b, 16, L"0x%08lX", (unsigned long)hr);
    WCHAR* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, (DWORD)hr, 0, (LPWSTR)&msg, 0, nullptr);
    std::wstring s = msg ? msg : L"";
    if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L'.')) s.pop_back();
    return s.empty() ? std::wstring(b) : s + L" (" + b + L")";
}

// ------------------------------------------------------------------ the vault
struct UserVault {
    std::unique_ptr<synckeys::KeyStore> ks = synckeys::credential_key_store();
    pw::Vault v;
    sync::Result open() {
        std::wstring file = pw::vault_file_setting();
        if (file.empty())
            return sync::Result::fail(sync::Status::NotFound, L"Explorer Plus keeps no passwords yet: open \"...\" > Passwords in Explorer Plus first.");
        sync::Result r = v.open(file, *ks);
        if (r.st == sync::Status::Locked)
            return sync::Result::fail(sync::Status::Locked, L"The passwords are locked: open \"...\" > Passwords in Explorer Plus and type the master password, then try again.");
        return r;
    }
};

std::vector<const pw::Entry*> passkeys_for(const pw::Vault& v, const std::wstring& rpId) {
    std::vector<const pw::Entry*> out;
    for (auto& e : v.entries()) if (e.is_passkey() && _wcsicmp(e.rpId.c_str(), rpId.c_str()) == 0 && !e.key.empty()) out.push_back(&e);
    return out;
}

void add_to_windows(const std::vector<const pw::Entry*>& list) {
    const wa::Api& a = wa::load();
    if (!a.ok || list.empty()) return;
    std::vector<wa::PLUGIN_CREDENTIAL_DETAILS> d;
    for (auto* e : list) {
        wa::PLUGIN_CREDENTIAL_DETAILS x{};
        x.cbCredentialId = (DWORD)e->credId.size();
        x.pbCredentialId = e->credId.data();
        x.pwszRpId = e->rpId.c_str();
        x.pwszRpName = e->rpName.empty() ? e->rpId.c_str() : e->rpName.c_str();
        x.cbUserId = (DWORD)e->userHandle.size();
        x.pbUserId = e->userHandle.data();
        x.pwszUserName = e->userName.c_str();
        x.pwszUserDisplayName = e->userDisplayName.empty() ? e->userName.c_str() : e->userDisplayName.c_str();
        d.push_back(x);
    }
    a.AddCredentials(&kClsid, (DWORD)d.size(), d.data());
}

void sync_windows_list() {
    const wa::Api& a = wa::load();
    if (!a.ok) return;
    UserVault uv;
    if (!uv.open().ok()) return;
    a.RemoveAllCredentials(&kClsid);
    std::vector<const pw::Entry*> all;
    for (auto& e : uv.v.entries()) if (e.is_passkey() && !e.key.empty()) all.push_back(&e);
    add_to_windows(all);
}

// ------------------------------------------------------------------ the COM server
std::atomic<long> s_objects{ 0 };
std::atomic<bool> s_cancel{ false };
HWND s_chooser = nullptr;                   // the "which passkey" form, while it's open
ULONGLONG s_lastUse = 0;

// the request is Windows' own: signed with the key it gave at registration
bool request_signed(const BYTE* data, DWORD n, const BYTE* sig, DWORD cbSig) {
    const wa::Api& a = wa::load();
    DWORD cb = 0;
    PBYTE pb = nullptr;
    if (!sig || !cbSig || FAILED(a.GetOperationSigningPublicKey(&kClsid, &cb, &pb)) || !pb || cb < sizeof(BCRYPT_KEY_BLOB)) return false;
    bool ok = false;
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    if (NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS &&
        NCryptImportKey(prov, 0, BCRYPT_PUBLIC_KEY_BLOB, nullptr, &key, pb, cb, 0) == ERROR_SUCCESS) {
        crypto::Hash32 h = crypto::sha256(data, n);
        bool rsa = ((const BCRYPT_KEY_BLOB*)pb)->Magic == BCRYPT_RSAPUBLIC_MAGIC;
        BCRYPT_PSS_PADDING_INFO pss{ BCRYPT_SHA256_ALGORITHM, 32 };
        ok = NCryptVerifySignature(key, rsa ? &pss : nullptr, h.data(), 32, const_cast<BYTE*>(sig), cbSig, rsa ? BCRYPT_PAD_PSS : 0) == ERROR_SUCCESS;
    }
    if (key) NCryptFreeObject(key);
    if (prov) NCryptFreeObject(prov);
    a.FreePublicKeyResponse(pb);
    return ok;
}

// Windows Hello (or the PIN) for this operation
HRESULT verify_user(HWND hwnd, const GUID& transaction, const std::wstring& user, const std::wstring& hint) {
    const wa::Api& a = wa::load();
    wa::PLUGIN_USER_VERIFICATION_REQUEST r{ hwnd, &transaction, user.c_str(), hint.c_str() };
    DWORD cb = 0;
    PBYTE pb = nullptr;
    HRESULT hr = a.PerformUserVerification(&r, &cb, &pb);
    if (pb) a.FreeUserVerificationResponse(pb);
    return hr;
}

void tell(HWND owner, const std::wstring& text) {
    MessageBoxW(nullptr, text.c_str(), L"Explorer Plus passkeys", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
    (void)owner;
}

// several passkeys for the site: the user picks one (-1: cancelled)
int choose(const std::vector<const pw::Entry*>& list, const std::wstring& rpId) {
    uiform::Form f;
    f.title = L"Sign in with a passkey";
    f.heading = L"Which passkey for " + rpId + L"?";
    f.columns = { L"User name", L"Name" };
    f.widths = { 550, 450 };
    f.listHeight = 160;
    f.width = 480;
    f.icon = IDI_APP;
    f.appId = nullptr;
    f.buttons = { { IDOK, L"Sign in" }, { IDCANCEL, L"Cancel" } };
    std::vector<std::vector<std::wstring>> rows;
    for (auto* e : list) rows.push_back({ e->userName.empty() ? e->userDisplayName : e->userName, e->title });
    int picked = -1;
    f.onShown = [&](uiform::Form& f) { s_chooser = f.wnd; f.set_rows(rows); };
    f.onActivate = [&](uiform::Form& f) { uiform::press(f, IDOK); };
    f.onButton = [&](uiform::Form& f, int id) {
        if (id == IDOK) {
            picked = f.selected();
            if (picked < 0) return false;
        }
        return true;
    };
    int r = uiform::run_form(nullptr, f);
    s_chooser = nullptr;
    return r == IDOK && !s_cancel ? picked : -1;
}

class Authenticator final : public wa::IPluginAuthenticator {
public:
    Authenticator() { ++s_objects; }
    ~Authenticator() { --s_objects; s_lastUse = GetTickCount64(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == wa::IID_IPluginAuthenticator) {
            *out = static_cast<wa::IPluginAuthenticator*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        long n = --m_ref;
        if (!n) delete this;
        return (ULONG)n;
    }

    HRESULT STDMETHODCALLTYPE MakeCredential(const wa::PLUGIN_OPERATION_REQUEST* rq, wa::PLUGIN_OPERATION_RESPONSE* resp) override {
        if (!rq || !resp) return E_INVALIDARG;
        *resp = {};
        s_cancel = false;
        const wa::Api& a = wa::load();
        if (!request_signed(rq->pbEncodedRequest, rq->cbEncodedRequest, rq->pbRequestSignature, rq->cbRequestSignature)) return E_ACCESSDENIED;
        wa::CTAPCBOR_MAKE_CREDENTIAL_REQUEST* m = nullptr;
        HRESULT hr = a.DecodeMakeCredentialRequest(rq->cbEncodedRequest, rq->pbEncodedRequest, &m);
        if (FAILED(hr) || !m) return FAILED(hr) ? hr : E_FAIL;
        hr = make(rq, m, resp);
        a.FreeDecodedMakeCredentialRequest(m);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetAssertion(const wa::PLUGIN_OPERATION_REQUEST* rq, wa::PLUGIN_OPERATION_RESPONSE* resp) override {
        if (!rq || !resp) return E_INVALIDARG;
        *resp = {};
        s_cancel = false;
        const wa::Api& a = wa::load();
        if (!request_signed(rq->pbEncodedRequest, rq->cbEncodedRequest, rq->pbRequestSignature, rq->cbRequestSignature)) return E_ACCESSDENIED;
        wa::CTAPCBOR_GET_ASSERTION_REQUEST* g = nullptr;
        HRESULT hr = a.DecodeGetAssertionRequest(rq->cbEncodedRequest, rq->pbEncodedRequest, &g);
        if (FAILED(hr) || !g) return FAILED(hr) ? hr : E_FAIL;
        hr = sign_in(rq, g, resp);
        a.FreeDecodedGetAssertionRequest(g);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE CancelOperation(const wa::PLUGIN_CANCEL_OPERATION_REQUEST*) override {
        s_cancel = true;
        if (s_chooser) PostMessageW(s_chooser, WM_CLOSE, 0, 0);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetLockStatus(wa::PLUGIN_LOCK_STATUS* st) override {
        if (!st) return E_POINTER;
        // opens with the key this PC remembers or the sync keys: nothing to unlock then
        std::wstring file = pw::vault_file_setting();
        *st = !file.empty() && pw::has_key_for(file, *synckeys::credential_key_store()) ? wa::PluginUnlocked : wa::PluginLocked;
        return S_OK;
    }

private:
    std::atomic<long> m_ref{ 1 };

    HRESULT make(const wa::PLUGIN_OPERATION_REQUEST* rq, const wa::CTAPCBOR_MAKE_CREDENTIAL_REQUEST* m, wa::PLUGIN_OPERATION_RESPONSE* resp) {
        const wa::Api& a = wa::load();
        bool es256 = false;
        for (DWORD i = 0; i < m->WebAuthNCredentialParameters.cCredentialParameters; ++i)
            es256 |= m->WebAuthNCredentialParameters.pCredentialParameters[i].lAlg == wa::kCoseES256;
        if (!es256) return NTE_NOT_SUPPORTED;
        if (!m->pRpInformation || !m->pRpInformation->pwszId || !m->pUserInformation || m->cbClientDataHash != 32) return E_INVALIDARG;
        std::wstring rpId = m->pRpInformation->pwszId;
        UserVault uv;
        if (sync::Result r = uv.open(); !r.ok()) { tell(rq->hWnd, r.message); return HRESULT_FROM_WIN32(ERROR_CANCELLED); }
        // a passkey of this account is here already (the site lists the ones it knows)
        for (DWORD i = 0; i < m->CredentialList.cCredentials; ++i) {
            const wa::CREDENTIAL_EX* c = m->CredentialList.ppCredentials[i];
            if (!c) continue;
            for (auto* e : passkeys_for(uv.v, rpId))
                if (e->credId.size() == c->cbId && memcmp(e->credId.data(), c->pbId, c->cbId) == 0) return NTE_EXISTS;
        }
        const wa::USER_ENTITY_INFORMATION* u = m->pUserInformation;
        std::wstring user = u->pwszName ? u->pwszName : L"", display = u->pwszDisplayName ? u->pwszDisplayName : L"";
        HRESULT hr = verify_user(rq->hWnd, rq->transactionId, user, L"Save a passkey for " + rpId + L" in Explorer Plus");
        if (FAILED(hr)) return hr;
        if (s_cancel) return HRESULT_FROM_WIN32(ERROR_CANCELLED);

        pw::P256 key;
        uint8_t x[32], y[32];
        if (!key.generate() || !key.public_xy(x, y)) return NTE_FAIL;
        pw::Entry e;
        e.rpName = m->pRpInformation->pwszName ? m->pRpInformation->pwszName : L"";
        e.title = (e.rpName.empty() ? rpId : e.rpName) + L" (Passkey)";     // as KeePassXC names them
        e.username = user;
        e.rpId = rpId;
        e.userName = user;
        e.userDisplayName = display;
        e.userHandle.assign(u->pbId, u->pbId + u->cbId);
        e.credId.resize(16);
        crypto::random(e.credId.data(), e.credId.size());
        e.key = key.priv;
        e.urls = L"https://" + rpId;
        if (sync::Result r = uv.v.save(e); !r.ok()) { key.wipe(); tell(rq->hWnd, r.message); return NTE_FAIL; }

        Bytes cose = pw::cose_es256(x, y);
        Bytes auth = pw::authenticator_data(u8(rpId), pw::kFlagUP | pw::kFlagUV | pw::kFlagBE | pw::kFlagBS | pw::kFlagAT, 0, pw::kAaguid,
                                            &e.credId, &cose);
        wa::CREDENTIAL_ATTESTATION att{};
        att.dwVersion = wa::kAttestationVersion;
        att.pwszFormatType = L"none";
        att.cbAuthenticatorData = (DWORD)auth.size();
        att.pbAuthenticatorData = auth.data();
        att.cbCredentialId = (DWORD)e.credId.size();
        att.pbCredentialId = e.credId.data();
        att.dwUsedTransport = wa::kCtapTransportInternal;
        att.bResidentKey = TRUE;
        att.dwTransports = wa::kCtapTransportInternal;
        DWORD cb = 0;
        BYTE* pb = nullptr;
        hr = a.EncodeMakeCredentialResponse(&att, &cb, &pb);
        key.wipe();
        if (FAILED(hr)) return hr;
        resp->cbEncodedResponse = cb;
        resp->pbEncodedResponse = pb;          // (CoTaskMemAlloc'ed by webauthn.dll; COM frees it)
        add_to_windows({ uv.v.find(e.id) });
        return S_OK;
    }

    HRESULT sign_in(const wa::PLUGIN_OPERATION_REQUEST* rq, const wa::CTAPCBOR_GET_ASSERTION_REQUEST* g, wa::PLUGIN_OPERATION_RESPONSE* resp) {
        const wa::Api& a = wa::load();
        if (!g->pwszRpId || g->cbClientDataHash != 32) return E_INVALIDARG;
        std::wstring rpId = g->pwszRpId;
        UserVault uv;
        if (sync::Result r = uv.open(); !r.ok()) { tell(rq->hWnd, r.message); return HRESULT_FROM_WIN32(ERROR_CANCELLED); }
        std::vector<const pw::Entry*> list;
        for (auto* e : passkeys_for(uv.v, rpId)) {
            bool allowed = g->CredentialList.cCredentials == 0;
            for (DWORD i = 0; i < g->CredentialList.cCredentials && !allowed; ++i) {
                const wa::CREDENTIAL_EX* c = g->CredentialList.ppCredentials[i];
                allowed = c && e->credId.size() == c->cbId && memcmp(e->credId.data(), c->pbId, c->cbId) == 0;
            }
            if (allowed) list.push_back(e);
        }
        if (list.empty()) return NTE_NOT_FOUND;
        int pick = list.size() == 1 ? 0 : choose(list, rpId);
        if (pick < 0) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        const pw::Entry& e = *list[(size_t)pick];
        HRESULT hr = verify_user(rq->hWnd, rq->transactionId, e.userName, L"Sign in to " + rpId + L" with Explorer Plus");
        if (FAILED(hr)) return hr;
        if (s_cancel) return HRESULT_FROM_WIN32(ERROR_CANCELLED);

        Bytes auth = pw::authenticator_data(u8(rpId), pw::kFlagUP | pw::kFlagUV | pw::kFlagBE | pw::kFlagBS, 0);
        Bytes signedData = auth;
        signedData.insert(signedData.end(), g->pbClientDataHash, g->pbClientDataHash + 32);
        pw::P256 key;
        key.priv = e.key;
        Bytes sig;
        bool ok = key.sign(signedData.data(), signedData.size(), sig);
        key.wipe();
        if (!ok) return NTE_FAIL;

        Bytes credId = e.credId, userId = e.userHandle;
        wa::USER_ENTITY_INFORMATION user{};
        user.dwVersion = 1;
        user.cbId = (DWORD)userId.size();
        user.pbId = userId.data();
        user.pwszName = e.userName.c_str();
        user.pwszDisplayName = e.userDisplayName.empty() ? e.userName.c_str() : e.userDisplayName.c_str();
        wa::CTAPCBOR_GET_ASSERTION_RESPONSE r{};
        r.WebAuthNAssertion.dwVersion = wa::kAssertionVersion;
        r.WebAuthNAssertion.cbAuthenticatorData = (DWORD)auth.size();
        r.WebAuthNAssertion.pbAuthenticatorData = auth.data();
        r.WebAuthNAssertion.cbSignature = (DWORD)sig.size();
        r.WebAuthNAssertion.pbSignature = sig.data();
        r.WebAuthNAssertion.Credential = { 1, (DWORD)credId.size(), credId.data(), L"public-key" };
        r.WebAuthNAssertion.cbUserId = (DWORD)userId.size();
        r.WebAuthNAssertion.pbUserId = userId.data();
        r.WebAuthNAssertion.dwUsedTransport = wa::kCtapTransportInternal;
        r.pUserInformation = &user;
        r.dwNumberOfCredentials = 1;
        r.lUserSelected = list.size() > 1;
        DWORD cb = 0;
        BYTE* pb = nullptr;
        hr = a.EncodeGetAssertionResponse(&r, &cb, &pb);
        if (FAILED(hr)) return hr;
        resp->cbEncodedResponse = cb;
        resp->pbEncodedResponse = pb;
        return S_OK;
    }
};

class Factory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IClassFactory) { *out = static_cast<IClassFactory*>(this); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** out) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* a = new (std::nothrow) Authenticator();
        if (!a) return E_OUTOFMEMORY;
        HRESULT hr = a->QueryInterface(iid, out);
        a->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) ++s_objects; else --s_objects;
        return S_OK;
    }
};

} // namespace

// ------------------------------------------------------------------ webauthn.dll
namespace wa {
const Api& load() {
    static Api a;
    static std::once_flag once;
    std::call_once(once, [] {
        HMODULE m = LoadLibraryExW(L"webauthn.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return;
        bool ok = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(m, name)));
            ok &= fn != nullptr;
        };
        get(a.GetAuthenticatorState, "WebAuthNPluginGetAuthenticatorState");
        get(a.AddAuthenticator, "WebAuthNPluginAddAuthenticator");
        get(a.FreeAddAuthenticatorResponse, "WebAuthNPluginFreeAddAuthenticatorResponse");
        get(a.RemoveAuthenticator, "WebAuthNPluginRemoveAuthenticator");
        get(a.AddCredentials, "WebAuthNPluginAuthenticatorAddCredentials");
        get(a.RemoveAllCredentials, "WebAuthNPluginAuthenticatorRemoveAllCredentials");
        get(a.PerformUserVerification, "WebAuthNPluginPerformUserVerification");
        get(a.FreeUserVerificationResponse, "WebAuthNPluginFreeUserVerificationResponse");
        get(a.GetOperationSigningPublicKey, "WebAuthNPluginGetOperationSigningPublicKey");
        get(a.FreePublicKeyResponse, "WebAuthNPluginFreePublicKeyResponse");
        get(a.EncodeMakeCredentialResponse, "WebAuthNEncodeMakeCredentialResponse");
        get(a.DecodeMakeCredentialRequest, "WebAuthNDecodeMakeCredentialRequest");
        get(a.FreeDecodedMakeCredentialRequest, "WebAuthNFreeDecodedMakeCredentialRequest");
        get(a.DecodeGetAssertionRequest, "WebAuthNDecodeGetAssertionRequest");
        get(a.FreeDecodedGetAssertionRequest, "WebAuthNFreeDecodedGetAssertionRequest");
        get(a.EncodeGetAssertionResponse, "WebAuthNEncodeGetAssertionResponse");
        a.ok = ok;
    });
    return a;
}
} // namespace wa

// ------------------------------------------------------------------ the provider
PasskeyProviderStatus passkey_provider_status() {
    PasskeyProviderStatus s;
    s.api = wa::load().ok;
    s.devMode = dev_mode();
    s.signedPackage = GetFileAttributesW((exe_dir() + L"\\" + kSignedPackage).c_str()) != INVALID_FILE_ATTRIBUTES;
    s.registered = !installed_full_name().empty();
    s.windows = windows_build();
    if (s.api && s.registered) {
        wa::AUTHENTICATOR_STATE st{};
        if (SUCCEEDED(wa::load().GetAuthenticatorState(&kClsid, &st))) s.enabled = st == wa::AuthenticatorState_Enabled ? 1 : 0;
    }
    return s;
}

bool passkey_provider_register(std::wstring& error) {
    ComInit ci;
    if (!wa::load().ok) {
        error = L"This Windows can't take passkey providers: that needs Windows 11 24H2 or 25H2 with the November 2025 update "
                L"or later (this is build " + windows_build() + L").";
        return false;
    }
    // a release's signed package beside the exe: installs without Developer Mode
    std::wstring msix = exe_dir() + L"\\" + kSignedPackage;
    bool installed = false;
    if (GetFileAttributesW(msix.c_str()) != INVALID_FILE_ATTRIBUTES) {
        installed = powershell(L"Add-AppxPackage -Path " + ps_quote(msix) + L" -ExternalLocation " + ps_quote(exe_dir()) +
                               L" -ForceApplicationShutdown -ForceUpdateFromAnyVersion", error);
        if (!installed && !dev_mode()) {
            error = L"Windows didn't install the signed package (" + std::wstring(kSignedPackage) + L"): " + error;
            return false;
        }
    }
    if (!installed) {
        // the same files unsigned, registered from %LOCALAPPDATA% (again when it's there: the exe may have moved since)
        std::wstring dir = package_dir();
        if (dir.empty() || (SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr) != ERROR_SUCCESS && GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES)) {
            error = L"The package's folder couldn't be made (" + dir + L").";
            return false;
        }
        if (!write_package(dir)) {
            error = L"The package's files couldn't be written in " + dir + L".";
            return false;
        }
        error.clear();
        if (!powershell(L"Add-AppxPackage -Register " + ps_quote(dir + L"\\AppxManifest.xml") + L" -ExternalLocation " + ps_quote(exe_dir()) +
                        L" -ForceApplicationShutdown -ForceUpdateFromAnyVersion", error)) {
            if (!dev_mode()) error += L"\n\nAn unsigned package needs Developer Mode: Settings > System > For developers.";
            return false;
        }
    }
    return run_with_identity(L"--passkey-register", error);
}

bool passkey_provider_unregister(std::wstring& error) {
    ComInit ci;
    std::wstring full = installed_full_name();
    if (full.empty()) return true;
    std::wstring ignored;
    run_with_identity(L"--passkey-unregister", ignored);     // (Windows forgets the provider; the package goes anyway)
    return powershell(L"Remove-AppxPackage -Package " + ps_quote(full), error);
}

void passkey_provider_refresh() {
    if (!wa::load().ok || installed_full_name().empty()) return;
    ComInit ci;
    std::wstring ignored;
    run_with_identity(L"--passkey-sync", ignored);
}

void passkey_open_settings() { ShellExecuteW(nullptr, nullptr, L"ms-settings:savedpasskeys", nullptr, nullptr, SW_SHOWNORMAL); }

int passkey_package_main(const std::wstring& folder) {
    if (folder.empty()) return 2;
    if (SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr) != ERROR_SUCCESS && GetFileAttributesW(folder.c_str()) == INVALID_FILE_ATTRIBUTES)
        return 1;
    return write_package(folder) ? 0 : 1;
}

int passkey_helper_main(const std::wstring& verb) {
    const wa::Api& a = wa::load();
    std::wstring result = package_dir() + L"\\result.txt";
    auto fail = [&](const std::wstring& text) {
        std::string s = u8(text);
        write_bytes(result, s.data(), s.size());
        return 1;
    };
    if (!a.ok) return fail(L"This Windows hasn't got the passkey plugin API.");
    UINT32 n = 0;
    if (GetCurrentPackageFullName(&n, nullptr) == APPMODEL_ERROR_NO_PACKAGE)
        return fail(L"Explorer Plus didn't get the package's identity: is the package registered for this exe's folder?");
    if (verb == L"--passkey-unregister") {
        HRESULT hr = a.RemoveAuthenticator(&kClsid);
        return SUCCEEDED(hr) ? 0 : fail(L"Windows didn't remove the provider: " + hr_text(hr));
    }
    if (verb == L"--passkey-sync") {
        sync_windows_list();
        return 0;
    }
    // --passkey-register
    Bytes info = pw::authenticator_info(pw::kAaguid);
    std::wstring light = logo_svg_base64(false), dark = logo_svg_base64(true);
    wa::PLUGIN_ADD_AUTHENTICATOR_OPTIONS o{};
    o.pwszAuthenticatorName = kAuthenticatorName;
    o.rclsid = &kClsid;
    o.pwszPluginRpId = nullptr;
    o.pwszLightThemeLogoSvg = light.c_str();
    o.pwszDarkThemeLogoSvg = dark.c_str();
    o.cbAuthenticatorInfo = (DWORD)info.size();
    o.pbAuthenticatorInfo = info.data();
    wa::PLUGIN_ADD_AUTHENTICATOR_RESPONSE* r = nullptr;
    HRESULT hr = a.AddAuthenticator(&o, &r);
    if (hr == E_INVALIDARG) {
        // (some builds want the provider's own RP ID, used for nested WebAuthn calls only)
        o.pwszPluginRpId = L"explorer-plus.local";
        hr = a.AddAuthenticator(&o, &r);
    }
    if (r) a.FreeAddAuthenticatorResponse(r);
    if (FAILED(hr) && hr != NTE_EXISTS && hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        return fail(L"Windows didn't take Explorer Plus as a passkey provider: " + hr_text(hr));
    sync_windows_list();
    return 0;
}

int passkey_server_main() {
    if (!wa::load().ok) return 1;
    static Factory factory;
    DWORD cookie = 0;
    if (FAILED(CoRegisterClassObject(kClsid, &factory, CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie))) return 1;
    // ends a while after the last request (Windows starts it again for the next)
    s_lastUse = GetTickCount64();
    SetTimer(nullptr, 0, 5000, [](HWND, UINT, UINT_PTR, DWORD) {
        if (s_objects <= 0 && !s_chooser && GetTickCount64() - s_lastUse > 60000) PostQuitMessage(0);
    });
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoRevokeClassObject(cookie);
    return 0;
}
