#pragma once
#include <memory>
#include <string>
#include <vector>

// The picture editor's objects in the picture's own pixels, and
// what the mouse does with them: hit, moved, resized by a handle. Pure logic (unit tested).

enum class ShapeKind { Rect, Ellipse, Arrow, Stroke, Text, Badge };
struct ShapePoint { double x, y; };

struct Shape {
    ShapeKind kind = ShapeKind::Rect;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;     // ordered box, or arrow tail and tip
    unsigned color = 0;                         // COLORREF
    bool fill = false;                          // a rectangle or ellipse filled with its colour
    double width = 4;                           // outline
    double size = 32;                           // text, badge: the font's height
    std::wstring text;
    int number = 0;                             // badge: the number in it
    std::shared_ptr<const std::vector<ShapePoint>> points;  // stroke samples shared by undo snapshots
    ShapePoint offset{};                         // stroke's translation since it was drawn
};

struct ArrowHead { ShapePoint left, right; double shaftWidth; };
ArrowHead shape_arrow_head(const Shape& s);
Shape shape_stroke(std::vector<ShapePoint> points);

// a numbered badge: a disc round (cx, cy), big enough for its number at `size`
Shape shape_badge(double cx, double cy, int number, double size);
// its number or size changed: the disc fitted again round the same centre
void shape_badge_fit(Shape& s);
// the number the next badge gets: one past the highest one there (1: none)
int shapes_next_badge(const std::vector<Shape>& v);

// the handles of a rectangle or ellipse:
// 0 top-left, 1 top, 2 top-right, 3 right, 4 bottom-right, 5 bottom, 6 bottom-left, 7 left
// arrows have a tail and tip handle, text, strokes and badges have none
int shape_handle_count(const Shape& s);
void shape_handle_pos(const Shape& s, int h, double& x, double& y);
// the handle within `tol` of (x, y), -1: none
int shape_handle_at(const Shape& s, double x, double y, double tol);
// (x, y) on the shape: inside it (the rectangle, the ellipse, the text's box) or within
// `tol` of its edge
bool shape_hit(const Shape& s, double x, double y, double tol);
int shapes_hit(const std::vector<Shape>& v, double x, double y, double tol);     // the topmost, -1: none
void shape_move(Shape& s, double dx, double dy);
// a drag from (ax, ay) to (x, y); Shift constrains boxes to squares and arrows to 45-degree steps
void shape_span(Shape& s, double ax, double ay, double x, double y, bool constrain);
// handle `h` dragged to (x, y): the opposite edges stay; dragged past them the shape turns
// over, so the handle held may become another: the one held now is returned
int shape_resize(Shape& s, int h, double x, double y, bool constrain);

// --- the picture resized (the Resize dialog) ---
// the picture scaled by sx, sy: the object with it - its place, points, line width and text
// size (those by the mean of the two, sqrt(sx * sy)); a badge stays a disc round its new
// centre. (A text's box is scaled too; the editor measures it again.)
void shape_scale(Shape& s, double sx, double sy);
// the largest picture made: each side, and all its pixels
constexpr int kResizeMaxSide = 32767;
constexpr long long kResizeMaxPixels = 120'000'000;
// `pct` percent of `size` pixels (at least 1)
int resize_px_from_percent(int size, double pct);
// `px` pixels as a percent of `size` (rounded)
int resize_percent_from_px(int size, int px);
// one side typed as `changed`, the aspect ratio kept: the other side, for a picture `from` x
// `to` (the side typed first): changed * to / from, rounded, at least 1
int resize_other_side(int changed, int from, int to);
// a size the editor can make
bool resize_size_ok(long long w, long long h);
