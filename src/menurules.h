#pragma once
#include "ini.h"
#include <string>
#include <vector>

// The compact context menu's hidden entries: settings' [contextmenu] hideN=<verb or text>
// lines. An entry is known by its key (its canonical verb, else its text) and matched by key or
// by its text, ignoring case and '&' marks: the same rule hides it in every menu. Shift+right-click
// (the classic menu) shows everything. Pure text handling, unit-tested (tests/).

// an entry's text as shown: '&' marks dropped ("&&" is one '&'), the accelerator after a tab cut
std::wstring menu_plain_text(const std::wstring& s);

// does one of `rules` hide the entry with this key and text?
bool menu_rule_hides(const std::vector<std::wstring>& rules, const std::wstring& key, const std::wstring& text);

// One entry of a menu as the checklist shows it.
struct MenuChoice {
    std::wstring key, text;
    bool shown = true;
};
// the rules after the checklist of one menu: those about its entries as ticked (a hidden one
// gets its key), all others kept as they were
std::vector<std::wstring> menu_rules_update(const std::vector<std::wstring>& rules, const std::vector<MenuChoice>& choices);

// [contextmenu]'s hideN lines: read; written in place of the old ones (the promote lines and
// comments kept)
std::vector<std::wstring> menu_rules_read(const IniDoc& d);
void menu_rules_write(IniDoc& d, const std::vector<std::wstring>& rules);
