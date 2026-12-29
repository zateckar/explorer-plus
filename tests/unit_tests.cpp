// Unit tests for the pure text handling: the settings INI document and the command
// line / typed path parsing. Run: ctest --test-dir build (or build\explorer-plus-tests.exe)
#include "ini.h"
#include "menurules.h"
#include "cmdline.h"
#include "playlist.h"
#include "mediadata.h"
#include "imageformats.h"
#include "shapes.h"
#include "userchoice.h"
#include "textfile.h"
#include "syntax.h"
#include "textops.h"
#include "openorder.h"
#include "scale.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

static int s_failed = 0, s_run = 0;

static std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += c < 0x80 ? (char)c : '?';
    return s;
}

#define CHECK(cond) check((cond), #cond, __FILE__, __LINE__)
#define CHECK_EQ(a, b) check_eq((a), (b), #a, __FILE__, __LINE__)

static void check(bool ok, const char* what, const char* file, int line) {
    ++s_run;
    if (ok) return;
    ++s_failed;
    std::printf("FAIL %s:%d: %s\n", file, line, what);
}

static void check_eq(const std::wstring& a, const std::wstring& b, const char* what, const char* file, int line) {
    ++s_run;
    if (a == b) return;
    ++s_failed;
    std::printf("FAIL %s:%d: %s\n  got:      \"%s\"\n  expected: \"%s\"\n", file, line, what,
                narrow(a).c_str(), narrow(b).c_str());
}

// ------------------------------------------------------------------
// INI document

static void ini_round_trip() {
    const std::wstring text =
        L"; written by hand\r\n"
        L"\r\n"
        L"[main]\r\n"
        L"view=1\r\n"
        L"; a comment between keys\r\n"
        L"hidden=0\r\n"
        L"[tabs]\r\n"
        L"tab0=C:\\Users\r\n";
    CHECK_EQ(ini_serialize(ini_parse(text)), text);
    // LF-only files (edited elsewhere) come back with CRLF, otherwise the same
    std::wstring lf = L"[a]\nk=v\n";
    CHECK_EQ(ini_serialize(ini_parse(lf)), L"[a]\r\nk=v\r\n");
}

static void ini_values() {
    IniDoc d = ini_parse(L"[ Main ]\r\n  Key  =  \"quoted value\"  \r\nempty=\r\n=novalue\r\n;k=comment\r\n");
    const std::wstring* v = d.get(L"main", L"KEY");       // sections and keys ignore case
    CHECK(v && *v == L"quoted value");
    v = d.get(L"main", L"empty");
    CHECK(v && v->empty());
    CHECK(d.get(L"main", L"") == nullptr);                 // "=novalue" isn't an entry
    CHECK(d.get(L"main", L";k") == nullptr);               // nor is a comment
    CHECK(d.get(L"other", L"key") == nullptr);
    CHECK_EQ(ini_trim(L" \t x y \t"), L"x y");
}

static void ini_set_erase() {
    IniDoc d = ini_parse(L"[s]\r\na=1\r\nb=2\r\n");
    d.set(L"s", L"A", L"3");                               // set again: moves to the end
    KeyValues kv = d.entries(L"s");
    CHECK(kv.size() == 2 && kv[0].first == L"b" && kv[1].first == L"A" && kv[1].second == L"3");
    d.erase(L"s", L"b");
    CHECK(d.entries(L"s").size() == 1);
    d.set(L"new", L"k", L"v");                             // a new section at the end
    CHECK_EQ(ini_serialize(d), L"[s]\r\nA=3\r\n[new]\r\nk=v\r\n");
    d.replace(L"s", { { L"x", L"1" }, { L"y", L"2" } });
    CHECK(d.entries(L"s").size() == 2 && *d.get(L"s", L"y") == L"2");
    // values the parse would change (quoted, blank at an end) read back as they were written
    for (const wchar_t* v : { L"\"quoted\"", L" lead", L"trail\t", L"\"", L"a \"b\" c", L"" }) {
        IniDoc q;
        q.set(L"s", L"k", v);
        IniDoc back = ini_parse(ini_serialize(q));
        CHECK(back.get(L"s", L"k") && *back.get(L"s", L"k") == v);
    }
}

// sizes the user sets, kept in 96-dpi units: what is shown stays what was set, saved and
// read back any number of times, at every DPI and text size
static void scaling() {
    const int dpis[] = { 96, 120, 144, 168, 192, 216, 240, 288 };
    const int pcts[] = { 80, 90, 100, 110, 125, 150, 175, 200 };
    int bad = 0;
    for (int dpi : dpis)
        for (int pct : pcts) {
            for (int px = 1; px <= 1500 && bad < 5; ++px) {
                int w = scale_unscaled(px, dpi, pct);
                // the smallest value showing at least px
                if (scale_px(w, dpi, pct) < px || (w > 1 && scale_px(w - 1, dpi, pct) >= px)) {
                    std::printf("  unscaled: dpi %d, %d %%, %d px -> %d\n", dpi, pct, px, w);
                    ++bad;
                }
            }
            for (int w0 = 1; w0 <= 1200 && bad < 5; ++w0) {
                int px = scale_px(w0, dpi, pct);
                // untouched: read back from the screen, kept exactly
                if (scale_kept(px, w0, dpi, pct) != w0) { std::printf("  kept: dpi %d, %d %%, %d\n", dpi, pct, w0); ++bad; }
                // a value that went through the screen shows the same, and stays put from then on
                int w1 = scale_unscaled(px, dpi, pct), w2 = scale_unscaled(scale_px(w1, dpi, pct), dpi, pct);
                if (scale_px(w1, dpi, pct) != px || w2 != w1) {
                    std::printf("  round trip: dpi %d, %d %%, %d -> %d -> %d\n", dpi, pct, w0, w1, w2);
                    ++bad;
                }
            }
        }
    CHECK(bad == 0);
    CHECK(scale_unscaled(0, 144, 100) == 1 && scale_unscaled(5, 144, 100, 180) == 180);   // (the least kept)
    // the divider between two lists: back where it was put, for every position on wide screens
    int splitBad = 0;
    for (int width : { 300, 1000, 1917, 3840, 7680 })
        for (int x = 0; x <= width; ++x)
            if (split_x(split_of(x, width), width) != x) ++splitBad;
    CHECK(splitBad == 0);
    CHECK(split_of(10, 0) == 5000);
}

static void ini_keys() {
    const std::vector<std::wstring> keys = {
        L"C:\\Users\\me", L"D:\\Sta\x17E" L"en\xE9 = [x]; 50%", L" leading", L"trailing ", L"a|b",
        L"\"quoted\"", L"\\\\server\\share\\dir", L"tab\there", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}",
    };
    for (auto& k : keys) {
        std::wstring e = ini_escape_key(k);
        CHECK(e.find_first_of(L"=;[]\"") == std::wstring::npos);
        CHECK(e.empty() || (e.front() != L' ' && e.back() != L' '));
        CHECK_EQ(ini_unescape_key(e), k);
        // and through a file: written, parsed, the same key again
        IniDoc d;
        d.set(L"views", e, L"1");
        IniDoc back = ini_parse(ini_serialize(d));
        KeyValues kv = back.entries(L"views");
        CHECK(kv.size() == 1 && ini_unescape_key(kv[0].first) == k);
    }
    CHECK_EQ(ini_escape_key(L"C:\\x"), L"C:|x");           // backslashes stay readable
    CHECK_EQ(ini_unescape_key(L"C:|x|y"), L"C:\\x\\y");    // legacy files
    CHECK_EQ(ini_unescape_key(L"100%"), L"100%");          // a lone % stays
}

static void ini_decoding() {
    std::wstring want = L"[s]\r\nk=Sta\x17E" L"en\xE9\r\n";
    std::string utf16 = "\xFF\xFE";
    utf16.append(reinterpret_cast<const char*>(want.data()), want.size() * sizeof(wchar_t));
    CHECK_EQ(ini_decode(utf16), want);
    std::string utf8 = "[s]\r\nk=Sta\xC5\xBE" "en\xC3\xA9\r\n";
    CHECK_EQ(ini_decode("\xEF\xBB\xBF" + utf8), want);     // UTF-8 with a BOM
    CHECK_EQ(ini_decode(utf8), want);                      // and without
    CHECK(!ini_decode("k=\xE9t\xE9").empty());             // not UTF-8: read as ANSI
    CHECK(ini_decode("").empty());
    CHECK(ini_decode("\xFF\xFE").empty());
    CHECK_EQ(ini_decode(utf16.substr(2)), want);           // UTF-16 LE without its BOM
    std::string be = "\xFE\xFF", bareBe;
    for (wchar_t c : want) { bareBe += (char)(c >> 8); bareBe += (char)(c & 0xFF); }
    CHECK_EQ(ini_decode(be + bareBe), want);               // UTF-16 BE, with a BOM and without
    CHECK_EQ(ini_decode(bareBe), want);
}

// ------------------------------------------------------------------
// command line and typed paths

static void command_line() {
    CommandLine c = parse_command_line(L"explorer-plus.exe \"D:\\\"");
    CHECK_EQ(c.path, L"D:\\");                             // arrives as D:" from a "%1" verb
    CHECK(!c.newWindow);
    c = parse_command_line(L"\"C:\\Program Files\\ep\\explorer-plus.exe\" --new-window \"C:\\Program Files\"");
    CHECK(c.newWindow);
    CHECK_EQ(c.path, L"C:\\Program Files");
    c = parse_command_line(L"explorer-plus.exe C:\\My Folder\\sub");
    CHECK_EQ(c.path, L"C:\\My Folder\\sub");               // unquoted, with spaces
    c = parse_command_line(L"explorer-plus.exe --NEW-WINDOW");
    CHECK(c.newWindow && c.path.empty());
    c = parse_command_line(L"explorer-plus.exe");
    CHECK(c.path.empty() && !c.newWindow);
    c = parse_command_line(L"");
    CHECK(c.path.empty());
    // a media file opened by its file type's verb: the player alone
    c = parse_command_line(L"explorer-plus.exe --play \"D:\\Music\\a b.mp3\"");
    CHECK(c.play && !c.newWindow && !c.notepad);
    CHECK_EQ(c.path, L"D:\\Music\\a b.mp3");
    c = parse_command_line(L"explorer-plus.exe --notepad \"D:\\Notes\\to do.txt\"");
    CHECK(c.notepad && !c.play);
    CHECK_EQ(c.path, L"D:\\Notes\\to do.txt");
    c = parse_command_line(L"explorer-plus.exe --notepad");
    CHECK(c.notepad && c.path.empty());
    c = parse_command_line(L"explorer-plus.exe --screenshot");
    CHECK(c.screenshot && !c.play && !c.notepad && !c.sync && c.path.empty());
    CHECK(!parse_command_line(L"explorer-plus.exe C:\\screenshot").screenshot);
    c = parse_command_line(L"explorer-plus.exe --passwords");
    CHECK(c.passwords && c.passkey.empty() && c.path.empty());
    // COM starts the passkey server with -Embedding after the manifest's arguments
    c = parse_command_line(L"\"C:\\ep\\explorer-plus.exe\" --Passkey-Server -Embedding");
    CHECK(c.passkey == L"--passkey-server" && c.path.empty() && !c.passwords);
    c = parse_command_line(L"explorer-plus.exe --passkey-register");
    CHECK(c.passkey == L"--passkey-register");
    // a quoted path ending in a backslash, with more after it: the flags aren't swallowed
    c = parse_command_line(L"explorer-plus.exe \"C:\\My Folder\\\" --new-window");
    CHECK(c.newWindow);
    CHECK_EQ(c.path, L"C:\\My Folder\\");
    c = parse_command_line(L"explorer-plus.exe \"C:\\\" --play --new-window");
    CHECK(c.play && c.newWindow);
    CHECK_EQ(c.path, L"C:\\");
    // two paths: the first, not both run together
    c = parse_command_line(L"explorer-plus.exe C:\\a C:\\b");
    CHECK_EQ(c.path, L"C:\\a");
    c = parse_command_line(L"explorer-plus.exe \"C:\\a\" \\\\server\\share");
    CHECK_EQ(c.path, L"C:\\a");
}

// ------------------------------------------------------------------
// the Notepad's files and remembered tabs

// ------------------------------------------------------------------
// the compact context menu's hidden entries

static void menu_rules() {
    CHECK_EQ(menu_plain_text(L"Copy &as path\tCtrl+Shift+C"), L"Copy as path");
    CHECK_EQ(menu_plain_text(L"Tom && Jerry"), L"Tom & Jerry");
    // a rule matches the key (the verb) or the text, ignoring case and '&'
    std::vector<std::wstring> rules = { L"copyaspath", L"Send to", L"  7-zip " };
    CHECK(menu_rule_hides(rules, L"copyaspath", L"Copy &as path"));
    CHECK(menu_rule_hides(rules, L"", L"Se&nd to"));
    CHECK(menu_rule_hides(rules, L"7-Zip", L"7-Zip"));
    CHECK(!menu_rule_hides(rules, L"properties", L"Properties"));
    CHECK(!menu_rule_hides(rules, L"", L""));
    CHECK(menu_rule_hides({ L"Copy as path" }, L"copyaspath", L"Copy &as path"));     // (hand-written: its text)
    // the checklist of one menu: its entries' rules as ticked, the others' kept
    std::vector<MenuChoice> choices = {
        { L"copyaspath", L"Copy as path", true },          // shown again: its rule goes
        { L"Send to", L"Send to", false },                  // still hidden: its rule stays
        { L"delete", L"Delete", false },                    // newly hidden: by its key
        { L"properties", L"Properties", true },
    };
    std::vector<std::wstring> next = menu_rules_update({ L"copyaspath", L"Send to", L"Pin to Start" }, choices);
    CHECK((next == std::vector<std::wstring>{ L"Send to", L"Pin to Start", L"delete" }));
    CHECK(menu_rules_update(next, choices) == next);         // (no change: the same rules)
    // two entries sharing a verb (two handlers' items): each hidden on its own, by its text
    std::vector<MenuChoice> shared = { { L"play", L"Play with A", false }, { L"play", L"Play with B", true } };
    CHECK((menu_rules_update({}, shared) == std::vector<std::wstring>{ L"Play with A" }));
    // ... ticking one wins over a rule that hid both: the other keeps hidden by its text
    CHECK((menu_rules_update({ L"play" }, shared) == std::vector<std::wstring>{ L"Play with A" }));
    // ... both unticked: the one rule, by the verb
    shared[1].shown = false;
    CHECK((menu_rules_update({}, shared) == std::vector<std::wstring>{ L"play" }));
    // an entry sharing the text of one that stays: by its key
    std::vector<MenuChoice> named = { { L"opennewtab", L"Open in new tab", false }, { L"Open in new tab", L"Open in new tab", true } };
    CHECK((menu_rules_update({}, named) == std::vector<std::wstring>{ L"opennewtab" }));
    // written in place of the old hide lines; promotions and comments kept
    IniDoc d = ini_parse(L"[contextmenu]\r\n; promoted\r\npromote1=7-Zip\r\nhide1=old\r\nhide2=older\r\n[prefs]\r\nx=1\r\n");
    CHECK((menu_rules_read(d) == std::vector<std::wstring>{ L"old", L"older" }));
    menu_rules_write(d, { L"Send to", L"delete" });
    CHECK((menu_rules_read(d) == std::vector<std::wstring>{ L"Send to", L"delete" }));
    CHECK(d.get(L"contextmenu", L"promote1") && *d.get(L"contextmenu", L"promote1") == L"7-Zip");
    CHECK(d.get(L"prefs", L"x") != nullptr);
    std::wstring text = ini_serialize(d);
    CHECK(text.find(L"; promoted") != std::wstring::npos && text.find(L"old") == std::wstring::npos);
    menu_rules_write(d, {});
    CHECK(menu_rules_read(d).empty() && d.get(L"contextmenu", L"promote1"));
    // a file without the section: made, with a comment saying what the lines are
    IniDoc e;
    menu_rules_write(e, { L"Edit" });
    CHECK((menu_rules_read(e) == std::vector<std::wstring>{ L"Edit" }) && ini_serialize(e).find(L"; entries") != std::wstring::npos);
    // ... the comment goes with the last rule; written again: one comment, the rules after it
    menu_rules_write(e, {});
    CHECK(menu_rules_read(e).empty() && ini_serialize(e).find(L"; entries") == std::wstring::npos);
    IniDoc o = ini_parse(L"[contextmenu]\r\n; entries the compact menu leaves out (Shift+right-click shows all): verb or text\r\npromote1=x\r\n");
    menu_rules_write(o, { L"Edit" });
    std::wstring ot = ini_serialize(o);
    CHECK(ot.find(L"; entries") == ot.rfind(L"; entries") && ot.find(L"hide1=Edit") < ot.find(L"promote1"));
    // only hide<number> keys are rules (others are left alone)
    IniDoc k = ini_parse(L"[contextmenu]\r\nhidden=1\r\nhideAll=0\r\nhide7=Edit\r\n");
    CHECK((menu_rules_read(k) == std::vector<std::wstring>{ L"Edit" }));
    menu_rules_write(k, { L"Print" });
    CHECK(k.get(L"contextmenu", L"hidden") && k.get(L"contextmenu", L"hideAll") && !k.get(L"contextmenu", L"hide7") &&
          k.get(L"contextmenu", L"hide1") && *k.get(L"contextmenu", L"hide1") == L"Print");
}

// the compact context menu in the user's order, with their dividing lines
static void menu_layout() {
    auto placed = [](const std::vector<MenuPlaced>& p) {
        std::wstring s;
        for (auto& x : p) s += (x.divider ? L"|" : L"") + std::to_wstring(x.index) + L" ";
        return s;
    };
    std::vector<MenuChoice> items = {
        { L"open", L"Open" }, { L"opennewtab", L"Open in new tab" }, { L"properties", L"Properties", true, true },
        { L"7-Zip", L"7-Zip", true, true }, { L"Take Ownership", L"Take Ownership" },
    };
    // no layout: as built, the lines as built
    CHECK_EQ(placed(menu_layout_apply({}, items)), L"0 1 |2 |3 4 ");
    // the known ones in the layout's order with its lines; the others after the item they followed
    std::vector<MenuSlot> layout = { { L"properties" }, { L"open", true }, { L"7-zip" } };
    CHECK_EQ(placed(menu_layout_apply(layout, items)), L"2 |0 1 3 4 ");
    // ... matched by the text too ('&' and case aside)
    CHECK_EQ(placed(menu_layout_apply({ { L"Take &ownership" }, { L"open" } }, items)), L"4 0 1 |2 |3 ");
    // ... the first one built unknown: at the top; a known one's line is the layout's
    CHECK_EQ(placed(menu_layout_apply({ { L"properties" } }, items)), L"0 1 2 |3 4 ");
    // two items on one slot: as built, the line above the first only
    std::vector<MenuChoice> twins = { { L"play", L"Play with A" }, { L"x", L"X" }, { L"play", L"Play with B" } };
    CHECK_EQ(placed(menu_layout_apply({ { L"x" }, { L"play", true } }, twins)), L"1 |0 2 ");
    // the layout after one menu's checklist: its entries as they stand, the other menus' slots
    // after the slot they followed (with their own lines)
    std::vector<MenuSlot> old = { { L"A" }, { L"X" }, { L"B", true }, { L"Y", true } };
    std::vector<MenuSlot> next = menu_layout_update(old, { { L"b" }, { L"a", true } });
    CHECK((next == std::vector<MenuSlot>{ { L"b" }, { L"Y", true }, { L"a", true }, { L"X" } }));
    CHECK(menu_layout_update(next, { { L"b" }, { L"a", true } }) == next);     // (no change: the same layout)
    CHECK((menu_layout_update({}, { { L"a" }, { L"A" }, { L"b", true } }) == std::vector<MenuSlot>{ { L"a" }, { L"b", true } }));
    // written as row / order lines, a line as "-"; hide lines and promotions kept
    IniDoc d = ini_parse(L"[contextmenu]\r\npromote1=7-Zip\r\nhide1=Edit\r\n");
    MenuLayout ml{ { { L"copy" }, { L"cut" } }, { { L"open", true }, { L"properties", true }, { L"Send to" } } };
    menu_layout_write(d, ml);
    std::wstring t = ini_serialize(d);
    CHECK(t.find(L"order1=open\r\norder2=-\r\norder3=properties\r\norder4=Send to") != std::wstring::npos);
    CHECK(t.find(L"row1=copy\r\nrow2=cut") != std::wstring::npos);
    MenuLayout back = menu_layout_read(d);
    CHECK(back.row == ml.row);
    CHECK((back.entries == std::vector<MenuSlot>{ { L"open" }, { L"properties", true }, { L"Send to" } }));   // (no line above the top)
    CHECK((menu_rules_read(d) == std::vector<std::wstring>{ L"Edit" } && d.get(L"contextmenu", L"promote1")));
    // hand-written: lines at the top, doubled or at the end mean one line or none
    IniDoc h = ini_parse(L"[contextmenu]\r\norder1=-\r\norder2=open\r\norder3=-\r\norder4=-\r\norder5=copy\r\norder6=-\r\n");
    CHECK((menu_layout_read(h).entries == std::vector<MenuSlot>{ { L"open" }, { L"copy", true } }));
    // emptied: the lines and their comments go
    menu_layout_write(d, {});
    t = ini_serialize(d);
    CHECK(menu_layout_read(d).empty() && t.find(L"order") == std::wstring::npos && t.find(L"row") == std::wstring::npos);
    CHECK((menu_rules_read(d) == std::vector<std::wstring>{ L"Edit" }));
}

static void text_files() {
    // encodings: by the BOM, by zero bytes (UTF-16 without one), UTF-8 where valid, else ANSI
    TextFile f = text_decode("\xEF\xBB\xBFh\xC3\xA9llo");
    CHECK(f.enc == TextEncoding::Utf8Bom && f.text == L"h\u00E9llo" && !f.binary);
    f = text_decode(std::string("\xFF\xFEh\0i\0", 6));
    CHECK(f.enc == TextEncoding::Utf16Le && f.text == L"hi");
    f = text_decode(std::string("\xFE\xFF\0h\0i", 6));
    CHECK(f.enc == TextEncoding::Utf16Be && f.text == L"hi");
    f = text_decode(std::string("a\0b\0c\0\r\0\n\0", 10));
    CHECK(f.enc == TextEncoding::Utf16Le && f.text == L"abc\r");
    f = text_decode("plain");
    CHECK(f.enc == TextEncoding::Utf8 && f.text == L"plain");
    f = text_decode("\xC5\xA1koda");                          // (UTF-8 without a BOM)
    CHECK(f.enc == TextEncoding::Utf8 && f.text == L"\u0161koda");
    f = text_decode("caf\xE9 \x80");                          // (not UTF-8)
    CHECK(f.enc == TextEncoding::Ansi && !f.text.empty());
    f = text_decode(std::string("MZ\0\x90", 4));
    CHECK(f.binary);
    f = text_decode("");
    CHECK(f.enc == TextEncoding::Utf8 && f.text.empty() && f.eol == LineEnding::CrLf);
    // line endings: the most used one; the text always with CR (as the text box has it)
    f = text_decode("a\nb\nc\r\nd");
    CHECK(f.eol == LineEnding::Lf && f.text == L"a\rb\rc\rd");
    f = text_decode("a\rb\rc");
    CHECK(f.eol == LineEnding::Cr && f.text == L"a\rb\rc");
    f = text_decode("a\r\nb\nc\r\n");
    CHECK(f.eol == LineEnding::CrLf && f.text == L"a\rb\rc\r");
    // written back: in the file's line endings and encoding
    CHECK(text_encode(L"a\r\nb\rc\nd", TextEncoding::Utf8, LineEnding::Lf) == "a\nb\nc\nd");
    CHECK(text_encode(L"a\nb", TextEncoding::Utf8, LineEnding::CrLf) == "a\r\nb");
    CHECK(text_encode(L"a\r\nb", TextEncoding::Utf8, LineEnding::Cr) == "a\rb");
    CHECK(text_encode(L"a\rb\r", TextEncoding::Utf8, LineEnding::CrLf) == "a\r\nb\r\n");
    CHECK(text_encode(L"a\rb", TextEncoding::Utf8, LineEnding::Cr) == "a\rb");
    CHECK(text_encode(L"\u00E9", TextEncoding::Utf8Bom, LineEnding::CrLf) == "\xEF\xBB\xBF\xC3\xA9");
    CHECK(text_encode(L"hi", TextEncoding::Utf16Le, LineEnding::CrLf) == std::string("\xFF\xFEh\0i\0", 6));
    CHECK(text_encode(L"hi", TextEncoding::Utf16Be, LineEnding::CrLf) == std::string("\xFE\xFF\0h\0i", 6));
    bool lossy = true;
    CHECK(text_encode(L"abc", TextEncoding::Ansi, LineEnding::CrLf, &lossy) == "abc" && !lossy);
    text_encode(L"\u4E2D", TextEncoding::Ansi, LineEnding::CrLf, &lossy);
    CHECK(lossy);
    // a round trip keeps the bytes
    std::string utf16 = text_encode(L"x\r\ny", TextEncoding::Utf16Le, LineEnding::Lf);
    f = text_decode(utf16);
    CHECK(f.enc == TextEncoding::Utf16Le && f.eol == LineEnding::Lf && text_encode(f.text, f.enc, f.eol) == utf16);
    CHECK(!f.lossy && !f.mixedEol);
    // ANSI comes back byte for byte (never written empty, whatever the system's code page)
    std::string ansi = "caf\xE9 na \xE8" "e\r\n";
    f = text_decode(ansi);
    CHECK(f.enc == TextEncoding::Ansi && !f.text.empty() && !f.lossy);
    CHECK(text_encode(f.text, f.enc, f.eol) == ansi);
    // a UTF-8 BOM before bytes that aren't UTF-8: read as ANSI, so saving gives back the same bytes
    std::string bad = "\xEF\xBB\xBFok \xE9 end";
    f = text_decode(bad);
    CHECK(f.enc == TextEncoding::Ansi && text_encode(f.text, f.enc, f.eol) == bad);
    // what can't come back the same is said: an odd byte after UTF-16, mixed line endings
    f = text_decode(std::string("\xFF\xFEh\0i\0!", 7));
    CHECK(f.enc == TextEncoding::Utf16Le && f.lossy);
    f = text_decode("a\r\nb\nc\r\n");
    CHECK(f.mixedEol && !f.lossy);
    // UTF-16 found by its zero bytes: written back without a BOM, as it was
    std::string bare("a\0b\0\r\0\n\0", 8);
    f = text_decode(bare);
    CHECK(f.enc == TextEncoding::Utf16Le && !f.bom);
    CHECK(text_encode(f.text, f.enc, f.eol, nullptr, f.bom) == bare);
    CHECK(text_decode(std::string("\xFF\xFEh\0", 4)).bom);
    CHECK(text_encode(L"hi", TextEncoding::Utf16Be, LineEnding::CrLf, nullptr, false) == std::string("\0h\0i", 4));
    // (the BOM flag is UTF-16's only)
    CHECK(text_encode(L"é", TextEncoding::Utf8Bom, LineEnding::CrLf, nullptr, false) == "\xEF\xBB\xBF\xC3\xA9");
}

// File > Reopen with encoding, and the guess that a file is ANSI for its bytes not being UTF-8
static void text_reopen() {
    TextFile f = text_decode("caf\xE9 \x80");
    CHECK(f.enc == TextEncoding::Ansi && f.badUtf8);
    CHECK(!text_decode("caf\xC3\xA9").badUtf8 && text_decode("caf\xE9").badUtf8);
    // as UTF-8: the bad bytes become U+FFFD, and it is lossy (saving changes them)
    f = text_decode_as("caf\xC3\xA9 \xFF", TextEncoding::Utf8);
    CHECK(f.enc == TextEncoding::Utf8 && f.lossy && f.text == L"caf\u00E9 \uFFFD" && !f.binary && !f.badUtf8);
    f = text_decode_as("caf\xC3\xA9", TextEncoding::Utf8);
    CHECK(f.enc == TextEncoding::Utf8 && !f.lossy && f.text == L"caf\u00E9");
    // a UTF-8 BOM: taken off for Utf8Bom (written back), a character for Utf8 (so saving gives it back)
    f = text_decode_as("\xEF\xBB\xBFh\xC3\xA9", TextEncoding::Utf8Bom);
    CHECK(f.enc == TextEncoding::Utf8Bom && f.text == L"h\u00E9" && !f.lossy);
    f = text_decode_as("\xEF\xBB\xBFh", TextEncoding::Utf8);
    CHECK(f.text == L"\uFEFFh" && text_encode(f.text, f.enc, f.eol) == "\xEF\xBB\xBFh");
    // UTF-16 as chosen: its BOM taken off and kept as `bom`; without one, saved without
    f = text_decode_as(std::string("\xFF\xFEh\0i\0", 6), TextEncoding::Utf16Le);
    CHECK(f.enc == TextEncoding::Utf16Le && f.text == L"hi" && f.bom && !f.lossy);
    std::string bare("h\0i\0", 4);
    f = text_decode_as(bare, TextEncoding::Utf16Be);
    CHECK(f.enc == TextEncoding::Utf16Be && f.text == L"\u6800\u6900" && !f.bom);
    f = text_decode_as(bare, TextEncoding::Utf16Le);
    CHECK(f.text == L"hi" && !f.bom && text_encode(f.text, f.enc, f.eol, nullptr, f.bom) == bare);
    f = text_decode_as(std::string("h\0i", 3), TextEncoding::Utf16Le);
    CHECK(f.lossy);                         // (an odd byte at the end)
    // ANSI as chosen: the bytes come back the same
    std::string ansi = "caf\xE9 na \xE8" "e\r\n";
    f = text_decode_as(ansi, TextEncoding::Ansi);
    CHECK(f.enc == TextEncoding::Ansi && !f.lossy && text_encode(f.text, f.enc, f.eol) == ansi);
    // the line endings and the binary check as for any file
    f = text_decode_as("a\nb\r\nc", TextEncoding::Utf8);
    CHECK(f.eol == LineEnding::CrLf && f.mixedEol && f.text == L"a\rb\rc");
    f = text_decode_as(std::string("a\0b", 3), TextEncoding::Utf8);
    CHECK(f.binary);
}

static void note_sessions() {
    NoteSession s;
    s.wrap = false;
    s.lineNumbers = false;
    s.whitespace = true;
    s.x = -8; s.y = 20; s.w = 900; s.h = 600; s.maximized = true;
    NoteTabState a;
    a.pinned = true;
    a.zoom = 150;
    a.path = L"C:\\Users\\me\\to do = list.txt";
    a.enc = TextEncoding::Utf16Be;
    a.eol = LineEnding::Lf;
    a.selStart = 3; a.selEnd = 7; a.top = 12;
    a.fileTime = 0x01DB1F0A5C1A2B3Full;
    a.syntax = L"json";
    NoteTabState b;
    b.untitled = 1;
    b.dirty = true;
    b.cache = L"note-1.txt";
    b.lossy = b.mixedEol = true;
    b.bom = false;
    NoteTabState viewed;
    viewed.path = L"viewed.txt";
    s.remember(viewed, true);
    s.remember(a, true);
    s.remember(viewed, true);
    s.remember(b, true);
    std::wstring ini = note_session_serialize(s);
    CHECK(ini.find(viewed.path) == std::wstring::npos);
    NoteSession r = note_session_parse(ini);
    CHECK(r.active == 1 && !r.wrap && r.statusBar && !r.lineNumbers && r.whitespace);
    CHECK(r.x == -8 && r.y == 20 && r.w == 900 && r.h == 600 && r.maximized);
    CHECK(r.tabs.size() == 2);
    if (r.tabs.size() == 2) {
        CHECK_EQ(r.tabs[0].path, a.path);
        CHECK(r.tabs[0].pinned && !r.tabs[0].edited && !r.tabs[1].pinned && r.tabs[1].edited);
        CHECK(r.tabs[0].zoom == 150 && r.tabs[1].zoom == 100);
        CHECK(r.tabs[0].enc == TextEncoding::Utf16Be && r.tabs[0].eol == LineEnding::Lf && !r.tabs[0].dirty);
        CHECK(r.tabs[0].selStart == 3 && r.tabs[0].selEnd == 7 && r.tabs[0].top == 12 && r.tabs[0].fileTime == a.fileTime);
        CHECK(r.tabs[0].syntax == L"json" && r.tabs[1].syntax.empty());
        CHECK(r.tabs[1].untitled == 1 && r.tabs[1].dirty && r.tabs[1].path.empty());
        CHECK(!r.tabs[0].lossy && !r.tabs[0].mixedEol && r.tabs[0].bom);
        CHECK(r.tabs[1].lossy && r.tabs[1].mixedEol && !r.tabs[1].bom);
        CHECK_EQ(r.tabs[1].cache, L"note-1.txt");
    }
    // Saving clears dirty, but the edit still counts. Unpinning a viewed file drops it.
    NoteTabState saved;
    saved.path = L"saved.txt";
    saved.edited = true;
    a.pinned = false;
    s = {};
    s.remember(a, true);
    s.remember(saved, true);
    s.remember(viewed, true);               // active: falls back to saved, before it
    s.remember(b, false);
    r = note_session_parse(note_session_serialize(s));
    CHECK(r.tabs.size() == 2 && r.active == 0);
    if (!r.tabs.empty()) CHECK(r.tabs[0].path == saved.path && r.tabs[0].edited && !r.tabs[0].dirty);
    // nothing, or nonsense: defaults
    r = note_session_parse(L"");
    CHECK(r.tabs.empty() && r.wrap && r.statusBar && r.lineNumbers && !r.whitespace && r.w == 0);
    // Older sessions: only unsaved edits can be identified. Keep their text and zoom.
    r = note_session_parse(L"[notepad]\r\nactive=9\r\nzoom=9999\r\n[tab1]\r\nencoding=77\r\n[tab2]\r\npath=viewed.txt\r\n"
                           L"[tab3]\r\npath=a.txt\r\ndirty=1\r\ncache=note-a.txt\r\n[tab4]\r\nuntitled=1\r\ndirty=1\r\ncache=note-b.txt\r\nzoom=80\r\n");
    CHECK(r.tabs.size() == 2 && r.active == 1);
    if (r.tabs.size() == 2) {
        CHECK(r.tabs[0].zoom == 500 && r.tabs[1].zoom == 80);
        CHECK(r.tabs[0].edited && r.tabs[0].cache == L"note-a.txt" && r.tabs[1].edited && r.tabs[1].untitled);
    }
}

// saving a text: in its place, nothing else beside it touched, nothing left behind
static void text_file_saves() {
    WCHAR tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"ep-unit-save-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    auto get = [](const std::wstring& path) {
        std::string s;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return std::string("<missing>");
        char b[256];
        DWORD n = 0;
        while (ReadFile(h, b, sizeof(b), &n, nullptr) && n) s.append(b, n);
        CloseHandle(h);
        return s;
    };
    auto count = [&] {
        int n = 0;
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) return 0;
        do n += !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY); while (FindNextFileW(f, &fd));
        FindClose(f);
        return n;
    };
    std::wstring note = dir + L"\\note.txt", other = note + L".saving~";
    CHECK(write_new(note, "original") == Wrote::Ok && write_new(other, "someone else's") == Wrote::Ok);
    CHECK(write_new(other, "again", {}, true) == Wrote::NotCreated);     // (exclusive: not over a file there)
    CHECK(text_file_write(note, "edited"));
    CHECK(get(note) == "edited" && get(other) == "someone else's" && count() == 2);
    SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
    CHECK(text_file_write(note, "edited twice"));
    CHECK(get(note) == "edited twice" && get(other) == "someone else's" && count() == 2);
    SetFileAttributesW(other.c_str(), FILE_ATTRIBUTE_NORMAL);
    CHECK(text_file_write(dir + L"\\new.txt", "new") && get(dir + L"\\new.txt") == "new" && count() == 3);
    // a hard link: written in place, both names see the text (replaced, the link would break)
    std::wstring linked = dir + L"\\linked.txt";
    if (CreateHardLinkW(linked.c_str(), note.c_str(), nullptr)) {
        CHECK(text_file_write(linked, "through the link"));
        CHECK(get(note) == "through the link" && get(linked) == "through the link");
    }
    // a read-only file: false, the error said
    SetFileAttributesW(note.c_str(), FILE_ATTRIBUTE_READONLY);
    CHECK(!text_file_write(note, "denied") && GetLastError() != 0 && get(note) == "through the link");
    SetFileAttributesW(note.c_str(), FILE_ATTRIBUTE_NORMAL);
    for (const wchar_t* f : { L"note.txt", L"note.txt.saving~", L"new.txt", L"linked.txt" }) DeleteFileW((dir + L"\\" + f).c_str());
    RemoveDirectoryW(dir.c_str());
}

// the player's requests, carried out as if at once though a folder's files come later
static void open_order() {
    using T = OpenOrder::Then;
    OpenOrder o;
    // Every open gets a tab, and the most recently requested ready tab plays.
    unsigned slow = o.request(false), file = o.request(false);
    CHECK(o.ready(false, file, true, true) == T::Do);
    CHECK(o.ready(false, slow, true, true) == T::Background);
    slow = o.request(false);
    file = o.request(false);
    o.gone(file);
    CHECK(o.ready(false, slow, true, true) == T::Do);
    // A targeted add can finish before or after a new tab opens, while its target exists.
    unsigned play = o.request(false);
    unsigned add = o.request(true);
    CHECK(o.ready(true, add, true, true) == T::Do);
    CHECK(o.ready(false, play, true, true) == T::Do);
    CHECK(o.ready(true, add, true, true) == T::Do);
    CHECK(o.ready(true, add, true, false) == T::Drop);
    // If there was no player yet, an add waits for the pending open.
    play = o.request(false);
    add = o.request(true);
    CHECK(o.ready(true, add, false, false) == T::Wait);
    CHECK(o.ready(false, play, false, false) == T::Do);
    CHECK(o.ready(true, add, false, false) == T::Do);
    play = o.request(false);
    add = o.request(true);
    CHECK(o.ready(true, add, false, false) == T::Wait);
    o.gone(play);
    CHECK(o.ready(true, add, false, false) == T::Do);
    CHECK(o.ready(false, o.request(false), false, false) == T::Do);
    CHECK(o.ready(true, add, false, false) == T::Drop);
}

static void command_line_round_trip() {
    // what "New window" starts must arrive as the folder it was made from
    const std::vector<std::wstring> paths = {
        L"C:\\", L"D:\\My Folder\\", L"\\\\server\\share", L"C:\\a\\b", L"::desktop",
        L"C:\\Users\\me\\Sta\x17E" L"en\xE9 = [x]; 50%", L"C:\\trailing space ",
    };
    for (auto& p : paths) {
        std::wstring line = quote_command_arg(L"C:\\Program Files\\ep\\explorer-plus.exe") + L" --new-window " +
                            quote_command_arg(p);
        CommandLine c = parse_command_line(line.c_str());
        CHECK(c.newWindow);
        CHECK_EQ(c.path, p);
    }
}

static void typed_text() {
    CHECK_EQ(typed_text_clean(L"  \"C:\\x y\"  "), L"C:\\x y");
    CHECK_EQ(typed_text_clean(L"\t..\\up "), L"..\\up");
    CHECK_EQ(typed_text_clean(L""), L"");
    CHECK_EQ(typed_text_clean(L"\"\""), L"");
    CHECK_EQ(typed_text_clean(L"\""), L"\"");              // a lone quote isn't a pair
    wchar_t root[MAX_PATH]{};
    GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
    CHECK_EQ(typed_text_clean(L"%SystemRoot%\\System32"), std::wstring(root) + L"\\System32");
    CHECK_EQ(typed_text_clean(L"%NO_SUCH_VARIABLE_EP%\\x"), L"%NO_SUCH_VARIABLE_EP%\\x");
}

// ------------------------------------------------------------------
// media player queue

static void playlists() {
    CHECK(playlist_file(L"C:\\a\\list.M3U") && playlist_file(L"x.m3u8") && !playlist_file(L"x.m3u8.txt"));
    const std::wstring text =
        L"\xFEFF#EXTM3U\r\n"
        L"#EXTINF:183,Artist - Song\r\n"
        L"Song.mp3\r\n"
        L"\r\n"
        L"# a comment\n"
        L"sub/Other.flac\n"
        L"#EXTINF:-1,Radio\r\n"
        L"http://example.com/stream\r\n"
        L"..\\Up\\Track.mp3\r"
        L"\\Root\\R.mp3\r\n"
        L"E:\\Abs\\A.wav\r\n"
        L"file:///D:/Url%20Dir/U.mp3\r\n"
        L"\\\\server\\share\\./x/../S.mp3\r\n"
        L"#EXTINF:12.6 tvg-id=\"x\",Spaced title  \r\n"
        L"  T.ogg  ";
    auto e = playlist_parse(text, L"C:\\Music\\List");
    CHECK(e.size() == 9);
    if (e.size() == 9) {
        CHECK_EQ(e[0].path, L"C:\\Music\\List\\Song.mp3");
        CHECK_EQ(e[0].title, L"Artist - Song");
        CHECK(e[0].duration == 1830000000LL);
        CHECK_EQ(e[1].path, L"C:\\Music\\List\\sub\\Other.flac");
        CHECK(e[1].title.empty() && e[1].duration == -1);          // (the comment isn't a title)
        CHECK_EQ(e[2].path, L"http://example.com/stream");          // (a stream: as it is, with its title)
        CHECK_EQ(e[2].title, L"Radio");
        CHECK(e[2].duration == -1);
        CHECK_EQ(e[3].path, L"C:\\Music\\Up\\Track.mp3");
        CHECK(e[3].title.empty());
        CHECK_EQ(e[4].path, L"C:\\Root\\R.mp3");
        CHECK_EQ(e[5].path, L"E:\\Abs\\A.wav");
        CHECK_EQ(e[6].path, L"D:\\Url Dir\\U.mp3");
        CHECK_EQ(e[7].path, L"\\\\server\\share\\S.mp3");
        CHECK_EQ(e[8].path, L"C:\\Music\\List\\T.ogg");
        CHECK_EQ(e[8].title, L"Spaced title");
        CHECK(e[8].duration == 126000000LL);
    }
    CHECK(playlist_parse(L"", L"C:\\").empty());
    CHECK(playlist_parse(L"spotify:track:123\r\nftp://x/y.mp3\r\n", L"C:\\").empty());     // (other schemes)
    CHECK(media_url(L"HTTPS://x/y") && media_url(L"mms://x") && !media_url(L"http://") && !media_url(L"C:\\a.mp3"));
    CHECK(playlist_file(L"a.PLS") && playlist_file(L"a.wpl") && playlist_file(L"a.zpl") && playlist_file(L"a.asx") &&
          playlist_file(L"a.wax") && playlist_file(L"a.wvx") && playlist_file(L"a.xspf") && !playlist_file(L"a.xml"));
    CHECK(!playlist_file(L"http://radio.example/listen.pls"));     // (a web address: not opened as a file)

    // PLS: by number, not by order
    auto pls = playlist_parse_pls(L"[playlist]\r\nNumberOfEntries=3\r\nFile2=b.mp3\r\nTitle2=Bee\r\nLength2=61\r\n"
                                  L"File1=http://radio.example:8000/live\r\nTitle1=Live radio\r\nLength1=-1\r\n"
                                  L"Title3=no file\r\nVersion=2\r\n", L"C:\\M");
    CHECK(pls.size() == 2);
    if (pls.size() == 2) {
        CHECK_EQ(pls[0].path, L"http://radio.example:8000/live");
        CHECK_EQ(pls[0].title, L"Live radio");
        CHECK(pls[0].duration == -1);
        CHECK_EQ(pls[1].path, L"C:\\M\\b.mp3");
        CHECK(pls[1].duration == 610000000LL && pls[1].title == L"Bee");
    }
    // WPL / ZPL
    auto wpl = playlist_parse_xml(L"<?wpl version=\"1.0\"?><smil><head><title>Mix</title></head><body><seq>"
                                  L"<media src=\"..\\Other\\a &amp; b.mp3\" tid=\"{x}\"/>"
                                  L"<!-- <media src=\"commented.mp3\"/> -->"
                                  L"<media src='C:\\Abs\\c.wma'/></seq></body></smil>", L"C:\\M\\Lists");
    CHECK(wpl.size() == 2);
    if (wpl.size() == 2) {
        CHECK_EQ(wpl[0].path, L"C:\\M\\Other\\a & b.mp3");
        CHECK(wpl[0].title.empty());                                  // (the playlist's title isn't a track's)
        CHECK_EQ(wpl[1].path, L"C:\\Abs\\c.wma");
    }
    // ASX: the first of an entry's alternatives, its title; another playlist referred to
    auto asx = playlist_parse_xml(L"<ASX version=\"3.0\"><Title>Show</Title>"
                                  L"<Entry><Title>One</Title><Ref HREF=\"mms://media.example/one\"/><Ref href=\"http://media.example/one\"/></Entry>"
                                  L"<ENTRY><REF HREF=\"two.wma\" /></ENTRY>"
                                  L"<EntryRef href=\"more.asx\"/></ASX>", L"C:\\M");
    CHECK(asx.size() == 3);
    if (asx.size() == 3) {
        CHECK_EQ(asx[0].path, L"mms://media.example/one");
        CHECK_EQ(asx[0].title, L"One");
        CHECK_EQ(asx[1].path, L"C:\\M\\two.wma");
        CHECK_EQ(asx[2].path, L"C:\\M\\more.asx");
    }
    // XSPF: file URLs, percent-encoded relative ones, durations in ms, CDATA
    auto xspf = playlist_parse_xml(L"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                   L"<playlist version=\"1\" xmlns=\"http://xspf.org/ns/0/\"><title>Not a track</title><trackList>"
                                   L"<track><location>file:///D:/Music/A%20b.flac</location><title>Ay</title><duration>2500</duration></track>"
                                   L"<track><title><![CDATA[R&B]]></title><location>sub/Caf%C3%A9.mp3</location></track>"
                                   L"<track><title>no location</title></track>"
                                   L"</trackList></playlist>", L"C:\\M");
    CHECK(xspf.size() == 2);
    if (xspf.size() == 2) {
        CHECK_EQ(xspf[0].path, L"D:\\Music\\A b.flac");
        CHECK_EQ(xspf[0].title, L"Ay");
        CHECK(xspf[0].duration == 25000000LL);
        CHECK_EQ(xspf[1].path, L"C:\\M\\sub\\Caf\xE9.mp3");
        CHECK_EQ(xspf[1].title, L"R&B");
    }
    // the content over the extension
    CHECK(playlist_parse_any(L"\r\n[Playlist]\nFile1=x.mp3\n", L"C:\\", PlaylistKind::M3U).size() == 1);
    CHECK(playlist_parse_any(L"x.mp3\ny.mp3\n", L"C:\\", PlaylistKind::XML).size() == 2);
    CHECK(midi_file(L"a.MID") && midi_file(L"a.kar") && !midi_file(L"a.mp3") && cd_track_file(L"D:\\Track01.cda"));
    CHECK_EQ(playlist_parse(L"..\\..\\..\\x.mp3", L"C:\\a")[0].path, L"C:\\x.mp3");    // (not above the root)
    // long-path prefixes as the paths they are; devices not at all
    auto pre = playlist_parse(L"\\\\?\\D:\\a.mp3\n\\\\?\\UNC\\nas\\m\\b.mp3\n\\\\.\\pipe\\x\n\\\\?\\Volume{1}\\c.mp3\n", L"C:\\");
    CHECK(pre.size() == 2 && pre[0].path == L"D:\\a.mp3" && pre[1].path == L"\\\\nas\\m\\b.mp3");
    // a downloaded playlist: only its own server's UNC paths
    auto remote = playlist_parse(L"a.mp3\n\\\\evil\\s\\x.mp3\nfile://evil/s/y.mp3\n\\\\NAS\\m\\z.mp3\nhttp://radio/s\n", L"\\\\nas\\m\\");
    CHECK(remote.size() == 5);
    playlist_drop_remote(remote, L"\\\\nas\\m\\");
    CHECK(remote.size() == 3 && remote[0].path == L"\\\\nas\\m\\a.mp3" && remote[1].path == L"\\\\NAS\\m\\z.mp3");
    playlist_drop_remote(remote, L"C:\\Downloads\\");
    CHECK(remote.size() == 1 && remote[0].path == L"http://radio/s");
    {
        WCHAR tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring file = std::wstring(tmp) + L"ep-unit-motw.m3u";
        auto put = [](const std::wstring& path, const char* text) {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            DWORD n = 0;
            if (h != INVALID_HANDLE_VALUE) { WriteFile(h, text, (DWORD)strlen(text), &n, nullptr); CloseHandle(h); }
        };
        put(file, "a.mp3\r\n\\\\203.0.113.9\\s\\x.mp3\r\n");
        std::vector<PlaylistEntry> got;
        CHECK(playlist_load(file, got) && got.size() == 2);                 // (made here: as it is)
        put(file + L":Zone.Identifier", "[ZoneTransfer]\r\nZoneId=3\r\n");
        CHECK(playlist_load(file, got) && got.size() == 1);                 // (downloaded: no other server)
        DeleteFileW(file.c_str());
    }

    // written: relative inside the playlist's folder, #EXTINF where something is known
    std::vector<PlaylistEntry> w = {
        { L"C:\\Music\\List\\Song.mp3", L"Artist - Song", 1830000000LL },
        { L"c:\\music\\list\\Sub\\B.mp3", L"", -1 },
        { L"D:\\Else\\C.mp3", L"", 1234567890LL },
        { L"C:\\Music\\ListOther\\D.mp3", L"Two\nlines", -1 },
    };
    std::wstring out = playlist_write(w, L"C:\\Music\\List");
    CHECK_EQ(out, L"#EXTM3U\r\n"
                  L"#EXTINF:183,Artist - Song\r\nSong.mp3\r\n"
                  L"Sub\\B.mp3\r\n"
                  L"#EXTINF:123,\r\nD:\\Else\\C.mp3\r\n"
                  L"#EXTINF:-1,Two lines\r\nC:\\Music\\ListOther\\D.mp3\r\n");
    auto back = playlist_parse(out, L"C:\\Music\\List\\");
    CHECK(back.size() == 4 && back[1].path == L"C:\\Music\\List\\Sub\\B.mp3" && back[3].path == w[3].path);

    // bytes: .m3u8 UTF-8; .m3u ANSI where it can be
    std::wstring accented = L"#EXTM3U\r\nCaf\xE9.mp3\r\n", cjk = L"#EXTM3U\r\n\x65E5\x672C.mp3\r\n";
    CHECK(playlist_encode(accented, true) == "#EXTM3U\r\nCaf\xC3\xA9.mp3\r\n");
    CHECK(playlist_encode(cjk, true) == "#EXTM3U\r\n\xE6\x97\xA5\xE6\x9C\xAC.mp3\r\n");
    if (GetACP() == 1252) CHECK(playlist_encode(accented, false) == "#EXTM3U\r\nCaf\xE9.mp3\r\n");
    CHECK(playlist_encode(cjk, false) == playlist_encode(cjk, true) || GetACP() == 932);    // (not in the code page: UTF-8)
    CHECK_EQ(ini_decode(playlist_encode(accented, false)), accented);
}

// ------------------------------------------------------------------
// picture editor objects

static void shapes() {
    Shape r;
    r.kind = ShapeKind::Rect;
    shape_span(r, 50, 40, 10, 20, false);                  // (dragged up and left)
    CHECK(r.x0 == 10 && r.y0 == 20 && r.x1 == 50 && r.y1 == 40);
    Shape sq;
    shape_span(sq, 10, 10, 40, 20, true);                   // Shift: a square, towards the drag
    CHECK(sq.x1 - sq.x0 == 30 && sq.y1 - sq.y0 == 30 && sq.y0 == 10);
    shape_span(sq, 10, 10, -20, 5, true);
    CHECK(sq.x0 == -20 && sq.x1 == 10 && sq.y0 == -20 && sq.y1 == 10);

    double x, y;
    shape_handle_pos(r, 3, x, y);
    CHECK(x == 50 && y == 30);
    CHECK(shape_handle_at(r, 11, 21, 3) == 0);
    CHECK(shape_handle_at(r, 30, 41, 3) == 5);
    CHECK(shape_handle_at(r, 30, 30, 3) == -1);
    Shape t = r;
    t.kind = ShapeKind::Text;
    CHECK(shape_handle_at(t, 11, 21, 3) == -1);             // (text: sized by its text size)

    // hits: inside, the outline's width and the tolerance around it
    r.width = 4;
    CHECK(shape_hit(r, 30, 30, 0) && shape_hit(r, 51.5, 30, 0) && !shape_hit(r, 53, 30, 0) && shape_hit(r, 53, 30, 2));
    Shape e = r;
    e.kind = ShapeKind::Ellipse;
    e.width = 0;
    CHECK(shape_hit(e, 30, 30, 0) && shape_hit(e, 10.5, 30, 0));
    CHECK(!shape_hit(e, 11, 21, 0));                        // (the corner of its box isn't the ellipse)
    std::vector<Shape> v = { r, e };
    CHECK(shapes_hit(v, 30, 30, 0) == 1);                   // the topmost
    CHECK(shapes_hit(v, 11, 21, 0) == 0);
    CHECK(shapes_hit(v, 200, 200, 2) == -1);

    shape_move(r, 5, -5);
    CHECK(r.x0 == 15 && r.x1 == 55 && r.y0 == 15 && r.y1 == 35);

    // resizing: the opposite side stays; past it, the other handle is held
    Shape s;
    shape_span(s, 0, 0, 100, 50, false);
    CHECK(shape_resize(s, 4, 120, 60, false) == 4 && s.x1 == 120 && s.y1 == 60 && s.x0 == 0);
    CHECK(shape_resize(s, 3, -20, 999, false) == 7 && s.x0 == -20 && s.x1 == 0 && s.y1 == 60);
    CHECK(shape_resize(s, 1, 999, 80, false) == 5 && s.y0 == 60 && s.y1 == 80 && s.x0 == -20);
    shape_span(s, 0, 0, 100, 50, false);
    CHECK(shape_resize(s, 0, 150, 70, false) == 4 && s.x0 == 100 && s.x1 == 150 && s.y0 == 50 && s.y1 == 70);
    shape_span(s, 0, 0, 100, 50, false);
    CHECK(shape_resize(s, 4, 80, 20, true) == 4 && s.x1 == 80 && s.y1 == 80);

    Shape arrow;
    arrow.kind = ShapeKind::Arrow;
    shape_span(arrow, 100, 80, 20, 20, false);
    CHECK(arrow.x0 == 100 && arrow.y0 == 80 && arrow.x1 == 20 && arrow.y1 == 20);
    CHECK(shape_handle_count(arrow) == 2 && shape_handle_at(arrow, 100, 80, 2) == 0 &&
          shape_handle_at(arrow, 20, 20, 2) == 1 && shape_handle_at(arrow, 60, 50, 2) == -1);
    CHECK(shape_hit(arrow, 60, 50, 0) && !shape_hit(arrow, 60, 25, 0));
    CHECK(shape_resize(arrow, 1, 150, 80, false) == 1 && arrow.x0 == 100 && arrow.x1 == 150);
    CHECK(shape_hit(arrow, 135, 87, 0) && shape_hit(arrow, 135, 73, 0) && !shape_hit(arrow, 145, 87, 0));
    CHECK(shape_resize(arrow, 0, 100, 70, true) == 0 && std::abs(arrow.y0 - 80) < 1e-9 &&
          arrow.x0 < 100 && arrow.x1 == 150);
    shape_move(arrow, -10, 5);
    CHECK(shape_handle_at(arrow, 140, 85, 0) == 1);
    shape_span(arrow, 10, 10, 10, 10, false);
    CHECK(shape_arrow_head(arrow).shaftWidth == 0 && !shape_hit(arrow, 100, 100, 0));

    Shape stroke = shape_stroke({{10, 10}, {40, 10}, {40, 35}});
    CHECK(shape_hit(stroke, 20, 10, 0) && shape_hit(stroke, 40, 25, 0));
    CHECK(!shape_hit(stroke, 20, 22, 0) && shape_handle_count(stroke) == 0);
    const Shape original = stroke;
    shape_move(stroke, 50, -5);
    CHECK(stroke.points == original.points && shape_hit(stroke, 70, 5, 0));
    CHECK(!shape_hit(stroke, 20, 10, 0) && shape_hit(original, 20, 10, 0));
    CHECK(shape_hit(shape_stroke({{4, 8}}), 4, 8, 0));
    CHECK(!shape_hit(shape_stroke({}), 0, 0, 0));

    // numbered badges: a disc round the click, numbered one past the highest there
    std::vector<Shape> marks = { r };
    CHECK(shapes_next_badge(marks) == 1);
    Shape b1 = shape_badge(100, 100, shapes_next_badge(marks), 20);
    CHECK(b1.kind == ShapeKind::Badge && b1.number == 1 && b1.fill);
    CHECK(b1.x0 == 84 && b1.x1 == 116 && b1.y0 == 84 && b1.y1 == 116);      // (radius 0.8 x size)
    marks.push_back(b1);
    marks.push_back(shape_badge(200, 100, shapes_next_badge(marks), 20));
    CHECK(marks.back().number == 2 && shapes_next_badge(marks) == 3);
    marks[1].number = 9;                                    // (changed by hand: the next follows it)
    CHECK(shapes_next_badge(marks) == 10);
    CHECK(shape_hit(b1, 100, 100, 0) && shape_hit(b1, 115, 100, 0) && !shape_hit(b1, 114, 114, 0));
    CHECK(shape_handle_count(b1) == 0 && shape_handle_at(b1, 84, 84, 3) == -1);
    Shape b12 = shape_badge(50, 50, 12, 20);                // two digits: wider, the same centre
    CHECK(b12.x1 - b12.x0 > b1.x1 - b1.x0 && b12.x0 + b12.x1 == 100 && b12.y1 - b12.y0 == b12.x1 - b12.x0);
    b12.number = 3;
    shape_badge_fit(b12);
    CHECK(b12.x0 == 34 && b12.x1 == 66);
    shape_move(b12, 10, 0);
    CHECK(shape_hit(b12, 60, 50, 0) && !shape_hit(b12, 30, 50, 0));
}

// the picture editor's Resize: the dialog's sizes, and the objects scaled with the picture
static void picture_resize() {
    // percent <-> pixels
    CHECK(resize_px_from_percent(1920, 50) == 960);
    CHECK(resize_px_from_percent(1081, 50) == 541);         // (540.5: rounded)
    CHECK(resize_px_from_percent(3, 10) == 1);              // (never below one pixel)
    CHECK(resize_px_from_percent(800, 250) == 2000);
    CHECK(resize_percent_from_px(1920, 960) == 50);
    CHECK(resize_percent_from_px(1920, 1600) == 83);
    CHECK(resize_percent_from_px(0, 10) == 100);
    // the aspect ratio kept: the other side from the one typed
    CHECK(resize_other_side(960, 1920, 1080) == 540);       // width typed: the height
    CHECK(resize_other_side(540, 1080, 1920) == 960);       // height typed: the width
    CHECK(resize_other_side(1000, 1920, 1080) == 563);      // (562.5: rounded)
    CHECK(resize_other_side(1, 4000, 10) == 1);             // (a thin strip stays one pixel)
    CHECK(resize_other_side(100, 0, 50) == 100);
    // the sizes made
    CHECK(resize_size_ok(1, 1) && resize_size_ok(kResizeMaxSide, 100));
    CHECK(!resize_size_ok(0, 10) && !resize_size_ok(10, -1) && !resize_size_ok(kResizeMaxSide + 1, 10));
    CHECK(!resize_size_ok(20000, 20000));                   // (400 megapixels)
    CHECK(resize_size_ok(12000, 10000));

    // the objects: places, line widths and text sizes with the picture
    Shape r;
    r.kind = ShapeKind::Rect;
    r.x0 = 10; r.y0 = 20; r.x1 = 50; r.y1 = 40;
    r.width = 4;
    shape_scale(r, 0.5, 0.5);
    CHECK(r.x0 == 5 && r.y0 == 10 && r.x1 == 25 && r.y1 == 20 && r.width == 2);
    Shape a;
    a.kind = ShapeKind::Arrow;
    a.x0 = 100; a.y0 = 10; a.x1 = 0; a.y1 = 90;             // (tail and tip: not an ordered box)
    a.width = 6;
    shape_scale(a, 2, 2);
    CHECK(a.x0 == 200 && a.y0 == 20 && a.x1 == 0 && a.y1 == 180 && a.width == 12);
    // not in proportion: places each way, widths by the mean of the two
    Shape e;
    e.kind = ShapeKind::Ellipse;
    e.x0 = 10; e.y0 = 10; e.x1 = 20; e.y1 = 20;
    e.width = 4;
    shape_scale(e, 2, 0.5);
    CHECK(e.x0 == 20 && e.x1 == 40 && e.y0 == 5 && e.y1 == 10 && e.width == 4);
    // a stroke: its points and the offset it was moved by, its box with them
    Shape st = shape_stroke({ { 0, 0 }, { 10, 20 } });
    shape_move(st, 4, 6);
    auto before = st.points;
    shape_scale(st, 3, 3);
    CHECK(st.points != before && (*before)[1].x == 10);     // (the undo step keeps the old points)
    CHECK((*st.points)[1].x == 30 && (*st.points)[1].y == 60 && st.offset.x == 12 && st.offset.y == 18);
    CHECK(st.x0 == 12 && st.y0 == 18 && st.x1 == 42 && st.y1 == 78);
    CHECK(shape_hit(st, 42, 78, 0.5) && !shape_hit(st, 14, 78, 0.5));
    // a badge: a disc round its new centre, its number at the size scaled
    Shape b = shape_badge(100, 100, 1, 20);
    shape_scale(b, 0.5, 0.5);
    CHECK(b.size == 10 && b.x0 + b.x1 == 100 && b.y0 + b.y1 == 100 && b.x1 - b.x0 == 16);
    Shape b2 = shape_badge(100, 100, 1, 20);
    shape_scale(b2, 2, 0.5);                                // (still round)
    CHECK(b2.size == 20 && b2.x0 + b2.x1 == 400 && b2.y0 + b2.y1 == 100 && b2.x1 - b2.x0 == b2.y1 - b2.y0);
    // text: its place and size (its box is measured again by the editor)
    Shape t;
    t.kind = ShapeKind::Text;
    t.x0 = 30; t.y0 = 40; t.x1 = 90; t.y1 = 64;
    t.size = 24;
    shape_scale(t, 1.5, 1.5);
    CHECK(t.x0 == 45 && t.y0 == 60 && t.size == 36);
    // nonsense factors: nothing changes
    Shape same = r;
    shape_scale(same, 0, 1);
    CHECK(same.x0 == r.x0 && same.width == r.width);
}

static std::vector<std::wstring> names(int n, int from = 0) {
    std::vector<std::wstring> v;
    for (int i = 0; i < n; ++i) v.push_back(L"f" + std::to_wstring(from + i));
    return v;
}

static void queue_order() {
    PlayQueue q;
    CHECK(q.current() == -1 && q.next(false) == -1 && q.previous() == -1);
    q.replace(names(3));
    CHECK(q.current() == 0 && q.next(false) == 1 && q.previous() == -1);
    q.set_current(2);
    CHECK(q.next(true) == -1);                             // the end: done
    q.repeat = Repeat::All;
    CHECK(q.next(true) == 0);                              // wraps
    q.set_current(0);
    CHECK(q.previous() == 2);
    q.repeat = Repeat::One;
    CHECK(q.next(true) == 0);                              // ended by itself: again
    CHECK(q.next(false) == 1);                             // Next: the next one
    CHECK(q.append(names(2, 3)) == 3 && q.size() == 5 && q.current() == 0);
    q.set_current(7);
    CHECK(q.current() == -1);
    CHECK(q.next(false) == 0);                             // nothing current: the first
}

static void queue_remove() {
    PlayQueue q;
    q.replace(names(5));
    q.set_current(2);
    CHECK(!q.remove({ 0 }));                               // before the current one
    CHECK(q.current() == 1 && q.entries()[1].path == L"f2");
    CHECK(q.remove({ 1, 2 }));                             // the current one and the next
    CHECK(q.size() == 2 && q.current() == 1 && q.entries()[1].path == L"f4");
    CHECK(q.remove({ 1 }));                                // the last: none current
    CHECK(q.current() == -1 && q.size() == 1);
    CHECK(!q.remove({ 9, -1 }));                           // out of range: nothing
    q.clear();
    CHECK(q.empty() && q.current() == -1);
}

static std::wstring paths_of(const PlayQueue& q) {
    std::wstring s;
    for (auto& e : q.entries()) s += e.path.substr(1) + L" ";
    return s;
}

static void queue_move() {
    PlayQueue q;
    q.replace(names(6));
    q.set_current(2);
    unsigned id2 = q.at(2).id;
    CHECK(q.move({ 4, 1 }, 0) == 0);                       // to the top, in their order
    CHECK_EQ(paths_of(q), std::wstring(L"1 4 0 2 3 5 "));
    CHECK(q.current() == 3 && q.at(3).id == id2);          // the current one goes along
    CHECK(q.next(false) == 4 && q.previous() == 2);        // the order: as listed
    CHECK(q.move({ 0 }, 6) == 5);                          // to the end
    CHECK_EQ(paths_of(q), std::wstring(L"4 0 2 3 5 1 "));
    CHECK(q.move({ 1, 2 }, 4) == 2);                       // down, before what was row 4
    CHECK_EQ(paths_of(q), std::wstring(L"4 3 0 2 5 1 "));
    CHECK(q.move({ 3 }, 3) == 3 && q.move({ 3 }, 4) == 3);  // where it is: stays
    CHECK_EQ(paths_of(q), std::wstring(L"4 3 0 2 5 1 "));
    CHECK(q.move({ 9, -1 }, 0) == -1);                     // none: nothing
    // into another queue: ids kept; copies: new ones
    PlayQueue b;
    b.replace(names(2, 10));
    b.set_current(1);
    std::vector<QueueEntry> e{ q.at(0), q.at(1) };
    CHECK(b.insert(1, e, false) == 1);
    CHECK_EQ(paths_of(b), std::wstring(L"10 4 3 11 "));
    CHECK(b.at(1).id == q.at(0).id && b.current() == 3 && b.next(false) == -1);
    CHECK(b.insert(99, e, true) == 4 && b.size() == 6 && b.at(4).id != q.at(0).id && b.at(4).path == q.at(0).path);
    // shuffled: the play order kept, every entry still in it once
    PlayQueue s;
    s.seed(3);
    s.replace(names(10));
    s.set_current(4);
    s.set_shuffle(true);
    std::vector<unsigned> order;
    for (int i = s.current(), n = 0; i >= 0 && n < 20; i = s.next(false), ++n) { order.push_back(s.at(i).id); s.set_current(i); }
    s.set_current(s.index_of(order[0]));
    s.move({ 0, 9, 5 }, 3);
    std::vector<unsigned> after;
    for (int i = s.current(), n = 0; i >= 0 && n < 20; i = s.next(false), ++n) { after.push_back(s.at(i).id); s.set_current(i); }
    CHECK(after == order);
    s.set_current(s.index_of(order[0]));
    s.insert(2, e, true);
    int n = 0;
    for (int i = s.current(); i >= 0 && n < 20; i = s.next(false), ++n) s.set_current(i);
    CHECK(n == 12);
}

static void queue_shuffle() {
    PlayQueue q;
    q.seed(7);
    q.replace(names(20));
    q.set_current(5);
    q.set_shuffle(true);
    CHECK(q.current() == 5 && q.previous() == -1);         // the current one leads
    // every entry exactly once, following Next from the current one
    std::vector<bool> seen(20, false);
    int n = 0;
    for (int i = q.current(); i >= 0 && n < 25; i = q.next(false), ++n) {
        CHECK(!seen[(size_t)i]);
        seen[(size_t)i] = true;
        q.set_current(i);
    }
    CHECK(n == 20);
    // added while shuffled: still each one once, all after the current one
    q.set_current(5);
    q.append(names(5, 20));
    std::fill(seen.begin(), seen.end(), false);
    seen.resize(25, false);
    n = 0;
    for (int i = q.current(); i >= 0 && n < 30; i = q.next(false), ++n) {
        CHECK(!seen[(size_t)i]);
        seen[(size_t)i] = true;
        q.set_current(i);
    }
    CHECK(n == 25);
    q.set_current(3);
    q.set_shuffle(false);
    CHECK(q.current() == 3 && q.next(false) == 4 && q.previous() == 2);
    q.set_shuffle(true);
    q.remove({ 0, 1, 2 });                                 // removal keeps the order consistent
    CHECK(q.current() == 0);
    n = 0;
    for (int i = q.current(); i >= 0 && n < 30; i = q.next(false), ++n) q.set_current(i);
    CHECK(n == 22);
    // one picked further on in a shuffled order: the ones it jumped over still play after it;
    // Previous from there leads back to the one that was playing
    {
        PlayQueue j;
        j.seed(3);
        j.replace(names(20));
        j.set_current(0);
        j.set_shuffle(true);
        PlayQueue walk = j;                                  // (the tenth in its order, found on a copy)
        int ahead = 0;
        for (int k = 0; k < 10; ++k) { ahead = walk.next(false); walk.set_current(ahead); }
        PlayQueue plain = j;                                  // (Next / Previous: no reorder)
        plain.set_current(ahead);
        CHECK(plain.previous() != 0);
        j.pick(ahead);
        CHECK(j.previous() == 0);
        int played = 0;
        for (int i = j.current(); i >= 0 && played < 25; i = j.next(false), ++played) j.set_current(i);
        CHECK(played == 19);
    }
    // ids: none shared between queues (the tags read find their entry in any of them)
    PlayQueue a, b;
    a.replace(names(2));
    b.replace(names(2));
    CHECK(a.at(0).id != b.at(0).id && a.at(1).id != b.at(1).id && b.index_of(a.at(0).id) == -1);
}

static void player_sessions() {
    PlayerSession s;
    s.active = 1;
    QueueState a;
    a.name = L" Mix = [one]; \"two\" ";
    a.current = 1;
    a.entries = { { L"C:\\Music\\a = b; [c].mp3", L"Title\twith a tab", 1234567 },
                  { L"https://radio.example.com/live?x=1", L"", -1 },
                  { L"D:\\x.flac", L"two\r\nlines", -1 } };
    QueueState b;
    b.name = L"Queue 2";
    s.queues = { a, b };
    PlayerSession r = player_session_parse(player_session_serialize(s));
    CHECK(r.active == 1 && r.queues.size() == 2);
    if (r.queues.size() == 2) {
        CHECK_EQ(r.queues[0].name, a.name);
        CHECK(r.queues[0].current == 1 && r.queues[0].entries.size() == 3);
        if (r.queues[0].entries.size() == 3) {
            CHECK_EQ(r.queues[0].entries[0].path, a.entries[0].path);
            CHECK_EQ(r.queues[0].entries[0].title, L"Title\twith a tab");
            CHECK(r.queues[0].entries[0].duration == 1234567);
            CHECK_EQ(r.queues[0].entries[1].path, a.entries[1].path);
            CHECK(r.queues[0].entries[1].title.empty() && r.queues[0].entries[1].duration == -1);
            CHECK_EQ(r.queues[0].entries[2].title, L"two  lines");
        }
        CHECK_EQ(r.queues[1].name, L"Queue 2");
        CHECK(r.queues[1].entries.empty() && r.queues[1].current == -1);
    }
    // nothing, or nonsense: defaults
    r = player_session_parse(L"");
    CHECK(r.queues.empty() && r.active == 0);
    r = player_session_parse(L"[player]\r\nactive=7\r\n[queue1]\r\ncurrent=5\r\n1=\r\n2=a.mp3\t\r\nx=b.mp3\r\n[queue3]\r\n1=c.mp3\r\n");
    CHECK(r.queues.size() == 1 && r.active == 0);
    if (r.queues.size() == 1) CHECK(r.queues[0].entries.size() == 1 && r.queues[0].current == -1 && r.queues[0].name.empty());
}

static void media_text() {
    CHECK_EQ(fmt_duration(-1), L"");
    CHECK_EQ(fmt_duration(0), L"0:00");
    CHECK_EQ(fmt_duration(1870000000LL), L"3:07");
    CHECK_EQ(fmt_duration(37230000000LL), L"1:02:03");
    CHECK(media_extension_excluded(L".M3U") && media_extension_excluded(L".xspf") && !media_extension_excluded(L".mid"));
    CHECK(!media_extension_excluded(L".mp3"));
    CHECK(!media_file_playable(L"C:\\x\\notes.txt"));
    CHECK(!media_file_playable(L"C:\\x\\list.m3u"));
    CHECK(!media_file_playable(L"C:\\x\\noextension"));
    std::vector<std::wstring> paths = { L"C:\\a.mp3", L"\\\\srv\\share\\b c.mkv", L"D:\\Sta\x17E" L"en\xE9\\x.wav" };
    std::wstring packed = pack_paths(paths);
    auto back = unpack_paths(packed.data(), packed.size());
    CHECK(back == paths);
    CHECK(unpack_paths(L"C:\\a\0\0C:\\b", 10).size() == 2);   // empty parts dropped, no final NUL
    CHECK(unpack_paths(nullptr, 5).empty());
}

// ------------------------------------------------------------------
// now playing: the album cover, the spectrogram, formats, Opus in MP4

static void cover_pick() {
    CHECK(pick_cover({}) == -1);
    CHECK(is_image_name(L"Cover.JPG") && is_image_name(L"a.webp") && !is_image_name(L"cover.txt") && !is_image_name(L"jpg"));
    // the names first, in their order, whatever the sizes
    CHECK(pick_cover({ { L"back.jpg", 900000 }, { L"Folder.jpg", 1000 }, { L"cover.png", 500 } }) == 2);
    CHECK(pick_cover({ { L"back.jpg", 900000 }, { L"folder.jpg", 1000 } }) == 1);
    CHECK(pick_cover({ { L"AlbumArtSmall.jpg", 10 }, { L"AlbumArt_{X}_Large.jpg", 20 }, { L"x.png", 99 } }) == 1);
    CHECK(pick_cover({ { L"cover.jpg", 10 }, { L"Cover.png", 20 } }) == 1);       // two covers: the bigger
    CHECK(pick_cover({ { L"covers.jpg", 10 }, { L"discover.jpg", 30 }, { L"scan.png", 20 } }) == 1);   // not names: the biggest
    CHECK(pick_cover({ { L"notes.txt", 1 << 20 }, { L"a.gif", 5 } }) == 1);       // pictures only
    CHECK(pick_cover({ { L"notes.txt", 1 } }) == -1);
}

static void spectrum_math() {
    const int rate = 48000, n = 4096;
    SpectrumMath m(n, rate, 160, 40, 18000);
    CHECK(m.size() == n && m.bands() == 160);
    CHECK(m.band_freq(0) > 39 && m.band_freq(0) < 45 && m.band_freq(159) > 16000 && m.band_freq(159) <= 18000);
    for (int b = 1; b < 160; ++b) CHECK(m.band_freq(b) > m.band_freq(b - 1));
    std::vector<float> s(n, 0.0f);
    std::vector<uint8_t> col(160);
    m.column(s.data(), col.data());
    CHECK(*std::max_element(col.begin(), col.end()) == 0);           // silence: nothing
    for (double hz : { 100.0, 1000.0, 10000.0 }) {
        for (int i = 0; i < n; ++i) s[i] = 0.5f * (float)std::sin(2 * 3.14159265358979 * hz * i / rate);
        m.column(s.data(), col.data());
        int peak = (int)(std::max_element(col.begin(), col.end()) - col.begin());
        CHECK(m.band_freq(peak) > hz / 1.1 && m.band_freq(peak) < hz * 1.1);
        CHECK(col[peak] > 200);                                       // -6 dBFS: near the top
        CHECK(col[0] < col[peak] / 2 && col[159] < col[peak] / 2);   // far from it: well below (a little leaks)
    }
}

static void loudness() {
    // BS.1770's reference: a 1 kHz sine of amplitude A in one channel reads 20 log A - 3.01 LUFS
    const unsigned rate = 44100;
    auto sine = [&](double amp, unsigned ch, double secs) {
        std::vector<float> v((size_t)(rate * secs) * ch);
        for (size_t i = 0; i < v.size() / ch; ++i)
            for (unsigned c = 0; c < ch; ++c) v[i * ch + c] = (float)(amp * std::sin(2 * 3.14159265358979 * 1000 * i / rate));
        return v;
    };
    auto about = [](double a, double b) { return std::fabs(a - b) < 0.2; };
    {
        LoudnessMeter m(rate, 1);
        auto s = sine(0.1, 1, 3);
        m.add(s.data(), s.size());
        CHECK(about(m.lufs(), -23.01));
    }
    {
        LoudnessMeter m(48000, 2);                         // two channels: their sum (+3 dB)
        std::vector<float> s(48000 * 2 * 3);
        for (size_t i = 0; i < s.size() / 2; ++i)
            s[2 * i] = s[2 * i + 1] = (float)(0.1 * std::sin(2 * 3.14159265358979 * 1000 * i / 48000));
        m.add(s.data(), s.size() / 2);
        CHECK(about(m.lufs(), -20.0));
    }
    {
        // silence between: gated out (the blocks partly over the tone count: -23.35)
        LoudnessMeter m(rate, 1);
        auto s = sine(0.1, 1, 2);
        std::vector<float> quiet(rate * 5, 0.0f);
        m.add(s.data(), s.size());
        m.add(quiet.data(), quiet.size());
        m.add(s.data(), s.size());
        CHECK(about(m.lufs(), -23.35));
    }
    {
        LoudnessMeter m(rate, 1);                          // excerpts (cut between): the same
        auto loud = sine(0.1, 1, 1), soft = sine(0.05, 1, 1);
        m.add(loud.data(), loud.size());
        m.cut();
        m.add(soft.data(), soft.size());
        double l = m.lufs();
        CHECK(l > -29.1 && l < -23.0);                     // (between the two; the softer one isn't 10 LU under)
        LoudnessMeter none(rate, 1);
        CHECK(!std::isfinite(none.lufs()));
        std::vector<float> zero(rate * 2, 0.0f);
        none.add(zero.data(), zero.size());
        CHECK(!std::isfinite(none.lufs()));
        none.add(loud.data(), 1000);                       // (under 400 ms: no block)
        CHECK(!std::isfinite(none.lufs()));
    }
    CHECK(about(loudness_gain_db(-9.0), -5.0));
    CHECK(about(loudness_gain_db(-60.0), 12.0));            // (a boost has its limit)
    CHECK(about(loudness_gain_db(-HUGE_VAL), 0.0));
    CHECK(about(loudness_gain_db(NAN), 0.0));
}

static void visuals() {
    auto about = [](double a, double b) { return std::fabs(a - b) < 1e-4; };
    // the samples ring: the newest kept, a gap and what isn't held read as silence
    SampleRing ring(8);
    const float a[5] = { 1, 2, 3, 4, 5 };
    ring.put(100, a, 5);                               // samples 100..104
    float out[6];
    CHECK(ring.get(105, out, 3) == 3 && out[0] == 3 && out[2] == 5);
    CHECK(ring.get(106, out, 3) == 2 && out[0] == 4 && out[2] == 0);     // (past the end: 0)
    CHECK(ring.get(101, out, 3) == 1 && out[0] == 0 && out[2] == 1);     // (before the start: 0)
    ring.put(107, a, 2);                               // a gap (105, 106), then 107..108
    CHECK(ring.end() == 109);
    CHECK(ring.get(109, out, 4) == 4 && out[0] == 0 && out[1] == 0 && out[2] == 1 && out[3] == 2);
    CHECK(ring.get(109, out, 6) == 6 && out[0] == 4 && out[1] == 5);    // (8 held: 101..108)
    CHECK(ring.get(101, out, 1) == 0);                 // (overwritten)
    ring.put(102, a, 3);                               // older than kept: written over in place
    CHECK(ring.end() == 109);
    ring.put(5000, a, 2);                              // a jump (a seek): from there on
    CHECK(ring.end() == 5002 && ring.get(5002, out, 3) == 2 && out[0] == 0 && out[1] == 1);
    const float many[20] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19 };
    SampleRing small(4);
    small.put(0, many, 20);                            // more than it holds: the last 4
    CHECK(small.get(20, out, 4) == 4 && out[0] == 16 && out[3] == 19);
    SampleRing early(8);
    early.put(-3, a, 5);                               // (a time before the start: only 0..1 kept)
    CHECK(early.end() == 2 && early.get(2, out, 2) == 2 && out[0] == 4 && out[1] == 5);
    early.put(-9, a, 5);                               // (all before it: nothing)
    CHECK(early.end() == 2);
    // a band's intensity to a level: -62 dB and less nothing, -12 dB and more all
    CHECK(vis_level(0) == 0.0f);
    CHECK(vis_level(255) == 1.0f);
    CHECK(about(vis_level(255 * (80 - 37) / 80.0f), 0.5));           // (-37 dB: half)
    // bars from bands: the loudest of each share; more bars than bands: between two
    const float bands[8] = { 0.1f, 0.9f, 0.2f, 0.3f, 0.4f, 0.0f, 0.5f, 0.6f };
    float bars[4];
    vis_bars(bands, 0, 8, bars, 4);
    CHECK(bars[0] == 0.9f && bars[1] == 0.3f && bars[2] == 0.4f && bars[3] == 0.6f);
    vis_bars(bands, 2, 6, bars, 2);                    // (only bands 2..5)
    CHECK(bars[0] == 0.3f && bars[1] == 0.4f);
    float fine[8];
    vis_bars(bands, 0, 2, fine, 4);                    // 2 bands, 4 bars: 0.1 .. 0.9 in steps
    CHECK(about(fine[0], 0.1) && about(fine[1], 0.3) && about(fine[2], 0.7) && about(fine[3], 0.9));
}

// the visualizations' beats: a track's bass drum found frame by frame, nothing else
static void beats() {
    const unsigned rate = 44100;
    const double pi = 3.14159265358979323846;
    // a band's loudness: a full-scale sine is -3 dB; out of the band, far less
    std::vector<float> tone(4096);
    for (size_t i = 0; i < tone.size(); ++i) tone[i] = (float)std::sin(2 * pi * 1000 * i / rate);
    CHECK(std::fabs(band_db(tone.data(), tone.size(), 1024, rate, 20000, false) + 3) < 0.5);
    CHECK(band_db(tone.data(), tone.size(), 1024, rate, 150, false) < -30);
    CHECK(band_db(tone.data(), tone.size(), 1024, rate, 4000, true) < -20);
    std::vector<float> none(2048, 0.0f);
    CHECK(band_db(none.data(), none.size(), 1024, rate, 150, false) == -120);
    // 20 s at 124 BPM: a kick on each beat, hi-hats on the eighths, a bass line and a pad throughout
    const double period = 60.0 / 124, secs = 20;
    std::vector<float> kick((size_t)(rate * secs)), hats(kick.size()), drone(kick.size());
    uint32_t seed = 1;
    auto noise = [&] { seed = seed * 1664525 + 1013904223; return (float)((seed >> 8) / 8388608.0 - 1); };
    for (size_t i = 0; i < kick.size(); ++i) {
        double t = (double)i / rate, k = std::fmod(t, period), e = std::fmod(t, period / 2);
        kick[i] = (float)(0.7 * std::exp(-k / 0.12) * std::sin(2 * pi * (50 * k + 60 * 0.03 * (1 - std::exp(-k / 0.03)))));
        hats[i] = (float)(0.3 * std::exp(-e / 0.03) * noise());
        drone[i] = (float)(0.25 * std::sin(2 * pi * 55 * t) + 0.1 * std::sin(2 * pi * 220 * t));
    }
    // the beats found in a mix, the bass's loudness given at `fps`; their times
    auto found = [&](bool withKick, bool withHats, bool withDrone, double fps) {
        std::vector<float> mix(kick.size());
        for (size_t i = 0; i < mix.size(); ++i)
            mix[i] = (withKick ? kick[i] : 0) + (withHats ? hats[i] : 0) + (withDrone ? drone[i] : 0);
        BeatDetector d;
        std::vector<double> at;
        for (double t = 1 / fps; t < secs; t += 1 / fps) {
            size_t end = (size_t)(t * rate);
            if (end < 2048) continue;
            if (d.update(band_db(mix.data() + end - 2048, 2048, rate / 40, rate, 150, false), (float)(1 / fps))) at.push_back(t);
        }
        return at;
    };
    for (double fps : { 60.0, 144.0 }) {
        std::vector<double> at = found(true, true, true, fps);
        int expected = 0, late = 0;
        for (double t = 2; t < secs - 0.1; t += period) ++expected;
        int got = 0;
        for (double t : at) {
            if (t < 2) continue;
            ++got;
            double since = std::fmod(t, period);    // (just after a kick starts)
            if (since > 0.06) ++late;
        }
        CHECK(std::abs(got - expected) <= 1);
        CHECK(late == 0);
    }
    // no kick: the hi-hats and the bass line aren't beats
    CHECK(found(false, true, true, 60).size() <= 1);
    CHECK(found(false, false, true, 60).size() <= 1);
}

static void formats() {
    CHECK_EQ(audio_format_name(0x55), L"MP3");
    CHECK_EQ(audio_format_name(0x1610), L"AAC");
    CHECK_EQ(audio_format_name(0xF1AC), L"FLAC");
    CHECK_EQ(audio_format_name(0x704F), L"Opus");
    CHECK_EQ(audio_format_name(0x4F707573), L"Opus");      // ('Opus' as the MP4 file gives it)
    CHECK_EQ(audio_format_name(1), L"PCM");
    CHECK_EQ(audio_format_name(0x12345678), L"");
    CHECK_EQ(fmt_sample_rate(44100), L"44.1 kHz");
    CHECK_EQ(fmt_sample_rate(48000), L"48 kHz");
    CHECK_EQ(fmt_sample_rate(0), L"");
    CHECK_EQ(fmt_channels(1), L"Mono");
    CHECK_EQ(fmt_channels(2), L"Stereo");
    CHECK_EQ(fmt_channels(6), L"5.1");
    CHECK_EQ(fmt_channels(0), L"");
    CHECK_EQ(fmt_bitrate(320000), L"320 kbps");
    CHECK_EQ(fmt_bitrate(0), L"");
    CHECK_EQ(fmt_file_size(512), L"512 bytes");
    CHECK_EQ(fmt_file_size(4404019), L"4.2 MB");
}

static void opus_head() {
    // an MP4 'Opus' sample entry's tail with its 'dOps' box (as in a real file): version 0,
    // 2 channels, pre-skip 312, 48000 Hz, gain 0, mapping family 0
    const uint8_t desc[] = { 0, 0, 0, 19, 'd', 'O', 'p', 's', 0, 2, 0x01, 0x38, 0, 0, 0xBB, 0x80, 0, 0, 0 };
    uint8_t h[19]{};
    CHECK(opus_head_from_dops(desc, sizeof(desc), h));
    const uint8_t want[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0 };
    CHECK(std::equal(h, h + 19, want));
    CHECK(!opus_head_from_dops(desc, sizeof(desc) - 1, h));            // cut short
    uint8_t surround[sizeof(desc)];
    std::copy(desc, desc + sizeof(desc), surround);
    surround[18] = 1;                                                   // mapping family 1: not converted
    CHECK(!opus_head_from_dops(surround, sizeof(surround), h));
    const uint8_t none[] = { 0, 0, 0, 8, 'e', 's', 'd', 's', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(!opus_head_from_dops(none, sizeof(none), h));
}

static void subtitles() {
    const long long S = 10000000;
    // SubRip: a BOM, CRLF, markup, two lines, a cue out of order, one with no text
    auto srt = subtitles_parse(L"\xFEFF" L"1\r\n00:00:01,000 --> 00:00:02,500\r\n<i>Hello</i> &amp; bye\r\n\r\n"
                               L"3\r\n00:00:10,000 --> 00:00:12,000\r\n{\\an8}Top\r\nsecond line\r\n\r\n"
                               L"2\r\n00:00:05,000 --> 00:00:06,000\r\n\r\n"
                               L"4\r\n01:00:00,040 --> 01:00:01,000\r\nLate\r\n");
    CHECK((int)srt.size() == 3);
    if (srt.size() == 3) {
        CHECK(srt[0].start == 1 * S);
        CHECK(srt[0].end == 25 * S / 10);
        CHECK_EQ(srt[0].text, L"Hello & bye");
        CHECK_EQ(srt[1].text, L"Top\nsecond line");
        CHECK(srt[2].start == 3600 * S + 400000);
    }
    CHECK_EQ(subtitle_at(srt, 2 * S), L"Hello & bye");
    CHECK_EQ(subtitle_at(srt, 25 * S / 10), L"");                     // the end is not shown
    CHECK_EQ(subtitle_at(srt, 11 * S), L"Top\nsecond line");
    CHECK_EQ(subtitle_at(srt, 0), L"");

    // WebVTT: a header, a NOTE, minutes-only times, cue settings, a cue id, voice tags
    auto vtt = subtitles_parse(L"WEBVTT\n\nNOTE some note\n\nintro\n00:01.000 --> 00:03.000 align:start line:0\n"
                               L"<v Roger>Hi</v> <c.yellow>there</c>\n\n00:02.000 --> 00:04.000\nOverlap\n");
    CHECK((int)vtt.size() == 2);
    if (vtt.size() == 2) {
        CHECK(vtt[0].start == 1 * S);
        CHECK(vtt[0].end == 3 * S);
        CHECK_EQ(vtt[0].text, L"Hi there");
    }
    CHECK_EQ(subtitle_at(vtt, 25 * S / 10), L"Hi there\nOverlap");

    // SubStation Alpha: its Format line, commas in the text, overrides, \N, drawings
    auto ass = subtitles_parse(L"[Script Info]\nTitle: x\n\n[V4+ Styles]\nFormat: Name, Fontname\n\n[Events]\n"
                               L"Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                               L"Dialogue: 0,0:00:01.50,0:00:03.00,Default,,0,0,0,,{\\b1}Yes,{\\b0} no\\Nmaybe\n"
                               L"Comment: 0,0:00:01.00,0:00:09.00,Default,,0,0,0,,not shown\n"
                               L"Dialogue: 0,0:00:04.00,0:00:05.00,Default,,0,0,0,,{\\p1}m 0 0 l 10 10{\\p0}A\\hB\n");
    CHECK((int)ass.size() == 2);
    if (ass.size() == 2) {
        CHECK(ass[0].start == 15 * S / 10);
        CHECK(ass[0].end == 3 * S);
        CHECK_EQ(ass[0].text, L"Yes, no\nmaybe");
        CHECK_EQ(ass[1].text, L"A B");
    }
    // older SSA: a Marked field first, no Format line
    auto ssa = subtitles_parse(L"[Events]\nDialogue: Marked=0,0:00:02.00,0:00:04.00,Default,,0000,0000,0000,,Old one\n");
    CHECK((int)ssa.size() == 1);
    if (ssa.size() == 1) CHECK_EQ(ssa[0].text, L"Old one");
    CHECK(subtitles_parse(L"nothing here").empty());

    CHECK(subtitle_file(L"a.SRT"));
    CHECK(subtitle_file(L"a.ass"));
    CHECK(!subtitle_file(L"a.sub"));
    std::wstring label = L"x";
    CHECK(subtitle_for(L"Film.mkv", L"film.srt", &label));
    CHECK_EQ(label, L"");
    CHECK(subtitle_for(L"Film.mkv", L"Film.en.srt", &label));
    CHECK_EQ(label, L"en");
    CHECK(subtitle_for(L"Film.mkv", L"Film.English.forced.vtt", &label));
    CHECK_EQ(label, L"English.forced");
    CHECK(subtitle_for(L"Film.mkv", L"Film.mkv.srt", &label));
    CHECK_EQ(label, L"");
    CHECK(subtitle_for(L"Film.mkv", L"Film.mkv.cs.srt", &label));
    CHECK_EQ(label, L"cs");
    CHECK(!subtitle_for(L"Film.mkv", L"Film2.srt"));
    CHECK(!subtitle_for(L"Film.mkv", L"Film.nfo"));
    CHECK(!subtitle_for(L"Film.mkv", L"Filmy.en.srt"));
}

static void image_formats() {
    using V = std::vector<uint8_t>;
    auto u16 = [](V& v, unsigned x) { v.push_back((uint8_t)x); v.push_back((uint8_t)(x >> 8)); };
    auto b16 = [](V& v, unsigned x) { v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x); };
    auto b32 = [](V& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s)); };
    RawImage im;

    // TGA: 24-bit, bottom-up
    V tga = { 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    u16(tga, 2); u16(tga, 2);
    tga.push_back(24); tga.push_back(0);
    for (uint8_t b : { 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255 }) tga.push_back(b);   // red green / blue white
    CHECK(tga_decode(tga.data(), tga.size(), im) && im.w == 2 && im.h == 2);
    if (im.px.size() == 4) {
        CHECK(im.px[0] == 0xFF0000FFu && im.px[1] == 0xFFFFFFFFu);          // (top row: blue, white)
        CHECK(im.px[2] == 0xFFFF0000u && im.px[3] == 0xFF00FF00u);
    }
    CHECK(!tga_decode(tga.data(), tga.size() - 1, im));                    // cut short
    // TGA: run-length 32-bit, top-down, half see-through (premultiplied out)
    V rle = { 0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    u16(rle, 3); u16(rle, 1);
    rle.push_back(32); rle.push_back(0x28);
    for (uint8_t b : { 0x82, 10, 20, 30, 128 }) rle.push_back(b);
    CHECK(tga_decode(rle.data(), rle.size(), im) && im.w == 3 && im.px.size() == 3);
    if (im.px.size() == 3) CHECK(im.px[2] == 0x800F0A05u);
    // TGA: 32-bit that says nothing of alpha and has none: opaque
    rle[17] = 0x20;
    rle[rle.size() - 1] = 0;
    CHECK(tga_decode(rle.data(), rle.size(), im) && im.px.size() == 3 && im.px[0] == 0xFF1E140Au);

    // QOI: RGB, run, diff, luma, index
    V qoi = { 'q', 'o', 'i', 'f' };
    b32(qoi, 5); b32(qoi, 1);
    qoi.push_back(4); qoi.push_back(0);
    for (uint8_t b : { 0xFE, 255, 0, 0, 0xC0, 0x5B, 0xA5, 0x88, 0x32, 0, 0, 0, 0, 0, 0, 0, 1 }) qoi.push_back(b);
    CHECK(qoi_decode(qoi.data(), qoi.size(), im) && im.w == 5 && im.h == 1);
    if (im.px.size() == 5) {
        CHECK(im.px[0] == 0xFFFF0000u && im.px[1] == 0xFFFF0000u);
        CHECK(im.px[2] == 0xFFFE0001u);
        CHECK(im.px[3] == 0xFF030506u);
        CHECK(im.px[4] == 0xFFFF0000u);
    }
    qoi[4] = 0x7F;                                                          // (an absurd width)
    CHECK(!qoi_decode(qoi.data(), qoi.size(), im));
    qoi[4] = 0; qoi[6] = 0x10; qoi[10] = 0x10;                              // (about 4096 x 4096: more than 31 bytes can give)
    CHECK(!qoi_decode(qoi.data(), qoi.size(), im));

    // Radiance HDR: flat, and run-length coded
    std::string hs = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 2\n";
    V hdr(hs.begin(), hs.end());
    for (uint8_t b : { 128, 128, 128, 129, 0, 0, 0, 0 }) hdr.push_back(b);
    CHECK(hdr_decode(hdr.data(), hdr.size(), im) && im.w == 2 && im.h == 1);
    if (im.px.size() == 2) {
        unsigned r = (im.px[0] >> 16) & 255, g = (im.px[0] >> 8) & 255, b = im.px[0] & 255;
        CHECK(r == g && g == b && r == 255);        // (within the screen's range: as it is)
        CHECK(im.px[1] == 0xFF000000u);
    }
    hs = "#?RADIANCE\n\n-Y 1 +X 8\n";
    V hdr2(hs.begin(), hs.end());
    for (uint8_t b : { 2, 2, 0, 8 }) hdr2.push_back(b);
    for (int c = 0; c < 4; ++c) { hdr2.push_back(128 + 8); hdr2.push_back(128); }
    CHECK(hdr_decode(hdr2.data(), hdr2.size(), im) && im.w == 8 && im.px.size() == 8);
    if (im.px.size() == 8) CHECK(std::all_of(im.px.begin(), im.px.end(), [&](uint32_t v) { return v == im.px[0]; }));
    hs = "#?RADIANCE\nFORMAT=32-bit_rle_xyze\n\n-Y 1 +X 1\n";
    V xyz(hs.begin(), hs.end());
    for (int k = 0; k < 4; ++k) xyz.push_back(1);
    CHECK(!hdr_decode(xyz.data(), xyz.size(), im));

    // PSD: raw RGB, and PackBits RGB
    auto psd_head = [&](unsigned ch, uint32_t h, uint32_t w, unsigned comp) {
        V v = { '8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0 };
        b16(v, ch); b32(v, h); b32(v, w); b16(v, 8); b16(v, 3);
        b32(v, 0); b32(v, 0); b32(v, 0);                                   // mode data, resources, layers
        b16(v, comp);
        return v;
    };
    V psd = psd_head(3, 1, 2, 0);
    for (uint8_t b : { 255, 0, 0, 255, 0, 0 }) psd.push_back(b);
    CHECK(psd_decode(psd.data(), psd.size(), im) && im.w == 2 && im.px.size() == 2);
    if (im.px.size() == 2) CHECK(im.px[0] == 0xFFFF0000u && im.px[1] == 0xFF00FF00u);
    V psdr = psd_head(3, 1, 4, 1);
    b16(psdr, 2); b16(psdr, 5); b16(psdr, 2);
    for (uint8_t b : { 0xFD, 10, 0x03, 1, 2, 3, 4, 0xFD, 7 }) psdr.push_back(b);
    CHECK(psd_decode(psdr.data(), psdr.size(), im) && im.w == 4 && im.px.size() == 4);
    if (im.px.size() == 4) CHECK(im.px[0] == 0xFF0A0107u && im.px[3] == 0xFF0A0407u);
    psdr.resize(psdr.size() - 3);
    CHECK(!psd_decode(psdr.data(), psdr.size(), im));

    // PCX: 256 colours run-length coded with the palette after; 24-bit planes
    V pcx(128, 0);
    pcx[0] = 0x0A; pcx[1] = 5; pcx[2] = 1; pcx[3] = 8;
    pcx[8] = 1; pcx[10] = 1; pcx[65] = 1; pcx[66] = 2;
    for (uint8_t b : { 0xC2, 1, 2, 0xC1, 3 }) pcx.push_back(b);
    pcx.push_back(0x0C);
    V pal(768, 0);
    pal[3] = 255; pal[7] = 255; pal[11] = 255;                              // 1 red, 2 green, 3 blue
    pcx.insert(pcx.end(), pal.begin(), pal.end());
    CHECK(pcx_decode(pcx.data(), pcx.size(), im) && im.w == 2 && im.h == 2);
    if (im.px.size() == 4)
        CHECK(im.px[0] == 0xFFFF0000u && im.px[1] == 0xFFFF0000u && im.px[2] == 0xFF00FF00u && im.px[3] == 0xFF0000FFu);
    V pcx24(128, 0);
    pcx24[0] = 0x0A; pcx24[3] = 8; pcx24[65] = 3; pcx24[66] = 1;
    for (uint8_t b : { 1, 2, 3 }) pcx24.push_back(b);
    CHECK(pcx_decode(pcx24.data(), pcx24.size(), im) && im.px.size() == 1 && im.px[0] == 0xFF010203u);

    CHECK(own_image_ext(L".TGA") && own_image_ext(L".psb") && own_image_ext(L".pic") && !own_image_ext(L".png"));
    CHECK(own_image_decode(L".Qoi", qoi.data(), 0, im) == false);

    // animation frames: kept, restored, cleared, drawn over
    AnimCanvas cv(2, 1);
    const uint32_t red[2] = { 0xFFFF0000u, 0xFFFF0000u }, blue = 0xFF0000FFu, half = 0x80808080u;
    AnimFrame a; a.w = 2; a.h = 1; a.px = red;
    CHECK(cv.add(a)[1] == 0xFFFF0000u);
    AnimFrame b; b.x = 1; b.w = 1; b.h = 1; b.px = &blue; b.dispose = AnimFrame::Restore;
    CHECK(cv.add(b)[1] == blue);
    AnimFrame c; c.w = 1; c.h = 1; c.px = &half; c.dispose = AnimFrame::Clear;
    const auto& afterC = cv.add(c);
    CHECK(afterC[0] == 0xFFFF8080u && afterC[1] == 0xFFFF0000u);           // (blue undone, half white over red)
    AnimFrame none;
    const auto& afterD = cv.add(none);
    CHECK(afterD[0] == 0 && afterD[1] == 0xFFFF0000u);

    // APNG: its frames as PNGs of their own
    auto chunk = [&](V& v, const char* t, const V& data) {
        b32(v, (uint32_t)data.size());
        v.insert(v.end(), t, t + 4);
        v.insert(v.end(), data.begin(), data.end());
        b32(v, 0);                                                          // (the CRC isn't checked)
    };
    auto fctl = [&](uint32_t seq, uint32_t w, uint32_t h, uint32_t x, uint32_t y, unsigned num, unsigned den, uint8_t disp, uint8_t blend) {
        V v;
        b32(v, seq); b32(v, w); b32(v, h); b32(v, x); b32(v, y); b16(v, num); b16(v, den);
        v.push_back(disp); v.push_back(blend);
        return v;
    };
    V png = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    V ihdr;
    b32(ihdr, 2); b32(ihdr, 2);
    for (uint8_t b2 : { 8, 6, 0, 0, 0 }) ihdr.push_back(b2);
    chunk(png, "IHDR", ihdr);
    V still = png;
    chunk(png, "acTL", { 0, 0, 0, 2, 0, 0, 0, 0 });
    chunk(png, "PLTE", { 1, 2, 3 });
    chunk(png, "fcTL", fctl(0, 2, 2, 0, 0, 1, 10, 0, 0));
    chunk(png, "IDAT", { 'a', 'b', 'c' });
    chunk(png, "fcTL", fctl(1, 1, 1, 1, 1, 0, 0, 1, 1));
    chunk(png, "fdAT", { 0, 0, 0, 2, 'x', 'y' });
    chunk(png, "IEND", {});
    int cw = 0, ch = 0;
    std::vector<ApngFrame> frames;
    CHECK(apng_split(png.data(), png.size(), cw, ch, frames) && cw == 2 && ch == 2 && frames.size() == 2);
    if (frames.size() == 2) {
        CHECK(frames[0].delayMs == 100 && frames[0].dispose == AnimFrame::Keep && !frames[0].over);
        CHECK(frames[1].x == 1 && frames[1].y == 1 && frames[1].w == 1 && frames[1].delayMs == 0);
        CHECK(frames[1].dispose == AnimFrame::Clear && frames[1].over);
        const V& f = frames[1].png;
        // signature, IHDR (1 x 1), PLTE, IDAT "xy", IEND
        CHECK(f.size() == 8 + 25 + 15 + 14 + 12);
        if (f.size() == 8 + 25 + 15 + 14 + 12) {
            CHECK(f[16 + 3] == 1 && f[20 + 3] == 1);
            CHECK(std::string(f.begin() + 8 + 25 + 4, f.begin() + 8 + 25 + 8) == "PLTE");
            CHECK(std::string(f.begin() + 8 + 25 + 15 + 4, f.begin() + 8 + 25 + 15 + 10) == "IDATxy");
            const uint8_t crc[4] = { f[8 + 25 + 15 + 10], f[8 + 25 + 15 + 11], f[8 + 25 + 15 + 12], f[8 + 25 + 15 + 13] };
            CHECK(crc[0] == 0xB2 && crc[1] == 0xC4 && crc[2] == 0x87 && crc[3] == 0xDC);   // crc32("IDATxy")
        }
    }
    {
        V away = png;                                  // a frame placed past the canvas (x + w overflowing an int)
        size_t at = 8 + 25 + 20 + 15 + 8;              // (the first fcTL's data: after IHDR, acTL, PLTE)
        CHECK(std::string(away.begin() + at - 4, away.begin() + at) == "fcTL");
        V bad = fctl(0, 2, 2, 0x7FFFFFFF, 0, 1, 10, 0, 0);
        std::copy(bad.begin(), bad.end(), away.begin() + at);
        CHECK(!apng_split(away.data(), away.size(), cw, ch, frames));
    }
    chunk(still, "IDAT", { 'a' });
    chunk(still, "IEND", {});
    CHECK(!apng_split(still.data(), still.size(), cw, ch, frames));
    CHECK(anim_delay(0) == 100 && anim_delay(10) == 100 && anim_delay(40) == 40);

    // SVG sizes
    double w = 0, h = 0;
    CHECK(svg_size("<?xml version='1.0'?><svg xmlns='http://www.w3.org/2000/svg' width='100' height='50'>", w, h) && w == 100 && h == 50);
    CHECK(svg_size("<svg viewBox=\"0 0 24 12\"/>", w, h) && w == 24 && h == 12);
    CHECK(svg_size("<svg width=\"48\" viewBox=\"0 0 24 12\">", w, h) && w == 48 && h == 24);
    CHECK(svg_size("<svg width=\"100%\" height=\"100%\" viewBox=\"0,0,10,20\">", w, h) && w == 10 && h == 20);
    CHECK(svg_size("<svg width=\"1in\" height=\"72pt\">", w, h) && w == 96 && h == 96);
    CHECK(svg_size("<!-- <svg width=\"1\" height=\"1\"> --><svg>", w, h) && w == 300 && h == 150);
    CHECK(svg_size("<svg stroke-width=\"5\" height=\"10\">", w, h) && w == 300 && h == 10);
    CHECK(!svg_size("<html><svgx/></html>", w, h));
}

// ------------------------------------------------------------------
// the default app's check value (checked against hashes Windows itself wrote)

static void user_choice() {
    const std::wstring sid = L"S-1-5-21-1111111111-2222222222-3333333333-1001";
    FILETIME t{ 0x5C1A2B3Fu, 0x01DB1F0Au };
    CHECK_EQ(user_choice_hash(L".mp3", sid, L"ExplorerPlus.mp3", t), L"atetQeeExhM=");
    // case doesn't count, nor the seconds
    FILETIME later{ t.dwLowDateTime + 10000000u, t.dwHighDateTime };
    CHECK_EQ(user_choice_hash(L".MP3", sid, L"explorerplus.mp3", later), L"atetQeeExhM=");
    FILETIME nextMinute{ t.dwLowDateTime + 600000000u, t.dwHighDateTime };
    CHECK(user_choice_hash(L".mp3", sid, L"ExplorerPlus.mp3", nextMinute) != L"atetQeeExhM=");
    CHECK(user_choice_hash(L".mp4", sid, L"ExplorerPlus.mp3", t) != L"atetQeeExhM=");
}

// the colour of the first span that is exactly `piece` (Tok::Count: none is)
static Tok tok_of(Lang l, const std::wstring& text, const std::wstring& piece, int state = 0) {
    std::vector<SyntaxSpan> spans;
    syntax_lex(l, text.c_str(), text.size(), state, &spans);
    for (auto& s : spans)
        if (text.compare(s.start, s.len, piece) == 0) return s.tok;
    return Tok::Count;
}

static void syntax_colours() {
    CHECK(lang_for_file(L"C:\\x\\main.CPP") == Lang::C);
    CHECK(lang_for_file(L"a.json") == Lang::Json && lang_for_file(L"b.yml") == Lang::Yaml);
    CHECK(lang_for_file(L"Dockerfile") == Lang::Shell && lang_for_file(L"notes.txt") == Lang::None);
    CHECK(lang_from_key(lang_key(Lang::PowerShell)) == Lang::PowerShell && lang_from_key(L"nonsense") == Lang::None);

    std::wstring c = L"#include <x.h>\r// note\rint main() { return f(0x1F, 2.5e-3) + 'c'; } /* a\rb */ \"s\\\"q\"";
    CHECK(tok_of(Lang::C, c, L"#include <x.h>") == Tok::Preproc);
    CHECK(tok_of(Lang::C, c, L"// note") == Tok::Comment);
    CHECK(tok_of(Lang::C, c, L"int") == Tok::Type);
    CHECK(tok_of(Lang::C, c, L"return") == Tok::Keyword);
    CHECK(tok_of(Lang::C, c, L"main") == Tok::Function && tok_of(Lang::C, c, L"f") == Tok::Function);
    CHECK(tok_of(Lang::C, c, L"0x1F") == Tok::Number && tok_of(Lang::C, c, L"2.5e-3") == Tok::Number);
    CHECK(tok_of(Lang::C, c, L"'c'") == Tok::String && tok_of(Lang::C, c, L"\"s\\\"q\"") == Tok::String);
    CHECK(tok_of(Lang::C, c, L"/* a\rb */") == Tok::Comment);

    // resumable: a block comment, a multi-line string go on into the next piece
    std::vector<SyntaxSpan> spans;
    std::wstring a = L"x = 1 /* open\r", b = L"still */ y\r";
    int st = syntax_lex(Lang::C, a.c_str(), a.size(), 0, &spans);
    CHECK(st != 0);
    CHECK(tok_of(Lang::C, b, L"still */", st) == Tok::Comment);
    std::wstring p1 = L"s = \"\"\"doc\r", p2 = L"end\"\"\" + x\r";
    st = syntax_lex(Lang::Python, p1.c_str(), p1.size(), 0, nullptr);
    CHECK(st != 0 && tok_of(Lang::Python, p2, L"end\"\"\"", st) == Tok::String);
    CHECK(syntax_lex(Lang::Python, p2.c_str(), p2.size(), st, nullptr) == 0);
    std::wstring js = L"const t = `a\r";
    CHECK(syntax_lex(Lang::JavaScript, js.c_str(), js.size(), 0, nullptr) != 0);
    std::wstring cs = L"var p = @\"C:\\dir\r";
    st = syntax_lex(Lang::CSharp, cs.c_str(), cs.size(), 0, nullptr);
    CHECK(st != 0 && tok_of(Lang::CSharp, L"x\"\"y\" z", L"x\"\"y\"", st) == Tok::String);

    CHECK(tok_of(Lang::Python, L"@dec\rdef f(self): return None", L"@dec") == Tok::Preproc);
    CHECK(tok_of(Lang::Python, L"x = r'\\d' # c", L"r'\\d'") == Tok::String);
    CHECK(tok_of(Lang::Python, L"x = r'\\d' # c", L"# c") == Tok::Comment);
    CHECK(tok_of(Lang::PowerShell, L"$x = Get-Item -Path $env:TEMP -eq $true", L"Get-Item") == Tok::Function);
    CHECK(tok_of(Lang::PowerShell, L"$x = Get-Item -Path $env:TEMP -eq $true", L"-Path") == Tok::Attr);
    CHECK(tok_of(Lang::PowerShell, L"$x = Get-Item -Path $env:TEMP -eq $true", L"$env:TEMP") == Tok::Variable);
    CHECK(tok_of(Lang::PowerShell, L"$x = Get-Item -Path $env:TEMP -EQ $True", L"-EQ") == Tok::Keyword);
    CHECK(tok_of(Lang::PowerShell, L"$x = Get-Item -Path $env:TEMP -EQ $True", L"$True") == Tok::Literal);
    CHECK(tok_of(Lang::Shell, L"echo $HOME a#b # c", L"$HOME") == Tok::Variable);
    CHECK(tok_of(Lang::Shell, L"echo $HOME a#b # c", L"# c") == Tok::Comment);
    CHECK(tok_of(Lang::Shell, L"echo $HOME a#b # c", L"#b # c") == Tok::Count);
    CHECK(tok_of(Lang::Sql, L"SELECT name FROM t WHERE x = 'it''s' -- c", L"SELECT") == Tok::Keyword);
    CHECK(tok_of(Lang::Sql, L"SELECT name FROM t WHERE x = 'it''s' -- c", L"'it''s'") == Tok::String);
    CHECK(tok_of(Lang::Rust, L"fn f<'a>(c: char) { 'x' }", L"'a") == Tok::Variable);
    CHECK(tok_of(Lang::Rust, L"fn f<'a>(c: char) { 'x' }", L"'x'") == Tok::String);
    CHECK(tok_of(Lang::Batch, L"@echo off\rrem note\r:label\rset X=%~dp0 & echo %X% !Y! %%i", L"rem note") == Tok::Comment);
    CHECK(tok_of(Lang::Batch, L"@echo off\rrem note\r:label\rset X=%~dp0 & echo %X% !Y! %%i", L":label") == Tok::Tag);
    CHECK(tok_of(Lang::Batch, L"@echo off\rrem note\r:label\rset X=%~dp0 & echo %X% !Y! %%i", L"%~dp0") == Tok::Variable);
    CHECK(tok_of(Lang::Batch, L"@echo off\rrem note\r:label\rset X=%~dp0 & echo %X% !Y! %%i", L"%X%") == Tok::Variable);
    CHECK(tok_of(Lang::Batch, L"@echo off\rrem note\r:label\rset X=%~dp0 & echo %X% !Y! %%i", L"!Y!") == Tok::Variable);

    std::wstring json = L"{ \"key\" : \"value\", \"n\": -1.5e3, \"ok\": true, \"z\": null }";
    CHECK(tok_of(Lang::Json, json, L"\"key\"") == Tok::Key);
    CHECK(tok_of(Lang::Json, json, L"\"value\"") == Tok::String);
    CHECK(tok_of(Lang::Json, json, L"1.5e3") == Tok::Number);
    CHECK(tok_of(Lang::Json, json, L"true") == Tok::Literal && tok_of(Lang::Json, json, L"null") == Tok::Literal);

    std::wstring xml = L"<?xml version=\"1.0\"?>\r<a x=\"1\" y='2'><!-- c --><b>t &amp; u</b><![CDATA[<raw>]]></a>";
    CHECK(tok_of(Lang::Xml, xml, L"<?xml version=\"1.0\"?>") == Tok::Preproc);
    CHECK(tok_of(Lang::Xml, xml, L"<a") == Tok::Tag && tok_of(Lang::Xml, xml, L"</b") == Tok::Tag);
    CHECK(tok_of(Lang::Xml, xml, L"x") == Tok::Attr && tok_of(Lang::Xml, xml, L"\"1\"") == Tok::String);
    CHECK(tok_of(Lang::Xml, xml, L"<!-- c -->") == Tok::Comment);
    CHECK(tok_of(Lang::Xml, xml, L"&amp;") == Tok::Literal);
    CHECK(tok_of(Lang::Xml, xml, L"<![CDATA[<raw>]]>") == Tok::String);
    std::wstring xa = L"<a>\r<!-- open\r";
    st = syntax_lex(Lang::Xml, xa.c_str(), xa.size(), 0, nullptr);
    CHECK(st != 0 && tok_of(Lang::Xml, L"close --> <b>", L"close -->", st) == Tok::Comment);
    std::wstring html = L"<script>if (a<b) x = \"s\";</script><p class=\"c\">";
    CHECK(tok_of(Lang::Html, html, L"\"s\"") == Tok::String);
    CHECK(tok_of(Lang::Html, html, L"if") == Tok::Keyword);
    CHECK(tok_of(Lang::Html, html, L"</script") == Tok::Tag && tok_of(Lang::Html, html, L"class") == Tok::Attr);

    std::wstring css = L"a.btn:hover, #id { color: #fff; margin: 0 2px !important; --v: 1; }\r@media (x) {}";
    CHECK(tok_of(Lang::Css, css, L"a") == Tok::Tag && tok_of(Lang::Css, css, L".btn") == Tok::Attr);
    CHECK(tok_of(Lang::Css, css, L":hover") == Tok::Keyword && tok_of(Lang::Css, css, L"#id") == Tok::Attr);
    CHECK(tok_of(Lang::Css, css, L"color") == Tok::Key && tok_of(Lang::Css, css, L"#fff") == Tok::Number);
    CHECK(tok_of(Lang::Css, css, L"2px") == Tok::Number && tok_of(Lang::Css, css, L"!important") == Tok::Keyword);
    CHECK(tok_of(Lang::Css, css, L"--v") == Tok::Variable && tok_of(Lang::Css, css, L"@media") == Tok::Keyword);

    std::wstring md = L"# Title\r- item with `code` and **bold** and [link](http://x)\r```\rint x;\r```\r> quote";
    CHECK(tok_of(Lang::Markdown, md, L"# Title") == Tok::Heading);
    CHECK(tok_of(Lang::Markdown, md, L"-") == Tok::Keyword && tok_of(Lang::Markdown, md, L"`code`") == Tok::String);
    CHECK(tok_of(Lang::Markdown, md, L"**bold**") == Tok::Emphasis && tok_of(Lang::Markdown, md, L"[link]") == Tok::Link);
    CHECK(tok_of(Lang::Markdown, md, L"int x;") == Tok::String && tok_of(Lang::Markdown, md, L"> quote") == Tok::Comment);
    CHECK(tok_of(Lang::Markdown, L"snake_case_name", L"_case_") == Tok::Count);

    std::wstring ini = L"; c\r[section]\rkey = value 1\rn=42\rflag=true\r\"Reg\"=dword:1";
    CHECK(tok_of(Lang::Ini, ini, L"; c") == Tok::Comment && tok_of(Lang::Ini, ini, L"[section]") == Tok::Heading);
    CHECK(tok_of(Lang::Ini, ini, L"key") == Tok::Key && tok_of(Lang::Ini, ini, L"42") == Tok::Number);
    CHECK(tok_of(Lang::Ini, ini, L"true") == Tok::Literal && tok_of(Lang::Ini, ini, L"\"Reg\"") == Tok::Key);
    std::wstring toml = L"[[bin]]\rname = \"x\" # c\rlist = [1, 2]\rd = 1979-05-27T07:32:00Z\rt = { a = 1 }";
    CHECK(tok_of(Lang::Toml, toml, L"[[bin]]") == Tok::Heading && tok_of(Lang::Toml, toml, L"\"x\"") == Tok::String);
    CHECK(tok_of(Lang::Toml, toml, L"# c") == Tok::Comment && tok_of(Lang::Toml, toml, L"2") == Tok::Number);
    CHECK(tok_of(Lang::Toml, toml, L"1979-05-27T07:32:00Z") == Tok::Number && tok_of(Lang::Toml, toml, L"a") == Tok::Key);

    std::wstring yaml = L"---\rkey: value # c\rlist:\r  - 1\r  - \"two\"\rok: yes\rref: *anchor\rtext: |\r  block\r  more\rnext: 2";
    CHECK(tok_of(Lang::Yaml, yaml, L"---") == Tok::Preproc && tok_of(Lang::Yaml, yaml, L"key") == Tok::Key);
    CHECK(tok_of(Lang::Yaml, yaml, L"value") == Tok::String && tok_of(Lang::Yaml, yaml, L"# c") == Tok::Comment);
    CHECK(tok_of(Lang::Yaml, yaml, L"1") == Tok::Number && tok_of(Lang::Yaml, yaml, L"\"two\"") == Tok::String);
    CHECK(tok_of(Lang::Yaml, yaml, L"yes") == Tok::Literal && tok_of(Lang::Yaml, yaml, L"*anchor") == Tok::Variable);
    CHECK(tok_of(Lang::Yaml, yaml, L"block") == Tok::String && tok_of(Lang::Yaml, yaml, L"next") == Tok::Key);

    std::wstring diff = L"--- a\r+++ b\r@@ -1 +1 @@\r-old\r+new\r same";
    CHECK(tok_of(Lang::Diff, diff, L"--- a") == Tok::Heading && tok_of(Lang::Diff, diff, L"@@ -1 +1 @@") == Tok::Preproc);
    CHECK(tok_of(Lang::Diff, diff, L"-old") == Tok::Removed && tok_of(Lang::Diff, diff, L"+new") == Tok::Added);

    // spans come in order and stay inside the text, whatever it holds
    std::wstring junk = L"\"unterminated\r/* x\r<a b='\r`\r#\r[\r-\r";
    for (int l = 0; l < (int)Lang::Count; ++l) {
        std::vector<SyntaxSpan> v;
        syntax_lex((Lang)l, junk.c_str(), junk.size(), 0, &v);
        uint32_t last = 0;
        for (auto& s : v) {
            CHECK(s.start >= last && s.start + s.len <= junk.size());
            last = s.start;
        }
    }
}

static void formatting() {
    std::wstring out;
    size_t err = 0;
    CHECK(format_json(L"{\"a\":1,\"b\":[1,2,{}],\"c\":{\"d\":\"x,y\"}}", false, out, &err));
    CHECK_EQ(out, L"{\r\n    \"a\": 1,\r\n    \"b\": [\r\n        1,\r\n        2,\r\n        {}\r\n    ],\r\n    \"c\": {\r\n        \"d\": \"x,y\"\r\n    }\r\n}");
    CHECK(format_json(L"{ \"a\" : [ 1 , 2 ] }", true, out, &err));
    CHECK_EQ(out, L"{\"a\":[1,2]}");
    CHECK(format_json(L"{\"a\": 1, // one\n\"b\": 2}", false, out, &err));
    CHECK_EQ(out, L"{\r\n    \"a\": 1, // one\r\n    \"b\": 2\r\n}");
    CHECK(!format_json(L"{\"a\": [1, 2}", false, out, &err) && err == 11);
    CHECK(!format_json(L"{\"a\": 1", false, out, &err) && err == 7);
    CHECK(!format_json(L"{\"a\": \"open}", false, out, &err) && err == 6);
    // values need their commas and colons: plain text isn't JSON (no "Buy milk" -> "Buymilk")
    CHECK(!format_json(L"Buy milk", false, out, &err) && err == 4);
    CHECK(!format_json(L"[1 2]", false, out, &err) && err == 3);
    CHECK(!format_json(L"{\"a\" \"b\"}", false, out, &err) && err == 5);
    CHECK(!format_json(L"[,1]", false, out, &err) && err == 1);
    CHECK(!format_json(L"{} {}", false, out, &err) && err == 3);
    CHECK(format_json(L"[1, 2,]", true, out, &err) && out == L"[1,2,]");        // (JSON5's trailing comma)
    CHECK(!format_json(std::wstring(2000, L'['), false, out, &err));          // too deep: refused, not gigabytes of indent

    CHECK(format_xml(L"<?xml version=\"1.0\"?><a x=\"1>\"><b>text</b><c/><d></d><e><f/></e><!-- c --></a>", out, &err));
    CHECK_EQ(out, L"<?xml version=\"1.0\"?>\r\n<a x=\"1>\">\r\n    <b>text</b>\r\n    <c/>\r\n    <d></d>\r\n    <e>\r\n        <f/>\r\n    </e>\r\n    <!-- c -->\r\n</a>");
    CHECK(format_xml(L"<a>\n  <b>  x  </b>\n</a>", out, &err));
    CHECK_EQ(out, L"<a>\r\n    <b>x</b>\r\n</a>");
    CHECK(!format_xml(L"<a><b></a>", out, &err) && err == 6);
    CHECK(!format_xml(L"<a><b>", out, &err) && err == 3);
}

static void text_operations() {
    CHECK_EQ(line_op(LineOp::SortAsc, L"b\rA\rfile10\rfile2\ra"), L"A\ra\rb\rfile2\rfile10");
    CHECK_EQ(line_op(LineOp::SortDesc, L"b\ra\rc"), L"c\rb\ra");
    CHECK_EQ(line_op(LineOp::Unique, L"a\rb\ra\r\rb\r"), L"a\rb\r");
    CHECK_EQ(line_op(LineOp::RemoveEmpty, L"a\r\r  \rb\r\n\nc"), L"a\rb\rc");
    CHECK_EQ(line_op(LineOp::TrimTrailing, L"a  \rb\t\r c "), L"a\rb\r c");
    CHECK_EQ(line_op(LineOp::Reverse, L"1\r2\r3"), L"3\r2\r1");
    CHECK_EQ(line_op(LineOp::Join, L"a \r  b\r\r c"), L"a b c");
    CHECK_EQ(change_case(CaseOp::Upper, L"\u0161koda x"), L"\u0160KODA X");
    CHECK_EQ(change_case(CaseOp::Lower, L"ABC"), L"abc");
    CHECK_EQ(change_case(CaseOp::Title, L"hello wORLD"), L"Hello World");

    CHECK_EQ(base64_encode(L""), L"");
    CHECK_EQ(base64_encode(L"f"), L"Zg==");
    CHECK_EQ(base64_encode(L"fo"), L"Zm8=");
    CHECK_EQ(base64_encode(L"foo"), L"Zm9v");
    CHECK_EQ(base64_encode(L"\u0161"), L"xaE=");
    std::wstring t;
    CHECK(base64_decode(L"Zm9v\r\nYmFy", t) && t == L"foobar");
    CHECK(base64_decode(L"Zg", t) && t == L"f");                    // (no padding)
    CHECK(base64_decode(L"xaE=", t) && t == L"\u0161");
    CHECK(base64_decode(L"-_8", t) == false);                      // (bytes, not UTF-8)
    CHECK(!base64_decode(L"Zm9v!", t) && !base64_decode(L"Z", t) && !base64_decode(L"Zg==Zg", t));
    CHECK_EQ(url_encode(L"a b&c=\u0161/~"), L"a%20b%26c%3D%C5%A1%2F~");
    CHECK(url_decode(L"a%20b%26c%3D%C5%A1%2F~+%zz%", t) && t == L"a b&c=\u0161/~+%zz%");
    CHECK(url_decode(L"\U0001F600%20", t) && t == L"\U0001F600 ");
    CHECK(!url_decode(L"%C5", t));
    CHECK(!base64_decode(L"AA==", t) && !url_decode(L"a%00b", t));   // (a NUL isn't text)
}

// BEGIN image fuzz
// hand-built samples of each picture format, each decoder path on its own (2x2 or 3x3), and
// the damage they must survive: every prefix, bytes changed, headers claiming far more
// picture than their bodies hold
namespace {
using ImgB = std::vector<uint8_t>;
struct ImgSample { const wchar_t* ext; ImgB bytes; };
enum ImgWhich {
    kTgaRaw, kTgaRle, kTgaGrey, kTgaMap, kTgaOpaque, kTgaAlpha,
    kHdrTop, kHdrFlip, kHdrRle, kHdrOld,
    kPsdRaw, kPsdPack, kPsdIndexed, kPsdCmyk, kPsdGrey16, kPsbPack, kPsdFloat, kPsdBitmap, kPsdExtra,
    kQoi, kPcxRle, kPcxMono, kApng, kSvg, kImgCount
};

void img_u8s(ImgB& v, std::initializer_list<unsigned> xs) { for (unsigned x : xs) v.push_back((uint8_t)x); }
void img_le16(ImgB& v, unsigned x) { img_u8s(v, { x, x >> 8 }); }
void img_be16(ImgB& v, unsigned x) { img_u8s(v, { x >> 8, x }); }
void img_be32(ImgB& v, uint32_t x) { img_u8s(v, { x >> 24, x >> 16, x >> 8, x }); }
void img_text(ImgB& v, const std::string& s) { v.insert(v.end(), s.begin(), s.end()); }
ImgB img_cat(ImgB a, const ImgB& b) { a.insert(a.end(), b.begin(), b.end()); return a; }

// a TGA: its 18-byte header, then the colour map (if any) and the pixels
ImgB img_tga(unsigned type, unsigned cmapType, unsigned cmapBits, unsigned cmapLen, unsigned bpp, unsigned w, unsigned h,
             unsigned desc, const ImgB& body) {
    ImgB v;
    img_u8s(v, { 0, cmapType, type });
    img_le16(v, 0); img_le16(v, cmapLen); img_u8s(v, { cmapBits });
    img_le16(v, 0); img_le16(v, 0); img_le16(v, w); img_le16(v, h);
    img_u8s(v, { bpp, desc });
    return img_cat(v, body);
}

// a Radiance HDR: its header, the resolution line `res`, then the scanlines
ImgB img_hdr(const std::string& res, const ImgB& body) {
    ImgB v;
    img_text(v, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n" + res + "\n");
    return img_cat(v, body);
}

// a PSD or PSB: the header, the colour mode data, no resources or layers, then the image
ImgB img_psd(unsigned version, unsigned channels, unsigned w, unsigned h, unsigned depth, unsigned mode,
             const ImgB& palette, unsigned compression, const ImgB& image) {
    ImgB v;
    img_text(v, "8BPS");
    img_be16(v, version);
    v.insert(v.end(), 6, 0);
    img_be16(v, channels); img_be32(v, h); img_be32(v, w); img_be16(v, depth); img_be16(v, mode);
    img_be32(v, (uint32_t)palette.size());
    v.insert(v.end(), palette.begin(), palette.end());
    img_be32(v, 0);                                  // image resources
    img_be32(v, 0);
    if (version == 2) img_be32(v, 0);                // layers and mask: 8 bytes in a PSB
    img_be16(v, compression);
    return img_cat(v, image);
}

// a QOI of 4 channels: the ops, then the end marker
ImgB img_qoi(uint32_t w, uint32_t h, const ImgB& ops) {
    ImgB v;
    img_text(v, "qoif");
    img_be32(v, w); img_be32(v, h); img_u8s(v, { 4, 0 });
    v = img_cat(v, ops);
    img_u8s(v, { 0, 0, 0, 0, 0, 0, 0, 1 });
    return v;
}

// a PCX: its 128-byte header, then the data (and any palette after it)
ImgB img_pcx(unsigned w, unsigned h, unsigned bits, unsigned planes, unsigned bpl, bool rle, const ImgB& body) {
    ImgB v(128, 0);
    v[0] = 10; v[1] = 5; v[2] = rle ? 1 : 0; v[3] = (uint8_t)bits;
    v[8] = (uint8_t)(w - 1); v[9] = (uint8_t)((w - 1) >> 8);
    v[10] = (uint8_t)(h - 1); v[11] = (uint8_t)((h - 1) >> 8);
    v[65] = (uint8_t)planes; v[66] = (uint8_t)bpl; v[67] = (uint8_t)(bpl >> 8);
    return img_cat(v, body);
}

// an APNG of two frames (CRCs are not checked, so none are written)
ImgB img_apng(uint32_t cw, uint32_t ch) {
    ImgB v = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    auto chunk = [&](const char* type, const ImgB& data) {
        img_be32(v, (uint32_t)data.size());
        img_text(v, type);
        v = img_cat(v, data);
        img_be32(v, 0);
    };
    ImgB ihdr;
    img_be32(ihdr, cw); img_be32(ihdr, ch); img_u8s(ihdr, { 8, 6, 0, 0, 0 });
    chunk("IHDR", ihdr);
    ImgB actl;
    img_be32(actl, 2); img_be32(actl, 0);
    chunk("acTL", actl);
    auto fctl = [](uint32_t seq, uint32_t w, uint32_t h, uint32_t x, uint32_t y) {
        ImgB d;
        img_be32(d, seq); img_be32(d, w); img_be32(d, h); img_be32(d, x); img_be32(d, y);
        img_be16(d, 1); img_be16(d, 10); img_u8s(d, { 0, 0 });          // 1/10 s, kept, drawn over
        return d;
    };
    chunk("fcTL", fctl(0, 2, 2, 0, 0));
    chunk("IDAT", { 1, 2, 3, 4, 5 });
    chunk("fcTL", fctl(1, 2, 1, 0, 1));
    ImgB fd;
    img_be32(fd, 2); img_u8s(fd, { 9, 8, 7 });
    chunk("fdAT", fd);
    chunk("IEND", {});
    return v;
}

std::vector<ImgSample> img_samples() {
    ImgB pal(768), pcxPal{ 0x0C };
    for (unsigned i = 0; i < 256; ++i) {
        pal[i] = (uint8_t)i; pal[256 + i] = (uint8_t)(255 - i); pal[512 + i] = (uint8_t)(3 * i);
        img_u8s(pcxPal, { i, 255 - i, i / 2 });
    }
    std::string svg = "<svg width='2' height='3' viewBox='0 0 4 6'/>";
    std::vector<ImgSample> s = {
        { L".tga", img_tga(2, 0, 0, 0, 24, 3, 2, 0, { 30, 20, 10, 60, 50, 40, 90, 80, 70, 3, 2, 1, 6, 5, 4, 9, 8, 7 }) },
        { L".tga", img_tga(10, 0, 0, 0, 32, 3, 2, 0x08, { 0x82, 0, 0, 0xFF, 0x80, 0x02, 0x10, 0x20, 0x30, 0xFF, 0x40, 0x50, 0x60, 0, 0x70, 0x80, 0x90, 0x40 }) },
        { L".tga", img_tga(3, 0, 0, 0, 8, 2, 2, 0x30, { 0x11, 0x22, 0x33, 0x44 }) },
        { L".tga", img_tga(1, 1, 24, 2, 8, 2, 2, 0x20, { 0, 0, 255, 0, 255, 0, 0, 1, 1, 0 }) },
        { L".tga", img_tga(2, 0, 0, 0, 32, 2, 2, 0x20, { 1, 2, 3, 0, 4, 5, 6, 0, 7, 8, 9, 0, 10, 11, 12, 0 }) },
        { L".tga", img_tga(2, 0, 0, 0, 32, 2, 2, 0x20, { 1, 2, 3, 0, 4, 5, 6, 0x40, 7, 8, 9, 0, 10, 11, 12, 0 }) },
        { L".hdr", img_hdr("-Y 2 +X 3", { 200, 100, 50, 137, 10, 20, 30, 128, 0, 0, 0, 0, 255, 255, 255, 136, 1, 2, 3, 120, 100, 0, 100, 130 }) },
        { L".hdr", img_hdr("+Y 2 -X 3", { 16, 32, 48, 128, 64, 64, 64, 127, 250, 0, 0, 128, 255, 255, 255, 128, 1, 2, 3, 120, 100, 0, 100, 126 }) },
        { L".hdr", img_hdr("-Y 2 +X 8", { 2, 2, 0, 8, 0x88, 200, 0x08, 1, 2, 3, 4, 5, 6, 7, 8, 0x84, 50, 0x04, 9, 8, 7, 6, 0x88, 136,
                                          2, 2, 0, 8, 0x08, 10, 11, 12, 13, 14, 15, 16, 17, 0x88, 0, 0x88, 255, 0x88, 128 }) },
        { L".hdr", img_hdr("-Y 2 +X 4", { 30, 60, 90, 129, 1, 1, 1, 3, 5, 5, 5, 130, 1, 1, 1, 2, 7, 8, 9, 128 }) },
        { L".psd", img_psd(1, 3, 3, 2, 8, 3, {}, 0, { 1, 2, 3, 4, 5, 6, 10, 11, 12, 13, 14, 15, 20, 21, 22, 23, 24, 25 }) },
        { L".psd", img_psd(1, 3, 4, 2, 8, 3, {}, 1, { 0, 2, 0, 5, 0, 4, 0, 2, 0, 5, 0, 5,
                                                   0xFD, 9, 3, 1, 2, 3, 4, 0xFE, 7, 0, 8, 0xFD, 0, 3, 0x32, 0x33, 0x34, 0x35, 0xFF, 0x3C, 1, 0x3D, 0x3E }) },
        { L".psd", img_psd(1, 1, 2, 2, 8, 2, pal, 0, { 0, 1, 200, 255 }) },
        { L".psd", img_psd(1, 4, 2, 1, 8, 4, {}, 0, { 0, 128, 255, 10, 50, 0, 255, 200 }) },
        { L".psd", img_psd(1, 1, 2, 2, 16, 1, {}, 0, { 0x12, 0x34, 0xFF, 0x00, 0x80, 0x01, 0x00, 0xFF }) },
        { L".psb", img_psd(2, 3, 3, 1, 8, 3, {}, 1, { 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 2, 0xFE, 5, 2, 1, 2, 3, 0xFE, 9 }) },
        { L".psd", img_psd(1, 3, 2, 1, 32, 3, {}, 0, { 0x3F, 0, 0, 0, 0x40, 0, 0, 0, 0x3E, 0x80, 0, 0, 0xBF, 0x80, 0, 0, 0, 0, 0, 0, 0x3A, 0x83, 0x12, 0x6F }) },
        { L".psd", img_psd(1, 1, 3, 2, 1, 0, {}, 0, { 0xA0, 0x40 }) },
        { L".psd", img_psd(1, 4, 2, 1, 8, 3, {}, 0, { 1, 2, 3, 4, 5, 6, 7, 8 }) },
        { L".qoi", img_qoi(2, 2, { 0xFF, 10, 20, 30, 0x80, 0xFE, 40, 50, 60, 0xC1 }) },
        { L".pcx", img_cat(img_pcx(2, 2, 8, 1, 2, true, { 0xC2, 5, 7, 9 }), pcxPal) },
        { L".pcx", img_pcx(3, 2, 1, 1, 1, false, { 0xA0, 0x40 }) },
        { L".png", img_apng(2, 2) },
        { L".svg", ImgB(svg.begin(), svg.end()) },
    };
    return s;
}

// a decode of `d`: whatever it reports, a success has exactly w x h pixels, and nothing throws
void img_decode_checked(const wchar_t* ext, const ImgB& d, RawImage& im) {
    try {
        if (wcscmp(ext, L".png") == 0) {
            int cw = 0, ch = 0;
            std::vector<ApngFrame> frames;
            if (apng_split(d.data(), d.size(), cw, ch, frames)) {
                CHECK(!frames.empty());
                for (auto& f : frames) CHECK(f.w > 0 && f.h > 0 && !f.png.empty());
            }
        } else if (wcscmp(ext, L".svg") == 0) {
            double w = 0, h = 0;
            if (svg_size(std::string(d.begin(), d.end()), w, h)) CHECK(w > 0 && h > 0);
        } else if (own_image_decode(ext, d.data(), d.size(), im)) {
            CHECK(im.w > 0 && im.h > 0 && im.px.size() == (size_t)im.w * im.h);
        }
    } catch (...) {
        check(false, "decoder threw", __FILE__, __LINE__);
    }
}

// the pixels the samples decode to, as the whole-picture decoders gave them: the row-by-row
// ones must match (TGA, HDR, PSD in particular)
void image_exact() {
    auto ss = img_samples();
    auto want = [&](const char* what, ImgWhich k, int w, int h, std::vector<uint32_t> px) {
        RawImage im;
        bool good = own_image_decode(ss[k].ext, ss[k].bytes.data(), ss[k].bytes.size(), im) && im.w == w && im.h == h && im.px == px;
        CHECK(good);
        if (!good) std::printf("  (%s)\n", what);
    };
    want("TGA 24-bit bottom-up, right to left", kTgaRaw, 3, 2, { 0xFF010203, 0xFF040506, 0xFF070809, 0xFF0A141E, 0xFF28323C, 0xFF46505A });
    want("TGA 32-bit RLE with alpha", kTgaRle, 3, 2, { 0xFF302010, 0x00000000, 0x4024201C, 0x80800000, 0x80800000, 0x80800000 });
    want("TGA grey, top-down right to left", kTgaGrey, 2, 2, { 0xFF222222, 0xFF111111, 0xFF444444, 0xFF333333 });
    want("TGA colour-mapped", kTgaMap, 2, 2, { 0xFFFF0000, 0xFF00FF00, 0xFF00FF00, 0xFFFF0000 });
    want("TGA 32-bit, no alpha said or present", kTgaOpaque, 2, 2, { 0xFF030201, 0xFF060504, 0xFF090807, 0xFF0C0B0A });
    want("TGA 32-bit, alpha present", kTgaAlpha, 2, 2, { 0x00000000, 0x40020101, 0x00000000, 0x00000000 });
    want("HDR flat, top-down, bright (tone mapped)", kHdrTop, 3, 2, { 0xFFFFEDAE, 0xFF374E5F, 0xFF000000, 0xFFFFFFFF, 0xFF000000, 0xFFFF00FF });
    want("HDR flat, bottom-up, right to left", kHdrFlip, 3, 2, { 0xFF580058, 0xFF000000, 0xFFFFFFFF, 0xFFFC0000, 0xFF636363, 0xFF476378 });
    want("HDR new run-length, bright", kHdrRle, 8, 2, { 0xFFFF28FF, 0xFFFF39FF, 0xFFFF46FF, 0xFFFF51FF, 0xFFFF5B78, 0xFFFF6372, 0xFFFF6A6A, 0xFFFF7162,
                                                         0xFF0B0054, 0xFF0D0054, 0xFF0D0054, 0xFF0E0054, 0xFF0F0054, 0xFF100054, 0xFF110054, 0xFF120054 });
    want("HDR old flat run", kHdrOld, 4, 2, { 0xFF85B6DA, 0xFF85B6DA, 0xFF85B6DA, 0xFF85B6DA, 0xFF4F4F4F, 0xFF4F4F4F, 0xFF4F4F4F, 0xFF2E3135 });
    want("PSD RGB raw", kPsdRaw, 3, 2, { 0xFF010A14, 0xFF020B15, 0xFF030C16, 0xFF040D17, 0xFF050E18, 0xFF060F19 });
    want("PSD RGB PackBits", kPsdPack, 4, 2, { 0xFF090732, 0xFF090733, 0xFF090734, 0xFF090835, 0xFF01003C, 0xFF02003C, 0xFF03003D, 0xFF04003E });
    want("PSD indexed", kPsdIndexed, 2, 2, { 0xFF00FF00, 0xFF01FE03, 0xFFC83758, 0xFFFF00FD });
    want("PSD CMYK", kPsdCmyk, 2, 1, { 0xFF00FF32, 0xFF640700 });
    want("PSD grey 16-bit", kPsdGrey16, 2, 2, { 0xFF121212, 0xFFFFFFFF, 0xFF808080, 0xFF000000 });
    want("PSB RGB PackBits, 4-byte lengths", kPsbPack, 3, 1, { 0xFF050109, 0xFF050209, 0xFF050309 });
    want("PSD RGB 32-bit float", kPsdFloat, 2, 1, { 0xFFBC8900, 0xFFFF0003 });
    want("PSD bitmap", kPsdBitmap, 3, 2, { 0xFF000000, 0xFFFFFFFF, 0xFF000000, 0xFFFFFFFF, 0xFF000000, 0xFFFFFFFF });
    want("PSD RGBA: the alpha plane unused", kPsdExtra, 2, 1, { 0xFF010305, 0xFF020406 });
    want("QOI RGBA with a run", kQoi, 2, 2, { 0x80050A0F, 0x8014191E, 0x8014191E, 0x8014191E });
    want("PCX 256 colours, RLE", kPcxRle, 2, 2, { 0xFF05FA02, 0xFF05FA02, 0xFF07F803, 0xFF09F604 });
    want("PCX 1-bit", kPcxMono, 3, 2, { 0xFFFFFFFF, 0xFF000000, 0xFFFFFFFF, 0xFF000000, 0xFFFFFFFF, 0xFF000000 });
}

// the damage: every prefix of each sample, then bytes changed, cut or appended at random
void image_fuzz(uint64_t& seed) {
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    std::vector<ImgSample> ss = img_samples();
    CHECK(ss.size() == (size_t)kImgCount);
    RawImage im;
    for (auto& s : ss) {
        for (size_t k = 0; k < s.bytes.size(); ++k) img_decode_checked(s.ext, ImgB(s.bytes.begin(), s.bytes.begin() + k), im);
        for (int r = 0; r < 300; ++r) {
            ImgB d = s.bytes;
            for (int m = 1 + (int)(rnd() % 3); m > 0; --m) d[rnd() % d.size()] = (uint8_t)rnd();
            if (rnd() % 4 == 0) d.resize(rnd() % (d.size() + 1));
            if (rnd() % 4 == 0) d.push_back((uint8_t)rnd());
            img_decode_checked(s.ext, d, im);
        }
    }
    // headers claiming far more picture than their (tiny) bodies can give: refused
    const std::pair<uint32_t, uint32_t> claims[] = { { 65535, 65535 }, { 8000, 8000 }, { 16384, 2 }, { 4096, 4096 }, { 1, 100000 } };
    for (auto [w, h] : claims) {
        const ImgB body(8, 0x55);
        const std::string res = "-Y " + std::to_string(h) + " +X " + std::to_string(w);
        const ImgB files[] = { img_tga(2, 0, 0, 0, 24, w, h, 0, body), img_qoi(w, h, body), img_hdr(res, body),
                               img_psd(1, 3, w, h, 8, 3, {}, 0, body), img_pcx(w, h, 8, 1, w, false, body) };
        const wchar_t* exts[] = { L".tga", L".qoi", L".hdr", L".psd", L".pcx" };
        for (int k = 0; k < 5; ++k) CHECK(!own_image_decode(exts[k], files[k].data(), files[k].size(), im));
    }
    // the animation canvas under random frames: every disposal, frames partly off the canvas
    std::vector<uint32_t> pix(256);
    for (int run = 0; run < 20; ++run) {
        AnimCanvas cv(5, 4);
        for (int k = 0; k < 30; ++k) {
            AnimFrame f;
            f.x = (int)(rnd() % 9) - 2;
            f.y = (int)(rnd() % 7) - 2;
            f.w = (int)(rnd() % 6);
            f.h = (int)(rnd() % 6);
            f.dispose = (AnimFrame::Dispose)(rnd() % 3);
            f.over = (rnd() & 1) != 0;
            for (auto& p : pix) p = (uint32_t)rnd();
            f.px = pix.data();
            CHECK(cv.add(f).size() == 20);
        }
    }
}
} // namespace

// damaged and hostile input: the decoders and parsers neither crash nor take quadratic time
// (--fuzz N [seed]: N rounds alone, the longer run ctest makes as well)
static void fuzz(int rounds = 4000, uint64_t seed = 0x9E3779B97F4A7C15ull) {
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    using V = std::vector<uint8_t>;
    auto be = [](V& v, uint32_t x) { for (int sh = 24; sh >= 0; sh -= 8) v.push_back((uint8_t)(x >> sh)); };
    // headers that pass the first checks, then random or mutated bytes
    std::vector<std::pair<const wchar_t*, V>> seeds;
    { V q = { 'q', 'o', 'i', 'f' }; be(q, 64); be(q, 64); q.push_back(4); q.push_back(0); seeds.push_back({ L".qoi", q }); }
    { V t = { 0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 64, 0, 64, 0, 32, 8 }; seeds.push_back({ L".tga", t }); }
    { std::string h = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 16 +X 16\n"; seeds.push_back({ L".hdr", V(h.begin(), h.end()) }); }
    { V p = { '8', 'B', 'P', 'S', 0, 1, 0, 0, 0, 0, 0, 0, 0, 3 }; be(p, 16); be(p, 16); p.push_back(0); p.push_back(8); p.push_back(0); p.push_back(3);
      for (int k = 0; k < 3; ++k) be(p, 0);
      seeds.push_back({ L".psd", p }); }
    { V x(128, 0); x[0] = 10; x[1] = 5; x[2] = 1; x[3] = 8; x[8] = 15; x[10] = 15; x[65] = 1; x[66] = 16; seeds.push_back({ L".pcx", x }); }
    { V a = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' }; be(a, 13); for (char c : std::string("IHDR")) a.push_back((uint8_t)c);
      be(a, 4); be(a, 4); for (uint8_t b : { 8, 6, 0, 0, 0 }) a.push_back(b); be(a, 0);
      be(a, 8); for (char c : std::string("acTL")) a.push_back((uint8_t)c); be(a, 2); be(a, 0); be(a, 0);
      seeds.push_back({ L".png", a }); }
    RawImage im;
    int cw = 0, ch = 0;
    std::vector<ApngFrame> frames;
    for (int it = 0; it < rounds; ++it) {
        auto& [ext, base] = seeds[it % seeds.size()];
        V d = base;
        size_t extra = rnd() % 600;
        for (size_t k = 0; k < extra; ++k) d.push_back((uint8_t)rnd());
        for (int m = (int)(rnd() % 4); m > 0; --m) d[rnd() % d.size()] = (uint8_t)rnd();     // a damaged header
        if (wcscmp(ext, L".png") == 0) apng_split(d.data(), d.size(), cw, ch, frames);
        else own_image_decode(ext, d.data(), d.size(), im);
        std::string s(d.begin(), d.end());
        double w = 0, h = 0;
        svg_size(s, w, h);
        TextFile tf = text_decode(s);
        std::wstring ws(tf.text.begin(), tf.text.end()), out;
        size_t err = 0;
        format_json(ws, (it & 1) != 0, out, &err);
        format_xml(ws, out, &err);
        subtitles_parse(ws);
        playlist_parse_any(ws, L"C:\\x\\", (PlaylistKind)(1 + it % 4));
    }
    image_exact();
    image_fuzz(seed);
    // texts that took quadratic time: each well under a second
    auto quick = [](const char* what, auto f) {
        auto t0 = std::chrono::steady_clock::now();
        f();
        double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (s > 1.0) std::printf("  slow: %s %.1f s\n", what, s);
        CHECK(s <= 1.0);
    };
    const size_t big = 400000;
    quick("xml &", [&] { playlist_parse_xml(L"<media src=\"" + std::wstring(big, L'&') + L"\"/>", L"C:\\"); });
    quick("srt <", [&] { subtitles_parse(L"00:00:01,000 --> 00:00:02,000\n" + std::wstring(big, L'<') + L"\n"); });
    quick("srt &", [&] { subtitles_parse(L"00:00:01,000 --> 00:00:02,000\n" + std::wstring(big, L'&') + L"\n"); });
    quick("ass {", [&] { subtitles_parse(L"[Events]\nDialogue: 0,0:00:01.00,0:00:02.00,D,,0,0,0,," + std::wstring(big, L'{') + L"\n"); });
    std::string svgs;
    for (size_t k = 0; k < big / 5; ++k) svgs += "<svgx";
    quick("svg", [&] { double w, h; svg_size(svgs, w, h); });
    quick("json [", [&] { std::wstring o; format_json(std::wstring(big, L'['), false, o, nullptr); });
}

// a file's remembered values: the newest kept, a path's entry replaced, round trip, forgotten
static void file_memo() {
    std::vector<FileMemo> v;
    memo_put(v, { L"C:\\a.mp3", 100, 5, -42, 1 }, 2);
    memo_put(v, { L"C:\\b.mp3", 200, 6, 7, 2 }, 2);
    memo_put(v, { L"C:\\c.mp3", 300, 7, 8, 3 }, 2);             // past the cap: a.mp3, the oldest, goes
    CHECK(v.size() == 2 && !memo_known(v, L"C:\\a.mp3") && memo_known(v, L"c:\\C.MP3"));
    memo_put(v, { L"C:\\B.mp3", 201, 9, 99, 4 }, 2);            // the same path again: replaces, not adds
    CHECK(v.size() == 2 && memo_find(v, L"C:\\b.mp3", 201, 9) && !memo_find(v, L"C:\\b.mp3", 200, 6));
    CHECK(!memo_find(v, L"C:\\c.mp3", 300, 8));                 // (same size, another write: not this file)
    std::wstring text = memo_serialize(v, L"resume");
    std::vector<FileMemo> back = memo_parse(text, L"resume");
    CHECK(back.size() == 2 && back[0].path == L"C:\\c.mp3" && back[0].size == 300 && back[0].written == 7 &&
          back[0].value == 8 && back[0].saved == 3);
    CHECK(back.size() == 2 && back[1].path == L"C:\\B.mp3" && back[1].value == 99 && back[1].saved == 4);
    CHECK(memo_parse(text, L"loudness").empty());
    std::vector<FileMemo> odd{ { L"D:\\x y, z.mp3", 5, 6, -1234, 7 } };         // blanks, a comma, a negative value
    std::vector<FileMemo> r = memo_parse(memo_serialize(odd, L"loudness"), L"loudness");
    CHECK(r.size() == 1 && r[0].path == L"D:\\x y, z.mp3" && r[0].value == -1234 && r[0].saved == 7);
    CHECK(memo_forget(back, L"c:\\C.mp3") && back.size() == 1 && !memo_forget(back, L"c:\\C.mp3"));
}

// a long item: from 10 minutes, kept 30 s in and not near its end (the last 2 % or 60 s,
// the larger), started 5 s before the place
static void resume_rules() {
    const long long S = 10000000, M = 60 * S;
    CHECK(!resume_eligible(10 * M - S) && resume_eligible(10 * M));
    CHECK(!resume_keep(20 * S, 3600 * S) && resume_keep(31 * S, 3600 * S));
    CHECK(!resume_keep(31 * S, 5 * M));
    CHECK(resume_near_end(3600 * S - 60 * S, 3600 * S) && !resume_near_end(3600 * S - 80 * S, 3600 * S));
    CHECK(resume_near_end(10 * M - 10 * S, 10 * M) && !resume_near_end(10 * M - 61 * S, 10 * M));
    CHECK(!resume_keep(3600 * S - 30 * S, 3600 * S));
    CHECK(!resume_near_end(5 * S, 0));                          // (not known: not near)
    CHECK(resume_start(100 * S) == 95 * S && resume_start(5 * S) == 0 && resume_start(3 * S) == 0);
}

static bool near_value(double a, double b) { return std::fabs(a - b) < 1e-9; }

static std::string le32_bytes(size_t v) {
    std::string s;
    for (int k = 0; k < 4; ++k) s += (char)((v >> (8 * k)) & 0xFF);
    return s;
}

// an ID3v2.3 tag of one TXXX frame (Latin-1)
static std::string id3_txxx_tag(const std::string& name, const std::string& value) {
    std::string body = std::string(1, '\0') + name + std::string(1, '\0') + value;
    std::string frame = "TXXX";
    frame += (char)((body.size() >> 24) & 0xFF);
    frame += (char)((body.size() >> 16) & 0xFF);
    frame += (char)((body.size() >> 8) & 0xFF);
    frame += (char)(body.size() & 0xFF);
    frame += std::string(2, '\0') + body;
    const size_t n = frame.size();
    std::string tag = "ID3";
    tag += '\x03';
    tag += std::string(2, '\0');
    tag += (char)((n >> 21) & 0x7F);
    tag += (char)((n >> 14) & 0x7F);
    tag += (char)((n >> 7) & 0x7F);
    tag += (char)(n & 0x7F);
    return tag + frame;
}

// an ID3v2.4 tag of one TXXX frame with these format flags (sizes synchsafe; 0x01: a data
// length indicator in front of the body)
static std::string id3v24_txxx_tag(const std::string& name, const std::string& value, uint8_t flags) {
    auto synchsafe = [](size_t n) {
        std::string s;
        s += (char)((n >> 21) & 0x7F);
        s += (char)((n >> 14) & 0x7F);
        s += (char)((n >> 7) & 0x7F);
        s += (char)(n & 0x7F);
        return s;
    };
    std::string body = std::string(1, '\0') + name + std::string(1, '\0') + value;
    if (flags & 0x01) body = synchsafe(body.size()) + body;
    std::string frame = "TXXX" + synchsafe(body.size()) + std::string(1, '\0') + std::string(1, (char)flags) + body;
    return std::string("ID3\x04\x00\x00", 6) + synchsafe(frame.size()) + frame;   // (the NULs kept)
}

// a Vorbis comment block: vendor, then the entries
static std::string vorbis_block(const std::vector<std::pair<std::string, std::string>>& comments) {
    std::string b = le32_bytes(4) + "test" + le32_bytes(comments.size());
    for (auto& [k, v] : comments) {
        std::string e = k + "=" + v;
        b += le32_bytes(e.size()) + e;
    }
    return b;
}

// an Ogg page holding these packets (lacing: 255s, then the rest)
static std::string ogg_page(const std::vector<std::string>& packets) {
    std::string segs, data;
    for (auto& p : packets) {
        size_t r = p.size();
        while (r >= 255) { segs += (char)255; r -= 255; }
        segs += (char)r;
        data += p;
    }
    std::string h = "OggS";
    h.append(22, '\0');
    h += (char)segs.size();
    return h + segs + data;
}

// the gains in a file's tags turn into the loudness they stand for (ReplayGain: -18 LUFS less
// the gain; R128: -23 LUFS less the Q7.8 gain), read from ID3v2, FLAC and Ogg comments
static void tag_gains() {
    double db = 0;
    CHECK(parse_gain_db(L"-6.54 dB", db) && near_value(db, -6.54));
    CHECK(parse_gain_db(L" +1.5 ", db) && near_value(db, 1.5));
    CHECK(parse_gain_db(L"3 dB", db) && near_value(db, 3));
    CHECK(!parse_gain_db(L"abc", db) && !parse_gain_db(L"1e3", db) && !parse_gain_db(L"dB", db));
    CHECK(near_value(lufs_from_replaygain(-6), -12) && near_value(lufs_from_r128(-256), -22));
    double lufs = 0;
    std::string id3 = id3_txxx_tag("REPLAYGAIN_TRACK_GAIN", "-6.00 dB");
    CHECK(tags_loudness((const uint8_t*)id3.data(), id3.size(), lufs) && near_value(lufs, -12));
    std::string r128 = id3_txxx_tag("R128_TRACK_GAIN", "-256");
    CHECK(tags_loudness((const uint8_t*)r128.data(), r128.size(), lufs) && near_value(lufs, -22));
    std::string other = id3_txxx_tag("TITLE", "-6.00 dB");
    CHECK(!tags_loudness((const uint8_t*)other.data(), other.size(), lufs));
    // ID3v2.4 frame flags: a data length indicator and unsynchronisation are read through; a
    // compressed or encrypted frame can't be, so it's left out
    std::string v24 = id3v24_txxx_tag("REPLAYGAIN_TRACK_GAIN", "-6.00 dB", 0x01);
    CHECK(tags_loudness((const uint8_t*)v24.data(), v24.size(), lufs) && near_value(lufs, -12));
    std::string v24u = id3v24_txxx_tag("REPLAYGAIN_TRACK_GAIN", "-6.00 dB", 0x02);
    CHECK(tags_loudness((const uint8_t*)v24u.data(), v24u.size(), lufs) && near_value(lufs, -12));
    std::string v24z = id3v24_txxx_tag("REPLAYGAIN_TRACK_GAIN", "-6.00 dB", 0x08);
    CHECK(!tags_loudness((const uint8_t*)v24z.data(), v24z.size(), lufs));
    std::string v24e = id3v24_txxx_tag("REPLAYGAIN_TRACK_GAIN", "-6.00 dB", 0x04);
    CHECK(!tags_loudness((const uint8_t*)v24e.data(), v24e.size(), lufs));
    // FLAC: a block before the comments (skipped), the comments last
    std::string block = vorbis_block({ { "artist", "x" }, { "replaygain_track_gain", "-2.5 dB" } });
    std::string flac = "fLaC";
    flac += (char)0x00;                                     // STREAMINFO, not the last
    flac += std::string("\0\0\x22", 3) + std::string(34, '\0');
    flac += (char)(0x80 | 4);                               // VORBIS_COMMENT, the last
    flac += (char)((block.size() >> 16) & 0xFF);
    flac += (char)((block.size() >> 8) & 0xFF);
    flac += (char)(block.size() & 0xFF);
    flac += block;
    CHECK(tags_loudness((const uint8_t*)flac.data(), flac.size(), lufs) && near_value(lufs, -15.5));
    // Opus: the OpusHead packet, then the OpusTags one (R128, Q7.8)
    std::string tags = "OpusTags" + vorbis_block({ { "R128_TRACK_GAIN", "512" } });
    std::string ogg = ogg_page({ std::string("OpusHead") + std::string(11, '\0'), tags });
    CHECK(tags_loudness((const uint8_t*)ogg.data(), ogg.size(), lufs) && near_value(lufs, -25));
    CHECK(!tags_loudness((const uint8_t*)nullptr, 0, lufs));
}

// the pool: the queued jobs dropped at a shutdown, the running one told so; a submit after a
// shutdown runs again
static void work_pool() {
    WorkPool pool(1);
    std::atomic<bool> started{ false }, release{ false }, sawCancel{ false }, first{ false };
    std::atomic<int> ran{ 0 };
    pool.submit([&](const std::atomic<bool>& c) {
        started = true;
        while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        sawCancel = c.load();
        ++ran;
        first = true;
    });
    for (int i = 0; i < 5; ++i) pool.submit([&](const std::atomic<bool>&) { ++ran; });
    for (int i = 0; i < 2000 && !started; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(started);
    pool.shutdown(0);                                       // (the running one isn't waited for)
    release = true;
    for (int i = 0; i < 2000 && !first; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(first && sawCancel);
    CHECK(ran == 1);
    std::atomic<bool> again{ false };
    pool.submit([&](const std::atomic<bool>& c) { again = !c; });
    for (int i = 0; i < 2000 && !again; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(again);
    pool.shutdown(2000);
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && wcscmp(argv[1], L"--fuzz") == 0) {
        fuzz(_wtoi(argv[2]), argc >= 4 ? _wcstoui64(argv[3], nullptr, 0) : 0x2545F4914F6CDD1Dull);
        std::printf("%d/%d checks passed\n", s_run - s_failed, s_run);
        return s_failed ? 1 : 0;
    }
    fuzz();
    user_choice();
    menu_rules();
    menu_layout();
    text_files();
    text_reopen();
    note_sessions();
    text_file_saves();
    open_order();
    syntax_colours();
    formatting();
    text_operations();
    queue_order();
    queue_remove();
    queue_move();
    queue_shuffle();
    player_sessions();
    playlists();
    file_memo();
    resume_rules();
    tag_gains();
    work_pool();
    shapes();
    picture_resize();
    media_text();
    cover_pick();
    spectrum_math();
    loudness();
    visuals();
    beats();
    formats();
    opus_head();
    subtitles();
    image_formats();
    ini_round_trip();
    ini_values();
    scaling();
    ini_set_erase();
    ini_keys();
    ini_decoding();
    command_line();
    command_line_round_trip();
    typed_text();
    std::printf("%d/%d checks passed\n", s_run - s_failed, s_run);
    return s_failed ? 1 : 0;
}
