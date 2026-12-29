#include "textfile.h"
#include "ini.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <cwchar>

namespace {

std::wstring from_codepage(UINT cp, const char* p, size_t n, bool strict, bool* ok = nullptr) {
    if (ok) *ok = true;
    if (!n) return {};
    DWORD flags = strict ? MB_ERR_INVALID_CHARS : 0;
    std::wstring w(n, L'\0');                   // (a byte makes a character at most: converted in one go)
    int len = MultiByteToWideChar(cp, flags, p, (int)n, w.data(), (int)n);
    if (len <= 0) {
        if (ok) *ok = false;
        w.clear();
    } else {
        w.resize((size_t)len);
    }
    return w;
}

// the code page "ANSI" means: the system's, or with the system on UTF-8 (the "Beta: Unicode UTF-8"
// option) the legacy one of the user's language, as files from before were written in
UINT ansi_cp() {
    UINT cp = GetACP();
    if (cp != CP_UTF8) return cp;
    DWORD legacy = 0;
    if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER, (LPWSTR)&legacy,
                        sizeof(legacy) / sizeof(WCHAR)) && legacy && legacy != CP_UTF8)
        return legacy;
    return 1252;
}

std::wstring from_utf16(const unsigned char* p, size_t n, bool bigEndian) {
    std::wstring w(n / 2, L'\0');
    for (size_t i = 0; i < w.size(); ++i)
        w[i] = bigEndian ? (wchar_t)(p[2 * i] << 8 | p[2 * i + 1]) : (wchar_t)(p[2 * i] | p[2 * i + 1] << 8);
    return w;
}

} // namespace

const wchar_t* encoding_name(TextEncoding e) {
    switch (e) {
        case TextEncoding::Utf8: return L"UTF-8";
        case TextEncoding::Utf8Bom: return L"UTF-8 with BOM";
        case TextEncoding::Utf16Le: return L"UTF-16 LE";
        case TextEncoding::Utf16Be: return L"UTF-16 BE";
        case TextEncoding::Ansi: return L"ANSI";
        default: return L"";
    }
}

const wchar_t* line_ending_name(LineEnding e) {
    switch (e) {
        case LineEnding::CrLf: return L"Windows (CRLF)";
        case LineEnding::Lf: return L"Unix (LF)";
        case LineEnding::Cr: return L"Macintosh (CR)";
        default: return L"";
    }
}

namespace {

struct LineEnds {
    size_t crs = 0, lfs = 0, pairs = 0;     // lone CRs, lone LFs, CRLFs
};

LineEnds count_line_ends(const std::wstring& s) {
    LineEnds c;
    const wchar_t* p = s.data();
    for (size_t i = 0, n = s.size(); i < n; ++i) {
        if (p[i] == L'\r') {
            if (i + 1 < n && p[i + 1] == L'\n') { ++c.pairs; ++i; }
            else ++c.crs;
        } else if (p[i] == L'\n') {
            ++c.lfs;
        }
    }
    return c;
}

// those all nl already (one or two characters)
bool all_line_ends(const LineEnds& c, const wchar_t* nl) {
    return nl[1] ? !c.crs && !c.lfs : !c.pairs && (nl[0] == L'\r' ? !c.lfs : !c.crs);
}

// s's line endings made nl: in place when that makes it no longer (CRLF to CR, say), the lines
// moved whole (a big file's millions of them)
void set_line_ends(std::wstring& s, const LineEnds& c, const wchar_t* nl) {
    if (all_line_ends(c, nl)) return;
    size_t nlLen = nl[1] ? 2 : 1, n = s.size(), breaks = c.crs + c.lfs + c.pairs;
    size_t size = n - breaks - c.pairs + breaks * nlLen;
    std::wstring grown;
    if (size > n) grown.assign(size, L'\0');
    const wchar_t* p = s.data();
    wchar_t* o = size > n ? grown.data() : s.data();
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && p[j] != L'\r' && p[j] != L'\n') ++j;
        memmove(o, p + i, (j - i) * sizeof(wchar_t));
        o += j - i;
        if (j == n) break;
        if (p[j] == L'\r' && j + 1 < n && p[j + 1] == L'\n') ++j;
        *o++ = nl[0];
        if (nlLen == 2) *o++ = nl[1];
        i = j + 1;
    }
    if (size > n) s.swap(grown);
    else s.resize(size);
}

// what both decoders leave to do: the ANSI's lossy check (bytes it has no character for), NUL
// characters (not a text), the line endings (the most used one; the text all CR)
void decode_finish(TextFile& f, std::wstring& w, const std::string& bytes) {
    if (f.enc == TextEncoding::Ansi && !w.empty()) {
        // (bytes the code page has no character for don't come back the same)
        std::string back(bytes.size(), '\0');
        int len = WideCharToMultiByte(ansi_cp(), 0, w.data(), (int)w.size(), back.data(), (int)bytes.size(), nullptr, nullptr);
        f.lossy = len != (int)bytes.size() || back != bytes;
    }
    f.binary = w.find(L'\0') != std::wstring::npos;
    LineEnds c = count_line_ends(w);
    f.mixedEol = (c.crs > 0) + (c.lfs > 0) + (c.pairs > 0) > 1;
    f.eol = c.lfs > c.pairs && c.lfs >= c.crs ? LineEnding::Lf : c.crs > c.pairs && c.crs > c.lfs ? LineEnding::Cr : LineEnding::CrLf;
    set_line_ends(w, c, L"\r");
    f.text.swap(w);
}

} // namespace

TextFile text_decode(const std::string& bytes) {
    TextFile f;
    const auto* p = (const unsigned char*)bytes.data();
    size_t n = bytes.size();
    std::wstring w;
    bool bomUtf8 = n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF, valid = true;
    if (bomUtf8) w = from_codepage(CP_UTF8, bytes.data() + 3, n - 3, true, &valid);
    if (bomUtf8 && valid) {
        f.enc = TextEncoding::Utf8Bom;
    } else if (bomUtf8) {
        f.enc = TextEncoding::Ansi;
        f.badUtf8 = true;
        w = from_codepage(ansi_cp(), bytes.data(), n, false);
    } else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
        f.enc = TextEncoding::Utf16Le;
        w = from_utf16(p + 2, n - 2, false);
        f.lossy = n % 2 != 0;
    } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
        f.enc = TextEncoding::Utf16Be;
        w = from_utf16(p + 2, n - 2, true);
        f.lossy = n % 2 != 0;
    } else {
        // no BOM: UTF-16 (of mostly Latin text) has a zero in every other byte
        size_t probe = std::min<size_t>(n & ~(size_t)1, 4096), zeroEven = 0, zeroOdd = 0;
        for (size_t i = 0; i < probe; ++i)
            if (!p[i]) ++(i & 1 ? zeroOdd : zeroEven);
        size_t half = probe / 2;
        if (probe >= 4 && zeroOdd * 10 >= half * 6 && zeroEven * 20 <= half) {
            f.enc = TextEncoding::Utf16Le;
            w = from_utf16(p, n, false);
            f.lossy = n % 2 != 0;
            f.bom = false;
        } else if (probe >= 4 && zeroEven * 10 >= half * 6 && zeroOdd * 20 <= half) {
            f.enc = TextEncoding::Utf16Be;
            w = from_utf16(p, n, true);
            f.lossy = n % 2 != 0;
            f.bom = false;
        } else {
            bool utf8 = true;
            w = from_codepage(CP_UTF8, bytes.data(), n, true, &utf8);
            if (!utf8) {
                f.enc = TextEncoding::Ansi;
                f.badUtf8 = true;
                w = from_codepage(ansi_cp(), bytes.data(), n, false);
            }
        }
    }
    decode_finish(f, w, bytes);
    return f;
}

TextFile text_decode_as(const std::string& bytes, TextEncoding enc) {
    TextFile f;
    f.enc = enc;
    const auto* p = (const unsigned char*)bytes.data();
    size_t n = bytes.size();
    std::wstring w;
    switch (enc) {
        case TextEncoding::Utf8:
        case TextEncoding::Utf8Bom: {
            // (the BOM goes for Utf8Bom only: that one writes it back)
            size_t skip = enc == TextEncoding::Utf8Bom && n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF ? 3 : 0;
            bool valid = true;
            w = from_codepage(CP_UTF8, bytes.data() + skip, n - skip, true, &valid);
            if (!valid) {                       // (the bytes that aren't UTF-8 become U+FFFD: saving changes them)
                w = from_codepage(CP_UTF8, bytes.data() + skip, n - skip, false);
                f.lossy = true;
            }
            break;
        }
        case TextEncoding::Utf16Le:
        case TextEncoding::Utf16Be: {
            bool be = enc == TextEncoding::Utf16Be;
            f.bom = n >= 2 && (be ? p[0] == 0xFE && p[1] == 0xFF : p[0] == 0xFF && p[1] == 0xFE);
            size_t skip = f.bom ? 2 : 0;
            w = from_utf16(p + skip, n - skip, be);
            f.lossy = (n - skip) % 2 != 0;      // (an odd byte at the end)
            break;
        }
        default:                                // ANSI
            w = from_codepage(ansi_cp(), bytes.data(), n, false);
            break;
    }
    decode_finish(f, w, bytes);
    return f;
}

std::string text_encode(const std::wstring& text, TextEncoding enc, LineEnding eol, bool* lossy, bool bom) {
    if (lossy) *lossy = false;
    const wchar_t* nl = eol == LineEnding::Lf ? L"\n" : eol == LineEnding::Cr ? L"\r" : L"\r\n";
    LineEnds c = count_line_ends(text);
    std::wstring converted;
    if (!all_line_ends(c, nl)) {
        converted = text;
        set_line_ends(converted, c, nl);
    }
    const std::wstring& t = all_line_ends(c, nl) ? text : converted;
    std::string out;
    switch (enc) {
        case TextEncoding::Utf16Le:
        case TextEncoding::Utf16Be: {
            bool be = enc == TextEncoding::Utf16Be;
            out.assign((bom ? 2 : 0) + t.size() * 2, '\0');
            char* o = out.data();
            if (bom) {
                *o++ = be ? '\xFE' : '\xFF';
                *o++ = be ? '\xFF' : '\xFE';
            }
            if (!be) {
                memcpy(o, t.data(), t.size() * 2);  // (as wchar_t is held)
                return out;
            }
            for (wchar_t c : t) {
                *o++ = (char)(c >> 8);
                *o++ = (char)(c & 0xFF);
            }
            return out;
        }
        case TextEncoding::Ansi: {
            // (never CP_UTF8, which takes neither the flag nor `used`: the call would fail and
            // the file be written empty)
            if (t.empty()) return out;
            UINT cp = ansi_cp();
            BOOL used = FALSE;
            int len = WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, t.data(), (int)t.size(), nullptr, 0, nullptr, &used);
            if (len <= 0) return out;
            out.resize((size_t)len);
            used = FALSE;
            if (WideCharToMultiByte(cp, WC_NO_BEST_FIT_CHARS, t.data(), (int)t.size(), out.data(), len, nullptr, &used) != len) out.clear();
            if (lossy) *lossy = used != FALSE;
            return out;
        }
        default: {
            if (enc == TextEncoding::Utf8Bom) out = "\xEF\xBB\xBF";
            if (t.empty()) return out;
            // (a failed conversion: empty, the BOM too - never a file of just the BOM for a text)
            int len = WideCharToMultiByte(CP_UTF8, 0, t.data(), (int)t.size(), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            size_t at = out.size();
            out.resize(at + (size_t)len);
            if (WideCharToMultiByte(CP_UTF8, 0, t.data(), (int)t.size(), out.data() + at, len, nullptr, nullptr) != len) return {};
            return out;
        }
    }
}

// ------------------------------------------------------------------
// the remembered tabs: an INI document ([notepad], then [tab1], [tab2], ...)
// ------------------------------------------------------------------
void NoteSession::remember(NoteTabState tab, bool atOrBeforeActive) {
    if (tab.dirty) tab.edited = true;       // older sessions only recorded unsaved edits
    if (!tab.pinned && !tab.edited) return;
    if (atOrBeforeActive) active = (int)tabs.size();
    tabs.push_back(std::move(tab));
}

std::wstring note_session_serialize(const NoteSession& s) {
    IniDoc d;
    const wchar_t* m = L"notepad";
    d.set(m, L"active", std::to_wstring(s.active));
    d.set(m, L"wrap", s.wrap ? L"1" : L"0");
    d.set(m, L"statusBar", s.statusBar ? L"1" : L"0");
    d.set(m, L"lineNumbers", s.lineNumbers ? L"1" : L"0");
    d.set(m, L"whitespace", s.whitespace ? L"1" : L"0");
    if (s.w > 0 && s.h > 0) {
        wchar_t b[96];
        swprintf(b, 96, L"%d,%d,%d,%d,%d", s.x, s.y, s.w, s.h, s.maximized ? 1 : 0);
        d.set(m, L"window", b);
    }
    for (size_t i = 0; i < s.tabs.size(); ++i) {
        const NoteTabState& t = s.tabs[i];
        std::wstring sec = L"tab" + std::to_wstring(i + 1);
        if (!t.path.empty()) d.set(sec, L"path", t.path);
        if (!t.cache.empty()) d.set(sec, L"cache", t.cache);
        if (t.untitled) d.set(sec, L"untitled", std::to_wstring(t.untitled));
        d.set(sec, L"dirty", t.dirty ? L"1" : L"0");
        if (t.pinned) d.set(sec, L"pinned", L"1");
        if (t.edited) d.set(sec, L"edited", L"1");
        d.set(sec, L"encoding", std::to_wstring((int)t.enc));
        d.set(sec, L"lineEnding", std::to_wstring((int)t.eol));
        d.set(sec, L"selection", std::to_wstring(t.selStart) + L"," + std::to_wstring(t.selEnd));
        d.set(sec, L"top", std::to_wstring(t.top));
        if (t.fileTime) {
            wchar_t b[24];
            swprintf(b, 24, L"%llx", t.fileTime);
            d.set(sec, L"fileTime", b);
        }
        if (!t.syntax.empty()) d.set(sec, L"syntax", t.syntax);
        d.set(sec, L"zoom", std::to_wstring(t.zoom));
        if (t.lossy) d.set(sec, L"lossy", L"1");
        if (t.mixedEol) d.set(sec, L"mixedEol", L"1");
        if (!t.bom) d.set(sec, L"bom", L"0");
        if (t.badUtf8) d.set(sec, L"badUtf8", L"1");
    }
    return ini_serialize(d);
}

NoteSession note_session_parse(const std::wstring& text) {
    NoteSession s;
    IniDoc d = ini_parse(text);
    auto num = [&](const std::wstring& sec, const wchar_t* key, int def) {
        const std::wstring* v = d.get(sec, key);
        return v && !v->empty() ? (int)wcstol(v->c_str(), nullptr, 10) : def;
    };
    auto str = [&](const std::wstring& sec, const wchar_t* key) {
        const std::wstring* v = d.get(sec, key);
        return v ? *v : std::wstring();
    };
    s.wrap = num(L"notepad", L"wrap", 1) != 0;
    s.statusBar = num(L"notepad", L"statusBar", 1) != 0;
    s.lineNumbers = num(L"notepad", L"lineNumbers", 1) != 0;
    s.whitespace = num(L"notepad", L"whitespace", 0) != 0;
    int zoom = num(L"notepad", L"zoom", 100);              // (a session from before: one zoom for all)
    int x, y, w, h, mx;
    if (swscanf(str(L"notepad", L"window").c_str(), L"%d,%d,%d,%d,%d", &x, &y, &w, &h, &mx) == 5 && w > 0 && h > 0) {
        s.x = x; s.y = y; s.w = w; s.h = h;
        s.maximized = mx != 0;
    }
    int active = num(L"notepad", L"active", 0);
    for (int i = 1; i < 10000; ++i) {
        std::wstring sec = L"tab" + std::to_wstring(i);
        if (!d.find(sec)) break;
        NoteTabState t;
        t.path = str(sec, L"path");
        t.cache = str(sec, L"cache");
        t.untitled = std::max(0, num(sec, L"untitled", 0));
        t.dirty = num(sec, L"dirty", 0) != 0;
        t.pinned = num(sec, L"pinned", 0) != 0;
        t.edited = num(sec, L"edited", 0) != 0;
        t.enc = (TextEncoding)std::clamp(num(sec, L"encoding", 0), 0, (int)TextEncoding::Count - 1);
        t.eol = (LineEnding)std::clamp(num(sec, L"lineEnding", 0), 0, (int)LineEnding::Count - 1);
        int a = 0, b = 0;
        if (swscanf(str(sec, L"selection").c_str(), L"%d,%d", &a, &b) == 2 && a >= 0 && b >= 0) {
            t.selStart = a;
            t.selEnd = b;
        }
        t.top = std::max(0, num(sec, L"top", 0));
        t.fileTime = wcstoull(str(sec, L"fileTime").c_str(), nullptr, 16);
        t.syntax = str(sec, L"syntax");
        t.zoom = std::clamp(num(sec, L"zoom", zoom), 10, 500);
        t.lossy = num(sec, L"lossy", 0) != 0;
        t.mixedEol = num(sec, L"mixedEol", 0) != 0;
        t.bom = num(sec, L"bom", 1) != 0;
        t.badUtf8 = num(sec, L"badUtf8", 0) != 0;
        // (a tab with neither a file nor kept text has nothing to show)
        if (t.path.empty() && t.cache.empty() && !t.untitled) continue;
        s.remember(std::move(t), i - 1 <= active);
    }
    return s;
}

Wrote write_new(const std::wstring& path, std::string_view data, std::string_view more, bool exclusive) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, exclusive ? CREATE_NEW : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return Wrote::NotCreated;
    bool ok = true;
    for (std::string_view part : { data, more }) {
        DWORD done = 0;
        ok = ok && (part.empty() || (WriteFile(h, part.data(), (DWORD)part.size(), &done, nullptr) && done == part.size()));
    }
    ok = ok && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok ? Wrote::Ok : Wrote::Failed;
}

namespace {

// the bytes over the file itself (through a link, into what it points to)
bool write_in_place(const std::wstring& path, const std::string& data) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    // the room reserved first: a full disk fails here, with the text as it was
    LARGE_INTEGER want{}, now{}, zero{};
    want.QuadPart = (LONGLONG)data.size();
    bool ok = GetFileSizeEx(h, &now) && (now.QuadPart >= want.QuadPart ||
              (SetFilePointerEx(h, want, nullptr, FILE_BEGIN) && SetEndOfFile(h)));
    ok = ok && SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
    DWORD done = 0;
    ok = ok && (data.empty() || (WriteFile(h, data.data(), (DWORD)data.size(), &done, nullptr) && done == data.size())) &&
         SetEndOfFile(h) && FlushFileBuffers(h);
    DWORD err = GetLastError();
    CloseHandle(h);
    SetLastError(err);
    return ok;
}

// a link (symbolic, a junction's file, a hard link's name): replaced, it would become a file
// of its own and what it was linked to not get the text
bool is_link(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return true;
    HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION fi{};
    bool linked = GetFileInformationByHandle(h, &fi) && fi.nNumberOfLinks > 1;
    CloseHandle(h);
    return linked;
}

} // namespace

bool text_file_write(const std::wstring& path, const std::string& data) {
    if (is_link(path)) return write_in_place(path, data);
    // beside it: "<name>.<number>.saving~", a name nothing else has (a file of that name already
    // there is someone's: another number)
    static unsigned s_seq = (unsigned)GetTickCount64();
    std::wstring tmp;
    Wrote w = Wrote::NotCreated;
    for (int i = 0; i < 100; ++i) {
        wchar_t tag[40];
        swprintf(tag, 40, L".%lx-%x.saving~", GetCurrentProcessId(), ++s_seq);
        tmp = path + tag;
        w = write_new(tmp, data, {}, true);
        if (w != Wrote::NotCreated || GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (w == Wrote::Ok) {
        bool ok = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES
                      ? ReplaceFileW(path.c_str(), tmp.c_str(), nullptr, REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS,
                                     nullptr, nullptr)
                      : MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
        if (ok) return true;
        DWORD err = GetLastError();             // (the caller says why)
        // a volume that can't replace (FAT, exFAT, some shares): the new text written in place
        if (err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION || err == ERROR_INVALID_PARAMETER) {
            ok = write_in_place(path, data);
            err = GetLastError();
        }
        DeleteFileW(tmp.c_str());
        SetLastError(err);
        return ok;
    }
    if (w == Wrote::Failed || GetLastError() != ERROR_ACCESS_DENIED) return false;
    return write_in_place(path, data);
}
