#pragma once
#include "menurules.h"
#include <windows.h>
#include <vector>

// "Customize this menu...": a checklist of the compact menu's icon-row buttons and entries
// (ticked: shown). OK saves the hide rules (settings' [contextmenu]); true when they changed.
bool menu_customize(HWND owner, const std::vector<MenuChoice>& buttons, const std::vector<MenuChoice>& entries);
