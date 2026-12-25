/* Demon's Souls mod menu: the UI toolkit's drawing (see ds_modmenu_ui.h). Pure CPU: no guest memory, no host
 * calls except reading the font file. Text is TrueType through stb_truetype (public domain, deps/ps3recomp/libs/font):
 * each (glyph, size, quarter-pixel offset) is rasterised once into an 8-bit coverage bitmap and cached; blending
 * into the premultiplied canvas is done in linear light (gamma-correct) so light text on a dark panel keeps its
 * weight. When no font file loads, the built-in 5x7 bitmap font draws instead (and the caller logs it once).
 *
 * The font (Oswald, SIL OFL 1.1; fonts/modmenu/) is a VARIABLE font whose default instance is Regular (400); stb
 * reads the default outlines and ignores the variation tables, which is what we want. */
#include "ds_modmenu_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unordered_map>
#include <algorithm>

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-function"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define STBTT_STATIC                 /* our own copy of the implementation: no clash with libs/font/cellFont.c's */
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace modui {
namespace {

/* ---- the font ---- */
struct GlyphBmp { int w = 0, h = 0, xoff = 0, yoff = 0; std::vector<uint8_t> a; };
std::vector<uint8_t> g_ttf;
stbtt_fontinfo g_font;
bool g_font_ok = false;
std::unordered_map<uint64_t, GlyphBmp> g_cache;

inline uint64_t gkey(int cp, int px, int sub) { return ((uint64_t)(uint32_t)cp << 16) | ((uint64_t)(px & 0x3FFF) << 2) | (uint64_t)(sub & 3); }

uint32_t next_cp(const char*& s)    /* UTF-8 -> code point (a bad byte becomes U+FFFD) */
{
    const unsigned char c = (unsigned char)*s++;
    if (c < 0x80) return c;
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : -1;
    if (n < 0) return 0xFFFD;
    uint32_t cp = c & (0x3F >> n);
    for (int i = 0; i < n; i++) {
        if (((unsigned char)*s & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | ((unsigned char)*s++ & 0x3F);
    }
    return cp;
}

/* ---- the 5x7 fallback: ASCII 0x20..0x7E, column-major, bit 0 = top row (the spike's font; g, y, p, q, j descend
 * one row below the baseline as they should) ---- */
const uint8_t kFont57[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
    {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},{0x7F,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},
    {0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7F,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08}
};
/* g j p q y have a real descender: 9-row glyphs (rows 7 and 8 hang below the baseline, which is row 6's bottom) */
const char* const kDesc[5][9] = {
    /* g */ { ".....", ".....", ".####", "#...#", "#...#", ".####", "....#", "#...#", ".###." },
    /* j */ { ".....", "...#.", ".....", "..##.", "...#.", "...#.", "...#.", "#..#.", ".##.." },
    /* p */ { ".....", ".....", "#.##.", "##..#", "#...#", "##..#", "#.##.", "#....", "#...." },
    /* q */ { ".....", ".....", ".##.#", "#..##", "#...#", "#..##", ".##.#", "....#", "....#" },
    /* y */ { ".....", ".....", "#...#", "#...#", "#...#", ".####", "....#", "#...#", ".###." } };
int fb_scale(int px) { int s = px / 9; return s < 1 ? 1 : s; }
int fb_desc(char c) { switch (c) { case 'g': return 1; case 'j': return 2; case 'p': return 3; case 'q': return 4; case 'y': return 5; default: return 0; } }

/* ---- gamma-correct blending ---- */
float g_s2l[256];
uint8_t g_l2s[4096];
bool g_lut = false;
void lut_init()
{
    if (g_lut) return;
    for (int i = 0; i < 256; i++) { const float c = i / 255.0f; g_s2l[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
    for (int i = 0; i < 4096; i++) { const float l = i / 4095.0f; const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
                                     g_l2s[i] = (uint8_t)(c * 255.0f + 0.5f); }
    g_lut = true;
}

struct Canvas {
    int w, h; std::vector<uint8_t> px;     /* premultiplied RGBA8 */
    Canvas(int W, int H) : w(W), h(H), px((size_t)W * H * 4, 0) {}
    /* source-over of a colour (straight rgb, alpha 0..255) onto the premultiplied pixel, in sRGB space (shapes) */
    void put(int x, int y, Rgba c, int a) {
        a = a * c.a / 255;
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
        uint8_t* d = &px[((size_t)y * w + x) * 4];
        const int ia = 255 - a;
        d[0] = (uint8_t)((c.r * a + d[0] * ia + 127) / 255);
        d[1] = (uint8_t)((c.g * a + d[1] * ia + 127) / 255);
        d[2] = (uint8_t)((c.b * a + d[2] * ia + 127) / 255);
        d[3] = (uint8_t)(a + (d[3] * ia + 127) / 255);
    }
    /* the same in linear light (text): the destination is un-premultiplied, blended, premultiplied again */
    void put_lin(int x, int y, Rgba c, int a) {
        a = a * c.a / 255;
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
        uint8_t* d = &px[((size_t)y * w + x) * 4];
        const float fa = a / 255.0f, da = d[3] / 255.0f;
        const float oa = fa + da * (1.0f - fa);
        if (oa <= 0.0f) return;
        const float src[3] = { g_s2l[c.r], g_s2l[c.g], g_s2l[c.b] };
        for (int i = 0; i < 3; i++) {
            const float dst = da > 0.0f ? g_s2l[std::min(255, (int)(d[i] / da + 0.5f))] : 0.0f;
            const float l = (src[i] * fa + dst * da * (1.0f - fa)) / oa;
            const int s = g_l2s[(int)(std::min(1.0f, std::max(0.0f, l)) * 4095.0f + 0.5f)];
            d[i] = (uint8_t)(s * oa + 0.5f);
        }
        d[3] = (uint8_t)(oa * 255.0f + 0.5f);
    }
    void rect(int x0, int y0, int x1, int y1, Rgba c) {
        for (int y = std::max(0, y0); y < std::min(h, y1); y++) for (int x = std::max(0, x0); x < std::min(w, x1); x++) put(x, y, c, 255);
    }
    /* a rounded rectangle with an anti-aliased edge */
    void rrect(float x0, float y0, float x1, float y1, float r, Rgba c) {
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
        for (int y = (int)floorf(y0); y < (int)ceilf(y1); y++) for (int x = (int)floorf(x0); x < (int)ceilf(x1); x++) {
            const float px_ = x + 0.5f - cx, py_ = y + 0.5f - cy;
            const float qx = fabsf(px_) - (hx - r), qy = fabsf(py_) - (hy - r);
            const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
            const float sd = sqrtf(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
            const float cov = std::min(1.0f, std::max(0.0f, 0.5f - sd));
            if (cov > 0.0f) put(x, y, c, (int)(cov * 255.0f + 0.5f));
        }
    }
    /* anti-aliased rounded rectangle border (SDF ring) for Liquid Glass rims */
    void rrect_stroke(float x0, float y0, float x1, float y1, float r, float thickness, Rgba c) {
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hx = (x1 - x0) * 0.5f, hy = (y1 - y0) * 0.5f;
        const float half_t = thickness * 0.5f;
        for (int y = (int)floorf(y0 - 1.0f); y < (int)ceilf(y1 + 1.0f); y++)
            for (int x = (int)floorf(x0 - 1.0f); x < (int)ceilf(x1 + 1.0f); x++) {
                const float px_ = x + 0.5f - cx, py_ = y + 0.5f - cy;
                const float qx = fabsf(px_) - (hx - r), qy = fabsf(py_) - (hy - r);
                const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
                const float sd = sqrtf(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
                const float ring = fabsf(sd + half_t) - half_t;
                const float cov = std::min(1.0f, std::max(0.0f, 0.5f - ring));
                if (cov > 0.0f) put(x, y, c, (int)(cov * 255.0f + 0.5f));
            }
    }
    /* a triangle, 4x4 supersampled */
    void tri(float ax, float ay, float bx, float by, float cx, float cy, Rgba c) {
        const int x0 = (int)floorf(std::min(ax, std::min(bx, cx))), x1 = (int)ceilf(std::max(ax, std::max(bx, cx)));
        const int y0 = (int)floorf(std::min(ay, std::min(by, cy))), y1 = (int)ceilf(std::max(ay, std::max(by, cy)));
        const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
        if (fabsf(area) < 1e-6f) return;
        for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) {
            int hit = 0;
            for (int sy = 0; sy < 4; sy++) for (int sx = 0; sx < 4; sx++) {
                const float px_ = x + (sx + 0.5f) / 4.0f, py_ = y + (sy + 0.5f) / 4.0f;
                const float w0 = ((bx - px_) * (cy - py_) - (cx - px_) * (by - py_)) / area;
                const float w1 = ((cx - px_) * (ay - py_) - (ax - px_) * (cy - py_)) / area;
                const float w2 = 1.0f - w0 - w1;
                if (w0 >= 0 && w1 >= 0 && w2 >= 0) hit++;
            }
            if (hit) put(x, y, c, hit * 255 / 16);
        }
    }
};

Rgba lerp(Rgba a, Rgba b, float t) {
    return { (uint8_t)(a.r + (b.r - a.r) * t), (uint8_t)(a.g + (b.g - a.g) * t), (uint8_t)(a.b + (b.b - a.b) * t), (uint8_t)(a.a + (b.a - a.a) * t) };
}
Rgba with_alpha(Rgba c, int a) { c.a = (uint8_t)(c.a * a / 255); return c; }

/* ---- text ---- */
const GlyphBmp& glyph(int cp, int px, int sub)
{
    const uint64_t k = gkey(cp, px, sub);
    auto it = g_cache.find(k);
    if (it != g_cache.end()) return it->second;
    GlyphBmp g;
    const float scale = stbtt_ScaleForMappingEmToPixels(&g_font, (float)px);
    int x0, y0, x1, y1;
    const float shx = sub / 4.0f;
    stbtt_GetCodepointBitmapBoxSubpixel(&g_font, cp, scale, scale, shx, 0, &x0, &y0, &x1, &y1);
    g.w = x1 - x0; g.h = y1 - y0; g.xoff = x0; g.yoff = y0;
    if (g.w > 0 && g.h > 0 && g.w < 512 && g.h < 512) {
        g.a.assign((size_t)g.w * g.h, 0);
        stbtt_MakeCodepointBitmapSubpixel(&g_font, g.a.data(), g.w, g.h, g.w, scale, scale, shx, 0, cp);
    } else { g.w = g.h = 0; }
    return g_cache.emplace(k, std::move(g)).first->second;
}

float advance_of(int cp, int next_cp_, int px)
{
    const float scale = stbtt_ScaleForMappingEmToPixels(&g_font, (float)px);
    int adv, lsb;
    stbtt_GetCodepointHMetrics(&g_font, cp, &adv, &lsb);
    float a = adv * scale;
    if (next_cp_) a += stbtt_GetCodepointKernAdvance(&g_font, cp, next_cp_) * scale;
    return a;
}

float text_width_f(const char* s, int px)
{
    if (!g_font_ok) { const int n = (int)strlen(s); const int sc = fb_scale(px); return (float)(n > 0 ? n * 6 * sc - sc : 0); }
    float w = 0;
    uint32_t cp = *s ? next_cp(s) : 0;
    while (cp) {
        const uint32_t nx = *s ? next_cp(s) : 0;
        w += advance_of((int)cp, (int)nx, px);
        cp = nx;
    }
    return w;
}

/* draw text with its baseline at by and its left edge at x; returns the width */
float draw_text(Canvas& c, float x, int by, const char* s, int px, Rgba col)
{
    if (!g_font_ok) {
        const int sc = fb_scale(px), top = by - 7 * sc;
        int pen = (int)x;
        for (const char* p = s; *p; p++) {
            char ch = *p; if (ch < 0x20 || ch > 0x7E) ch = '?';
            if (const int d = fb_desc(ch)) {
                for (int k = 0; k < 9; k++) for (int cc = 0; cc < 5; cc++)
                    if (kDesc[d - 1][k][cc] == '#')
                        for (int dy = 0; dy < sc; dy++) for (int dx = 0; dx < sc; dx++) c.put(pen + cc * sc + dx, top + k * sc + dy, col, 255);
            } else {
                const uint8_t* cols = kFont57[ch - 0x20];
                for (int cc = 0; cc < 5; cc++) for (int k = 0; k < 7; k++)
                    if (cols[cc] >> k & 1)
                        for (int dy = 0; dy < sc; dy++) for (int dx = 0; dx < sc; dx++) c.put(pen + cc * sc + dx, top + k * sc + dy, col, 255);
            }
            pen += 6 * sc;
        }
        return (float)(pen - (int)x - sc);
    }
    float pen = x;
    uint32_t cp = *s ? next_cp(s) : 0;
    while (cp) {
        const uint32_t nx = *s ? next_cp(s) : 0;
        const int ipen = (int)floorf(pen);
        const int sub = (int)((pen - ipen) * 4.0f) & 3;
        const GlyphBmp& g = glyph((int)cp, px, sub);
        for (int yy = 0; yy < g.h; yy++) for (int xx = 0; xx < g.w; xx++) {
            const uint8_t a = g.a[(size_t)yy * g.w + xx];
            if (a) c.put_lin(ipen + g.xoff + xx, by + g.yoff + yy, col, a);
        }
        pen += advance_of((int)cp, (int)nx, px);
        cp = nx;
    }
    return pen - x;
}

float draw_text_right(Canvas& c, float xr, int by, const char* s, int px, Rgba col)
{
    const float w = text_width_f(s, px);
    draw_text(c, xr - w, by, s, px, col);
    return w;
}

int baseline_centered(int px, int cy) { return cy + (cap_height(px) + 1) / 2; }

Rgba row_color(const Row& r, bool sel, const Theme& th)
{
    if (!r.enabled) return sel ? with_alpha(th.sel_text, 150) : th.disabled;
    if (sel) return th.sel_text;
    return r.kind == Row::READOUT ? th.dim : th.text;
}

}   // namespace

/* ---- the public text API ---- */
bool font_load_memory(const uint8_t* data, size_t n)
{
    g_cache.clear(); g_font_ok = false;
    if (!data || n < 64) return false;
    g_ttf.assign(data, data + n);
    const int off = stbtt_GetFontOffsetForIndex(g_ttf.data(), 0);
    if (off < 0 || !stbtt_InitFont(&g_font, g_ttf.data(), off)) return false;
    g_font_ok = true;
    lut_init();
    return true;
}
bool font_load(const char* path)
{
    lut_init();
    g_cache.clear(); g_font_ok = false;
    if (!path || !*path) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> buf;
    uint8_t tmp[16384]; size_t k;
    while ((k = fread(tmp, 1, sizeof tmp, f)) > 0) { buf.insert(buf.end(), tmp, tmp + k); if (buf.size() > (32u << 20)) break; }
    fclose(f);
    return font_load_memory(buf.data(), buf.size());
}
bool font_ok() { return g_font_ok; }
int text_width(const char* s, int px) { return (int)ceilf(text_width_f(s, px)); }
int cap_height(int px)
{
    if (!g_font_ok) return 7 * fb_scale(px);
    int x0, y0, x1, y1;
    const float scale = stbtt_ScaleForMappingEmToPixels(&g_font, (float)px);
    stbtt_GetCodepointBitmapBox(&g_font, 'H', scale, scale, &x0, &y0, &x1, &y1);
    return y1 - y0;
}
std::string fit_text(const std::string& s, int px, int maxw)
{
    if (text_width(s.c_str(), px) <= maxw) return s;
    const std::string dots = "...";
    const int dw = text_width(dots.c_str(), px);
    std::string out;
    const char* p = s.c_str();
    while (*p) {
        const char* q = p; next_cp(q);                    /* one UTF-8 character */
        std::string t = out + std::string(p, q);
        if (text_width(t.c_str(), px) + dw > maxw) break;
        out = t; p = q;
    }
    return out + dots;
}

/* ---- the panel (Nexus Obsidian Liquid Glass) ---- */
void render(const View& v, const Theme& th, const Metrics& m, Image* out)
{
    lut_init();
    Layout L = make_layout(m, (int)v.rows.size(), v.cursor, v.first);
    Canvas c(L.W, L.H);

    /* 1. Rounded Liquid Glass slab body + elevated upper header glass */
    const float panelR = 16.0f;
    c.rrect(1.0f, 1.0f, (float)(L.W - 1), (float)(L.H - 1), panelR, th.panel);
    /* Upper specular glass wash across the header + top rows */
    for (int y = 2; y < m.header_h; y++) {
        const float fade = 1.0f - (float)y / (float)m.header_h;
        const int sheenA = (int)(fade * 26.0f);
        for (int x = 14; x < L.W - 14; x++)
            c.put(x, y, { 255, 250, 238, 255 }, sheenA);
    }
    /* Outer glass rim + top ivory specular crest */
    c.rrect_stroke(1.0f, 1.0f, (float)(L.W - 1), (float)(L.H - 1), panelR, 1.5f, { 120, 134, 154, 120 });
    c.rect(20, 2, L.W - 20, 3, { 255, 248, 234, 96 });

    /* Gold -> cool glass specular divider line under header */
    for (int x = m.pad; x < L.W - m.pad; x++) {
        const float t = (float)(x - m.pad) / (float)std::max(1, L.W - 2 * m.pad - 1);
        const Rgba col = lerp(th.accent_a, th.accent_b, t);
        for (int y = m.header_h; y < m.header_h + m.stripe_h; y++) c.put(x, y, col, 255);
    }
    /* header: the title, the ALTERED SAVE badge, the page indicator */
    {
        const int cy = m.header_h / 2;
        int right = L.W - m.pad;
        if (v.pages > 1) {
            char pg[16]; snprintf(pg, sizeof pg, "%d / %d", v.page, v.pages);
            const int tw = text_width(pg, th.px_pager), w = tw + 22, h = th.px_pager + 12;
            c.rrect((float)(right - w), (float)(cy - h / 2), (float)right, (float)(cy + h / 2), h / 2.0f, th.pager_bg);
            c.rrect_stroke((float)(right - w), (float)(cy - h / 2), (float)right, (float)(cy + h / 2), h / 2.0f, 1.0f, { 212, 164, 74, 135 });
            draw_text(c, (float)(right - w + 11), baseline_centered(th.px_pager, cy), pg, th.px_pager, th.on);
            right -= w + 10;
        }
        if (v.altered) {
            const char* t = "ALTERED SAVE";
            const int tw = text_width(t, th.px_badge), w = tw + 18, h = th.px_badge + 10;
            c.rrect((float)(right - w), (float)(cy - h / 2), (float)right, (float)(cy + h / 2), h / 2.0f, th.badge_bg);
            c.rrect_stroke((float)(right - w), (float)(cy - h / 2), (float)right, (float)(cy + h / 2), h / 2.0f, 1.0f, th.bad);
            draw_text(c, (float)(right - w + 9), baseline_centered(th.px_badge, cy), t, th.px_badge, th.badge_text);
            right -= w + 10;
        }
        const std::string title = fit_text(v.title, th.px_title, right - m.pad);
        float x = (float)m.pad;
        const char* p = title.c_str();
        while (*p) { const char* q = p; next_cp(q); const std::string one(p, q);
                     x += draw_text(c, x, baseline_centered(th.px_title, cy), one.c_str(), th.px_title, th.title) + 1.0f; p = q; }
    }
    /* the rows */
    const int ncur = (int)v.rows.size();
    for (int k = 0; k < L.shown; k++) {
        const int i = L.first + k;
        const Row& r = v.rows[i];
        const bool sel = i == std::min(std::max(v.cursor, 0), ncur - 1) && r.selectable();
        const int top = L.row_top(k), cy = top + m.row_h / 2;
        const int x0 = L.row_x0, x1 = L.row_x1;
        if (sel) {
            c.rrect((float)x0, (float)top + 1.0f, (float)x1, (float)(top + m.row_h - 1), 8.0f, th.sel_bg);
            c.rrect_stroke((float)x0, (float)top + 1.0f, (float)x1, (float)(top + m.row_h - 1), 8.0f, 1.5f, th.sel_edge);
            c.rect(x0 + 10, top + 2, x1 - 10, top + 3, { 255, 248, 232, 70 });
        }
        const Rgba tc = row_color(r, sel, th);
        const int by = baseline_centered(th.px_row, cy);
        const int lx = x0 + 16 + (r.kind == Row::BACK ? 14 : 0);
        const int vr = x1 - 14;                                 /* right edge of the value */
        /* the value (right) first, so the label can be cut to the room that is left */
        int vleft = vr;
        const float ay = (float)cy;
        switch (r.kind) {
        case Row::TOGGLE: {
            const int tw = 38, tha = 18;
            const Rgba track = r.on ? th.on : (sel ? Rgba{ 70, 78, 92, 220 } : th.bar_track);
            const Rgba knob = r.on ? Rgba{ 16, 19, 25, 255 } : Rgba{ 222, 218, 210, 255 };
            c.rrect((float)(vr - tw), ay - tha / 2.0f, (float)vr, ay + tha / 2.0f, tha / 2.0f, r.enabled ? track : with_alpha(track, 90));
            const float kx = r.on ? (float)(vr - tha / 2.0f) : (float)(vr - tw + tha / 2.0f);
            c.rrect(kx - 6.0f, ay - 6.0f, kx + 6.0f, ay + 6.0f, 6.0f, r.enabled ? knob : with_alpha(knob, 90));
            vleft = vr - tw - 10;
        } break;
        case Row::STEPPER: {
            const int aw = 6, ah = 7;
            const Rgba arrow = !r.enabled ? th.disabled : sel ? th.on : th.dim;
            c.tri((float)(vr), ay, (float)(vr - aw), ay - ah, (float)(vr - aw), ay + ah, arrow);              /* right arrow */
            const int tw = text_width(r.value.c_str(), th.px_row);
            const Rgba vc = !r.enabled ? th.disabled : th.on;
            draw_text(c, (float)(vr - aw - 8 - tw), by, r.value.c_str(), th.px_row, vc);
            const int lx2 = vr - aw - 8 - tw - 8;
            c.tri((float)(lx2 - aw), ay, (float)lx2, ay - ah, (float)lx2, ay + ah, arrow);                    /* left arrow */
            vleft = lx2 - aw - 8;
        } break;
        case Row::READOUT:
        case Row::ACTION: {
            if (!r.value.empty()) {
                const int tw = text_width(r.value.c_str(), th.px_row);
                const Rgba vc = !r.enabled ? th.disabled : (r.kind == Row::READOUT ? th.text : th.on);
                draw_text(c, (float)(vr - tw), by, r.value.c_str(), th.px_row, vc);
                vleft = vr - tw - 12;
            }
        } break;
        case Row::SUBPAGE: {
            const Rgba arrow = !r.enabled ? th.disabled : sel ? th.on : th.dim;
            c.tri((float)(vr), ay, (float)(vr - 7), ay - 8, (float)(vr - 7), ay + 8, arrow);
            vleft = vr - 7 - 10;
        } break;
        case Row::BACK: {
            const Rgba arrow = sel ? th.on : th.dim;
            c.tri((float)(x0 + 14), ay, (float)(x0 + 21), ay - 7, (float)(x0 + 21), ay + 7, arrow);
        } break;
        }
        const std::string lab = fit_text(r.label, th.px_row, vleft - lx);
        draw_text(c, (float)lx, by, lab.c_str(), th.px_row, tc);
    }
    /* 'more' arrows (rows above / below the window) and the scrollbar */
    if (L.more_up)   c.tri((float)(L.W / 2), (float)(L.list_y + 2), (float)(L.W / 2 - 7), (float)(L.list_y + 8), (float)(L.W / 2 + 7), (float)(L.list_y + 8), th.on);
    if (L.more_down) c.tri((float)(L.W / 2), (float)(L.footer_y - 2), (float)(L.W / 2 - 7), (float)(L.footer_y - 8), (float)(L.W / 2 + 7), (float)(L.footer_y - 8), th.on);
    if (L.has_bar) {
        c.rrect((float)L.bar_x, (float)L.bar_y, (float)(L.bar_x + m.bar_w), (float)(L.bar_y + L.bar_h), m.bar_w / 2.0f, th.bar_track);
        c.rrect((float)L.bar_x, (float)L.thumb_y, (float)(L.bar_x + m.bar_w), (float)(L.thumb_y + L.thumb_h), m.bar_w / 2.0f, th.on);
    }
    /* footer: separator, the selected row's help (or a banner), the controls */
    c.rect(m.pad, L.footer_y, L.W - m.pad, L.footer_y + 1, th.sep);
    {
        std::string help = v.banner;
        Rgba hc = v.banner_bad ? th.bad : th.good;
        if (help.empty()) {
            hc = th.help;
            const int sel = std::min(std::max(v.cursor, 0), ncur - 1);
            if (sel >= 0 && sel < ncur) help = v.rows[sel].help;
        }
        const std::string t = fit_text(help, th.px_help, L.W - 2 * m.pad);
        draw_text(c, (float)m.pad, L.footer_y + 8 + cap_height(th.px_help) + 4, t.c_str(), th.px_help, hc);
        const std::string hint = fit_text(v.hint.empty() ? "UP/DOWN Move   LEFT/RIGHT Change   X Select   O Back   L1/R1 Page" : v.hint, th.px_hint, L.W - 2 * m.pad);
        draw_text(c, (float)m.pad, L.H - 9, hint.c_str(), th.px_hint, th.hint);
    }
    out->w = L.W; out->h = L.H; out->px.swap(c.px);
}

}   // namespace modui
