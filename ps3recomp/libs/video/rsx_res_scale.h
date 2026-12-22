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

#endif
