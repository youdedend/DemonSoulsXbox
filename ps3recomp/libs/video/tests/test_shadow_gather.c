/*
 * Host unit test: the linear shadow PCF path emits one GatherRed (Round 36) instead of four
 * SampleLevel taps, and the gather's texel mapping and weights match the four-tap formula.
 *
 * Build (no D3D12 dependency), from this directory:
 *   cc -std=gnu11 -Wall -Wextra -Werror -I../../../include -I.. \
 *       test_shadow_gather.c ../rsx_fp_decompiler.c -o test_shadow_gather
 *
 * Checks:
 *  1. Default (DES_SHADOW_GATHER unset): the linear helper contains one GatherRed on rsx_tex[u] with the
 *     (base + 1.0) / size coordinate, the four component reads .w/.z/.x/.y, the same lerp, and no SampleLevel.
 *  2. DES_SHADOW_GATHER=0: the four SampleLevel taps at base + {0.5, 1.5}, and no GatherRed.
 *  3. Non-linear (point) shadow: unchanged, one SampleLevel at uv, no GatherRed, under either gate.
 *  4. Weight equivalence: a model of D3D Gather (texel footprint floor(uv*size - 0.5) + {0,1},
 *     order x=(0,1) y=(1,1) z=(1,0) w=(0,0)) feeds the same comparison and lerp as the taps. It must match
 *     the four-tap result for random sizes, coordinates (including outside [0,1) under clamp addressing),
 *     and all eight compare functions.
 */

#define _POSIX_C_SOURCE 200809L   /* setenv / unsetenv */
#include "../rsx_fp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define OPC(x)      ((u32)(x) << 24)
#define OUTMASK_ALL (0xFu << 9)
#define END         (1u << 0)
#define INSRC(x)    ((u32)(x) << 13)
#define TEXU(x)     ((u32)(x) << 17)
#define SWZ_IDENT   ((0u<<9)|(1u<<11)|(2u<<13)|(3u<<15))
#define T_INPUT     1u
#define EXEC_ALWAYS ((7u << 18) | (0u << 21) | (1u << 23) | (2u << 25) | (3u << 27))
#define CTRL_32BIT  0x40u
#define OP_TEX_CODE 0x17u

static int g_pass = 0, g_fail = 0;

static void check(const char* name, int ok)
{
    if (ok) { g_pass++; printf("  PASS %s\n", name); }
    else    { g_fail++; printf("  FAIL %s\n", name); }
}

static void put_word(u8* p, u32 h)
{
    u32 be = (h << 16) | (h >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16);
    p[2] = (u8)(be >> 8);  p[3] = (u8)(be);
}

static int count_sub(const char* hay, const char* needle)
{
    int n = 0; size_t l = strlen(needle);
    for (const char* p = hay; (p = strstr(p, needle)) != NULL; p += l) n++;
    return n;
}

/* One TEX TC0 from unit 0 with a shadow descriptor on unit 0. */
static int decompile_shadow(const rsx_fp_shadow_desc* d, char* hlsl, size_t hlsl_size)
{
    u8 prog[16];
    rsx_fp_shadow_desc sh[16];
    u32 nk = 0;
    memset(sh, 0, sizeof sh);
    sh[0] = *d;
    put_word(prog + 0, OPC(OP_TEX_CODE) | OUTMASK_ALL | INSRC(4) | TEXU(0) | END);
    put_word(prog + 4, T_INPUT | SWZ_IDENT | EXEC_ALWAYS);
    put_word(prog + 8, 0);
    put_word(prog + 12, 0);
    return rsx_fp_decompile_buffered_shadow_ex(prog, sizeof prog, CTRL_32BIT, 0, sh,
                                               hlsl, (u32)hlsl_size, &nk);
}

/* ---- the four-tap formula and the gather model, on a float texel array -------------------------- */

static float cmp_func(int func, float reference, float depth)
{
    switch (func) {
    case 0: return 0.0f;
    case 1: return depth < reference;
    case 2: return depth == reference;
    case 3: return depth <= reference;
    case 4: return depth > reference;
    case 5: return depth != reference;
    case 6: return depth >= reference;
    default: return 1.0f;
    }
}

/* Clamp-addressed texel fetch, the sampler the shadow units use. */
static float texel(const float* t, int w, int h, int x, int y)
{
    x = x < 0 ? 0 : (x >= w ? w - 1 : x);
    y = y < 0 ? 0 : (y >= h ? h - 1 : y);
    return t[y * w + x];
}

/* SampleLevel at a texel center returns that texel exactly: the taps read centers base + {0.5,1.5}. */
static float tap_depth(const float* t, int w, int h, float base_x, float base_y, int ox, int oy)
{
    float px = (base_x + (ox ? 1.5f : 0.5f));
    float py = (base_y + (oy ? 1.5f : 0.5f));
    return texel(t, w, h, (int)floorf(px), (int)floorf(py));
}

/* D3D Gather model: the 2x2 footprint around uv, texels floor(uv*size - 0.5) + {0,1}; returns
 * x = (0,1) bottom-left, y = (1,1) bottom-right, z = (1,0) top-right, w = (0,0) top-left. */
typedef struct { float x, y, z, w; } gather4;
static gather4 gather_model(const float* t, int w, int h, float u, float v)
{
    float fx = floorf(u * (float)w - 0.5f), fy = floorf(v * (float)h - 0.5f);
    int x0 = (int)fx, y0 = (int)fy;
    gather4 g;
    g.w = texel(t, w, h, x0,     y0);
    g.z = texel(t, w, h, x0 + 1, y0);
    g.x = texel(t, w, h, x0,     y0 + 1);
    g.y = texel(t, w, h, x0 + 1, y0 + 1);
    return g;
}

/* The emitted linear formula, given the four depths in tap order c0 (0,0), c1 (1,0), c2 (0,1), c3 (1,1). */
static float lerp_result(float c0, float c1, float c2, float c3, float fx, float fy)
{
    float a = c0 + (c1 - c0) * fx;
    float b = c2 + (c3 - c2) * fx;
    return a + (b - a) * fy;
}

static int equivalence_ok(void)
{
    /* Fixed-seed LCG so the run is reproducible. */
    u32 seed = 0x9E3779B9u;
    #define RND() (seed = seed * 1664525u + 1013904223u, (float)(seed >> 8) / 16777216.0f)
    int worst_fail = 0;
    for (int trial = 0; trial < 20000; trial++) {
        int w = 1 + (int)(RND() * 12.0f), h = 1 + (int)(RND() * 12.0f);
        float t_buf[144];
        for (int i = 0; i < w * h; i++) t_buf[i] = RND();
        float u = (RND() * 2.4f) - 0.7f, v = (RND() * 2.4f) - 0.7f;   /* include outside [0,1) */
        int func = trial & 7;
        float reference = RND();

        /* Taps: base = floor(uv*size - 0.5), fraction = position - base. */
        float pos_x = u * (float)w - 0.5f, pos_y = v * (float)h - 0.5f;
        float bx = floorf(pos_x), by = floorf(pos_y);
        float fx = pos_x - bx, fy = pos_y - by;
        float c_tap[4];
        for (int tap = 0; tap < 4; tap++) {
            int ox = tap & 1, oy = (tap >> 1) & 1;
            c_tap[tap] = cmp_func(func, reference, tap_depth(t_buf, w, h, bx, by, ox, oy));
        }
        float ref = lerp_result(c_tap[0], c_tap[1], c_tap[2], c_tap[3], fx, fy);

        /* Gather: one fetch, components mapped .w=c0, .z=c1, .x=c2, .y=c3, as emitted. */
        gather4 g = gather_model(t_buf, w, h, (bx + 1.0f) / (float)w, (by + 1.0f) / (float)h);
        float c_g0 = cmp_func(func, reference, g.w);
        float c_g1 = cmp_func(func, reference, g.z);
        float c_g2 = cmp_func(func, reference, g.x);
        float c_g3 = cmp_func(func, reference, g.y);
        float got = lerp_result(c_g0, c_g1, c_g2, c_g3, fx, fy);

        if (fabsf(got - ref) > 1e-6f) { worst_fail++; if (worst_fail < 4)
            printf("    trial %d: taps %.6f gather %.6f (w=%d h=%d u=%.4f v=%.4f func=%d)\n",
                   trial, ref, got, w, h, u, v, func); }
    }
    #undef RND
    return worst_fail == 0;
}

int main(void)
{
    char hlsl[8192];
    rsx_fp_shadow_desc lin = { 1, 3, 1, 0 };   /* enabled, func = LEQUAL, linear, normalized */
    rsx_fp_shadow_desc pt  = { 1, 3, 0, 0 };

    printf("== Linear shadow PCF: GatherRed by default, four taps under DES_SHADOW_GATHER=0 ==\n");

    /* 1. Default gate. */
    unsetenv("DES_SHADOW_GATHER");
    check("default_decompiles", decompile_shadow(&lin, hlsl, sizeof hlsl) > 0);
    check("gather_emitted", strstr(hlsl, "float4 g = rsx_tex[0].GatherRed(rsx_samp[0], (base + 1.0) / size);") != NULL);
    check("gather_components",
          strstr(hlsl, "c0 = _rsx_shadow_cmp0(reference, g.w);") != NULL &&
          strstr(hlsl, "c1 = _rsx_shadow_cmp0(reference, g.z);") != NULL &&
          strstr(hlsl, "c2 = _rsx_shadow_cmp0(reference, g.x);") != NULL &&
          strstr(hlsl, "c3 = _rsx_shadow_cmp0(reference, g.y);") != NULL);
    check("gather_lerp_unchanged",
          strstr(hlsl, "lerp(lerp(c0, c1, fraction.x), lerp(c2, c3, fraction.x), fraction.y)") != NULL);
    check("gather_no_sample_level", strstr(hlsl, "SampleLevel") == NULL);

    /* 2. Fallback gate. */
    setenv("DES_SHADOW_GATHER", "0", 1);
    check("fallback_decompiles", decompile_shadow(&lin, hlsl, sizeof hlsl) > 0);
    check("fallback_no_gather", strstr(hlsl, "GatherRed") == NULL);
    check("fallback_four_taps", count_sub(hlsl, "SampleLevel(rsx_samp[0], (base + float2(") == 4);
    check("fallback_tap_offsets",
          strstr(hlsl, "(base + float2(0.5, 0.5)) / size") != NULL &&
          strstr(hlsl, "(base + float2(1.5, 0.5)) / size") != NULL &&
          strstr(hlsl, "(base + float2(0.5, 1.5)) / size") != NULL &&
          strstr(hlsl, "(base + float2(1.5, 1.5)) / size") != NULL);
    check("fallback_lerp_unchanged",
          strstr(hlsl, "lerp(lerp(c0, c1, fraction.x), lerp(c2, c3, fraction.x), fraction.y)") != NULL);

    /* 3. Point shadow is untouched by the gate. */
    unsetenv("DES_SHADOW_GATHER");
    check("point_default_no_gather", decompile_shadow(&pt, hlsl, sizeof hlsl) > 0 &&
          strstr(hlsl, "GatherRed") == NULL &&
          strstr(hlsl, "SampleLevel(rsx_samp[0], uv, 0.0)") != NULL);
    setenv("DES_SHADOW_GATHER", "0", 1);
    check("point_fallback_no_gather", decompile_shadow(&pt, hlsl, sizeof hlsl) > 0 &&
          strstr(hlsl, "GatherRed") == NULL &&
          strstr(hlsl, "SampleLevel(rsx_samp[0], uv, 0.0)") != NULL);
    unsetenv("DES_SHADOW_GATHER");

    /* 4. Texel mapping and weights. */
    printf("== GatherRed texel order and weights match the four-tap formula ==\n");
    check("gather_matches_taps_20k", equivalence_ok());

    printf("shadow_gather: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
