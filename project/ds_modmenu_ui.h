/* Demon's Souls mod menu: the UI toolkit (project/ds_modmenu_ui.cpp). Pure CPU, no guest access, no host calls:
 * it turns a View (title, page indicator, rows, cursor, help text) into a premultiplied RGBA picture that the
 * caller hands to ps3_overlay_image. Text is real TrueType (stb_truetype, anti-aliased, gamma-correct blend,
 * kerning, UTF-8, cached glyph bitmaps); the built-in 5x7 font is only the fallback when the font file is missing.
 *
 * Three layers, all in this header's namespace:
 *   1. Pure layout / navigation functions (inline here, unit-tested in mac/tests/test_modmenu_ui.cpp): cursor
 *      stepping over unselectable rows, scroll window, scrollbar thumb, page cycling, make_layout().
 *   2. Theme (every colour in one struct; default = dark translucent panel, amber / red accent).
 *   3. font_load / text_width / fit_text / render.
 */
#ifndef DS_MODMENU_UI_H
#define DS_MODMENU_UI_H
#include <stdint.h>
#include <string>
#include <vector>

namespace modui {

/* ---- 1. pure layout / navigation --------------------------------------------------------------------------- */
inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Move the cursor one selectable row in direction dir (+1 down / -1 up), wrapping round the ends and skipping
 * rows that are not selectable (readouts, disabled rows). Returns cur when nothing is selectable. */
inline int step_cursor(const unsigned char* selectable, int n, int cur, int dir)
{
    if (n <= 0) return 0;
    if (cur < 0 || cur >= n) cur = 0;
    for (int k = 1; k <= n; k++) {
        const int i = ((cur + dir * k) % n + n) % n;
        if (selectable[i]) return i;
    }
    return cur;
}
/* The first selectable row at or after `from` (wrapping); 0 when none. */
inline int first_selectable(const unsigned char* selectable, int n, int from)
{
    for (int k = 0; k < n; k++) { const int i = ((from + k) % n + n) % n; if (selectable[i]) return i; }
    return 0;
}
/* The scroll window: the first visible row so that the cursor is inside [first, first + visible), moving the old
 * window as little as possible, and clamped to [0, n - visible]. */
inline int scroll_first(int cursor, int first, int visible, int n)
{
    if (n <= visible) return 0;
    if (cursor < first) first = cursor;
    if (cursor >= first + visible) first = cursor - visible + 1;
    return clampi(first, 0, n - visible);
}
/* The scrollbar thumb inside a track of track_h texels: y offset and height (at least min_thumb). */
inline void scrollbar_thumb(int n, int visible, int first, int track_h, int min_thumb, int* y, int* h)
{
    if (n <= visible || n <= 0 || track_h <= 0) { *y = 0; *h = track_h; return; }
    int th = (int)((long long)track_h * visible / n);
    if (th < min_thumb) th = min_thumb;
    if (th > track_h) th = track_h;
    const int span = n - visible;
    const int ty = span > 0 ? (int)((long long)(track_h - th) * clampi(first, 0, span) / span) : 0;
    *y = ty; *h = th;
}
/* The next / previous page of `pages` (1-based out, cycling). */
inline int page_cycle(int page, int pages, int dir) { return pages <= 1 ? 1 : (((page - 1 + dir) % pages + pages) % pages) + 1; }

/* Panel metrics, in texels (the picture is shown at height / 720 of the screen: 1 texel = 1 pixel at 720p). */
struct Metrics {
    int W = 500;
    int header_h = 58, stripe_h = 4;
    int row_h = 32, visible = 8;       /* visible rows (8 to 10 per the design) */
    int list_pad = 10;                 /* space above / below the rows: the 'more' arrows sit in it */
    int footer_h = 58;                 /* separator + one help line + the control hints */
    int pad = 16;                      /* left / right text margin */
    int bar_w = 4, bar_gap = 8;        /* scrollbar */
};
struct Layout {
    int W = 0, H = 0;
    int list_y = 0;                    /* top of the list area (below the stripe) */
    int rows_y = 0;                    /* y of visible row 0 */
    int footer_y = 0;
    int first = 0, shown = 0;          /* first row shown, how many rows are shown (<= visible) */
    bool more_up = false, more_down = false;
    bool has_bar = false;
    int bar_x = 0, bar_y = 0, bar_h = 0, thumb_y = 0, thumb_h = 0;   /* absolute texels */
    int row_x0 = 0, row_x1 = 0;        /* the row bars' extent */
    int row_top(int k) const { return rows_y + k * row_h_; }          /* k = visible row index */
    int row_h_ = 32;
};
inline Layout make_layout(const Metrics& m, int nrows, int cursor, int first)
{
    Layout L;
    L.W = m.W; L.row_h_ = m.row_h;
    L.list_y = m.header_h + m.stripe_h;
    L.rows_y = L.list_y + m.list_pad;
    L.footer_y = L.rows_y + m.visible * m.row_h + m.list_pad;
    L.H = L.footer_y + m.footer_h;
    L.first = scroll_first(clampi(cursor, 0, nrows > 0 ? nrows - 1 : 0), first, m.visible, nrows);
    L.shown = nrows - L.first < m.visible ? nrows - L.first : m.visible;
    if (L.shown < 0) L.shown = 0;
    L.more_up = L.first > 0;
    L.more_down = L.first + m.visible < nrows;
    L.has_bar = nrows > m.visible;
    L.row_x0 = 8;
    L.row_x1 = m.W - 8 - (m.bar_w + m.bar_gap);
    L.bar_x = m.W - 8 - m.bar_w;
    L.bar_y = L.rows_y; L.bar_h = m.visible * m.row_h;
    int ty = 0, th = L.bar_h;
    scrollbar_thumb(nrows, m.visible, L.first, L.bar_h, 18, &ty, &th);
    L.thumb_y = L.bar_y + ty; L.thumb_h = th;
    return L;
}

/* ---- 2. theme ---------------------------------------------------------------------------------------------- */
struct Rgba { uint8_t r, g, b, a; };
struct Theme {
    Rgba panel      = { 12, 10, 10, 224 };    /* the list background: dark, translucent */
    Rgba header     = { 20, 13, 11, 244 };
    Rgba accent_a   = { 168, 32, 26, 255 };   /* the stripe under the header: blood red ... */
    Rgba accent_b   = { 226, 164, 52, 255 };  /* ... to amber */
    Rgba title      = { 236, 196, 116, 255 };
    Rgba sel_bg     = { 224, 176, 82, 246 };  /* selected row */
    Rgba sel_edge   = { 150, 26, 22, 255 };   /* red edge on the selected row */
    Rgba sel_text   = { 26, 17, 10, 255 };
    Rgba text       = { 228, 221, 208, 255 };
    Rgba dim        = { 150, 142, 130, 255 };
    Rgba disabled   = { 92, 86, 80, 255 };
    Rgba on         = { 236, 190, 100, 255 }; /* an ON value on an unselected row */
    Rgba sep        = { 76, 64, 54, 255 };
    Rgba bar_track  = { 58, 50, 44, 255 };
    Rgba badge_bg   = { 156, 26, 22, 255 };   /* the ALTERED SAVE marker */
    Rgba badge_text = { 255, 232, 220, 255 };
    Rgba pager_bg   = { 52, 40, 32, 255 };
    Rgba help       = { 206, 198, 184, 255 };
    Rgba hint       = { 128, 120, 108, 255 };
    Rgba good       = { 150, 218, 120, 255 };  /* a banner: something worked ... */
    Rgba bad        = { 255, 112, 92, 255 };   /* ... or did not */
    /* text sizes (em, in texels) */
    int px_title = 30, px_row = 21, px_help = 17, px_hint = 14, px_badge = 14, px_pager = 19;
};

/* ---- the view model --------------------------------------------------------------------------------------- */
struct Row {
    enum Kind { TOGGLE, STEPPER, ACTION, READOUT, SUBPAGE, BACK };
    Kind kind = ACTION;
    std::string label, value, help;
    bool on = false;          /* TOGGLE state */
    bool enabled = true;      /* false: greyed out and not selectable (the player is absent, ...) */
    bool selectable() const { return enabled; }   /* readouts too: the cursor rests on them (to scroll and to read their help) but Cross does nothing */
};
struct View {
    std::string title;
    int page = 1, pages = 1;      /* the indicator '1/2' (pages > 1 only) */
    bool altered = false;         /* the ALTERED SAVE marker */
    std::vector<Row> rows;
    int cursor = 0, first = 0;
    std::string hint;             /* the controls line; empty = default */
    std::string banner;           /* a transient message in place of the help line (empty = none) */
    bool banner_bad = false;
};
struct Image { int w = 0, h = 0; std::vector<uint8_t> px; };    /* premultiplied RGBA8 */

/* ---- 3. text and drawing ----------------------------------------------------------------------------------- */
/* Load the TrueType font. path = a .ttf (NULL / "" = the default places: see ds_modmenu.cpp). Returns true when it
 * loaded; false keeps the built-in 5x7 fallback (and the caller logs). Safe to call again (replaces the font). */
bool font_load(const char* path);
bool font_load_memory(const uint8_t* data, size_t n);
bool font_ok();
/* Width in texels of utf8 text at an em size of px (kerning included); the fallback font when no TTF is loaded. */
int text_width(const char* utf8, int px);
/* The text cut with a trailing '...' so that it fits maxw. */
std::string fit_text(const std::string& utf8, int px, int maxw);
/* Height of a capital letter at that size (what vertical centring uses). */
int cap_height(int px);
/* Draw the whole panel. */
void render(const View& v, const Theme& th, const Metrics& m, Image* out);
inline void render(const View& v, Image* out) { Theme th; Metrics m; render(v, th, m, out); }

}   // namespace modui
#endif
