#include "menurules.h"
#include <algorithm>
#include <cwctype>

namespace {

std::wstring folded(const std::wstring& s) {
    std::wstring o = ini_trim(menu_plain_text(s));
    for (auto& c : o) c = (wchar_t)towlower(c);
    return o;
}

bool matches(const std::wstring& rule, const std::wstring& key, const std::wstring& text) {
    std::wstring r = folded(rule);
    if (r.empty()) return false;
    return (!key.empty() && r == folded(key)) || (!text.empty() && r == folded(text));
}

const wchar_t kSection[] = L"contextmenu";
const wchar_t kComment[] = L"; entries the compact menu leaves out (Shift+right-click shows all): verb or text";
const wchar_t kRowComment[] = L"; the compact menu's icon row in your order: verb or text";
const wchar_t kOrderComment[] = L"; the compact menu's entries in your order: verb or text, - for a dividing line";

// "<prefix><number>" (not any key that happens to start with the prefix: "hidden", "hideAll")
bool is_numbered_key(const std::wstring& k, const wchar_t* prefix) {
    size_t n = wcslen(prefix);
    if (k.size() <= n || _wcsnicmp(k.c_str(), prefix, n) != 0) return false;
    return std::all_of(k.begin() + (ptrdiff_t)n, k.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

std::vector<std::wstring> read_numbered(const IniDoc& d, const wchar_t* prefix) {
    std::vector<std::wstring> out;
    if (const IniSection* s = d.find(std::wstring(kSection)))
        for (auto& l : s->lines)
            if (l.entry && is_numbered_key(l.key, prefix) && !ini_trim(l.value).empty()) out.push_back(ini_trim(l.value));
    return out;
}

// the <prefix>N lines written in place of the old ones: where the first one was; else after
// their comment (left by an earlier write); else at the end, after a new comment saying what
// they are. None left: their comment goes too.
void write_numbered(IniDoc& d, const wchar_t* prefix, const wchar_t* comment, const std::vector<std::wstring>& values) {
    IniSection* s = d.find(kSection, true);
    auto& lines = s->lines;
    auto is_comment = [&](const IniLine& l) { return !l.entry && ini_trim(l.raw) == comment; };
    size_t at = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].entry && is_numbered_key(lines[i].key, prefix)) { at = i; break; }
    bool had = at < lines.size();
    lines.erase(std::remove_if(lines.begin(), lines.end(),
                               [&](const IniLine& l) {
                                   return (l.entry && is_numbered_key(l.key, prefix)) || (values.empty() && is_comment(l));
                               }),
                lines.end());
    if (values.empty()) return;                      // (their comment gone with them)
    std::vector<IniLine> add;
    // (had: `at` still holds - nothing before the first such line was removed)
    if (!had) {
        auto c = std::find_if(lines.begin(), lines.end(), is_comment);
        if (c != lines.end()) {
            at = (size_t)(c - lines.begin()) + 1;
        } else {
            at = lines.size();
            IniLine l;
            l.raw = comment;
            add.push_back(l);
        }
    }
    for (size_t i = 0; i < values.size(); ++i) {
        IniLine l;
        l.entry = true;
        l.key = prefix + std::to_wstring(i + 1);
        l.value = values[i];
        add.push_back(std::move(l));
    }
    lines.insert(lines.begin() + (ptrdiff_t)std::min(at, lines.size()), add.begin(), add.end());
}

std::vector<MenuSlot> read_slots(const IniDoc& d, const wchar_t* prefix) {
    std::vector<MenuSlot> out;
    bool line = false;
    for (auto& v : read_numbered(d, prefix)) {
        if (v == L"-") { line = !out.empty(); continue; }      // (one at the top: nothing above it to part)
        out.push_back({ v, line });
        line = false;
    }
    return out;
}

void write_slots(IniDoc& d, const wchar_t* prefix, const wchar_t* comment, const std::vector<MenuSlot>& slots) {
    std::vector<std::wstring> values;
    for (auto& s : slots) {
        if (s.divider && !values.empty() && values.back() != L"-") values.push_back(L"-");
        values.push_back(s.key);
    }
    write_numbered(d, prefix, comment, values);
}

} // namespace

std::wstring menu_plain_text(const std::wstring& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size() && s[i] != L'\t'; ++i)
        if (s[i] != L'&' || (i + 1 < s.size() && s[i + 1] == L'&' && ++i)) out += s[i];
    return out;
}

bool menu_rule_hides(const std::vector<std::wstring>& rules, const std::wstring& key, const std::wstring& text) {
    for (auto& r : rules)
        if (matches(r, key, text)) return true;
    return false;
}

std::vector<std::wstring> menu_rules_update(const std::vector<std::wstring>& rules, const std::vector<MenuChoice>& choices) {
    auto hits_shown = [&](const std::wstring& r) {
        for (auto& c : choices)
            if (c.shown && matches(r, c.key, c.text)) return true;
        return false;
    };
    std::vector<std::wstring> out;
    // (a rule that hides an entry ticked now goes - ticking wins, also over a rule that hid two
    // entries at once; rules about nothing ticked here stay as they are)
    for (auto& r : rules)
        if (!hits_shown(r)) out.push_back(r);
    // a newly hidden entry: known by its key; by its text when an entry that stays shares the key
    // (two handlers' items reporting one verb, an app entry named as a shell one). One that a
    // ticked entry shares both with is the same entry to a rule: its key, hiding both.
    for (auto& c : choices) {
        if (c.shown || menu_rule_hides(out, c.key, c.text)) continue;
        std::wstring k = ini_trim(menu_plain_text(c.key)), t = ini_trim(menu_plain_text(c.text));
        std::wstring r = !k.empty() && !hits_shown(k) ? k : !t.empty() && !hits_shown(t) ? t : !k.empty() ? k : t;
        if (!r.empty()) out.push_back(r);
    }
    return out;
}

std::vector<std::wstring> menu_rules_read(const IniDoc& d) { return read_numbered(d, L"hide"); }

void menu_rules_write(IniDoc& d, const std::vector<std::wstring>& rules) { write_numbered(d, L"hide", kComment, rules); }

std::vector<MenuPlaced> menu_layout_apply(const std::vector<MenuSlot>& layout, const std::vector<MenuChoice>& items) {
    const size_t none = (size_t)-1, n = items.size();
    std::vector<MenuPlaced> out;
    out.reserve(n);
    std::vector<size_t> slot(n, none);
    for (size_t i = 0; i < n; ++i)
        for (size_t s = 0; s < layout.size(); ++s)
            if (matches(layout[s].key, items[i].key, items[i].text)) { slot[i] = s; break; }
    // the items the layout knows, in its order (two on one slot: as built, the line above the first)
    std::vector<size_t> known;
    for (size_t i = 0; i < n; ++i)
        if (slot[i] != none) known.push_back(i);
    std::stable_sort(known.begin(), known.end(), [&](size_t a, size_t b) { return slot[a] < slot[b]; });
    for (size_t k = 0; k < known.size(); ++k) {
        size_t s = slot[known[k]];
        out.push_back({ known[k], layout[s].divider && (k == 0 || slot[known[k - 1]] != s) });
    }
    // the others after the item they followed as built (taken in that order: it is placed by then)
    for (size_t i = 0; i < n; ++i) {
        if (slot[i] != none) continue;
        size_t at = 0;
        if (i > 0)
            for (size_t p = 0; p < out.size(); ++p)
                if (out[p].index == i - 1) { at = p + 1; break; }
        out.insert(out.begin() + (ptrdiff_t)at, MenuPlaced{ i, items[i].divider });
    }
    return out;
}

std::vector<MenuSlot> menu_layout_update(const std::vector<MenuSlot>& old, const std::vector<MenuSlot>& shown) {
    std::vector<MenuSlot> out;
    auto find = [&](const std::wstring& key) {
        std::wstring k = folded(key);
        for (size_t i = 0; i < out.size(); ++i)
            if (folded(out[i].key) == k) return i;
        return (size_t)-1;
    };
    for (auto& s : shown)                            // (an entry listed twice: its first place)
        if (!folded(s.key).empty() && find(s.key) == (size_t)-1) out.push_back(s);
    // (this menu's slots stand where it put them; a slot listed twice before keeps its first)
    for (size_t j = 0; j < old.size(); ++j) {
        if (folded(old[j].key).empty() || find(old[j].key) != (size_t)-1) continue;
        size_t at = 0;
        if (j > 0) {
            size_t p = find(old[j - 1].key);
            at = p == (size_t)-1 ? out.size() : p + 1;
        }
        out.insert(out.begin() + (ptrdiff_t)at, old[j]);
    }
    return out;
}

MenuLayout menu_layout_read(const IniDoc& d) { return { read_slots(d, L"row"), read_slots(d, L"order") }; }

void menu_layout_write(IniDoc& d, const MenuLayout& layout) {
    write_slots(d, L"row", kRowComment, layout.row);
    write_slots(d, L"order", kOrderComment, layout.entries);
}
