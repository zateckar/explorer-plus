#include "menurules.h"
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

bool is_hide_key(const std::wstring& k) { return k.size() > 4 && _wcsnicmp(k.c_str(), L"hide", 4) == 0; }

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
    std::vector<std::wstring> out;
    // (a rule about an entry of this menu: as ticked now - dropped when it's shown)
    for (auto& r : rules) {
        bool about = false, keep = false;
        for (auto& c : choices)
            if (matches(r, c.key, c.text)) {
                about = true;
                keep |= !c.shown;
            }
        if (!about || keep) out.push_back(r);
    }
    for (auto& c : choices) {
        if (c.shown || menu_rule_hides(out, c.key, c.text)) continue;
        std::wstring k = ini_trim(menu_plain_text(c.key.empty() ? c.text : c.key));
        if (!k.empty()) out.push_back(k);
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
    // (where the first hide line was, else at the end, after a comment saying what they are)
    size_t at = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].entry && is_hide_key(lines[i].key)) { at = i; break; }
    bool fresh = at == lines.size();
    size_t before = 0;
    for (size_t i = 0; i < at; ++i) before += lines[i].entry && is_hide_key(lines[i].key);
    lines.erase(std::remove_if(lines.begin(), lines.end(), [](const IniLine& l) { return l.entry && is_hide_key(l.key); }),
                lines.end());
    at -= before;
    std::vector<IniLine> add;
    if (fresh && !rules.empty()) {
        IniLine c;
        c.raw = L"; entries the compact menu leaves out (Shift+right-click shows all): verb or text";
        add.push_back(c);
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
