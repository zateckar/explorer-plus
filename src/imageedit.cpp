#include "imageedit.h"
#include "imageview.h"
#include "shapes.h"
#include "theme.h"
#include "resource.h"
#include "settings.h"
#include "shell_utils.h"
#include <gdiplus.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {

namespace gp = Gdiplus;

const wchar_t kClass[] = L"ExplorerPlusEditor";
const UINT WM_TEXT_DONE = WM_APP + 60;      // the text box is done: wParam 1 keep, 0 drop the change

enum class Tool { Select, Rect, Ellipse, Arrow, Freehand, Text, Badge };

const COLORREF kColors[] = {
    RGB(232, 17, 35), RGB(247, 99, 12), RGB(255, 196, 0), RGB(16, 137, 62),
    RGB(0, 120, 215), RGB(136, 23, 152), RGB(0, 0, 0), RGB(255, 255, 255),
};
const wchar_t* const kColorNames[] = { L"Red", L"Orange", L"Yellow", L"Green", L"Blue", L"Purple", L"Black", L"White" };
constexpr int kColorCount = ARRAYSIZE(kColors);
// line widths and text sizes offered, in units of the picture's size (1: up to 1920 pixels)
const int kWidths[] = { 1, 2, 4, 6, 8, 12, 16 };
const int kSizes[] = { 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128 };

// the toolbar's buttons
enum Btn : int {
    B_SELECT, B_RECT, B_ELLIPSE, B_ARROW, B_FREEHAND, B_TEXT, B_BADGE,
    B_COLOR,                                   // .. + kColorCount - 1
    B_MORE = B_COLOR + kColorCount,
    B_FILL, B_WIDTH, B_SIZE,
    B_UNDO, B_REDO, B_DELETE,
    B_RESIZE,
    B_OPEN, B_COPY, B_QUALITY, B_SAVE, B_SAVEAS,
    B_COUNT
};

// one of the picture file's metadata tags (EXIF, GPS, colour profile, XMP), as GDI+ reads it
struct Meta {
    PROPID id = 0;
    ULONG type = 0;
    std::vector<BYTE> data;
};

struct Editor {
    HWND wnd = nullptr, edit = nullptr, tip = nullptr;
    int dpi = 96;
    HFONT font = nullptr, glyphs = nullptr, editFont = nullptr;
    HBRUSH editBrush = nullptr;
    COLORREF editBrushColor = CLR_INVALID;
    // the picture
    std::shared_ptr<const std::vector<uint32_t>> px;    // premultiplied BGRA, w x h
    int w = 0, h = 0;
    // the file's metadata, written back on a save to JPEG, TIFF (and its colour profile to PNG); null: none
    std::shared_ptr<const std::vector<Meta>> meta;
    std::wstring path;              // the file it is (saved to); empty: a screenshot not saved yet
    std::wstring name;              // in the title
    bool shot = false;              // made from a screenshot: the screenshot icon, its own taskbar button
    bool partial = false;           // its file holds more than is edited (frames, pages, a bigger size): Save asks for a new file
    bool dirty = false;
    bool copied = false;            // (a screenshot copied, nothing changed since: closed without asking)
    DWORD copySeq = 0;              // the clipboard's sequence number after that copy: another program's copy ends it
    bool rewriteWarned = false;     // the Save over its file was asked about (once per session)
    // the view: picture pixels to client ones (x * k + ox)
    double k = 1, ox = 0, oy = 0;
    RECT canvas{};
    HBITMAP view = nullptr;         // the picture drawn at k
    int viewW = 0, viewH = 0;
    // the objects; the states before each change (the picture too: Resize changes it)
    std::vector<Shape> shapes;
    struct State {
        std::vector<Shape> shapes;
        std::shared_ptr<const std::vector<uint32_t>> px;
        int w = 0, h = 0;
    };
    std::vector<State> undo, redo;
    // a run of key presses changing the selection, one undo step for them all: arrow keys
    // moving it, or + / - renumbering a badge (another kind of change: a step of its own)
    enum class Run { None, Nudge, Step } run = Run::None;
    int sel = -1;
    // what new objects get (choosing one changes the selected object too)
    Tool tool = Tool::Rect;
    COLORREF color = kColors[0];
    bool fill = false;
    double unit = 1;                // kWidths / kSizes times this
    double width = 4, textSize = 24;
    // the mouse
    enum class Drag { None, New, Stroke, Move, Resize, Button } drag = Drag::None;
    std::vector<ShapePoint> stroke;   // the freehand stroke still being drawn
    double ax = 0, ay = 0;          // where it started (picture pixels)
    int handle = -1;
    Shape before;                   // the selected object as the drag found it
    std::vector<Shape> beforeAll;
    bool moved = false;
    // the text box: a new text, or one changed (`editing`)
    int editing = -1;
    double editX = 0, editY = 0, editSize = 24;
    COLORREF editColor = 0;
    // the toolbar
    int barH = 0;
    RECT btn[B_COUNT]{};
    int hot = -1, pressed = -1;
    COLORREF custom[16]{};
    int modal = 0;                  // a dialog of its own is up (Resize, Open, Save as): not closed under it
};

struct ModalScope {
    Editor& e;
    explicit ModalScope(Editor& ed) : e(ed) { ++e.modal; }
    ~ModalScope() { --e.modal; }
};

std::vector<Editor*> s_editors;

int px(const Editor& e, int v) { return MulDiv(v, e.dpi, 96); }

// ------------------------------------------------------------------
// drawing the objects (on screen and into the file alike)
// ------------------------------------------------------------------
gp::FontFamily& text_family() {
    static gp::FontFamily* ff = [] {
        auto* f = new gp::FontFamily(L"Segoe UI Semibold");
        if (f->GetLastStatus() != gp::Ok) { delete f; f = new gp::FontFamily(L"Segoe UI"); }
        return f;
    }();
    return *ff;
}

const gp::StringFormat* text_format() {
    static gp::StringFormat* f = [] {
        auto* s = new gp::StringFormat(gp::StringFormat::GenericTypographic());
        s->SetFormatFlags(s->GetFormatFlags() | gp::StringFormatFlagsMeasureTrailingSpaces);
        return s;
    }();
    return f;
}

gp::Color gcolor(COLORREF c, BYTE a = 255) { return gp::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }

// a text object's box from its text and size
void measure_text(Shape& s) {
    HDC dc = GetDC(nullptr);
    {
        gp::Graphics g(dc);
        g.SetPageUnit(gp::UnitPixel);
        gp::Font f(&text_family(), (gp::REAL)s.size, gp::FontStyleRegular, gp::UnitPixel);
        std::wstring t = s.text.empty() ? L" " : s.text;
        if (t.back() == L'\n') t += L' ';           // (a last empty line counts)
        gp::RectF box;
        g.MeasureString(t.c_str(), (INT)t.size(), &f, gp::PointF(0, 0), text_format(), &box);
        s.x1 = s.x0 + std::max<double>(box.Width, s.size * 0.3);
        s.y1 = s.y0 + std::max<double>(box.Height, s.size);
    }
    ReleaseDC(nullptr, dc);
}

void draw_arrow(gp::Graphics& g, const Shape& s, gp::Color color) {
    auto [left, right, shaftWidth] = shape_arrow_head(s);
    if (shaftWidth == 0) return;
    gp::PointF tip((gp::REAL)s.x1, (gp::REAL)s.y1);
    double bx = (left.x + right.x) / 2, by = (left.y + right.y) / 2;
    double dx = s.x1 - bx, dy = s.y1 - by;
    double overlap = shaftWidth / (2 * std::hypot(dx, dy));
    gp::Pen shaft(color, (gp::REAL)shaftWidth);
    g.DrawLine(&shaft, (gp::REAL)s.x0, (gp::REAL)s.y0,
               (gp::REAL)(bx + dx * overlap), (gp::REAL)(by + dy * overlap));
    gp::PointF head[] = { tip, { (gp::REAL)left.x, (gp::REAL)left.y }, { (gp::REAL)right.x, (gp::REAL)right.y } };
    gp::SolidBrush fill(color);
    g.FillPolygon(&fill, head, ARRAYSIZE(head));
}

void draw_stroke(gp::Graphics& g, const std::vector<ShapePoint>& points, ShapePoint offset,
                 gp::Color color, double width) {
    if (points.empty()) return;
    if (points.size() == 1) {
        gp::SolidBrush dot(color);
        auto p = points.front();
        g.FillEllipse(&dot, (gp::REAL)(p.x + offset.x - width / 2),
                      (gp::REAL)(p.y + offset.y - width / 2), (gp::REAL)width, (gp::REAL)width);
        return;
    }
    std::vector<gp::PointF> line;
    line.reserve(points.size());
    for (const auto& p : points) line.emplace_back((gp::REAL)(p.x + offset.x), (gp::REAL)(p.y + offset.y));
    gp::Pen pen(color, (gp::REAL)width);
    pen.SetStartCap(gp::LineCapRound);
    pen.SetEndCap(gp::LineCapRound);
    pen.SetLineJoin(gp::LineJoinRound);
    g.DrawLines(&pen, line.data(), (INT)line.size());
}

bool can_fill(ShapeKind kind) { return kind == ShapeKind::Rect || kind == ShapeKind::Ellipse; }
// text and badges go by the text size, the rest by the line width
bool sized_by_text(ShapeKind kind) { return kind == ShapeKind::Text || kind == ShapeKind::Badge; }

// a disc in the colour, the number on it in white (black on a light colour)
void draw_badge(gp::Graphics& g, const Shape& s) {
    gp::RectF r((gp::REAL)s.x0, (gp::REAL)s.y0, (gp::REAL)(s.x1 - s.x0), (gp::REAL)(s.y1 - s.y0));
    gp::SolidBrush disc(gcolor(s.color));
    g.FillEllipse(&disc, r);
    double lum = (0.299 * GetRValue(s.color) + 0.587 * GetGValue(s.color) + 0.114 * GetBValue(s.color)) / 255;
    gp::SolidBrush ink(lum > 0.6 ? gp::Color(255, 0, 0, 0) : gp::Color(255, 255, 255, 255));
    static gp::FontFamily* ff = [] {
        auto* f = new gp::FontFamily(L"Segoe UI");
        if (f->GetLastStatus() != gp::Ok) { delete f; f = new gp::FontFamily(L"Arial"); }
        return f;
    }();
    gp::Font f(ff, (gp::REAL)s.size, gp::FontStyleBold, gp::UnitPixel);
    gp::StringFormat fmt(gp::StringFormat::GenericTypographic());
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    fmt.SetFormatFlags(fmt.GetFormatFlags() | gp::StringFormatFlagsNoWrap | gp::StringFormatFlagsNoClip);
    std::wstring t = std::to_wstring(s.number);
    // (the font's line box puts digits a little low in the disc: raised slightly)
    r.Y -= (gp::REAL)(s.size * 0.04);
    g.DrawString(t.c_str(), (INT)t.size(), &f, r, &fmt, &ink);
}

void draw_shape(gp::Graphics& g, const Shape& s) {
    gp::Color c = gcolor(s.color);
    if (s.kind == ShapeKind::Badge) {
        draw_badge(g, s);
        return;
    }
    if (s.kind == ShapeKind::Arrow) {
        draw_arrow(g, s, c);
        return;
    }
    if (s.kind == ShapeKind::Stroke) {
        if (s.points) draw_stroke(g, *s.points, s.offset, c, s.width);
        return;
    }
    if (s.kind == ShapeKind::Text) {
        gp::Font f(&text_family(), (gp::REAL)s.size, gp::FontStyleRegular, gp::UnitPixel);
        gp::SolidBrush b(c);
        g.DrawString(s.text.c_str(), (INT)s.text.size(), &f, gp::PointF((gp::REAL)s.x0, (gp::REAL)s.y0), text_format(), &b);
        return;
    }
    gp::RectF r((gp::REAL)s.x0, (gp::REAL)s.y0, (gp::REAL)(s.x1 - s.x0), (gp::REAL)(s.y1 - s.y0));
    if (s.fill) {
        gp::SolidBrush b(c);
        if (s.kind == ShapeKind::Rect) g.FillRectangle(&b, r);
        else g.FillEllipse(&b, r);
    }
    gp::Pen pen(c, (gp::REAL)s.width);
    pen.SetLineJoin(gp::LineJoinMiter);
    if (s.kind == ShapeKind::Rect) g.DrawRectangle(&pen, r);
    else g.DrawEllipse(&pen, r);
}

void prepare(gp::Graphics& g) {
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(gp::TextRenderingHintAntiAlias);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
}

// the picture with the objects drawn in, at its own size (`opaque`: on white, for JPEG)
std::unique_ptr<gp::Bitmap> flatten(Editor& e, bool opaque) {
    auto out = std::make_unique<gp::Bitmap>(e.w, e.h, PixelFormat32bppARGB);
    gp::Graphics g(out.get());
    g.Clear(opaque ? gp::Color(255, 255, 255, 255) : gp::Color(0, 0, 0, 0));
    gp::Bitmap src(e.w, e.h, e.w * 4, PixelFormat32bppPARGB, (BYTE*)const_cast<uint32_t*>(e.px->data()));
    g.SetCompositingMode(opaque ? gp::CompositingModeSourceOver : gp::CompositingModeSourceCopy);
    g.SetInterpolationMode(gp::InterpolationModeNearestNeighbor);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
    g.DrawImage(&src, gp::Rect(0, 0, e.w, e.h), 0, 0, e.w, e.h, gp::UnitPixel);
    g.SetCompositingMode(gp::CompositingModeSourceOver);
    prepare(g);
    for (auto& s : e.shapes) draw_shape(g, s);
    return out;
}

// ------------------------------------------------------------------
// files and the clipboard
// ------------------------------------------------------------------
bool encoder(const wchar_t* mime, CLSID& out) {
    UINT n = 0, size = 0;
    if (gp::GetImageEncodersSize(&n, &size) != gp::Ok || !size) return false;
    std::vector<BYTE> buf(size);
    auto* info = reinterpret_cast<gp::ImageCodecInfo*>(buf.data());
    if (gp::GetImageEncoders(n, size, info) != gp::Ok) return false;
    for (UINT i = 0; i < n; ++i)
        if (lstrcmpiW(info[i].MimeType, mime) == 0) { out = info[i].Clsid; return true; }
    return false;
}

// the type a file is written as, by its extension; nullptr: not one written here
const wchar_t* mime_for(const std::wstring& path) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    static const struct { const wchar_t* ext; const wchar_t* mime; } kTypes[] = {
        { L".png", L"image/png" }, { L".jpg", L"image/jpeg" }, { L".jpeg", L"image/jpeg" }, { L".jpe", L"image/jpeg" },
        { L".jfif", L"image/jpeg" }, { L".bmp", L"image/bmp" }, { L".dib", L"image/bmp" }, { L".gif", L"image/gif" },
        { L".tif", L"image/tiff" }, { L".tiff", L"image/tiff" },
    };
    for (auto& t : kTypes)
        if (lstrcmpiW(ext, t.ext) == 0) return t.mime;
    return nullptr;
}

// the JPEG quality of a save (Maximum, High, Medium, Small); High unless another is chosen
const int kJpegQualities[] = { 100, 95, 85, 75 };
const wchar_t* const kJpegQualityNames[] = { L"Maximum", L"High", L"Medium", L"Small" };
int jpeg_quality() {
    int q = settings_pref(L"editorJpegQuality", 95);
    for (int v : kJpegQualities)
        if (v == q) return v;
    return 95;
}

// the picture file's metadata as GDI+ reads it (a file it can't read: none)
std::vector<Meta> read_meta(const std::wstring& path) {
    std::vector<Meta> out;
    gp::Bitmap src(path.c_str());
    if (src.GetLastStatus() != gp::Ok) return out;
    UINT size = 0, count = 0;
    if (src.GetPropertySize(&size, &count) != gp::Ok || !count) return out;
    std::vector<BYTE> buf(size);
    auto* items = reinterpret_cast<gp::PropertyItem*>(buf.data());
    if (src.GetAllPropertyItems(size, count, items) != gp::Ok) return out;
    for (UINT i = 0; i < count; ++i) {
        const gp::PropertyItem& it = items[i];
        if (!it.value || !it.length) continue;
        const BYTE* p = static_cast<const BYTE*>(it.value);
        out.push_back({ it.id, it.type, std::vector<BYTE>(p, p + it.length) });
    }
    return out;
}

// the EXIF types of a tag holding a number: SHORT (2 bytes), LONG (4 bytes)
constexpr ULONG kTypeShort = 3, kTypeLong = 4;
constexpr PROPID kTagWidth = 0x0100, kTagHeight = 0x0101, kTagOrientation = 0x0112, kTagIcc = 0x8773,
                 kTagExifWidth = 0xA002, kTagExifHeight = 0xA003;

// the tag set to v in its own type; false: it can't hold v (the tag is dropped then)
bool set_number(Meta& m, UINT v) {
    if (m.type == kTypeShort && m.data.size() == 2 && v <= 0xFFFF) {
        WORD x = (WORD)v;
        memcpy(m.data.data(), &x, 2);
        return true;
    }
    if (m.type == kTypeLong && m.data.size() == 4) {
        DWORD x = v;
        memcpy(m.data.data(), &x, 4);
        return true;
    }
    return false;
}

// the tags carried to JPEG and TIFF: an allowlist, as the rest describe the old file's structure
// (strips, tiles, compression, sample layout, JPEG tables) or its thumbnail (0x0201/0x0202,
// 0x5000-0x5FFF). Descriptive IFD0 tags, GPS (GDI+ ids 0x0000-0x001F), the Exif sub-IFDs and XMP.
// The IFD pointers (0x8769, 0x8825, 0xA005) go: GDI+ writes its own.
bool carried_tag(PROPID id) {
    if (id <= 0x001F) return true;                                   // (GPS)
    switch (id) {
        case 0x0100: case 0x0101:                                    // (the size: set to the picture's)
        case 0x010E: case 0x010F: case 0x0110: case 0x0112: case 0x011A: case 0x011B: case 0x0128:
        case 0x0131: case 0x0132: case 0x013B: case 0x02BC:          // (XMP)
            return true;
    }
    if (id >= 0x8000 && id <= 0xAFFF) return id != 0x8769 && id != 0x8825 && id != 0xA005;
    return false;
}

// a colour profile only if it is RGB (its header's colour space, bytes 16-19): a CMYK or grey one
// on RGB pixels makes the colours wrong in viewers
bool rgb_profile(const Meta& m) {
    return m.data.size() >= 20 && memcmp(m.data.data() + 16, "RGB ", 4) == 0;
}

// the metadata to write with the picture as `mime` holds it: the colour profile to PNG too; to
// JPEG and TIFF the carried tags, fixed to the pixels now (upright, the picture's own size)
std::vector<Meta> meta_to_write(const Editor& e, const wchar_t* mime) {
    std::vector<Meta> out;
    if (!e.meta) return out;
    bool jpegOrTiff = lstrcmpW(mime, L"image/jpeg") == 0 || lstrcmpW(mime, L"image/tiff") == 0;
    if (!jpegOrTiff && lstrcmpW(mime, L"image/png") != 0) return out;
    for (Meta m : *e.meta) {
        if (m.id == kTagIcc) { if (rgb_profile(m)) out.push_back(std::move(m)); continue; }
        if (!jpegOrTiff || !carried_tag(m.id)) continue;
        bool keep = true;
        if (m.id == kTagOrientation) keep = set_number(m, 1);            // (the pixels are upright already)
        else if (m.id == kTagWidth || m.id == kTagExifWidth) keep = set_number(m, (UINT)e.w);
        else if (m.id == kTagHeight || m.id == kTagExifHeight) keep = set_number(m, (UINT)e.h);
        if (keep) out.push_back(std::move(m));
    }
    return out;
}

bool write_file(Editor& e, const std::wstring& file) {
    const wchar_t* mime = mime_for(file);
    CLSID clsid;
    if (!mime || !encoder(mime, clsid)) return false;
    bool jpeg = lstrcmpW(mime, L"image/jpeg") == 0;
    auto bmp = flatten(e, jpeg);
    for (const Meta& m : meta_to_write(e, mime)) {
        gp::PropertyItem item{};
        item.id = m.id;
        item.type = (WORD)m.type;
        item.length = (ULONG)m.data.size();
        item.value = const_cast<BYTE*>(m.data.data());
        bmp->SetPropertyItem(&item);           // (a tag GDI+ can't take: left out)
    }
    // (written beside it, then put in its place: a failed write leaves the old one)
    std::wstring tmp = file + L".saving~";
    gp::Status st;
    if (jpeg) {
        ULONG quality = (ULONG)jpeg_quality();
        gp::EncoderParameters params;
        params.Count = 1;
        params.Parameter[0].Guid = gp::EncoderQuality;
        params.Parameter[0].Type = gp::EncoderParameterValueTypeLong;
        params.Parameter[0].NumberOfValues = 1;
        params.Parameter[0].Value = &quality;
        st = bmp->Save(tmp.c_str(), &clsid, &params);
    } else {
        st = bmp->Save(tmp.c_str(), &clsid, nullptr);
    }
    bmp.reset();
    bool ok = st == gp::Ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

std::wstring title_of(const std::wstring& file) {
    std::wstring s = PathFindFileNameW(file.c_str());
    return s;
}

void update_title(Editor& e) {
    std::wstring t = (e.dirty ? L"*" : L"") + e.name + L" - Explorer Plus";
    SetWindowTextW(e.wnd, t.c_str());
}

void set_dirty(Editor& e, bool on) {
    if (on) e.copied = false;
    if (e.dirty == on) return;
    e.dirty = on;
    update_title(e);
}

// the Save dialog: the file chosen, empty when cancelled
std::wstring ask_file(Editor& e) {
    ModalScope modal(e);
    IFileSaveDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return {};
    const COMDLG_FILTERSPEC types[] = {
        { L"PNG", L"*.png" }, { L"JPEG", L"*.jpg;*.jpeg;*.jpe;*.jfif" }, { L"Bitmap", L"*.bmp" },
        { L"GIF", L"*.gif" }, { L"TIFF", L"*.tif;*.tiff" },
    };
    static const wchar_t* const kExt[] = { L"png", L"jpg", L"bmp", L"gif", L"tif" };
    d->SetFileTypes(ARRAYSIZE(types), types);
    UINT type = 1;
    if (const wchar_t* m = mime_for(e.path)) {
        static const wchar_t* const kMime[] = { L"image/png", L"image/jpeg", L"image/bmp", L"image/gif", L"image/tiff" };
        for (UINT i = 0; i < ARRAYSIZE(kMime); ++i)
            if (lstrcmpW(m, kMime[i]) == 0) type = i + 1;
    }
    d->SetFileTypeIndex(type);
    d->SetDefaultExtension(kExt[type - 1]);
    d->SetTitle(e.path.empty() ? L"Save screenshot" : L"Save picture as");
    std::wstring base = e.name;
    if (!e.path.empty()) {
        size_t dot = base.rfind(L'.');
        if (dot != std::wstring::npos && dot > 0) base.resize(dot);
    }
    d->SetFileName(base.c_str());
    FILEOPENDIALOGOPTIONS opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT | FOS_PATHMUSTEXIST);
    // its own folder; a screenshot: Pictures\Screenshots, as Windows keeps them
    std::wstring dir;
    if (!e.path.empty()) {
        dir = e.path.substr(0, e.path.find_last_of(L"\\/"));
    } else {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Screenshots, KF_FLAG_CREATE, nullptr, &p)) ||
            SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p)))
            dir = p;
        CoTaskMemFree(p);
    }
    IShellItem* folder = nullptr;
    if (!dir.empty() && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
        d->SetFolder(folder);
        folder->Release();
    }
    std::wstring out;
    IShellItem* item = nullptr;
    if (SUCCEEDED(d->Show(e.wnd)) && SUCCEEDED(d->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { out = p; CoTaskMemFree(p); }
        item->Release();
    }
    d->Release();
    return out;
}

void end_text(Editor& e, bool keep);

bool save_as(Editor& e) {
    if (e.edit) end_text(e, true);
    std::wstring file = ask_file(e);
    if (file.empty()) return false;
    if (!mime_for(file)) {
        file += L".png";
        // (the dialog asked about the name as typed; with .png added it may be another file)
        if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES &&
            MessageBoxW(e.wnd, (L"Replace " + title_of(file) + L"?").c_str(), L"Explorer Plus", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return false;
    }
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    bool ok = write_file(e, file);
    SetCursor(old);
    if (!ok) {
        MessageBoxW(e.wnd, (L"The picture couldn't be saved:\n" + file).c_str(), L"Explorer Plus", MB_OK | MB_ICONWARNING);
        return false;
    }
    e.path = file;
    e.name = title_of(file);
    e.rewriteWarned = true;
    e.dirty = true;                 // (the title changes either way)
    set_dirty(e, false);
    return true;
}

// Save: over its file where it is a type written here and the picture edited is all the file has;
// else (a screenshot, a WebP, an animation, a TIFF's page...) Save as. Unchanged: nothing to write.
bool save(Editor& e) {
    if (e.edit) end_text(e, true);
    if (!e.dirty && !e.path.empty()) return true;
    if (e.path.empty() || e.partial || !mime_for(e.path)) return save_as(e);
    // the first save over the opened file asks once, where something is really lost: a JPEG is
    // compressed again, a TIFF is written at 8 bits a channel (a deeper one loses depth). Save as
    // keeps the original. (The metadata is written back, so it is not a reason to ask.)
    const wchar_t* kind = mime_for(e.path);
    bool jpegFile = lstrcmpW(kind, L"image/jpeg") == 0, tiffFile = lstrcmpW(kind, L"image/tiff") == 0;
    if (!e.rewriteWarned && (jpegFile || tiffFile) && GetFileAttributesW(e.path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring what = jpegFile
            ? L"Saving compresses the JPEG again, at quality " + std::to_wstring(jpeg_quality()) +
              L" (JPEG quality in the toolbar)."
            : L"Saving writes the TIFF again at 8 bits a channel, so a deeper picture loses depth.";
        int r = MessageBoxW(e.wnd,
            (what + L"\n\nYes: save over " + e.name + L".\nNo: save as a new file.").c_str(),
            L"Explorer Plus", MB_YESNOCANCEL | MB_ICONWARNING);
        if (r == IDCANCEL) return false;
        if (r == IDNO) return save_as(e);
        e.rewriteWarned = true;
    }
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    bool ok = write_file(e, e.path);
    SetCursor(old);
    if (!ok) {
        MessageBoxW(e.wnd, (L"The picture couldn't be saved:\n" + e.path).c_str(), L"Explorer Plus", MB_OK | MB_ICONWARNING);
        return false;
    }
    set_dirty(e, false);
    return true;
}

// the clipboard is busy for a moment now and then (another program's copy): asked again a few times
bool open_clipboard_retry(HWND w) {
    for (int i = 0; i < 5; ++i) {
        if (OpenClipboard(w)) return true;
        Sleep(20);
    }
    return false;
}

// a screenshot still on the clipboard is not lost by closing; another program's copy since, it is
bool copy_kept(const Editor& e) { return e.copied && GetClipboardSequenceNumber() == e.copySeq; }

// the picture as drawn: a DIB (any program), and a PNG (keeps transparency)
void copy(Editor& e) {
    if (e.edit) end_text(e, true);
    auto bmp = flatten(e, false);
    gp::Rect r(0, 0, e.w, e.h);
    gp::BitmapData bd{};
    if (bmp->LockBits(&r, gp::ImageLockModeRead, PixelFormat32bppARGB, &bd) != gp::Ok) return;
    size_t row = (size_t)e.w * 4, bytes = row * e.h;
    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bytes);
    if (dib) {
        auto* bih = (BITMAPINFOHEADER*)GlobalLock(dib);
        *bih = { sizeof(BITMAPINFOHEADER), e.w, e.h, 1, 32, BI_RGB, (DWORD)bytes };
        BYTE* dst = (BYTE*)(bih + 1);
        for (int y = 0; y < e.h; ++y)                // (bottom-up)
            memcpy(dst + row * (e.h - 1 - y), (BYTE*)bd.Scan0 + (size_t)bd.Stride * y, row);
        GlobalUnlock(dib);
    }
    bmp->UnlockBits(&bd);
    HGLOBAL png = nullptr;
    CLSID clsid;
    IStream* st = nullptr;
    if (encoder(L"image/png", clsid) && SUCCEEDED(CreateStreamOnHGlobal(nullptr, FALSE, &st))) {
        if (bmp->Save(st, &clsid, nullptr) != gp::Ok || FAILED(GetHGlobalFromStream(st, &png))) png = nullptr;
        st->Release();
    }
    bool put = false;
    if (open_clipboard_retry(e.wnd)) {
        EmptyClipboard();
        if (dib && SetClipboardData(CF_DIB, dib)) { dib = nullptr; put = true; }
        if (png && SetClipboardData(RegisterClipboardFormatW(L"PNG"), png)) { png = nullptr; put = true; }
        CloseClipboard();
    }
    if (dib) GlobalFree(dib);
    if (png) GlobalFree(png);
    if (put && e.path.empty()) {
        e.copied = true;
        e.copySeq = GetClipboardSequenceNumber();
    }
}

// ------------------------------------------------------------------
// changes
// ------------------------------------------------------------------
void invalidate_canvas(Editor& e) { InvalidateRect(e.wnd, &e.canvas, FALSE); }
void invalidate_bar(Editor& e) {
    RECT r{ 0, 0, 0x7FFF, e.barH };
    InvalidateRect(e.wnd, &r, FALSE);
}

void layout(Editor& e);
void picture_changed(Editor& e);

void push_undo(Editor& e, std::vector<Shape> state) {
    e.undo.push_back({ std::move(state), e.px, e.w, e.h });
    if (e.undo.size() > 300) e.undo.erase(e.undo.begin());
    e.redo.clear();
    e.run = Editor::Run::None;
    set_dirty(e, true);
    invalidate_bar(e);
}

void checkpoint(Editor& e) { push_undo(e, e.shapes); }

void select(Editor& e, int i) {
    e.sel = i >= 0 && i < (int)e.shapes.size() ? i : -1;
    if (e.sel >= 0) {                       // (the toolbar shows what it has)
        const Shape& s = e.shapes[e.sel];
        e.color = s.color;
        if (sized_by_text(s.kind)) e.textSize = s.size;
        else {
            if (can_fill(s.kind)) e.fill = s.fill;
            e.width = s.width;
        }
    }
    e.run = Editor::Run::None;
    invalidate_canvas(e);
    invalidate_bar(e);
}

void undo_redo(Editor& e, bool undo) {
    if (e.edit) end_text(e, true);
    auto& from = undo ? e.undo : e.redo;
    auto& to = undo ? e.redo : e.undo;
    if (from.empty()) return;
    Editor::State st = std::move(from.back());
    from.pop_back();
    to.push_back({ std::move(e.shapes), e.px, e.w, e.h });
    e.shapes = std::move(st.shapes);
    e.sel = -1;
    e.run = Editor::Run::None;
    if (st.px != e.px) {                    // (a resize undone or done again)
        e.px = std::move(st.px);
        e.w = st.w;
        e.h = st.h;
        picture_changed(e);
    }
    set_dirty(e, true);
    invalidate_canvas(e);
    invalidate_bar(e);
}

void delete_selected(Editor& e) {
    if (e.sel < 0) return;
    checkpoint(e);
    e.shapes.erase(e.shapes.begin() + e.sel);
    select(e, -1);
}

void text_font(Editor& e);

void set_color(Editor& e, COLORREF c) {
    e.color = c;
    if (e.edit) {
        e.editColor = c;
        InvalidateRect(e.edit, nullptr, TRUE);
    } else if (e.sel >= 0 && e.shapes[e.sel].color != c) {
        checkpoint(e);
        e.shapes[e.sel].color = c;
        invalidate_canvas(e);
    }
    invalidate_bar(e);
}

void set_fill(Editor& e, bool on) {
    e.fill = on;
    if (e.sel >= 0 && !e.edit && can_fill(e.shapes[e.sel].kind) && e.shapes[e.sel].fill != on) {
        checkpoint(e);
        e.shapes[e.sel].fill = on;
        invalidate_canvas(e);
    }
    invalidate_bar(e);
}

void set_width(Editor& e, double wd) {
    e.width = wd;
    if (e.sel >= 0 && !e.edit && !sized_by_text(e.shapes[e.sel].kind) && e.shapes[e.sel].width != wd) {
        checkpoint(e);
        e.shapes[e.sel].width = wd;
        invalidate_canvas(e);
    }
    invalidate_bar(e);
}

void fit_text_box(Editor& e);

void set_size(Editor& e, double size) {
    e.textSize = size;
    if (e.edit) {
        e.editSize = size;
        text_font(e);
        fit_text_box(e);
    } else if (e.sel >= 0 && sized_by_text(e.shapes[e.sel].kind) && e.shapes[e.sel].size != size) {
        checkpoint(e);
        Shape& s = e.shapes[e.sel];
        s.size = size;
        if (s.kind == ShapeKind::Badge) shape_badge_fit(s);
        else measure_text(s);
        invalidate_canvas(e);
    }
    invalidate_bar(e);
}

// the selected badge's number one up or down (+ / -); the next badges count on from the highest
bool step_badge(Editor& e, int by) {
    if (e.sel < 0 || e.edit || e.shapes[e.sel].kind != ShapeKind::Badge) return false;
    Shape& s = e.shapes[e.sel];
    if (s.number + by < 0) return true;
    if (e.run != Editor::Run::Step) { checkpoint(e); e.run = Editor::Run::Step; }      // (a run of presses: one undo step)
    s.number += by;
    shape_badge_fit(s);
    invalidate_canvas(e);
    return true;
}

void set_tool(Editor& e, Tool t) {
    if (e.edit) end_text(e, true);
    e.tool = t;
    // a drawing tool: the colour and fill picked next are for the next object, not the last one
    if (t != Tool::Select && e.sel >= 0) select(e, -1);
    invalidate_bar(e);
}

// ------------------------------------------------------------------
// the text box: typed into where the text goes, at its size and colour
// ------------------------------------------------------------------
LRESULT CALLBACK edit_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    HWND owner = GetParent(h);
    bool shift = GetKeyState(VK_SHIFT) < 0;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) { PostMessageW(owner, WM_TEXT_DONE, 0, 0); return 0; }
            if (wp == VK_RETURN && !shift) { PostMessageW(owner, WM_TEXT_DONE, 1, 0); return 0; }   // (Shift+Enter: a new line)
            break;
        case WM_CHAR:
            if (wp == VK_ESCAPE || (wp == L'\r' && !shift)) return 0;
            break;
        case WM_KILLFOCUS: PostMessageW(owner, WM_TEXT_DONE, 1, 0); break;
        case WM_GETDLGCODE: return DLGC_WANTALLKEYS;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

void text_font(Editor& e) {
    HFONT old = e.editFont;
    LOGFONTW lf{};
    lf.lfHeight = -std::max(6, (int)std::lround(e.editSize * e.k));
    lf.lfWeight = FW_SEMIBOLD;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    e.editFont = CreateFontIndirectW(&lf);
    if (e.edit) {
        SendMessageW(e.edit, WM_SETFONT, (WPARAM)e.editFont, TRUE);
        SendMessageW(e.edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    }
    if (old) DeleteObject(old);
}

std::wstring edit_text(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring t(n + 1, L'\0');
    GetWindowTextW(h, t.data(), n + 1);
    t.resize(n);
    std::wstring out;
    for (wchar_t c : t) if (c != L'\r') out += c;
    return out;
}

// the box as big as its text (and a little room to type on)
void fit_text_box(Editor& e) {
    if (!e.edit) return;
    std::wstring t = edit_text(e.edit);
    if (t.empty() || t.back() == L'\n') t += L'W';
    HDC dc = GetDC(e.edit);
    HGDIOBJ of = SelectObject(dc, e.editFont);
    RECT r{ 0, 0, 0, 0 };
    DrawTextW(dc, t.c_str(), (int)t.size(), &r, DT_CALCRECT | DT_NOPREFIX | DT_EXPANDTABS);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, of);
    ReleaseDC(e.edit, dc);
    int x = (int)std::lround(e.ox + e.editX * e.k), y = (int)std::lround(e.oy + e.editY * e.k);
    int wd = r.right + tm.tmAveCharWidth * 2 + px(e, 4), ht = r.bottom + px(e, 2);
    SetWindowPos(e.edit, HWND_TOP, x, y, wd, ht, SWP_NOACTIVATE);
}

// a text typed at (x, y) (picture pixels), or text object `shape` changed
void begin_text(Editor& e, int shape, double x, double y) {
    if (e.edit) end_text(e, true);
    e.editing = shape;
    if (shape >= 0) {
        select(e, shape);
        const Shape& s = e.shapes[shape];
        x = s.x0;
        y = s.y0;
        e.editSize = s.size;
        e.editColor = s.color;
    } else {
        select(e, -1);
        e.editSize = e.textSize;
        e.editColor = e.color;
    }
    e.editX = x;
    e.editY = y;
    e.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_MULTILINE | ES_AUTOHSCROLL | ES_AUTOVSCROLL | ES_WANTRETURN,
                             0, 0, 0, 0, e.wnd, nullptr, g_hinst, nullptr);
    if (!e.edit) return;
    SetWindowSubclass(e.edit, edit_proc, 1, 0);
    text_font(e);
    if (shape >= 0) {
        std::wstring t;
        for (wchar_t c : e.shapes[shape].text) { if (c == L'\n') t += L'\r'; t += c; }
        SetWindowTextW(e.edit, t.c_str());
        SendMessageW(e.edit, EM_SETSEL, 0, -1);
    }
    fit_text_box(e);
    ShowWindow(e.edit, SW_SHOW);
    SetFocus(e.edit);
    invalidate_canvas(e);
}

void end_text(Editor& e, bool keep) {
    if (!e.edit) return;
    HWND ed = e.edit;
    e.edit = nullptr;                       // (first: losing the focus posts WM_TEXT_DONE again)
    std::wstring t = edit_text(ed);
    while (!t.empty() && iswspace(t.back())) t.pop_back();
    if (GetFocus() == ed) SetFocus(e.wnd);
    DestroyWindow(ed);
    int i = e.editing;
    e.editing = -1;
    if (keep) {
        if (i >= 0 && i < (int)e.shapes.size()) {
            Shape s = e.shapes[i];
            if (t.empty()) {
                checkpoint(e);
                e.shapes.erase(e.shapes.begin() + i);
                e.sel = -1;
            } else if (t != s.text || s.size != e.editSize || s.color != e.editColor) {
                checkpoint(e);
                s.text = t;
                s.size = e.editSize;
                s.color = e.editColor;
                measure_text(s);
                e.shapes[i] = s;
            }
        } else if (!t.empty()) {
            checkpoint(e);
            Shape s;
            s.kind = ShapeKind::Text;
            s.x0 = e.editX;
            s.y0 = e.editY;
            s.color = e.editColor;
            s.size = e.editSize;
            s.text = t;
            measure_text(s);
            e.shapes.push_back(s);
            e.sel = (int)e.shapes.size() - 1;
        }
    }
    invalidate_canvas(e);
    invalidate_bar(e);
}

// ------------------------------------------------------------------
// layout and painting
// ------------------------------------------------------------------
// the buttons from the left, copy and save at the right end; `compact`: narrower, for a narrow
// window. Returns the width it needs.
int layout_bar(const Editor& e, int width, bool compact, RECT* buttons) {
    int bh = px(e, 36), y = (e.barH - bh) / 2, x = px(e, 8);
    int tool = px(e, compact ? 32 : 40), sp = px(e, 2);
    auto put = [&](int b, int wd) {
        if (buttons) buttons[b] = { x, y, x + wd, y + bh };
        x += wd + sp;
    };
    auto gap = [&] { x += px(e, compact ? 4 : 14); };
    for (int b = B_SELECT; b <= B_BADGE; ++b) put(b, tool);
    gap();
    for (int i = 0; i < kColorCount; ++i) put(B_COLOR + i, px(e, compact ? 26 : 30));
    put(B_MORE, px(e, compact ? 32 : 36));
    gap();
    put(B_FILL, tool);
    put(B_WIDTH, px(e, compact ? 52 : 60));
    put(B_SIZE, px(e, compact ? 60 : 66));
    gap();
    put(B_UNDO, tool);
    put(B_REDO, tool);
    put(B_DELETE, tool);
    gap();
    put(B_RESIZE, tool);
    int right = 5 * tool + 4 * sp + px(e, 8);
    int need = x + px(e, 12) + right;
    x = std::max(x + px(e, 12), width - right);
    put(B_OPEN, tool);
    put(B_COPY, tool);
    put(B_QUALITY, tool);
    put(B_SAVE, tool);
    put(B_SAVEAS, tool);
    return need;
}

int min_width(const Editor& e) {
    RECT frame{ 0, 0, layout_bar(e, 0, true, nullptr), 0 };
    AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, e.dpi);
    return frame.right - frame.left;
}

void layout(Editor& e) {
    RECT rc{};
    GetClientRect(e.wnd, &rc);
    e.barH = px(e, 52);
    if (layout_bar(e, rc.right, false, e.btn) > rc.right) layout_bar(e, rc.right, true, e.btn);
    for (int b = 0; b < B_COUNT; ++b) {
        TTTOOLINFOW ti{ sizeof(ti) };
        ti.hwnd = e.wnd;
        ti.uId = (UINT_PTR)b + 1;
        ti.rect = e.btn[b];
        SendMessageW(e.tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti);
    }
    // the picture fitted to the rest, never enlarged
    e.canvas = { 0, e.barH, rc.right, rc.bottom };
    int m = px(e, 16);
    double aw = std::max(1L, rc.right - 2 * m), ah = std::max(1L, rc.bottom - e.barH - 2 * m);
    e.k = std::min({ 1.0, aw / e.w, ah / e.h });
    double dw = std::max(1.0, std::round(e.w * e.k)), dh = std::max(1.0, std::round(e.h * e.k));
    e.ox = std::floor((rc.right - dw) / 2);
    e.oy = std::floor(e.barH + (rc.bottom - e.barH - dh) / 2);
    if (e.edit) { text_font(e); fit_text_box(e); }
}

void make_view(Editor& e, int dw, int dh) {
    if (e.view && e.viewW == dw && e.viewH == dh) return;
    if (e.view) DeleteObject(e.view);
    e.view = nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), dw, -dh, 1, 32, BI_RGB };
    void* bits = nullptr;
    e.view = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!e.view) return;
    gp::Bitmap src(e.w, e.h, e.w * 4, PixelFormat32bppPARGB, (BYTE*)const_cast<uint32_t*>(e.px->data()));
    gp::Bitmap out(dw, dh, dw * 4, PixelFormat32bppPARGB, (BYTE*)bits);
    gp::Graphics g(&out);
    g.SetCompositingMode(gp::CompositingModeSourceCopy);
    g.SetInterpolationMode(dw == e.w && dh == e.h ? gp::InterpolationModeNearestNeighbor : gp::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
    gp::ImageAttributes clampEdges;
    clampEdges.SetWrapMode(gp::WrapModeTileFlipXY);
    g.DrawImage(&src, gp::Rect(0, 0, dw, dh), 0, 0, e.w, e.h, gp::UnitPixel, &clampEdges);
    e.viewW = dw;
    e.viewH = dh;
}

// the picture replaced (resized, or that undone): drawn again, fitted again; the line widths
// and text sizes offered follow its size
void picture_changed(Editor& e) {
    if (e.view) DeleteObject(e.view);
    e.view = nullptr;
    e.viewW = e.viewH = 0;
    double unit = std::max(1.0, std::round(std::max(e.w, e.h) / 1920.0));
    if (unit != e.unit) {
        e.width *= unit / e.unit;
        e.textSize *= unit / e.unit;
        e.unit = unit;
    }
    layout(e);
    InvalidateRect(e.wnd, nullptr, FALSE);
}

bool enabled(const Editor& e, int b) {
    switch (b) {
        case B_FILL:
            // (rectangles and ellipses: text is drawn in its colour, with nothing behind it)
            if (e.sel >= 0) return can_fill(e.shapes[e.sel].kind);
            return e.tool == Tool::Select || e.tool == Tool::Rect || e.tool == Tool::Ellipse;
        case B_UNDO: return !e.undo.empty();
        case B_REDO: return !e.redo.empty();
        case B_DELETE: return e.sel >= 0 && !e.edit;
    }
    return true;
}

bool toggled(const Editor& e, int b) {
    switch (b) {
        case B_SELECT: return e.tool == Tool::Select;
        case B_RECT: return e.tool == Tool::Rect;
        case B_ELLIPSE: return e.tool == Tool::Ellipse;
        case B_ARROW: return e.tool == Tool::Arrow;
        case B_FREEHAND: return e.tool == Tool::Freehand;
        case B_TEXT: return e.tool == Tool::Text;
        case B_BADGE: return e.tool == Tool::Badge;
        case B_FILL: return enabled(e, b) && e.fill;
    }
    return false;
}

void glyph(Editor& e, HDC dc, wchar_t g, const RECT& r, COLORREF c) {
    HGDIOBJ of = SelectObject(dc, e.glyphs);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c);
    RECT rr = r;
    wchar_t s[2] = { g, 0 };
    DrawTextW(dc, s, 1, &rr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, of);
}

// the tools' icons
void tool_icon(Editor& e, gp::Graphics& g, int b, const RECT& r, COLORREF c) {
    float cx = (r.left + r.right) / 2.0f, cy = (r.top + r.bottom) / 2.0f, u = (float)e.dpi / 96.0f;
    gp::Pen pen(gcolor(c), 1.4f * u);
    pen.SetLineJoin(gp::LineJoinRound);
    if (b == B_SELECT) {
        const float pts[][2] = { { -4, -8 }, { -4, 6 }, { -0.5f, 2.5f }, { 2, 8 }, { 4, 7 }, { 1.5f, 1.5f }, { 6, 1.5f } };
        gp::PointF p[ARRAYSIZE(pts)];
        for (size_t i = 0; i < ARRAYSIZE(pts); ++i) p[i] = gp::PointF(cx + pts[i][0] * u, cy + pts[i][1] * u);
        g.DrawPolygon(&pen, p, ARRAYSIZE(pts));
    } else if (b == B_RECT) {
        g.DrawRectangle(&pen, cx - 8 * u, cy - 6 * u, 16 * u, 12 * u);
    } else if (b == B_ELLIPSE) {
        g.DrawEllipse(&pen, cx - 8.5f * u, cy - 6.5f * u, 17 * u, 13 * u);
    } else if (b == B_ARROW) {
        Shape arrow;
        arrow.kind = ShapeKind::Arrow;
        arrow.width = 1.7 * u;
        shape_span(arrow, cx - 7 * u, cy + 7 * u, cx + 7 * u, cy - 7 * u, false);
        draw_arrow(g, arrow, gcolor(c));
    } else if (b == B_BADGE) {
        Shape badge = shape_badge(cx, cy, 1, 11 * u);
        badge.color = c;
        draw_badge(g, badge);
    }
}

void paint_bar(Editor& e, HDC dc, const RECT& rc) {
    const Palette& c = pal();
    RECT bar{ 0, 0, rc.right, e.barH };
    fill_rect(dc, bar, c.layer);
    RECT line{ 0, e.barH - 1, rc.right, e.barH };
    fill_rect(dc, line, c.divider);
    gp::Graphics g(dc);
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
    for (int b = 0; b < B_COUNT; ++b) {
        const RECT& r = e.btn[b];
        bool en = enabled(e, b), hot = e.hot == b && en, down = hot && e.pressed == b;
        COLORREF fg = en ? c.text : c.textDisabled;
        int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        if (toggled(e, b)) fill_rrect(dc, r, px(e, 4), down ? c.pressed : blend(c.layer, c.text, hot ? 0.16 : 0.11));
        else if (hot) fill_rrect(dc, r, px(e, 4), down ? c.pressed : c.hover);
        if (b >= B_COLOR && b < B_COLOR + kColorCount) {
            COLORREF col = kColors[b - B_COLOR];
            int d = std::min(px(e, 18), (int)(r.right - r.left) - px(e, 8));
            RECT sw{ cx - d / 2, cy - d / 2, cx - d / 2 + d, cy - d / 2 + d };
            if (col == e.color) {           // (the colour in use: ringed)
                RECT ring = sw;
                InflateRect(&ring, px(e, 4), px(e, 4));
                fill_rrect(dc, ring, (ring.right - ring.left) / 2, c.text);
                InflateRect(&ring, -px(e, 2), -px(e, 2));
                fill_rrect(dc, ring, (ring.right - ring.left) / 2, hot ? c.hover : c.layer);
            }
            fill_rrect(dc, sw, d / 2, col, blend(col, c.text, 0.45));
            continue;
        }
        switch (b) {
            case B_SELECT: case B_RECT: case B_ELLIPSE: case B_ARROW: case B_BADGE: tool_icon(e, g, b, r, fg); break;
            case B_FREEHAND: glyph(e, dc, L'\xE70F', r, fg); break;
            case B_TEXT: glyph(e, dc, L'\xE8D2', r, fg); break;
            case B_MORE: glyph(e, dc, L'\xE790', r, fg); break;
            case B_FILL: {                  // a square in the colour: filled or not
                int d = px(e, 16);
                RECT sq{ cx - d / 2, cy - d / 2, cx - d / 2 + d, cy - d / 2 + d };
                COLORREF edge = !en ? c.textDisabled : e.color == c.layer ? c.text : e.color;
                bool fill = en && e.fill;
                fill_rrect(dc, sq, px(e, 2), fill ? e.color : CLR_NONE, edge);
                if (!fill) { InflateRect(&sq, -1, -1); fill_rrect(dc, sq, px(e, 2), CLR_NONE, edge); }
                break;
            }
            case B_WIDTH: {                 // a line as thick as the width (its place among the choices)
                int i = 0;
                for (int j = 0; j < (int)ARRAYSIZE(kWidths); ++j)
                    if (kWidths[j] * e.unit <= e.width + 0.01) i = j;
                float t = (1.0f + i * 0.9f) * e.dpi / 96.0f;
                gp::Pen pen(gcolor(fg), t);
                g.DrawLine(&pen, (gp::REAL)r.left + px(e, 8), (gp::REAL)cy, (gp::REAL)r.right - px(e, 22), (gp::REAL)cy);
                RECT ch{ r.right - px(e, 20), r.top, r.right - px(e, 4), r.bottom };
                glyph(e, dc, L'\xE70D', ch, fg);
                break;
            }
            case B_SIZE: {
                RECT tr{ r.left + px(e, 6), r.top, r.right - px(e, 20), r.bottom };
                HGDIOBJ of = SelectObject(dc, e.font);
                SetTextColor(dc, fg);
                SetBkMode(dc, TRANSPARENT);
                std::wstring t = L"A " + std::to_wstring((int)std::lround(e.textSize));
                DrawTextW(dc, t.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(dc, of);
                RECT ch{ r.right - px(e, 20), r.top, r.right - px(e, 4), r.bottom };
                glyph(e, dc, L'\xE70D', ch, fg);
                break;
            }
            case B_UNDO: glyph(e, dc, L'\xE7A7', r, fg); break;
            case B_REDO: glyph(e, dc, L'\xE7A6', r, fg); break;
            case B_DELETE: glyph(e, dc, L'\xE74D', r, fg); break;
            case B_RESIZE: glyph(e, dc, L'\xE740', r, fg); break;
            case B_OPEN: glyph(e, dc, L'\xE838', r, fg); break;
            case B_COPY: glyph(e, dc, L'\xE8C8', r, fg); break;
            case B_QUALITY: glyph(e, dc, L'\xE713', r, fg); break;
            case B_SAVE: glyph(e, dc, L'\xE74E', r, fg); break;
            case B_SAVEAS: glyph(e, dc, L'\xE792', r, fg); break;
        }
    }
}

void paint(Editor& e) {
    BufferedPaint bp(e.wnd);
    HDC dc = bp.dc;
    const Palette& c = pal();
    RECT canvas{ 0, e.barH, bp.rc.right, bp.rc.bottom };
    fill_rect(dc, canvas, blend(c.content, RGB(128, 128, 128), 0.12));
    int dw = std::max(1, (int)std::lround(e.w * e.k)), dh = std::max(1, (int)std::lround(e.h * e.k));
    int x = (int)e.ox, y = (int)e.oy;
    make_view(e, dw, dh);
    if (e.view) {
        HDC mem = CreateCompatibleDC(dc);
        HGDIOBJ old = SelectObject(mem, e.view);
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };      // (a transparent picture: on the background)
        AlphaBlend(dc, x, y, dw, dh, mem, 0, 0, dw, dh, bf);
        SelectObject(mem, old);
        DeleteDC(mem);
    }
    {
        gp::Graphics g(dc);
        prepare(g);
        g.SetClip(gp::Rect(x, y, dw, dh));
        g.TranslateTransform((gp::REAL)e.ox, (gp::REAL)e.oy);
        g.ScaleTransform((gp::REAL)e.k, (gp::REAL)e.k);
        for (int i = 0; i < (int)e.shapes.size(); ++i)
            if (!(e.edit && i == e.editing)) draw_shape(g, e.shapes[i]);
        if (e.drag == Editor::Drag::Stroke) draw_stroke(g, e.stroke, {}, gcolor(e.color), e.width);
        g.ResetTransform();
        g.ResetClip();
        // the selected object: a frame, and the handles that resize it
        if (e.sel >= 0 && e.sel < (int)e.shapes.size() && !(e.edit && e.sel == e.editing)) {
            const Shape& s = e.shapes[e.sel];
            if (s.kind != ShapeKind::Arrow) {
                double pad = sized_by_text(s.kind) ? px(e, 4) : 0;
                if (s.kind == ShapeKind::Stroke) pad = px(e, 4) + s.width * e.k / 2;
                gp::RectF box((gp::REAL)(e.ox + s.x0 * e.k - pad), (gp::REAL)(e.oy + s.y0 * e.k - pad),
                              (gp::REAL)((s.x1 - s.x0) * e.k + 2 * pad), (gp::REAL)((s.y1 - s.y0) * e.k + 2 * pad));
                gp::Pen under(gp::Color(160, 255, 255, 255), 1.0f), dash(gcolor(c.accent), 1.0f);
                dash.SetDashStyle(gp::DashStyleDash);
                g.DrawRectangle(&under, box);
                g.DrawRectangle(&dash, box);
            }
            int handles = shape_handle_count(s);
            if (handles > 0) {
                gp::SolidBrush face(gp::Color(255, 255, 255, 255));
                gp::Pen edge(gcolor(c.accent), 1.0f);
                float hs = (float)px(e, 8);
                for (int h = 0; h < handles; ++h) {
                    double hx, hy;
                    shape_handle_pos(s, h, hx, hy);
                    gp::RectF hr((gp::REAL)(e.ox + hx * e.k - hs / 2), (gp::REAL)(e.oy + hy * e.k - hs / 2), hs, hs);
                    g.FillRectangle(&face, hr);
                    g.DrawRectangle(&edge, hr);
                }
            }
        }
    }
    paint_bar(e, dc, bp.rc);
}

// ------------------------------------------------------------------
// the mouse
// ------------------------------------------------------------------
void to_picture(const Editor& e, int x, int y, double& X, double& Y) {
    X = (x - e.ox) / e.k;
    Y = (y - e.oy) / e.k;
}

int bar_hit(const Editor& e, POINT pt) {
    for (int b = 0; b < B_COUNT; ++b)
        if (PtInRect(&e.btn[b], pt)) return b;
    return -1;
}

void begin_drag(Editor& e, Editor::Drag d, double X, double Y) {
    e.drag = d;
    e.ax = X;
    e.ay = Y;
    e.beforeAll = e.shapes;
    e.before = e.sel >= 0 ? e.shapes[e.sel] : Shape();
    e.moved = false;
    SetCapture(e.wnd);
}

void menu_choice(Editor& e, int b);

void on_down(Editor& e, int x, int y, bool dbl) {
    POINT pt{ x, y };
    if (y < e.barH) {
        int b = bar_hit(e, pt);
        if (b >= 0 && enabled(e, b)) {
            e.hot = e.pressed = b;
            e.drag = Editor::Drag::Button;
            SetCapture(e.wnd);
            invalidate_bar(e);
        }
        return;
    }
    if (e.edit) { end_text(e, true); return; }     // (a click elsewhere ends the typing)
    SetFocus(e.wnd);
    double X, Y;
    to_picture(e, x, y, X, Y);
    if (e.tool == Tool::Freehand) {
        if (X < 0 || Y < 0 || X >= e.w || Y >= e.h) return;
        select(e, -1);
        e.stroke = { { X, Y } };
        e.drag = Editor::Drag::Stroke;
        SetCapture(e.wnd);
        return;
    }
    double tol = px(e, 5) / e.k;
    if (e.sel >= 0) {                           // a handle of the one selected: resized
        int h = shape_handle_at(e.shapes[e.sel], X, Y, tol);
        if (h >= 0) {
            begin_drag(e, Editor::Drag::Resize, X, Y);
            e.handle = h;
            return;
        }
    }
    int hit = shapes_hit(e.shapes, X, Y, tol);
    if (dbl && hit >= 0 && e.shapes[hit].kind == ShapeKind::Text) { begin_text(e, hit, 0, 0); return; }
    switch (e.tool) {
        case Tool::Select:
            select(e, hit);
            if (hit >= 0) begin_drag(e, Editor::Drag::Move, X, Y);
            break;
        case Tool::Text:
            if (hit >= 0 && e.shapes[hit].kind == ShapeKind::Text) begin_text(e, hit, 0, 0);
            else begin_text(e, -1, std::clamp(X, 0.0, (double)e.w), std::clamp(Y, 0.0, (double)e.h));
            break;
        case Tool::Badge:
            if (hit >= 0 && e.shapes[hit].kind == ShapeKind::Badge) {     // (one there: moved)
                select(e, hit);
                begin_drag(e, Editor::Drag::Move, X, Y);
                break;
            }
            if (X < 0 || Y < 0 || X >= e.w || Y >= e.h) break;
            // put where clicked, numbered on from the highest; dragged on, it moves with the mouse
            e.sel = -1;
            begin_drag(e, Editor::Drag::New, X, Y);
            {
                Shape s = shape_badge(X, Y, shapes_next_badge(e.shapes), e.textSize);
                s.color = e.color;
                e.shapes.push_back(s);
                e.sel = (int)e.shapes.size() - 1;
                e.before = s;
            }
            invalidate_canvas(e);
            invalidate_bar(e);
            break;
        default: {
            X = std::clamp(X, 0.0, (double)e.w);
            Y = std::clamp(Y, 0.0, (double)e.h);
            e.sel = -1;
            begin_drag(e, Editor::Drag::New, X, Y);         // (the shapes before it: the undo step)
            Shape s;
            s.kind = e.tool == Tool::Rect ? ShapeKind::Rect : e.tool == Tool::Ellipse ? ShapeKind::Ellipse : ShapeKind::Arrow;
            s.x0 = s.x1 = X;
            s.y0 = s.y1 = Y;
            s.color = e.color;
            s.fill = can_fill(s.kind) && e.fill;
            s.width = e.width;
            e.shapes.push_back(s);
            e.sel = (int)e.shapes.size() - 1;
            e.before = s;
            invalidate_bar(e);
            break;
        }
    }
}

void on_move(Editor& e, int x, int y, bool shift) {
    POINT pt{ x, y };
    if (e.drag == Editor::Drag::None || e.drag == Editor::Drag::Button) {
        int h = y < e.barH ? bar_hit(e, pt) : -1;
        if (h != e.hot) { e.hot = h; invalidate_bar(e); }
        if (e.drag == Editor::Drag::None) {
            TRACKMOUSEEVENT te{ sizeof(te), TME_LEAVE, e.wnd, 0 };
            TrackMouseEvent(&te);
        }
        return;
    }
    double X, Y;
    to_picture(e, x, y, X, Y);
    if (e.drag == Editor::Drag::Stroke) {
        const auto& last = e.stroke.back();
        if (X != last.x || Y != last.y) {
            e.stroke.push_back({ X, Y });
            invalidate_canvas(e);
        }
        return;
    }
    if (e.sel < 0) return;
    Shape s = e.before;
    switch (e.drag) {
        case Editor::Drag::New:
            if (s.kind == ShapeKind::Badge)
                shape_move(s, std::clamp(X, 0.0, (double)e.w) - e.ax, std::clamp(Y, 0.0, (double)e.h) - e.ay);
            else
                shape_span(s, e.ax, e.ay, std::clamp(X, 0.0, (double)e.w), std::clamp(Y, 0.0, (double)e.h), shift);
            break;
        case Editor::Drag::Move: {
            double dx = X - e.ax, dy = Y - e.ay;
            if (!e.moved && std::hypot(dx * e.k, dy * e.k) < 2) return;     // (a click isn't a move)
            shape_move(s, dx, dy);
            break;
        }
        case Editor::Drag::Resize:
            shape_resize(s, e.handle, X, Y, shift);
            break;
        default: return;
    }
    e.moved = true;
    e.shapes[e.sel] = s;
    invalidate_canvas(e);
}

void end_drag(Editor& e, bool keep, int releasedButton = -1) {
    Editor::Drag d = e.drag;
    e.drag = Editor::Drag::None;
    if (GetCapture() == e.wnd) ReleaseCapture();
    if (d == Editor::Drag::Stroke) {
        if (keep) {
            Shape s = shape_stroke(std::move(e.stroke));
            s.color = e.color;
            s.width = e.width;
            checkpoint(e);
            e.shapes.push_back(std::move(s));
            select(e, (int)e.shapes.size() - 1);
        }
        e.stroke.clear();
        invalidate_canvas(e);
        return;
    }
    if (d == Editor::Drag::Button) {
        int b = e.pressed;
        e.pressed = -1;
        invalidate_bar(e);
        if (keep && b >= 0 && b == releasedButton) menu_choice(e, b);
        return;
    }
    if (d == Editor::Drag::None) return;
    if (!keep) {
        e.shapes = e.beforeAll;
        e.sel = std::min(e.sel, (int)e.shapes.size() - 1);
        if (d == Editor::Drag::New) e.sel = -1;
    } else if (d == Editor::Drag::New) {
        const Shape& s = e.shapes[e.sel];
        if (s.kind != ShapeKind::Badge &&             // (a badge is put by a click)
            std::abs(s.x1 - s.x0) * e.k < 3 && std::abs(s.y1 - s.y0) * e.k < 3) {  // (a click: nothing drawn)
            e.shapes.pop_back();
            e.sel = -1;
        } else {
            push_undo(e, std::move(e.beforeAll));
        }
    } else if (e.moved) {
        push_undo(e, std::move(e.beforeAll));
    }
    e.beforeAll.clear();
    invalidate_canvas(e);
    invalidate_bar(e);
}

void set_cursor(Editor& e) {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(e.wnd, &pt);
    LPCWSTR cur = IDC_ARROW;
    if (pt.y >= e.barH) {
        double X, Y;
        to_picture(e, pt.x, pt.y, X, Y);
        double tol = px(e, 5) / e.k;
        int h = e.drag == Editor::Drag::Resize ? e.handle
              : e.drag == Editor::Drag::None && e.sel >= 0 ? shape_handle_at(e.shapes[e.sel], X, Y, tol) : -1;
        if (h >= 0) {
            if (e.shapes[e.sel].kind == ShapeKind::Arrow) cur = IDC_CROSS;
            else cur = h == 0 || h == 4 ? IDC_SIZENWSE : h == 2 || h == 6 ? IDC_SIZENESW : h == 1 || h == 5 ? IDC_SIZENS : IDC_SIZEWE;
        }
        else if (e.drag == Editor::Drag::Move) cur = IDC_SIZEALL;
        else if (e.tool == Tool::Select) cur = shapes_hit(e.shapes, X, Y, tol) >= 0 ? IDC_SIZEALL : IDC_ARROW;
        else if (e.tool == Tool::Text) cur = IDC_IBEAM;
        else if (e.tool == Tool::Badge) {           // (over a badge: a drag moves it)
            int hit = shapes_hit(e.shapes, X, Y, tol);
            cur = hit >= 0 && e.shapes[hit].kind == ShapeKind::Badge ? IDC_SIZEALL : IDC_CROSS;
        }
        else cur = IDC_CROSS;
    }
    SetCursor(LoadCursorW(nullptr, cur));
}

// ------------------------------------------------------------------
// Resize: a small dialog (pixels or percent, the aspect ratio kept), then the picture
// resampled and the objects scaled with it - one undo step
// ------------------------------------------------------------------
const wchar_t kResizeClass[] = L"ExplorerPlusResize";
enum { ID_RS_PIXELS = 101, ID_RS_PERCENT, ID_RS_WIDTH, ID_RS_HEIGHT, ID_RS_KEEP };

struct ResizeDlg {
    HWND wnd = nullptr, pixels = nullptr, percent = nullptr, width = nullptr, height = nullptr, keep = nullptr;
    HWND wLabel = nullptr, hLabel = nullptr, wUnit = nullptr, hUnit = nullptr, ok = nullptr, cancel = nullptr;
    HWND lastFocus = nullptr;
    int dpi = 96;
    HFONT font = nullptr, bold = nullptr;
    int w0 = 0, h0 = 0;                 // the picture's size now
    bool inPercent = false, syncing = false, done = false, accepted = false;
    int outW = 0, outH = 0;
    std::wstring now, result;           // "Now ..." and the size it will be (or what's wrong)
    bool bad = false;
    RECT headRc{}, nowRc{}, resultRc{};
};
ResizeDlg* s_resize = nullptr;

int rpx(const ResizeDlg& d, int v) { return MulDiv(v, d.dpi, 96); }

HBRUSH theme_brush(HBRUSH& b, COLORREF& have, COLORREF want) {
    if (!b || have != want) {
        if (b) DeleteObject(b);
        b = CreateSolidBrush(want);
        have = want;
    }
    return b;
}
HBRUSH s_rsBg = nullptr, s_rsBox = nullptr;
COLORREF s_rsBgColor = CLR_INVALID, s_rsBoxColor = CLR_INVALID;

// a number typed (digits only); -1: none
int field_value(HWND h) {
    wchar_t s[16]{};
    GetWindowTextW(h, s, ARRAYSIZE(s));
    if (!s[0] || wcslen(s) > 9) return -1;
    for (const wchar_t* p = s; *p; ++p)
        if (*p < L'0' || *p > L'9') return -1;
    return _wtoi(s);
}

void set_field(ResizeDlg& d, HWND h, int v) {
    d.syncing = true;                   // (its EN_CHANGE isn't a change typed)
    SetWindowTextW(h, std::to_wstring(v).c_str());
    d.syncing = false;
}

bool keep_aspect(const ResizeDlg& d) { return SendMessageW(d.keep, BM_GETCHECK, 0, 0) == BST_CHECKED; }

// the size asked for, in pixels; false: a field is empty
bool asked_size(const ResizeDlg& d, int& w, int& h) {
    int a = field_value(d.width), b = field_value(d.height);
    if (a <= 0 || b <= 0) return false;
    if (!d.inPercent) { w = a; h = b; return true; }
    w = resize_px_from_percent(d.w0, a);
    h = keep_aspect(d) ? resize_other_side(w, d.w0, d.h0) : resize_px_from_percent(d.h0, b);
    return true;
}

void update_result(ResizeDlg& d) {
    int w = 0, h = 0;
    d.bad = true;
    if (!asked_size(d, w, h)) d.result = L"Type the width and the height.";
    else if (!resize_size_ok(w, h))
        d.result = L"Too big: at most " + std::to_wstring(kResizeMaxSide) + L" pixels a side and " +
                   std::to_wstring(kResizeMaxPixels / 1'000'000) + L" megapixels.";
    else {
        d.bad = false;
        d.result = L"New size: " + std::to_wstring(w) + L" \x00D7 " + std::to_wstring(h) + L" pixels";
    }
    EnableWindow(d.ok, !d.bad);
    InvalidateRect(d.wnd, &d.resultRc, TRUE);
}

// one side typed: the other follows when the aspect ratio is kept
void field_changed(ResizeDlg& d, bool widthTyped) {
    if (d.syncing) return;
    if (keep_aspect(d)) {
        int v = field_value(widthTyped ? d.width : d.height);
        if (v > 0)
            set_field(d, widthTyped ? d.height : d.width,
                      d.inPercent ? v : widthTyped ? resize_other_side(v, d.w0, d.h0) : resize_other_side(v, d.h0, d.w0));
    }
    update_result(d);
}

// pixels <-> percent: the fields in the other unit, the same size
void set_unit(ResizeDlg& d, bool percent) {
    if (percent == d.inPercent) return;
    int w = 0, h = 0;
    if (!asked_size(d, w, h)) { w = d.w0; h = d.h0; }
    d.inPercent = percent;
    SendMessageW(d.pixels, BM_SETCHECK, percent ? BST_UNCHECKED : BST_CHECKED, 0);
    SendMessageW(d.percent, BM_SETCHECK, percent ? BST_CHECKED : BST_UNCHECKED, 0);
    if (percent) {
        int pw = resize_percent_from_px(d.w0, w);
        set_field(d, d.width, std::max(1, pw));
        set_field(d, d.height, keep_aspect(d) ? std::max(1, pw) : std::max(1, resize_percent_from_px(d.h0, h)));
    } else {
        set_field(d, d.width, w);
        set_field(d, d.height, h);
    }
    SetWindowTextW(d.wUnit, percent ? L"%" : L"pixels");
    SetWindowTextW(d.hUnit, percent ? L"%" : L"pixels");
    update_result(d);
}

void rs_layout(ResizeDlg& d) {
    RECT rc{};
    GetClientRect(d.wnd, &rc);
    int m = rpx(d, 24), x = m, y = m;
    d.headRc = { m, y, rc.right - m, y + rpx(d, 28) };
    y += rpx(d, 32);
    d.nowRc = { m, y, rc.right - m, y + rpx(d, 20) };
    y += rpx(d, 32);
    MoveWindow(d.pixels, x, y, rpx(d, 96), rpx(d, 24), TRUE);
    MoveWindow(d.percent, x + rpx(d, 104), y, rpx(d, 110), rpx(d, 24), TRUE);
    y += rpx(d, 36);
    int lw = rpx(d, 64), ew = rpx(d, 96), eh = rpx(d, 24);
    MoveWindow(d.wLabel, x, y, lw, eh, TRUE);
    MoveWindow(d.width, x + lw, y, ew, eh, TRUE);
    MoveWindow(d.wUnit, x + lw + ew + rpx(d, 8), y, rpx(d, 60), eh, TRUE);
    y += eh + rpx(d, 8);
    MoveWindow(d.hLabel, x, y, lw, eh, TRUE);
    MoveWindow(d.height, x + lw, y, ew, eh, TRUE);
    MoveWindow(d.hUnit, x + lw + ew + rpx(d, 8), y, rpx(d, 60), eh, TRUE);
    y += eh + rpx(d, 12);
    MoveWindow(d.keep, x, y, rc.right - 2 * m, rpx(d, 24), TRUE);
    y += rpx(d, 32);
    d.resultRc = { m, y, rc.right - m, y + rpx(d, 40) };
    int bh = rpx(d, 32), bw = rpx(d, 100), by = rc.bottom - m - bh;
    MoveWindow(d.cancel, rc.right - m - bw, by, bw, bh, TRUE);
    MoveWindow(d.ok, rc.right - m - 2 * bw - rpx(d, 8), by, bw, bh, TRUE);
    InvalidateRect(d.wnd, nullptr, TRUE);
}

void rs_fonts(ResizeDlg& d) {
    if (d.font) DeleteObject(d.font);
    if (d.bold) DeleteObject(d.bold);
    d.font = theme_create_font(d.dpi, FW_REGULAR);
    d.bold = theme_create_font(d.dpi, FW_SEMIBOLD, 140);
    for (HWND h : { d.pixels, d.percent, d.width, d.height, d.keep, d.wLabel, d.hLabel, d.wUnit, d.hUnit, d.ok, d.cancel })
        if (h) SendMessageW(h, WM_SETFONT, (WPARAM)d.font, TRUE);
}

void rs_theme(ResizeDlg& d) {
    BOOL dark = g_dark;
    DwmSetWindowAttribute(d.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    for (HWND h : { d.pixels, d.percent, d.keep, d.ok, d.cancel }) theme_style_control(h);
    for (HWND h : { d.width, d.height }) SetWindowTheme(h, g_dark ? L"DarkMode_CFD" : nullptr, nullptr);
    RedrawWindow(d.wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
}

// a check box or radio button, drawn here (NM_CUSTOMDRAW): the theme's box, but the dark
// theme would draw its label black
LRESULT draw_choice_button(ResizeDlg& d, NMCUSTOMDRAW* cd) {
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND h = cd->hdr.hwndFrom;
    HDC dc = cd->hdc;
    RECT rc = cd->rc;
    FillRect(dc, &rc, theme_brush(s_rsBg, s_rsBgColor, pal().content));
    bool radio = h != d.keep;
    bool on = SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
    bool off = !IsWindowEnabled(h);
    // (CBS_* and RBS_* number their states alike)
    int state = (on ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL) +
                (off ? 3 : (cd->uItemState & CDIS_SELECTED) ? 2 : (cd->uItemState & CDIS_HOT) ? 1 : 0);
    int part = radio ? BP_RADIOBUTTON : BP_CHECKBOX;
    SIZE sz{ rpx(d, 13), rpx(d, 13) };
    HTHEME th = OpenThemeData(h, L"Button");
    if (th) GetThemePartSize(th, dc, part, state, nullptr, TS_DRAW, &sz);
    RECT b{ rc.left, (rc.top + rc.bottom - sz.cy) / 2, 0, 0 };
    b.right = b.left + sz.cx;
    b.bottom = b.top + sz.cy;
    if (th) DrawThemeBackground(th, dc, part, state, &b, nullptr);
    else DrawFrameControl(dc, &b, DFC_BUTTON, (radio ? DFCS_BUTTONRADIO : DFCS_BUTTONCHECK) | (on ? DFCS_CHECKED : 0) |
                                                  (off ? DFCS_INACTIVE : 0));
    if (th) CloseThemeData(th);
    wchar_t s[128] = {};
    GetWindowTextW(h, s, ARRAYSIZE(s));
    HGDIOBJ of = SelectObject(dc, d.font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, off ? pal().textDisabled : pal().text);
    RECT t{ b.right + rpx(d, 6), rc.top, rc.right, rc.bottom };
    LRESULT ui = SendMessageW(h, WM_QUERYUISTATE, 0, 0);
    UINT prefix = (ui & UISF_HIDEACCEL) ? DT_HIDEPREFIX : 0;       // (the "&" a mnemonic, underlined once Alt is used)
    DrawTextW(dc, s, -1, &t, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | prefix);
    if ((cd->uItemState & CDIS_FOCUS) && !(ui & UISF_HIDEFOCUS)) {
        RECT f = t;
        DrawTextW(dc, s, -1, &f, DT_SINGLELINE | DT_CALCRECT | prefix);
        OffsetRect(&f, 0, ((t.bottom - t.top) - (f.bottom - f.top)) / 2);
        InflateRect(&f, rpx(d, 2), 1);
        DrawFocusRect(dc, &f);
    }
    SelectObject(dc, of);
    return CDRF_SKIPDEFAULT;
}

void rs_create(ResizeDlg& d, HWND hwnd) {
    d.wnd = hwnd;
    d.dpi = (int)GetDpiForWindow(hwnd);
    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
        return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)id,
                               g_hinst, nullptr);
    };
    d.pixels = mk(L"BUTTON", L"Pixels", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, ID_RS_PIXELS);
    d.percent = mk(L"BUTTON", L"Percent", BS_AUTORADIOBUTTON, ID_RS_PERCENT);
    d.wLabel = mk(L"STATIC", L"&Width:", SS_CENTERIMAGE | WS_GROUP, -1);
    d.width = mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP | WS_GROUP, ID_RS_WIDTH, WS_EX_CLIENTEDGE);
    d.wUnit = mk(L"STATIC", L"pixels", SS_CENTERIMAGE, -1);
    d.hLabel = mk(L"STATIC", L"&Height:", SS_CENTERIMAGE, -1);
    d.height = mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, ID_RS_HEIGHT, WS_EX_CLIENTEDGE);
    d.hUnit = mk(L"STATIC", L"pixels", SS_CENTERIMAGE, -1);
    d.keep = mk(L"BUTTON", L"&Keep the aspect ratio", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, ID_RS_KEEP);
    d.ok = mk(L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP | WS_GROUP, IDOK);
    d.cancel = mk(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, IDCANCEL);
    for (HWND h : { d.width, d.height }) SendMessageW(h, EM_LIMITTEXT, 6, 0);
    SendMessageW(d.pixels, BM_SETCHECK, BST_CHECKED, 0);
    SendMessageW(d.keep, BM_SETCHECK, BST_CHECKED, 0);
    set_field(d, d.width, d.w0);
    set_field(d, d.height, d.h0);
    d.now = L"Now " + std::to_wstring(d.w0) + L" \x00D7 " + std::to_wstring(d.h0) + L" pixels";
    rs_fonts(d);
    rs_theme(d);
    rs_layout(d);
    update_result(d);
}

LRESULT CALLBACK resize_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ResizeDlg* pd = s_resize;
    if (msg == WM_CREATE && pd) { rs_create(*pd, hwnd); return 0; }
    if (!pd || pd->wnd != hwnd) return DefWindowProcW(hwnd, msg, wp, lp);
    ResizeDlg& d = *pd;
    switch (msg) {
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect((HDC)wp, &rc, theme_brush(s_rsBg, s_rsBgColor, pal().content));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            const Palette& c = pal();
            SetBkMode(dc, TRANSPARENT);
            HGDIOBJ of = SelectObject(dc, d.bold);
            SetTextColor(dc, c.text);
            DrawTextW(dc, L"Resize the picture", -1, &d.headRc, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(dc, d.font);
            SetTextColor(dc, c.textSecondary);
            DrawTextW(dc, d.now.c_str(), -1, &d.nowRc, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SetTextColor(dc, d.bad ? (g_dark ? RGB(255, 153, 164) : RGB(196, 43, 28)) : c.text);
            RECT r = d.resultRc;
            DrawTextW(dc, d.result.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, of);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            SetTextColor((HDC)wp, pal().text);
            SetBkColor((HDC)wp, pal().content);
            return (LRESULT)theme_brush(s_rsBg, s_rsBgColor, pal().content);
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)wp, pal().text);
            SetBkColor((HDC)wp, pal().boxFill);
            return (LRESULT)theme_brush(s_rsBox, s_rsBoxColor, pal().boxFill);
        case WM_CTLCOLORBTN:
            SetBkColor((HDC)wp, pal().content);
            return (LRESULT)theme_brush(s_rsBg, s_rsBgColor, pal().content);
        case WM_NOTIFY: {
            auto* hdr = (NMHDR*)lp;
            if (hdr->code == NM_CUSTOMDRAW && (hdr->hwndFrom == d.pixels || hdr->hwndFrom == d.percent || hdr->hwndFrom == d.keep))
                return draw_choice_button(d, (NMCUSTOMDRAW*)lp);
            break;
        }
        case DM_GETDEFID: return MAKELRESULT(IDOK, DC_HASDEFID);
        case WM_COMMAND: {
            int id = LOWORD(wp), code = HIWORD(wp);
            switch (id) {
                case ID_RS_WIDTH: case ID_RS_HEIGHT:
                    if (code == EN_CHANGE) field_changed(d, id == ID_RS_WIDTH);
                    break;
                case ID_RS_PIXELS: case ID_RS_PERCENT:
                    if (code == BN_CLICKED) set_unit(d, id == ID_RS_PERCENT);
                    break;
                case ID_RS_KEEP:
                    if (code == BN_CLICKED) field_changed(d, true);     // (on: the height follows the width)
                    break;
                case IDOK: {
                    int w = 0, h = 0;
                    if (asked_size(d, w, h) && resize_size_ok(w, h)) {
                        d.outW = w;
                        d.outH = h;
                        d.accepted = true;
                        d.done = true;
                    }
                    break;
                }
                case IDCANCEL: d.done = true; break;
            }
            return 0;
        }
        case WM_ACTIVATE:
            // (first the width, all of it selected; later where the focus was)
            if (LOWORD(wp) == WA_INACTIVE) {
                HWND f = GetFocus();
                if (f && IsChild(hwnd, f)) d.lastFocus = f;
            } else if (d.lastFocus && IsWindow(d.lastFocus)) {
                SetFocus(d.lastFocus);
            } else {
                SetFocus(d.width);
                SendMessageW(d.width, EM_SETSEL, 0, -1);
            }
            return 0;
        case WM_SETTINGCHANGE:
            if (!((lp && lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST)) break;
            [[fallthrough]];
        case WM_SYSCOLORCHANGE:
            theme_reload();
            rs_theme(d);
            break;
        case WM_DPICHANGED: {
            d.dpi = HIWORD(wp);
            rs_fonts(d);
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            rs_layout(d);
            return 0;
        }
        case WM_CLOSE: d.done = true; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// the size chosen (false: cancelled), for a picture w x h; modal over the editor
bool resize_dialog(HWND owner, int w, int h, int& outW, int& outH) {
    if (s_resize) return false;
    static bool registered = false;
    if (!registered) {
        registered = true;
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.hInstance = g_hinst;
        wc.lpfnWndProc = resize_proc;
        wc.lpszClassName = kResizeClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);
    }
    ResizeDlg d;
    d.w0 = w;
    d.h0 = h;
    s_resize = &d;
    // centred on the editor, at its DPI
    RECT orc{};
    GetWindowRect(owner, &orc);
    int dpi = (int)GetDpiForWindow(owner);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, ex = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;
    RECT want{ 0, 0, MulDiv(380, dpi, 96), MulDiv(340, dpi, 96) };
    AdjustWindowRectExForDpi(&want, style, FALSE, ex, (UINT)dpi);
    int ww = want.right - want.left, wh = want.bottom - want.top;
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi);
    int x = std::clamp((int)(orc.left + orc.right - ww) / 2, (int)mi.rcWork.left, std::max((int)mi.rcWork.left, (int)mi.rcWork.right - ww));
    int y = std::clamp((int)(orc.top + orc.bottom - wh) / 2, (int)mi.rcWork.top, std::max((int)mi.rcWork.top, (int)mi.rcWork.bottom - wh));
    HWND wnd = CreateWindowExW(ex, kResizeClass, L"Resize", style, x, y, ww, wh, owner, nullptr, g_hinst, nullptr);
    if (!wnd) { s_resize = nullptr; return false; }
    EnableWindow(owner, FALSE);
    ShowWindow(wnd, SW_SHOW);
    SetForegroundWindow(wnd);
    // modal: its own loop until closed (a WM_QUIT is passed on)
    MSG m{};
    bool quit = false;
    while (!d.done) {
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) { quit = true; break; }
        if (IsDialogMessageW(wnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    DestroyWindow(wnd);
    if (d.font) DeleteObject(d.font);
    if (d.bold) DeleteObject(d.bold);
    s_resize = nullptr;
    if (quit) PostQuitMessage((int)m.wParam);
    outW = d.outW;
    outH = d.outH;
    return d.accepted && !quit;
}

// the picture resampled to nw x nh (high-quality bicubic); null: no memory for it
std::shared_ptr<const std::vector<uint32_t>> resampled(const Editor& e, int nw, int nh) {
    std::shared_ptr<std::vector<uint32_t>> out;
    try {
        out = std::make_shared<std::vector<uint32_t>>((size_t)nw * nh);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
    gp::Bitmap src(e.w, e.h, e.w * 4, PixelFormat32bppPARGB, (BYTE*)const_cast<uint32_t*>(e.px->data()));
    gp::Bitmap dst(nw, nh, nw * 4, PixelFormat32bppPARGB, (BYTE*)out->data());
    if (src.GetLastStatus() != gp::Ok || dst.GetLastStatus() != gp::Ok) return nullptr;
    gp::Graphics g(&dst);
    if (g.GetLastStatus() != gp::Ok) return nullptr;
    g.SetCompositingMode(gp::CompositingModeSourceCopy);
    g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(gp::PixelOffsetModeHighQuality);
    gp::ImageAttributes clampEdges;                 // (the edges not faded into nothing)
    clampEdges.SetWrapMode(gp::WrapModeTileFlipXY);
    if (g.DrawImage(&src, gp::Rect(0, 0, nw, nh), 0, 0, e.w, e.h, gp::UnitPixel, &clampEdges) != gp::Ok) return nullptr;
    return out;
}

void resize(Editor& e) {
    if (e.edit) end_text(e, true);
    if (e.drag != Editor::Drag::None || e.modal) return;
    int nw = 0, nh = 0;
    {
        ModalScope modal(e);
        if (!resize_dialog(e.wnd, e.w, e.h, nw, nh)) return;
    }
    if ((nw == e.w && nh == e.h) || !resize_size_ok(nw, nh)) return;
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    auto px = resampled(e, nw, nh);
    SetCursor(old);
    if (!px) {
        MessageBoxW(e.wnd, L"The picture couldn't be resized: not enough memory for it.", L"Explorer Plus",
                    MB_OK | MB_ICONWARNING);
        return;
    }
    double sx = (double)nw / e.w, sy = (double)nh / e.h;
    checkpoint(e);                          // (the picture and the objects before: one undo step)
    for (auto& s : e.shapes) {
        shape_scale(s, sx, sy);
        if (s.kind == ShapeKind::Text) measure_text(s);
    }
    e.px = std::move(px);
    e.w = nw;
    e.h = nh;
    picture_changed(e);
    if (e.sel >= 0) select(e, e.sel);       // (the toolbar: its width and size now)
}

// ------------------------------------------------------------------
// Open: another picture, in an editor of its own
// ------------------------------------------------------------------
void open_picture(Editor& e) {
    if (e.edit) end_text(e, true);
    if (e.drag != Editor::Drag::None || e.modal) return;
    ModalScope modal(e);
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
    std::wstring spec;
    for (const auto& x : image_extensions()) {
        if (!spec.empty()) spec += L';';
        spec += L'*' + x;
    }
    const COMDLG_FILTERSPEC types[] = { { L"Pictures", spec.c_str() }, { L"All files", L"*.*" } };
    d->SetFileTypes(ARRAYSIZE(types), types);
    d->SetFileTypeIndex(1);
    d->SetTitle(L"Open picture");
    FILEOPENDIALOGOPTIONS opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    // its own picture's folder; a screenshot's: Pictures, unless the dialog remembers another
    IShellItem* folder = nullptr;
    if (!e.path.empty()) {
        std::wstring dir = e.path.substr(0, e.path.find_last_of(L"\\/"));
        if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) d->SetFolder(folder);
    } else if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_Pictures, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder)))) {
        d->SetDefaultFolder(folder);
    }
    if (folder) folder->Release();
    std::wstring file;
    IShellItem* item = nullptr;
    if (SUCCEEDED(d->Show(e.wnd)) && SUCCEEDED(d->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) { file = p; CoTaskMemFree(p); }
        item->Release();
    }
    d->Release();
    if (!file.empty()) imageedit_open_file(file);
}

// a button pressed (released over it)
void menu_choice(Editor& e, int b) {
    if (b >= B_COLOR && b < B_COLOR + kColorCount) { set_color(e, kColors[b - B_COLOR]); return; }
    switch (b) {
        case B_SELECT: set_tool(e, Tool::Select); break;
        case B_RECT: set_tool(e, Tool::Rect); break;
        case B_ELLIPSE: set_tool(e, Tool::Ellipse); break;
        case B_ARROW: set_tool(e, Tool::Arrow); break;
        case B_FREEHAND: set_tool(e, Tool::Freehand); break;
        case B_TEXT: set_tool(e, Tool::Text); break;
        case B_BADGE: set_tool(e, Tool::Badge); break;
        case B_MORE: {
            CHOOSECOLORW cc{ sizeof(cc) };
            cc.hwndOwner = e.wnd;
            cc.rgbResult = e.color;
            cc.lpCustColors = e.custom;
            cc.Flags = CC_FULLOPEN | CC_RGBINIT | CC_ANYCOLOR;
            if (ChooseColorW(&cc)) set_color(e, cc.rgbResult);
            break;
        }
        case B_FILL: set_fill(e, !e.fill); break;
        case B_WIDTH: case B_SIZE: {
            HMENU m = CreatePopupMenu();
            bool width = b == B_WIDTH;
            int n = width ? (int)ARRAYSIZE(kWidths) : (int)ARRAYSIZE(kSizes);
            for (int i = 0; i < n; ++i) {
                double v = (width ? kWidths[i] : kSizes[i]) * e.unit;
                double cur = width ? e.width : e.textSize;
                std::wstring t = std::to_wstring((int)std::lround(v)) + L" px";
                AppendMenuW(m, MF_STRING | (std::fabs(v - cur) < 0.01 ? MF_CHECKED : 0), (UINT_PTR)i + 1, t.c_str());
            }
            POINT pt{ e.btn[b].left, e.btn[b].bottom };
            ClientToScreen(e.wnd, &pt);
            UINT id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTBUTTON, pt.x, pt.y, e.wnd, nullptr);
            DestroyMenu(m);
            if (id) {
                if (width) set_width(e, kWidths[id - 1] * e.unit);
                else set_size(e, kSizes[id - 1] * e.unit);
            }
            if (e.edit) SetFocus(e.edit);
            break;
        }
        case B_QUALITY: {                   // (the choice kept in the settings: every editor, every save)
            HMENU m = CreatePopupMenu();
            int cur = jpeg_quality();
            for (int i = 0; i < (int)ARRAYSIZE(kJpegQualities); ++i) {
                std::wstring t = std::wstring(kJpegQualityNames[i]) + L" (" + std::to_wstring(kJpegQualities[i]) +
                                 (kJpegQualities[i] == 95 ? L", default)" : L")");
                AppendMenuW(m, MF_STRING | (kJpegQualities[i] == cur ? MF_CHECKED : 0), (UINT_PTR)i + 1, t.c_str());
            }
            POINT pt{ e.btn[b].left, e.btn[b].bottom };
            ClientToScreen(e.wnd, &pt);
            UINT id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTBUTTON, pt.x, pt.y, e.wnd, nullptr);
            DestroyMenu(m);
            if (id) settings_set_pref(L"editorJpegQuality", kJpegQualities[id - 1]);
            if (e.edit) SetFocus(e.edit);
            break;
        }
        case B_UNDO: undo_redo(e, true); break;
        case B_REDO: undo_redo(e, false); break;
        case B_DELETE: delete_selected(e); break;
        case B_RESIZE: resize(e); break;
        case B_OPEN: open_picture(e); break;
        case B_COPY: copy(e); break;
        case B_SAVE: save(e); break;
        case B_SAVEAS: save_as(e); break;
    }
}

bool key(Editor& e, UINT vk) {
    if (e.drag == Editor::Drag::Stroke && vk != VK_ESCAPE) return true;
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    if (ctrl) {
        switch (vk) {
            case 'Z': undo_redo(e, !shift); return true;
            case 'Y': undo_redo(e, false); return true;
            case 'C': copy(e); return true;
            case 'S': if (shift) save_as(e); else save(e); return true;
            case 'O': open_picture(e); return true;
            case 'R': resize(e); return true;
        }
        return false;
    }
    switch (vk) {
        case VK_DELETE: case VK_BACK: delete_selected(e); return true;
        case VK_ESCAPE:
            if (e.drag != Editor::Drag::None) end_drag(e, false);
            else select(e, -1);
            return true;
        case 'V': set_tool(e, Tool::Select); return true;
        case 'R': set_tool(e, Tool::Rect); return true;
        case 'E': set_tool(e, Tool::Ellipse); return true;
        case 'A': set_tool(e, Tool::Arrow); return true;
        case 'P': set_tool(e, Tool::Freehand); return true;
        case 'T': set_tool(e, Tool::Text); return true;
        case 'N': set_tool(e, Tool::Badge); return true;
        case 'F': if (enabled(e, B_FILL)) set_fill(e, !e.fill); return true;
        case VK_RETURN:
            if (e.sel >= 0 && e.shapes[e.sel].kind == ShapeKind::Text) begin_text(e, e.sel, 0, 0);
            return true;
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: {
            if (e.sel < 0 || e.drag != Editor::Drag::None) return true;
            double step = (shift ? 10 : 1) / std::min(1.0, e.k);      // (screen pixels)
            if (e.run != Editor::Run::Nudge) { checkpoint(e); e.run = Editor::Run::Nudge; }
            shape_move(e.shapes[e.sel], vk == VK_LEFT ? -step : vk == VK_RIGHT ? step : 0,
                       vk == VK_UP ? -step : vk == VK_DOWN ? step : 0);
            invalidate_canvas(e);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------
// the window
// ------------------------------------------------------------------
bool can_close(Editor& e) {
    if (e.edit) end_text(e, true);
    if (!e.dirty || copy_kept(e)) return true;
    std::wstring q = e.path.empty() ? L"Save the screenshot before closing?"
                                    : L"Save the changes to " + e.name + L" before closing?";
    int r = MessageBoxW(e.wnd, q.c_str(), L"Explorer Plus", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    return r == IDNO || save(e);
}

void make_fonts(Editor& e) {
    if (e.font) DeleteObject(e.font);
    if (e.glyphs) DeleteObject(e.glyphs);
    e.font = theme_create_font(e.dpi, FW_REGULAR);
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(16, e.dpi, 96);
    lf.lfWeight = FW_REGULAR;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    wcscpy_s(lf.lfFaceName, theme_glyph_face());
    e.glyphs = CreateFontIndirectW(&lf);
}

void apply_theme(Editor& e) {
    BOOL dark = g_dark;
    DwmSetWindowAttribute(e.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    InvalidateRect(e.wnd, nullptr, FALSE);
}

const wchar_t* tip_text(int b) {
    if (b >= B_COLOR && b < B_COLOR + kColorCount) return kColorNames[b - B_COLOR];
    switch (b) {
        case B_SELECT: return L"Select and move (V)";
        case B_RECT: return L"Rectangle (R) - Shift: square";
        case B_ELLIPSE: return L"Ellipse (E) - Shift: circle";
        case B_ARROW: return L"Arrow (A)";
        case B_FREEHAND: return L"Freehand (P)";
        case B_TEXT: return L"Text (T)";
        case B_BADGE: return L"Numbers (N) - each click the next one; + / -: change the selected";
        case B_MORE: return L"More colors";
        case B_FILL: return L"Fill with the color (F)";
        case B_WIDTH: return L"Line width";
        case B_SIZE: return L"Text and number size";
        case B_UNDO: return L"Undo (Ctrl+Z)";
        case B_REDO: return L"Redo (Ctrl+Y)";
        case B_DELETE: return L"Delete (Del)";
        case B_RESIZE: return L"Resize the picture (Ctrl+R)";
        case B_OPEN: return L"Open a picture (Ctrl+O)";
        case B_COPY: return L"Copy (Ctrl+C)";
        case B_QUALITY: return L"JPEG quality of a save";
        case B_SAVE: return L"Save (Ctrl+S)";
        case B_SAVEAS: return L"Save as (Ctrl+Shift+S)";
    }
    return L"";
}

void on_create(Editor& e) {
    e.dpi = (int)GetDpiForWindow(e.wnd);
    make_fonts(e);
    e.tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0, 0,
                            e.wnd, nullptr, g_hinst, nullptr);
    for (int b = 0; b < B_COUNT; ++b) {
        TTTOOLINFOW ti{ sizeof(ti) };
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = e.wnd;
        ti.uId = (UINT_PTR)b + 1;
        ti.lpszText = const_cast<wchar_t*>(tip_text(b));
        SendMessageW(e.tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
    }
    apply_theme(e);
    update_title(e);
}

void on_destroy(Editor& e) {
    if (e.view) DeleteObject(e.view);
    if (e.font) DeleteObject(e.font);
    if (e.glyphs) DeleteObject(e.glyphs);
    if (e.editFont) DeleteObject(e.editFont);
    if (e.editBrush) DeleteObject(e.editBrush);
    s_editors.erase(std::remove(s_editors.begin(), s_editors.end(), &e), s_editors.end());
}

LRESULT CALLBACK editor_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* ed = static_cast<Editor*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        ed->wnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)ed);
    }
    auto* pe = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!pe) return DefWindowProcW(hwnd, msg, wp, lp);
    Editor& e = *pe;
    switch (msg) {
        case WM_CREATE: on_create(e); return 0;
        case WM_SIZE: layout(e); InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = { min_width(e), px(e, 420) };
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(e); return 0;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
            on_down(e, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), msg == WM_LBUTTONDBLCLK);
            return 0;
        case WM_MOUSEMOVE: on_move(e, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), (wp & MK_SHIFT) != 0); return 0;
        case WM_MOUSELEAVE:
            if (e.hot >= 0 && e.drag == Editor::Drag::None) { e.hot = -1; invalidate_bar(e); }
            return 0;
        case WM_LBUTTONUP: {
            int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            if (e.drag == Editor::Drag::Stroke) on_move(e, x, y, false);
            end_drag(e, true, bar_hit(e, { x, y }));
            return 0;
        }
        case WM_CAPTURECHANGED:
            if ((HWND)lp != hwnd && e.drag != Editor::Drag::None) end_drag(e, e.drag != Editor::Drag::Button);
            return 0;
        case WM_SETCURSOR:
            if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT) { set_cursor(e); return TRUE; }
            break;
        case WM_KEYDOWN:
            if (key(e, (UINT)wp)) return 0;
            break;
        case WM_CHAR:
            // + / -: by the character typed, whatever key gives it (Czech: "+" is the 1 key's)
            if (wp == L'+' || wp == L'-') { step_badge(e, wp == L'+' ? 1 : -1); return 0; }
            break;
        case WM_COMMAND:
            if ((HWND)lp == e.edit && e.edit && HIWORD(wp) == EN_CHANGE) fit_text_box(e);
            else if (!lp && e.drag == Editor::Drag::None && !e.modal) {
                // (the toolbar's commands by message: tests drive them so)
                switch (LOWORD(wp)) {
                    case IDM_EDITOR_OPEN: open_picture(e); break;
                    case IDM_EDITOR_RESIZE: resize(e); break;
                    case IDM_EDITOR_SAVE: save(e); break;
                    case IDM_EDITOR_UNDO: undo_redo(e, true); break;
                    case IDM_EDITOR_REDO: undo_redo(e, false); break;
                }
            }
            return 0;
        case WM_CTLCOLOREDIT:
            if ((HWND)lp == e.edit && e.edit) {
                // the text in its colour, on what sets it apart
                double lum = (0.299 * GetRValue(e.editColor) + 0.587 * GetGValue(e.editColor) + 0.114 * GetBValue(e.editColor)) / 255;
                COLORREF bg = lum > 0.6 ? RGB(45, 45, 45) : RGB(255, 255, 255);
                if (!e.editBrush || e.editBrushColor != bg) {
                    if (e.editBrush) DeleteObject(e.editBrush);
                    e.editBrush = CreateSolidBrush(bg);
                    e.editBrushColor = bg;
                }
                SetTextColor((HDC)wp, e.editColor);
                SetBkColor((HDC)wp, bg);
                return (LRESULT)e.editBrush;
            }
            break;
        case WM_TEXT_DONE: end_text(e, wp != 0); return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) != WA_INACTIVE && !HIWORD(wp)) SetFocus(e.edit ? e.edit : hwnd);
            return 0;
        case WM_SETTINGCHANGE:
            if (!((lp && lstrcmpW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST)) break;
            [[fallthrough]];
        case WM_SYSCOLORCHANGE:
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            theme_reload();
            apply_theme(e);
            break;
        case WM_DPICHANGED: {
            e.dpi = HIWORD(wp);
            make_fonts(e);
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout(e);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_QUERYENDSESSION:
            // sign-out or shutdown: unsaved edits hold it, so the user can save first (the block's reason
            // is shown); nothing left unsaved, the block goes
            if (e.edit) end_text(e, true);
            if (e.dirty && !copy_kept(e)) {
                ShutdownBlockReasonCreate(hwnd, L"Picture edits are not saved.");
                return FALSE;
            }
            ShutdownBlockReasonDestroy(hwnd);
            return TRUE;
        case WM_CLOSE:
            if (e.modal) return 0;          // (its dialog first: the editor is still in use under it)
            if (e.drag == Editor::Drag::Stroke) end_drag(e, true);
            if (can_close(e)) DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (e.shot) window_app_id(hwnd, nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            on_destroy(e);
            delete pe;
            app_window_closed();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void register_class() {
    static bool done = false;
    if (done) return;
    done = true;
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.hInstance = g_hinst;
    wc.lpfnWndProc = editor_proc;
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.style = CS_DBLCLKS;
    LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &wc.hIcon);
    LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &wc.hIconSm);
    RegisterClassExW(&wc);
}

bool open(Editor* e) {
    register_class();
    // line widths and text sizes in proportion to the picture (a photo of 6000 pixels: thrice)
    e->unit = std::max(1.0, std::round(std::max(e->w, e->h) / 1920.0));
    e->width = 4 * e->unit;
    e->textSize = 24 * e->unit;
    s_editors.push_back(e);
    HWND w = CreateWindowExW(0, kClass, L"", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                             840, 600, nullptr, nullptr, g_hinst, e);
    if (!w) {
        s_editors.erase(std::remove(s_editors.begin(), s_editors.end(), e), s_editors.end());
        delete e;
        return false;
    }
    if (e->shot) {                          // (before it's shown: the taskbar button is made then)
        static HICON big = nullptr, small = nullptr;
        if (!big) {
            LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_SCREENSHOT), LIM_LARGE, &big);
            LoadIconMetric(g_hinst, MAKEINTRESOURCEW(IDI_SCREENSHOT), LIM_SMALL, &small);
        }
        SendMessageW(w, WM_SETICON, ICON_BIG, (LPARAM)big);
        SendMessageW(w, WM_SETICON, ICON_SMALL, (LPARAM)small);
        window_app_id(w, L"RadimZatecka.ExplorerPlus.Screenshot");
    }
    // on the monitor with the mouse (its DPI comes with the move), the picture at its own size
    // where that fits, centred
    POINT cur{};
    GetCursorPos(&cur);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi);
    RECT work = mi.rcWork;
    SetWindowPos(w, nullptr, work.left + 40, work.top + 40, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE);
    RECT want{ 0, 0, e->w + 2 * px(*e, 16), e->h + px(*e, 52) + 2 * px(*e, 16) };
    AdjustWindowRectExForDpi(&want, WS_OVERLAPPEDWINDOW, FALSE, 0, (UINT)e->dpi);
    int ww = want.right - want.left, wh = want.bottom - want.top;
    int workW = work.right - work.left, workH = work.bottom - work.top;
    bool big = ww > workW || wh > workH;
    int maxW = std::max(workW * 9 / 10, std::min(min_width(*e), workW));
    ww = std::clamp(ww, std::min(px(*e, 960), maxW), maxW);
    wh = std::clamp(wh, std::min(px(*e, 480), workH), workH * 9 / 10);
    SetWindowPos(w, nullptr, work.left + (workW - ww) / 2, work.top + (workH - wh) / 2, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(w, big ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
    SetForegroundWindow(w);
    return true;
}

} // namespace

void imageedit_open_file(const std::wstring& path) {
    for (Editor* e : s_editors)
        if (lstrcmpiW(e->path.c_str(), path.c_str()) == 0) {
            if (IsIconic(e->wnd)) ShowWindow(e->wnd, SW_RESTORE);
            SetForegroundWindow(e->wnd);
            return;
        }
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    ImageNote img;
    bool ok = image_decode_full(path, img) && img.pixels && img.w > 0 && img.h > 0;
    std::shared_ptr<const std::vector<Meta>> meta;
    if (ok) meta = std::make_shared<const std::vector<Meta>>(read_meta(path));
    SetCursor(old);
    if (!ok) {
        MessageBoxW(GetActiveWindow(), (L"Explorer Plus can't open this picture:\n" + path).c_str(), L"Explorer Plus",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    auto* e = new Editor;
    e->px = img.pixels;
    e->w = img.w;
    e->h = img.h;
    e->meta = meta;
    e->path = path;
    e->name = title_of(path);
    e->partial = img.partial;
    open(e);
}

void imageedit_open_pixels(std::vector<uint32_t> pixels, int w, int h, const std::wstring& name) {
    if (w <= 0 || h <= 0 || pixels.size() < (size_t)w * h) return;
    auto* e = new Editor;
    e->px = std::make_shared<const std::vector<uint32_t>>(std::move(pixels));
    e->w = w;
    e->h = h;
    e->name = name;
    e->shot = true;
    e->dirty = true;                        // (not saved anywhere yet)
    // on the clipboard at once, as Windows' own screenshots: pasted anywhere as it is, and closed
    // unchanged without a question
    if (open(e)) copy(*e);
}

bool imageedit_any() { return !s_editors.empty(); }

bool imageedit_owns(HWND h) {
    if (!h) return false;
    HWND root = GetAncestor(h, GA_ROOT);
    for (Editor* e : s_editors)
        if (h == e->wnd || root == e->wnd) return true;
    return false;
}
