#pragma once
#include <windows.h>
#include <string>

// Explorer Plus as a passkey provider of Windows (Windows 11 24H2 / 25H2 with the November
// 2025 update and later): Windows' own passkey dialog ("Save a passkey", "Sign in with a
// passkey") offers Explorer Plus, and the passkeys are kept with the passwords (pw_vault.h),
// so they reach the user's other PCs through the sync like the rest.
//
// Windows takes a provider only from an app with package identity. Explorer Plus is a plain
// exe, so it registers a sparse package ("packaged with external location"): a manifest
// naming the exe where it is, its COM server (--passkey-server) and the exe's own manifest's
// <msix> element. Release builds ship it signed beside the exe (kSignedPackage, made by
// tools/package.ps1 from --passkey-package): that installs on any PC. Without it, the same
// files in %LOCALAPPDATA%\ExplorerPlus\Passkeys are registered unsigned, which takes
// Developer Mode. Then the user turns it on in Settings > Accounts > Passkeys > Advanced options.
//
// The COM server (IPluginAuthenticator): Windows hands it a CTAP2 request signed with a key
// it gave at registration; the server checks that signature, asks Windows Hello
// (WebAuthNPluginPerformUserVerification), makes or uses the ES256 key and answers.
struct PasskeyProviderStatus {
    bool api = false;                       // this Windows has the plugin API
    bool devMode = false;                   // Developer Mode is on (an unsigned package registers)
    bool signedPackage = false;             // kSignedPackage is beside the exe (no Developer Mode needed)
    bool registered = false;                // the package is registered
    int enabled = -1;                       // in Settings: -1 unknown, 0 off, 1 on
    std::wstring windows;                   // "26100.7171"
};
PasskeyProviderStatus passkey_provider_status();
// both block for seconds (PowerShell's Add-AppxPackage / Remove-AppxPackage): call off the UI thread
bool passkey_provider_register(std::wstring& error);
bool passkey_provider_unregister(std::wstring& error);
// the passkeys Windows lists for autofill, again from the vault (after one was deleted or the
// vault changed); nothing when the package isn't registered
void passkey_provider_refresh();
void passkey_open_settings();               // Settings > Accounts > Passkeys

// command-line verbs (main.cpp)
int passkey_server_main();                  // --passkey-server: COM starts it for Windows' passkey dialog
// --passkey-register / --passkey-unregister / --passkey-sync: run with the package's identity
// (started by passkey_provider_register / _unregister / _refresh); 0 when it worked
int passkey_helper_main(const std::wstring& verb);
// --passkey-package <folder>: the package's files (AppxManifest.xml, logos) there, for
// tools/package.ps1 to pack and sign; 0 when it worked
int passkey_package_main(const std::wstring& folder);

// the signed package release builds ship beside the exe
inline constexpr wchar_t kSignedPackage[] = L"explorer-plus-passkeys.msix";
