#include "shapes.h"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace {

double distance_to_segment(ShapePoint p, ShapePoint a, ShapePoint b) {
    double dx = b.x - a.x, dy = b.y - a.y;
    double length2 = dx * dx + dy * dy;
    double t = length2 > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / length2, 0.0, 1.0) : 0;
    return std::hypot(p.x - (a.x + t * dx), p.y - (a.y + t * dy));
}

double side(ShapePoint a, ShapePoint b, ShapePoint p) {
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

void snap_arrow(double ax, double ay, double& x, double& y) {
    constexpr double step = std::numbers::pi / 4;
    double dx = x - ax, dy = y - ay;
    double length = std::hypot(dx, dy);
    double angle = std::round(std::atan2(dy, dx) / step) * step;
    x = ax + length * std::cos(angle);
    y = ay + length * std::sin(angle);
}

} // namespace

ArrowHead shape_arrow_head(const Shape& s) {
    double dx = s.x1 - s.x0, dy = s.y1 - s.y0;
    double length = std::hypot(dx, dy);
    if (length == 0) return { { s.x1, s.y1 }, { s.x1, s.y1 }, 0 };
    double headLength = std::min(length * 0.6, s.width * 4);
    double back = headLength / length, halfWidth = back * 0.55;
    double x = s.x1 - dx * back, y = s.y1 - dy * back;
    return { { x - dy * halfWidth, y + dx * halfWidth }, { x + dy * halfWidth, y - dx * halfWidth },
             std::min(s.width, headLength * 0.6) };
}

Shape shape_stroke(std::vector<ShapePoint> points) {
    Shape s;
    s.kind = ShapeKind::Stroke;
    if (points.empty()) return s;
    s.x0 = s.x1 = points.front().x;
    s.y0 = s.y1 = points.front().y;
    for (const auto& p : points) {
        s.x0 = std::min(s.x0, p.x);
        s.x1 = std::max(s.x1, p.x);
        s.y0 = std::min(s.y0, p.y);
        s.y1 = std::max(s.y1, p.y);
    }
    s.points = std::make_shared<const std::vector<ShapePoint>>(std::move(points));
    return s;
}

void shape_badge_fit(Shape& s) {
    int digits = 1;
    for (int n = std::abs(s.number); n >= 10; n /= 10) ++digits;
    if (s.number < 0) ++digits;
    // (a digit is about 0.55 of the font's height wide; the disc keeps a margin round them)
    double r = std::max(s.size * 0.8, digits * s.size * 0.55 / 2 + s.size * 0.4);
    double cx = (s.x0 + s.x1) / 2, cy = (s.y0 + s.y1) / 2;
    s.x0 = cx - r; s.x1 = cx + r;
    s.y0 = cy - r; s.y1 = cy + r;
}

Shape shape_badge(double cx, double cy, int number, double size) {
    Shape s;
    s.kind = ShapeKind::Badge;
    s.x0 = s.x1 = cx;
    s.y0 = s.y1 = cy;
    s.number = number;
    s.size = size;
    s.width = 0;
    s.fill = true;
    shape_badge_fit(s);
    return s;
}

int shapes_next_badge(const std::vector<Shape>& v) {
    int high = 0;
    for (const auto& s : v)
        if (s.kind == ShapeKind::Badge) high = std::max(high, s.number);
    return high + 1;
}

int shape_handle_count(const Shape& s) {
    if (s.kind == ShapeKind::Text || s.kind == ShapeKind::Stroke || s.kind == ShapeKind::Badge) return 0;
    return s.kind == ShapeKind::Arrow ? 2 : 8;
}

void shape_handle_pos(const Shape& s, int h, double& x, double& y) {
    if (s.kind == ShapeKind::Arrow) {
        x = h == 0 ? s.x0 : s.x1;
        y = h == 0 ? s.y0 : s.y1;
        return;
    }
    double mx = (s.x0 + s.x1) / 2, my = (s.y0 + s.y1) / 2;
    static const int kx[] = { 0, 1, 2, 2, 2, 1, 0, 0 };    // 0 left, 1 middle, 2 right
    static const int ky[] = { 0, 0, 0, 1, 2, 2, 2, 1 };
    x = kx[h] == 0 ? s.x0 : kx[h] == 1 ? mx : s.x1;
    y = ky[h] == 0 ? s.y0 : ky[h] == 1 ? my : s.y1;
}

int shape_handle_at(const Shape& s, double x, double y, double tol) {
    int best = -1;
    double bestD = tol * tol;
    for (int h = 0; h < shape_handle_count(s); ++h) {
        double hx, hy;
        shape_handle_pos(s, h, hx, hy);
        double d = (hx - x) * (hx - x) + (hy - y) * (hy - y);
        if (d <= bestD) { bestD = d; best = h; }
    }
    return best;
}

bool shape_hit(const Shape& s, double x, double y, double tol) {
    double t = tol + (s.kind == ShapeKind::Text ? 0 : s.width / 2);
    if (s.kind == ShapeKind::Badge) {
        double r = (s.x1 - s.x0) / 2 + tol;
        return std::hypot(x - (s.x0 + s.x1) / 2, y - (s.y0 + s.y1) / 2) <= r;
    }
    if (s.kind == ShapeKind::Arrow) {
        ShapePoint p{ x, y }, tail{ s.x0, s.y0 }, tip{ s.x1, s.y1 };
        auto [left, right, shaftWidth] = shape_arrow_head(s);
        ShapePoint base{ (left.x + right.x) / 2, (left.y + right.y) / 2 };
        if (distance_to_segment(p, tail, base) <= tol + shaftWidth / 2) return true;
        if (tail.x == tip.x && tail.y == tip.y) return false;
        return (side(tip, left, p) >= 0 && side(left, right, p) >= 0 && side(right, tip, p) >= 0) ||
               distance_to_segment(p, tip, left) <= tol || distance_to_segment(p, left, right) <= tol ||
               distance_to_segment(p, right, tip) <= tol;
    }
    if (x < s.x0 - t || x > s.x1 + t || y < s.y0 - t || y > s.y1 + t) return false;
    if (s.kind == ShapeKind::Stroke) {
        if (!s.points) return false;
        ShapePoint p{ x - s.offset.x, y - s.offset.y };
        ShapePoint from = s.points->front();
        for (const auto& to : *s.points) {
            if (distance_to_segment(p, from, to) <= t) return true;
            from = to;
        }
        return false;
    }
    if (s.kind != ShapeKind::Ellipse) return true;
    // inside the ellipse grown by t
    double rx = (s.x1 - s.x0) / 2 + t, ry = (s.y1 - s.y0) / 2 + t;
    double dx = x - (s.x0 + s.x1) / 2, dy = y - (s.y0 + s.y1) / 2;
    return rx > 0 && ry > 0 && (dx * dx) / (rx * rx) + (dy * dy) / (ry * ry) <= 1.0;
}

int shapes_hit(const std::vector<Shape>& v, double x, double y, double tol) {
    for (int i = (int)v.size() - 1; i >= 0; --i)
        if (shape_hit(v[(size_t)i], x, y, tol)) return i;
    return -1;
}

void shape_move(Shape& s, double dx, double dy) {
    s.x0 += dx; s.x1 += dx;
    s.y0 += dy; s.y1 += dy;
    if (s.kind == ShapeKind::Stroke) {
        s.offset.x += dx;
        s.offset.y += dy;
    }
}

void shape_span(Shape& s, double ax, double ay, double x, double y, bool constrain) {
    if (s.kind == ShapeKind::Arrow) {
        if (constrain) snap_arrow(ax, ay, x, y);
        s.x0 = ax; s.x1 = x;
        s.y0 = ay; s.y1 = y;
        return;
    }
    if (constrain) {
        double side = std::max(std::fabs(x - ax), std::fabs(y - ay));
        x = ax + (x < ax ? -side : side);
        y = ay + (y < ay ? -side : side);
    }
    s.x0 = std::min(ax, x); s.x1 = std::max(ax, x);
    s.y0 = std::min(ay, y); s.y1 = std::max(ay, y);
}

int shape_resize(Shape& s, int h, double x, double y, bool constrain) {
    if (s.kind == ShapeKind::Arrow) {
        if (h == 0) {
            if (constrain) snap_arrow(s.x1, s.y1, x, y);
            s.x0 = x; s.y0 = y;
        } else {
            if (constrain) snap_arrow(s.x0, s.y0, x, y);
            s.x1 = x; s.y1 = y;
        }
        return h;
    }
    bool left = h == 0 || h == 6 || h == 7, right = h >= 2 && h <= 4;
    bool top = h <= 2, bottom = h >= 4 && h <= 6;
    if ((left || right) && (top || bottom)) {
        // a corner: the opposite one stays
        double ax = left ? s.x1 : s.x0, ay = top ? s.y1 : s.y0;
        shape_span(s, ax, ay, x, y, constrain);
        bool l = x < ax, t = y < ay;
        return t ? (l ? 0 : 2) : (l ? 6 : 4);
    }
    if (left || right) {
        double ax = left ? s.x1 : s.x0;
        s.x0 = std::min(ax, x); s.x1 = std::max(ax, x);
        return x < ax ? 7 : 3;
    }
    double ay = top ? s.y1 : s.y0;
    s.y0 = std::min(ay, y); s.y1 = std::max(ay, y);
    return y < ay ? 1 : 5;
}

void shape_scale(Shape& s, double sx, double sy) {
    if (!(sx > 0) || !(sy > 0)) return;
    double k = std::sqrt(sx * sy);
    s.x0 *= sx; s.x1 *= sx;
    s.y0 *= sy; s.y1 *= sy;
    s.width *= k;
    s.size *= k;
    if (s.kind == ShapeKind::Stroke) {
        if (s.points) {
            std::vector<ShapePoint> p(*s.points);
            for (auto& q : p) { q.x *= sx; q.y *= sy; }
            s.points = std::make_shared<const std::vector<ShapePoint>>(std::move(p));
        }
        s.offset.x *= sx;
        s.offset.y *= sy;
    } else if (s.kind == ShapeKind::Badge) {
        shape_badge_fit(s);                 // (a disc again, round the centre moved)
    }
}

int resize_px_from_percent(int size, double pct) {
    return (int)std::max(1.0, std::min(2.0e9, std::round(size * pct / 100.0)));
}

int resize_percent_from_px(int size, int px) {
    if (size <= 0) return 100;
    return (int)std::min(2.0e9, std::round(px * 100.0 / size));
}

int resize_other_side(int changed, int from, int to) {
    if (from <= 0 || to <= 0) return std::max(1, changed);
    return (int)std::max(1.0, std::min(2.0e9, std::round((double)changed * to / from)));
}

bool resize_size_ok(long long w, long long h) {
    return w >= 1 && h >= 1 && w <= kResizeMaxSide && h <= kResizeMaxSide && w * h <= kResizeMaxPixels;
}
