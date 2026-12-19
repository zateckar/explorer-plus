#pragma once
#include <windows.h>

// Sizes the user sets (splitters, column and queue widths) are kept in 96-dpi units at 100 %
// text size, and shown scaled. Not every pixel width has a 96-dpi value of its own, and one
// that goes px -> 96 dpi -> px through plain rounding can come back a pixel off: saved and
// read back over and over, it crept. These keep what is shown exactly what was set where
// any value can show it, and the nearest above where none can. Pure: unit tested.

// v96 on screen at `dpi` and `pct` % text size (as theme.h's S() for 100, SC() for its scale)
inline int scale_px(int v96, int dpi, int pct = 100) { return MulDiv(MulDiv(v96, dpi, 96), pct, 100); }

// the smallest 96-dpi value showing at least px (a column sized to fit its text must not come
// back a pixel short, the text cut by "..."); at least `least`
inline int scale_unscaled(int px, int dpi, int pct = 100, int least = 1) {
    if (dpi <= 0 || pct <= 0) return px > least ? px : least;   // (no scale known: 1:1)
    int w = MulDiv(px, 96 * 100, dpi * pct);
    if (w < least) w = least;
    while (scale_px(w, dpi, pct) < px) ++w;
    while (w > least && scale_px(w - 1, dpi, pct) >= px) --w;
    return w;
}

// px read back from the screen: the value kept (`was`) while it still shows px, else the
// value for px (a width nobody touched stays exactly as it was)
inline int scale_kept(int px, int was, int dpi, int pct = 100, int least = 1) {
    return scale_px(was, dpi, pct) == px ? was : scale_unscaled(px, dpi, pct, least);
}

// a divider between two lists, kept per 10000 of their width: finer than a pixel on any
// screen, so a position read back shows where it was put
inline int split_of(int x, int width) { return width > 0 ? MulDiv(x, 10000, width) : 5000; }
inline int split_x(int split, int width) { return MulDiv(width, split, 10000); }
