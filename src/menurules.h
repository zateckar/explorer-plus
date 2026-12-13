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

// One entry of a menu as the checklist shows it (divider: a dividing line above it).
struct MenuChoice {
    std::wstring key, text;
    bool shown = true;
    bool divider = false;
};
// the rules after the checklist of one menu: those about its entries as ticked (a hidden one
// gets its key), all others kept as they were
std::vector<std::wstring> menu_rules_update(const std::vector<std::wstring>& rules, const std::vector<MenuChoice>& choices);

// [contextmenu]'s hideN lines: read; written in place of the old ones (the promote lines and
// comments kept)
std::vector<std::wstring> menu_rules_read(const IniDoc& d);
void menu_rules_write(IniDoc& d, const std::vector<std::wstring>& rules);

// The user's order of the compact menu: [contextmenu] rowN=<verb or text> lines for the icon
// row, orderN= lines for the entries, an orderN=- line for a dividing line. A line belongs to
// the entry below it. Entries are matched as the hide rules match them.
struct MenuSlot {
    std::wstring key;
    bool divider = false;               // a dividing line above it
    bool operator==(const MenuSlot&) const = default;
};
struct MenuLayout {
    std::vector<MenuSlot> row, entries;
    bool empty() const { return row.empty() && entries.empty(); }
};

// Where `layout` puts a menu's `items` (key, text, divider as built): their indices in the new
// order, each with its line. An item the layout knows goes to its place, with the layout's
// line; one it doesn't know (an entry of another file type) follows the item it followed as
// built and keeps its own line. An empty layout keeps the menu as built.
struct MenuPlaced {
    size_t index;
    bool divider;
};
std::vector<MenuPlaced> menu_layout_apply(const std::vector<MenuSlot>& layout, const std::vector<MenuChoice>& items);

// The layout after one menu's checklist was ordered (`shown`: its entries as they stand now):
// the slots of entries this menu doesn't have stay, after the slot they followed.
std::vector<MenuSlot> menu_layout_update(const std::vector<MenuSlot>& old, const std::vector<MenuSlot>& shown);

// [contextmenu]'s row / order lines: read; written in place of the old ones
MenuLayout menu_layout_read(const IniDoc& d);
void menu_layout_write(IniDoc& d, const MenuLayout& layout);
