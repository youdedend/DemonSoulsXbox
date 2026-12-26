/*
 * Trophy unlock popup (see sce_trophy_popup.h). Portable C: the card is drawn
 * on the CPU with the 24px ASCII atlas the D3D12 HUD uses (rsx_hud_font.h), so
 * it needs no font file and no GPU code here. The picture is posted through
 * ps3_overlay_image; on Windows that is the D3D12 backend's overlay pass
 * (rsx_ovl_image.c on UWP), elsewhere a no-op (rsx_live_draw.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "sce_trophy_popup.h"
#include "../codec/stb_image.h"       /* decoder is defined in cellPngDec.c */
#include "../video/rsx_hud_font.h"    /* ASCII 32..126 atlas + glyph metrics */

#if defined(_WIN32)
  #include <windows.h>
  #include <process.h>
#else
  #include <pthread.h>
  #include <unistd.h>
#endif

void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height);

#define CARD_W   560
#define CARD_H   128
#define ICON_SZ  96
#define ICON_X   20
#define ICON_Y   16
#define TEXT_X   136
#define TEXT_MAX (CARD_W - 16)        /* right limit for text, px */

typedef struct { uint8_t r, g, b; } rgb8;

static rgb8 grade_colour(char g)
{
    switch (g) {
    case 'P': { rgb8 c = { 229, 228, 226 }; return c; }   /* platinum */
    case 'G': { rgb8 c = { 255, 215,   0 }; return c; }   /* gold */
    case 'S': { rgb8 c = { 192, 192, 192 }; return c; }   /* silver */
    case 'B': { rgb8 c = { 205, 127,  50 }; return c; }   /* bronze */
    default:  { rgb8 c = { 160, 160, 160 }; return c; }
    }
}

/* ---- premultiplied RGBA8 canvas ----------------------------------------- */

/* Source-over one non-premultiplied colour sample with coverage/alpha a. */
static void blend_px(uint8_t* px, int w, int h, int x, int y,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    if (x < 0 || y < 0 || x >= w || y >= h || a == 0) return;
    uint8_t* d = px + ((size_t)y * (size_t)w + (size_t)x) * 4;
    uint32_t ia = 255u - a;
    d[0] = (uint8_t)((r * a + 127u) / 255u + (d[0] * ia + 127u) / 255u);
    d[1] = (uint8_t)((g * a + 127u) / 255u + (d[1] * ia + 127u) / 255u);
    d[2] = (uint8_t)((b * a + 127u) / 255u + (d[2] * ia + 127u) / 255u);
    d[3] = (uint8_t)(a + (d[3] * ia + 127u) / 255u);
}

static void fill_rect(uint8_t* px, int w, int h, int x0, int y0, int x1, int y1,
                      rgb8 c, uint8_t a)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            blend_px(px, w, h, x, y, c.r, c.g, c.b, a);
}

/* ---- text ----------------------------------------------------------------- */

/* Latin text only: map the UTF-8 punctuation game text uses to its ASCII
 * look-alike, everything else non-ASCII to '?'. Control bytes become spaces. */
static void fold_ascii(char* dst, size_t cap, const char* src)
{
    size_t o = 0;
    const unsigned char* p = (const unsigned char*)src;
    while (*p && o + 1 < cap) {
        unsigned char c = *p;
        if (c < 0x80) {
            dst[o++] = (c < 32) ? ' ' : (char)c;
            p++;
            continue;
        }
        if (c == 0xE2 && p[1] == 0x80 && p[2]) {
            unsigned char t = p[2];
            char r = '?';
            if (t == 0x9C || t == 0x9D) r = '"';          /* curly double quotes */
            else if (t == 0x98 || t == 0x99) r = '\'';    /* curly single quotes */
            else if (t == 0x93 || t == 0x94) r = '-';     /* en/em dash */
            else if (t == 0xA6) r = '.';                  /* ellipsis */
            dst[o++] = r;
            p += 3;
            continue;
        }
        /* Other multi-byte sequence: one '?' for the whole character. */
        p++;
        while ((*p & 0xC0) == 0x80) p++;
        dst[o++] = '?';
    }
    dst[o] = 0;
}

static const rsx_hud_glyph* glyph_for(unsigned char c)
{
    if (c < RSX_HUD_GLYPH_FIRST || c >= RSX_HUD_GLYPH_FIRST + RSX_HUD_GLYPH_COUNT)
        return NULL;
    return &rsx_hud_glyphs[c - RSX_HUD_GLYPH_FIRST];
}

static int text_width(const char* s)
{
    float x = 0.0f;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        const rsx_hud_glyph* g = glyph_for(*p);
        x += g ? g->xadvance : 8.0f;
    }
    return (int)(x + 0.5f);
}

/* Cut s so that it fits maxw, adding "..." when it had to be shortened. */
static void fit_line(char* s, int maxw)
{
    if (text_width(s) <= maxw) return;
    size_t n = strlen(s);
    while (n > 0 && text_width(s) + text_width("...") > maxw) s[--n] = 0;
    strcat(s, "...");
}

/* Copy the longest prefix of s that fits maxw, breaking at a space when one
 * exists. Returns the rest of s (leading spaces skipped). */
static const char* take_line(const char* s, int maxw, char* out, size_t cap)
{
    while (*s == ' ') s++;
    size_t o = 0, brk_o = 0;
    const char* brk = NULL;
    const char* p = s;
    while (*p && o + 1 < cap) {
        out[o] = *p;
        out[o + 1] = 0;
        if (text_width(out) > maxw) break;
        if (*p == ' ') { brk = p; brk_o = o; }
        o++;
        p++;
    }
    if (!*p) { out[o] = 0; return p; }
    if (brk) { out[brk_o] = 0; p = brk; while (*p == ' ') p++; return p; }
    out[o] = 0;
    return p;
}

/* Draw s with its baseline at y, left edge at x, colour c, overall alpha a. */
static void draw_text(uint8_t* px, int w, int h, int x, int y, const char* s,
                      rgb8 c, uint8_t a)
{
    float pen = (float)x;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        const rsx_hud_glyph* g = glyph_for(*p);
        if (!g) { pen += 8.0f; continue; }
        int gx = (int)(pen + 0.5f) + (int)g->xoff;
        int gy = y + (int)g->yoff;
        int gw = (int)(g->x1 - g->x0), gh = (int)(g->y1 - g->y0);
        int ax = (int)g->x0, ay = (int)g->y0;
        for (int dy = 0; dy < gh; dy++)
            for (int dx = 0; dx < gw; dx++) {
                unsigned cov = rsx_hud_atlas[(ay + dy) * RSX_HUD_ATLAS_W + (ax + dx)];
                if (!cov) continue;
                blend_px(px, w, h, gx + dx, gy + dy, c.r, c.g, c.b,
                         (uint8_t)((cov * a + 127u) / 255u));
            }
        pen += g->xadvance;
    }
}

/* ---- icon ----------------------------------------------------------------- */

/* Decode the trophy PNG and box-filter it to ICON_SZ x ICON_SZ, premultiplied.
 * Returns NULL when there is no icon or it does not decode. */
static uint8_t* decode_icon(const uint8_t* png, size_t len)
{
    if (!png || len == 0 || len > (size_t)0x7fffffff) return NULL;
    int iw = 0, ih = 0, ch = 0;
    stbi_uc* src = stbi_load_from_memory(png, (int)len, &iw, &ih, &ch, 4);
    if (!src) return NULL;
    uint8_t* dst = (uint8_t*)malloc((size_t)ICON_SZ * ICON_SZ * 4);
    if (!dst) { stbi_image_free(src); return NULL; }
    for (int y = 0; y < ICON_SZ; y++) {
        int y0 = y * ih / ICON_SZ, y1 = (y + 1) * ih / ICON_SZ;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < ICON_SZ; x++) {
            int x0 = x * iw / ICON_SZ, x1 = (x + 1) * iw / ICON_SZ;
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t sr = 0, sg = 0, sb = 0, sa = 0, n = 0;
            for (int sy = y0; sy < y1 && sy < ih; sy++)
                for (int sx = x0; sx < x1 && sx < iw; sx++) {
                    const stbi_uc* s = src + ((size_t)sy * (size_t)iw + (size_t)sx) * 4;
                    uint32_t a = s[3];
                    sr += s[0] * a / 255u; sg += s[1] * a / 255u; sb += s[2] * a / 255u;
                    sa += a; n++;
                }
            uint8_t* d = dst + ((size_t)y * ICON_SZ + (size_t)x) * 4;
            if (n) {
                d[0] = (uint8_t)(sr / n); d[1] = (uint8_t)(sg / n);
                d[2] = (uint8_t)(sb / n); d[3] = (uint8_t)(sa / n);
            } else {
                d[0] = d[1] = d[2] = d[3] = 0;
            }
        }
    }
    stbi_image_free(src);
    return dst;
}

static void blit_premul(uint8_t* px, int w, int h, int x0, int y0,
                        const uint8_t* src, int sw, int sh)
{
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            const uint8_t* s = src + ((size_t)y * (size_t)sw + (size_t)x) * 4;
            int dx = x0 + x, dy = y0 + y;
            if (dx < 0 || dy < 0 || dx >= w || dy >= h || s[3] == 0) continue;
            uint8_t* d = px + ((size_t)dy * (size_t)w + (size_t)dx) * 4;
            uint32_t ia = 255u - s[3];
            for (int k = 0; k < 4; k++)
                d[k] = (uint8_t)(s[k] + (d[k] * ia + 127u) / 255u);
        }
}

/* ---- card ----------------------------------------------------------------- */

int sce_trophy_popup_render(const sce_trophy_info* t, const char* game_title,
                            const uint8_t* icon_png, size_t icon_len,
                            uint8_t** out_rgba, int* out_w, int* out_h)
{
    if (!t || !out_rgba || !out_w || !out_h) return -1;

    uint8_t* px = (uint8_t*)calloc((size_t)CARD_W * CARD_H, 4);
    if (!px) return -1;

    const int w = CARD_W, h = CARD_H;
    rgb8 gc = grade_colour(t->grade);
    rgb8 white = { 255, 255, 255 }, grey = { 200, 200, 205 };

    /* Backdrop, grade-coloured bar on the left. */
    fill_rect(px, w, h, 0, 0, w, h, (rgb8){ 14, 14, 20 }, 224);
    fill_rect(px, w, h, 0, 0, 8, h, gc, 255);

    /* Icon (optional). */
    uint8_t* icon = decode_icon(icon_png, icon_len);
    if (icon) {
        blit_premul(px, w, h, ICON_X, ICON_Y, icon, ICON_SZ, ICON_SZ);
        free(icon);
    }

    /* Header: "TROPHY UNLOCKED" in the grade colour, then the game title. */
    char head[160], name[SCE_TROPHY_TEXT_MAX + 8], rest[SCE_TROPHY_DETAIL_MAX + 8];
    char line[SCE_TROPHY_DETAIL_MAX + 8];
    fold_ascii(name, sizeof name, t->name[0] ? t->name : "Trophy");
    snprintf(head, sizeof head, "TROPHY UNLOCKED%s%s",
             (game_title && game_title[0]) ? "  |  " : "",
             game_title ? game_title : "");
    char head_f[sizeof head];
    fold_ascii(head_f, sizeof head_f, head);
    fit_line(head_f, TEXT_MAX - TEXT_X);
    draw_text(px, w, h, TEXT_X, 34, head_f, gc, 255);

    /* Name, then the detail over up to two lines. */
    fit_line(name, TEXT_MAX - TEXT_X);
    draw_text(px, w, h, TEXT_X, 66, name, white, 255);

    fold_ascii(rest, sizeof rest, t->detail);
    const char* r = take_line(rest, TEXT_MAX - TEXT_X, line, sizeof line);
    draw_text(px, w, h, TEXT_X, 96, line, grey, 230);
    if (*r) {
        char line2[SCE_TROPHY_DETAIL_MAX + 8];
        take_line(r, TEXT_MAX - TEXT_X, line2, sizeof line2);
        fit_line(line2, TEXT_MAX - TEXT_X);
        draw_text(px, w, h, TEXT_X, 120, line2, grey, 230);
    }

    *out_rgba = px;
    *out_w = w;
    *out_h = h;
    return 0;
}

/* ---- hide timer ----------------------------------------------------------- */

/* Each popup takes a new generation; its timer hides the overlay only while
 * that generation is still the newest one. */
#if defined(_WIN32)
static volatile LONG s_pop_gen = 0;
static uint32_t pop_next_gen(void) { return (uint32_t)InterlockedIncrement(&s_pop_gen); }
static uint32_t pop_cur_gen(void)  { return (uint32_t)InterlockedCompareExchange(&s_pop_gen, 0, 0); }
static unsigned __stdcall pop_hide_thread(void* arg)
{
    Sleep(SCE_TROPHY_POPUP_MS);
    if (pop_cur_gen() == (uint32_t)(uintptr_t)arg)
        ps3_overlay_image(NULL, 0, 0, 0.0f, 0.0f, 0.0f);
    return 0;
}
static void pop_start_timer(uint32_t gen)
{
    uintptr_t arg = (uintptr_t)gen;
    HANDLE th = (HANDLE)_beginthreadex(NULL, 0, pop_hide_thread, (void*)arg, 0, NULL);
    if (th) CloseHandle(th);
}
#else
static unsigned s_pop_gen = 0;
static uint32_t pop_next_gen(void) { return (uint32_t)__atomic_add_fetch(&s_pop_gen, 1u, __ATOMIC_SEQ_CST); }
static uint32_t pop_cur_gen(void)  { return (uint32_t)__atomic_load_n(&s_pop_gen, __ATOMIC_SEQ_CST); }
static void* pop_hide_thread(void* arg)
{
    usleep((useconds_t)SCE_TROPHY_POPUP_MS * 1000u);
    if (pop_cur_gen() == (uint32_t)(uintptr_t)arg)
        ps3_overlay_image(NULL, 0, 0, 0.0f, 0.0f, 0.0f);
    return NULL;
}
static void pop_start_timer(uint32_t gen)
{
    pthread_t th;
    if (pthread_create(&th, NULL, pop_hide_thread, (void*)(uintptr_t)gen) == 0)
        pthread_detach(th);
}
#endif

void sce_trophy_popup_show(const sce_trophy_info* t, const char* game_title,
                           const uint8_t* icon_png, size_t icon_len)
{
    uint8_t* px = NULL;
    int w = 0, h = 0;
    if (sce_trophy_popup_render(t, game_title, icon_png, icon_len, &px, &w, &h) != 0)
        return;

    /* Top centre; height is a fraction of the screen height, aspect kept. */
    uint32_t gen = pop_next_gen();
    ps3_overlay_image(px, w, h, 0.5f, 0.2f, (float)CARD_H / 720.0f);
    free(px);
    pop_start_timer(gen);
    printf("[sceNpTrophy] popup shown (grade=%c)\n", t->grade ? t->grade : '?');
}
