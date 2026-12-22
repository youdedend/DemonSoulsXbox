/* Internal resolution scale rules for the D3D12 backend (DES_RES_SCALE, fallback LD_RES_SCALE).
 * Pure functions, no environment or D3D12 dependency, so tests/vp_index/res_scale_harness.c can
 * check them on the host. The rules follow rsx_live_draw.c (Demon's Souls NOTES fix 74):
 *   - scale is clamped to [1.0, 3.0]; 1.0 changes nothing (bit-identical behaviour);
 *   - only targets whose guest size fits the display canvas (<= 1280x720) are scaled, so the
 *     2048x2048 shadow maps stay at 1x;
 *   - targets below 128 in either dimension stay at 1x (16x16 / 64x64 luminance results that
 *     are read back to guest memory), and so do float-RT CPU readback targets;
 *   - scaled sizes round to the nearest host pixel. */
#ifndef PS3RECOMP_RSX_RES_SCALE_H
#define PS3RECOMP_RSX_RES_SCALE_H

#include <stdlib.h>
#include <string.h>

/* Parses DES_RES_SCALE / LD_RES_SCALE. Missing, empty, non-numeric or NaN -> 1.0. */
static inline float rsx_res_scale_parse(const char* e)
{
    float v = (e && *e) ? (float)atof(e) : 1.0f;
    if (!(v >= 1.0f)) v = 1.0f;          /* also catches NaN */
    if (v > 3.0f) v = 3.0f;
    return v;
}

/* A guest size or coordinate in host pixels at scale s (1.0 returns v unchanged). */
static inline unsigned rsx_res_scale_px(unsigned v, float s)
{
    if (s <= 1.0f) return v;
    return (unsigned)((float)v * s + 0.5f);
}

/* Host size of a guest target. Returns 1 and the scaled size when the target is scaled, 0 and
 * the guest size otherwise. */
static inline int rsx_res_scale_target(unsigned w, unsigned h, int float_readback, float s,
                                       unsigned* out_w, unsigned* out_h)
{
    *out_w = w; *out_h = h;
    if (s <= 1.0f || !w || !h || float_readback) return 0;
    if (w > 1280u || h > 720u) return 0;      /* larger than the canvas: shadow maps */
    if (w < 128u || h < 128u) return 0;       /* luminance / tiny results read back to guest memory */
    const unsigned sw = rsx_res_scale_px(w, s), sh = rsx_res_scale_px(h, s);
    if (sw > 16384u || sh > 16384u) return 0;
    *out_w = sw; *out_h = sh;
    return 1;
}


/* The Resolution row (DES_RES in xbox/ui/des_ini.h): a named internal resolution -> scale.
 * Returns 1 and the scale for 720p / 1080p / 1440p / 4k (case-insensitive), 0 for anything else
 * (auto, empty, unknown), which leaves the choice to DES_RES_SCALE / LD_RES_SCALE. */
static inline int rsx_res_scale_named(const char* e, float* out)
{
    if (!e) return 0;
    char b[8];
    size_t n = 0;
    for (; e[n] && n < sizeof b - 1; n++) {
        char c = e[n];
        b[n] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    if (e[n]) return 0;             /* too long to be a name */
    b[n] = 0;
    if (!strcmp(b, "720p"))  { *out = 1.0f; return 1; }
    if (!strcmp(b, "1080p")) { *out = 1.5f; return 1; }
    if (!strcmp(b, "1440p")) { *out = 2.0f; return 1; }
    if (!strcmp(b, "4k"))    { *out = 3.0f; return 1; }
    return 0;
}

/* The internal scale as the environment says it now: DES_RES (a named resolution) first, else DES_RES_SCALE, else
 * LD_RES_SCALE. Reads the environment on every call (no latch), so a value set after startup, such as one from
 * des.ini, is what a late reader sees. Always >= 1.0. */
static inline float rsx_res_scale_from_env(void)
{
    float named = 0.0f;
    if (rsx_res_scale_named(getenv("DES_RES"), &named)) return named;
    const char* e = getenv("DES_RES_SCALE");
    if (!e || !*e) e = getenv("LD_RES_SCALE");
    return rsx_res_scale_parse(e);
}

/* Guest viewport/scissor rect (x, y, w, h in guest pixels) -> the rect in a scaled target of
 * host_w x host_h that was allocated for a guest_w x guest_h surface. Proportional to host/guest,
 * each edge clamped to the host target. The scissor of a scaled draw is this same rect. */
static inline void rsx_res_scale_rect(float x, float y, float w, float h,
                                      float guest_w, float guest_h, float host_w, float host_h,
                                      float* ox, float* oy, float* ow, float* oh)
{
    const float sx = host_w / guest_w, sy = host_h / guest_h;
    float x0 = x * sx, y0 = y * sy, x1 = (x + w) * sx, y1 = (y + h) * sy;
    if (x0 < 0.0f) x0 = 0.0f;
    if (x0 > host_w) x0 = host_w;
    if (y0 < 0.0f) y0 = 0.0f;
    if (y0 > host_h) y0 = host_h;
    if (x1 > host_w) x1 = host_w;
    if (x1 < x0) x1 = x0;
    if (y1 > host_h) y1 = host_h;
    if (y1 < y0) y1 = y0;
    *ox = x0; *oy = y0; *ow = x1 - x0; *oh = y1 - y0;
}

#endif
