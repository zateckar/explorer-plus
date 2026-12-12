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

// "hide<number>" (not any key that happens to start with "hide")
bool is_hide_key(const std::wstring& k) {
    if (k.size() <= 4 || _wcsnicmp(k.c_str(), L"hide", 4) != 0) return false;
    return std::all_of(k.begin() + 4, k.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

bool is_comment(const IniLine& l) { return !l.entry && ini_trim(l.raw) == kComment; }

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

std::vector<std::wstring> menu_rules_read(const IniDoc& d) {
    std::vector<std::wstring> out;
    if (const IniSection* s = d.find(std::wstring(kSection)))
        for (auto& l : s->lines)
            if (l.entry && is_hide_key(l.key) && !ini_trim(l.value).empty()) out.push_back(ini_trim(l.value));
    return out;
}

void menu_rules_write(IniDoc& d, const std::vector<std::wstring>& rules) {
    IniSection* s = d.find(kSection, true);
    auto& lines = s->lines;
    // where the first hide line was; else after their comment (left by an earlier write); else
    // at the end, after a new comment saying what they are
    size_t at = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].entry && is_hide_key(lines[i].key)) { at = i; break; }
    bool had = at < lines.size();
    lines.erase(std::remove_if(lines.begin(), lines.end(),
                               [&](const IniLine& l) { return (l.entry && is_hide_key(l.key)) || (rules.empty() && is_comment(l)); }),
                lines.end());
    if (rules.empty()) return;                       // (their comment gone with them)
    std::vector<IniLine> add;
    // (had: `at` still holds - nothing before the first hide line was removed)
    if (!had) {
        auto c = std::find_if(lines.begin(), lines.end(), is_comment);
        if (c != lines.end()) {
            at = (size_t)(c - lines.begin()) + 1;
        } else {
            at = lines.size();
            IniLine l;
            l.raw = kComment;
            add.push_back(l);
        }
    }
    for (size_t i = 0; i < rules.size(); ++i) {
        IniLine l;
        l.entry = true;
        l.key = L"hide" + std::to_wstring(i + 1);
        l.value = rules[i];
        add.push_back(std::move(l));
    }
    lines.insert(lines.begin() + (ptrdiff_t)std::min(at, lines.size()), add.begin(), add.end());
}
