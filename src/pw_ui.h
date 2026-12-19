#pragma once
#include <windows.h>

// "..." > Passwords: logins with their one-time codes, and passkeys (pw_vault.h), kept in a
// folder of a sync folder so the user's other PCs have them too. Modal; owner may be null
// (`--passwords`).
void passwords_dialog(HWND owner);
