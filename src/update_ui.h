#pragma once
#include <windows.h>

// New versions in the main window (update.h does the work). Once a day a release build asks
// GitHub for the newest release; a newer one shows as a button in the navigation row and in
// the "..." menu. Nothing is downloaded before the user presses "Update and restart".

void update_start(HWND main);           // WM_CREATE, before the navigation row: what the last check found; the timer
void update_on_timer(HWND main);        // TIMER_UPDATE
bool update_available();                // a newer version is known (UI thread)
const wchar_t* update_menu_text();      // "Chec&k for updates..." / "Update Explorer Plus..."
void update_dialog(HWND owner);         // looks for a new version, then offers it
// the main window has closed and saved its tabs: the new exe, when an update asked for it
void update_restart(bool ownedTabs);
