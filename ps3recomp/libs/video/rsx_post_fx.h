/*
 * ps3recomp - picture options in the present, shared by the D3D12 (rsx_live_draw.c) and Vulkan
 * (rsx_vulkan_backend.c) backends. The Metal backend has the same options (rsx_metal_backend.m,
 * eng_blit_to_display / kEngHelperMSL); this is a port of them, so one settings file gives the same
 * picture on all three:
 *
 *   PS3_AA=fxaa             FXAA 3.11 (quality preset 29) on the display buffer, at its own size
 *   PS3_AA=smaa             SMAA 1x (high preset, luma edges) instead: three passes, sharper than FXAA
 *                           (third_party/smaa/smaa_hlsl.h; a backend that cannot set it up falls back to FXAA)
 *   PS3_SHARPEN=0..1        contrast-adaptive sharpening (AMD FidelityFX CAS, non-scaling); 0 = off
 *   PS3_VIBRANCE=-1..1      saturation raised most on dull colours; 0 = off
 *   PS3_CONTRAST=0.5..1.5   contrast around mid-grey; 1 = off
 *   PS3_LUT=<file.png>      a colour LUT in ReShade's strip layout (N tiles of N x N, e.g. 1024x32)
 *   PS3_LUT_PRESET=warm|cool|film|vivid   a built-in 32^3 LUT instead of the file
 *   PS3_LUT_STRENGTH=0..1   how much of the LUT is mixed in (1)
 *   PS3_VIGNETTE=0..1       darker corners; 0 = off
 *   PS3_GRAIN=0..1          film grain; 0 = off
 *   PS3_DISPLAY_GAMMA=g     the video out's gamma, out = in^g (cellAvconfExt_display_gamma)
 *
 * Order, as on Metal: FXAA (or SMAA) into a texture of the display buffer's size, then one full-screen pass:
 * sharpen (taps one source texel apart), vibrance, contrast, LUT, vignette, grain, gamma. Both passes
 * run at the display buffer's own size, before the backend's usual copy / scale into the window, so
 * the overlays drawn after that (the boss rush timer) are never filtered. All options off (and a gamma
 * of 1) = no pass at all: the present is exactly what it was.
 *
 * Out-of-range numbers are clamped; a non-number means the default, with one log line; an unknown
 * name for PS3_AA or PS3_LUT_PRESET logs one line and means off.
 */
#ifndef PS3RECOMP_RSX_POST_FX_H
#define PS3RECOMP_RSX_POST_FX_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifdef _WIN32
#define rsx_post_strcasecmp _stricmp
#else
#include <strings.h>
#define rsx_post_strcasecmp strcasecmp
#endif

typedef struct rsx_post_opts {
    int   fxaa;          /* PS3_AA=fxaa */
    int   smaa;          /* PS3_AA=smaa */
    float sharpen;       /* 0..1 */
    float vibrance;      /* -1..1 */
    float contrast;      /* 0.5..1.5, 1 = off */
    float vignette;      /* 0..1 */
    float grain;         /* 0..1 */
    float lut_strength;  /* 0..1 */
    int   lut_preset;    /* RSX_POST_LUT_* */
    const char* lut_path;/* PS3_LUT, when no preset */
} rsx_post_opts;

enum { RSX_POST_LUT_NONE, RSX_POST_LUT_WARM, RSX_POST_LUT_COOL, RSX_POST_LUT_FILM, RSX_POST_LUT_VIVID,
       RSX_POST_LUT_N };
static const char* const k_rsx_post_lut_name[RSX_POST_LUT_N] = { "off", "warm", "cool", "film", "vivid" };

/* A value from the environment: def when unset or not a number (one log line), else clamped. */
static inline float rsx_post_value(const char* tag, const char* name, float def, float lo, float hi)
{
    const char* e = getenv(name);
    if (!e || !*e) return def;
    char* end = NULL;
    const double v = strtod(e, &end);
    if (end == e || !(v == v)) {
        fprintf(stderr, "[%s] %s=%s: not a number; %.2f\n", tag, name, e, (double)def);
        return def;
    }
    return v < lo ? lo : v > hi ? hi : (float)v;
}

/* All options, read from the environment. tag prefixes the log lines ("live-draw", "RSX vulkan"). */
static inline void rsx_post_read(rsx_post_opts* o, const char* tag)
{
    memset(o, 0, sizeof *o);
    { const char* e = getenv("PS3_AA");
      o->fxaa = e && !rsx_post_strcasecmp(e, "fxaa");
      o->smaa = e && !rsx_post_strcasecmp(e, "smaa");
      if (e && *e && !o->fxaa && !o->smaa && rsx_post_strcasecmp(e, "off") && strcmp(e, "0"))
          fprintf(stderr, "[%s] PS3_AA=%s unknown (fxaa, smaa); off\n", tag, e); }
    o->sharpen      = rsx_post_value(tag, "PS3_SHARPEN", 0.0f, 0.0f, 1.0f);
    o->vibrance     = rsx_post_value(tag, "PS3_VIBRANCE", 0.0f, -1.0f, 1.0f);
    o->contrast     = rsx_post_value(tag, "PS3_CONTRAST", 1.0f, 0.5f, 1.5f);
    o->vignette     = rsx_post_value(tag, "PS3_VIGNETTE", 0.0f, 0.0f, 1.0f);
    o->grain        = rsx_post_value(tag, "PS3_GRAIN", 0.0f, 0.0f, 1.0f);
    o->lut_strength = rsx_post_value(tag, "PS3_LUT_STRENGTH", 1.0f, 0.0f, 1.0f);
    { const char* e = getenv("PS3_LUT_PRESET");
      for (int k = 1; e && k < RSX_POST_LUT_N; k++) if (!rsx_post_strcasecmp(e, k_rsx_post_lut_name[k])) o->lut_preset = k;
      if (e && *e && !o->lut_preset && rsx_post_strcasecmp(e, "off") && strcmp(e, "0"))
          fprintf(stderr, "[%s] PS3_LUT_PRESET=%s unknown (warm, cool, film, vivid); off\n", tag, e); }
    if (!o->lut_preset) { const char* e = getenv("PS3_LUT"); o->lut_path = (e && *e) ? e : NULL; }
}

/* The present pass is needed (any filter but FXAA, or a gamma other than 1). */
static inline int rsx_post_filters_on(const rsx_post_opts* o, int have_lut, float gamma)
{
    return o->sharpen > 0.0f || o->vibrance != 0.0f || o->contrast != 1.0f || o->vignette > 0.0f ||
           o->grain > 0.0f || (have_lut && o->lut_strength > 0.0f) || gamma != 1.0f;
}

/* ---- the built-in LUT presets (PS3_LUT_PRESET), as on Metal (eng_lut_grade) ----------------------
 * Each is a small grade written as a formula, baked into a 32^3 LUT in ReShade's strip layout, so the
 * present samples it exactly like a player's file. Display-referred RGB in and out, 0..1. */
static inline float rsx_post_sat(float x) { return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }
static inline float rsx_post_smooth(float x) { x = rsx_post_sat(x); return x * x * (3.0f - 2.0f * x); }
static inline void rsx_post_lut_grade(int preset, const float in[3], float out[3])
{
    float r = in[0], g = in[1], b = in[2];
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    switch (preset) {
    case RSX_POST_LUT_WARM:     /* low sun: red up, blue down, a little more colour */
        r = r * 1.06f + 0.012f * (1.0f - r);
        g = g * 1.01f;
        b = b * 0.88f;
        { const float m = 0.2126f * r + 0.7152f * g + 0.0722f * b;
          r = m + (r - m) * 1.06f; g = m + (g - m) * 1.06f; b = m + (b - m) * 1.06f; }
        break;
    case RSX_POST_LUT_COOL:     /* overcast: blue up, a teal lift in the shadows */
        { const float sh = (1.0f - l) * (1.0f - l);
          r = r * 0.93f;
          g = g * 0.99f + 0.010f * sh;
          b = b * 1.07f + 0.022f * sh; }
        break;
    case RSX_POST_LUT_FILM: {   /* print film: soft S-curve, lifted blacks, rolled-off whites, a little
                                 * less colour, cool shadows and warm highlights */
        const float m = l;
        r = m + (r - m) * 0.86f; g = m + (g - m) * 0.86f; b = m + (b - m) * 0.86f;
        float c[3] = { r, g, b };
        for (int k = 0; k < 3; k++) {
            const float x = rsx_post_sat(c[k]);
            const float sc = x + (rsx_post_smooth(x) - x) * 0.55f;
            c[k] = 0.035f + sc * (0.955f - 0.035f);
        }
        const float hi = rsx_post_smooth((m - 0.45f) / 0.55f), lo = 1.0f - rsx_post_smooth(m / 0.45f);
        r = c[0] + 0.030f * hi - 0.010f * lo;
        g = c[1] + 0.008f * hi + 0.004f * lo;
        b = c[2] - 0.022f * hi + 0.026f * lo;
        break; }
    case RSX_POST_LUT_VIVID: {  /* more colour, a gentle S-curve */
        r = l + (r - l) * 1.32f; g = l + (g - l) * 1.32f; b = l + (b - l) * 1.32f;
        float c[3] = { r, g, b };
        for (int k = 0; k < 3; k++) {
            const float x = rsx_post_sat(c[k]);
            c[k] = x + (rsx_post_smooth(x) - x) * 0.30f;
        }
        r = c[0]; g = c[1]; b = c[2];
        break; }
    default: break;
    }
    out[0] = rsx_post_sat(r); out[1] = rsx_post_sat(g); out[2] = rsx_post_sat(b);
}

/* The LUT the options ask for, as RGBA8 rows of n*n x n pixels (malloc'd; free() it), or NULL (no LUT,
 * logged when a file was named and cannot be used). The file is read with stb_image (libs/codec), as
 * RGBA8 with no colour conversion. */
extern unsigned char* stbi_load(const char* filename, int* x, int* y, int* comp, int req_comp);
extern void stbi_image_free(void* retval_from_stbi_load);
static inline uint8_t* rsx_post_lut_pixels(const rsx_post_opts* o, const char* tag, int* n_out)
{
    *n_out = 0;
    if (o->lut_preset > 0 && o->lut_preset < RSX_POST_LUT_N) {
        enum { N = 32 };
        uint8_t* px = (uint8_t*)malloc((size_t)N * N * N * 4);
        if (!px) return NULL;
        for (int bi = 0; bi < N; bi++)
            for (int gi = 0; gi < N; gi++)
                for (int ri = 0; ri < N; ri++) {
                    const float in[3] = { ri / (float)(N - 1), gi / (float)(N - 1), bi / (float)(N - 1) };
                    float c[3];
                    rsx_post_lut_grade(o->lut_preset, in, c);
                    uint8_t* q = px + ((size_t)gi * N * N + (size_t)bi * N + ri) * 4;
                    q[0] = (uint8_t)(c[0] * 255.0f + 0.5f);
                    q[1] = (uint8_t)(c[1] * 255.0f + 0.5f);
                    q[2] = (uint8_t)(c[2] * 255.0f + 0.5f);
                    q[3] = 255;
                }
        fprintf(stderr, "[%s] colour LUT preset %s, strength %.2f\n", tag, k_rsx_post_lut_name[o->lut_preset],
                (double)o->lut_strength);
        *n_out = N;
        return px;
    }
    if (!o->lut_path) return NULL;
    int w = 0, h = 0, comp = 0;
    unsigned char* img = stbi_load(o->lut_path, &w, &h, &comp, 4);
    if (!img) { fprintf(stderr, "[%s] PS3_LUT=%s: cannot read the image; no LUT\n", tag, o->lut_path); return NULL; }
    if (h < 2 || h > 256 || w != h * h) {
        fprintf(stderr, "[%s] PS3_LUT=%s is %dx%d: a LUT is N*N wide and N high (ReShade's 1024x32); no LUT\n",
                tag, o->lut_path, w, h);
        stbi_image_free(img);
        return NULL;
    }
    uint8_t* px = (uint8_t*)malloc((size_t)w * h * 4);
    if (px) memcpy(px, img, (size_t)w * h * 4);
    stbi_image_free(img);
    if (px) {
        fprintf(stderr, "[%s] colour LUT %s (%d^3), strength %.2f\n", tag, o->lut_path, h, (double)o->lut_strength);
        *n_out = h;
    }
    return px;
}

/* The present pass's constants: 12 floats, as root constants (D3D12) or push constants (Vulkan).
 *   a = (gamma, sharpen, 1/src width, 1/src height)   -- FXAA reads a.zw as its rcp
 *   b = (vibrance, contrast, vignette, grain)
 *   c = (grain time 0..1023, LUT size, LUT amount, 0) */
typedef struct rsx_post_consts { float a[4], b[4], c[4]; } rsx_post_consts;

/* The shaders, HLSL for D3DCompile (vs_5_0 / ps_5_0) and for glslang (rsx_hlsl_to_spirv). Vulkan builds
 * prepend "#define RSX_POST_VK 1" and append one of the k_rsx_post_main_* wrappers (glslang's entry is
 * main); D3D12 compiles the entry points by name. Bindings: t0 the source, t1 the LUT, s0 point, s1 linear,
 * all clamped. rsx_hlsl_to_spirv flips the vertex position's y for Vulkan, so uv (0,0) is the top-left
 * texel on both. */
static const char k_rsx_post_hlsl[] =
"#ifdef RSX_POST_VK\n"   /* glslang takes the attribute on a cbuffer (not on a plain global struct) */
"[[vk::push_constant]] cbuffer PostC { float4 PA; float4 PB; float4 PC; };\n"
"#else\n"
"cbuffer PostC : register(b0) { float4 PA; float4 PB; float4 PC; };\n"
"#endif\n"
"Texture2D<float4> src : register(t0);\n"
"Texture2D<float4> lut : register(t1);\n"
"SamplerState sp : register(s0);\n"
"SamplerState sl : register(s1);\n"
"struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"V post_vs(uint id) {\n"
"    float2 q = float2((id << 1) & 2, id & 2);\n"
"    V o; o.pos = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = q; return o;\n"
"}\n"
"float4 S(float2 uv) { return src.SampleLevel(sp, uv, 0); }\n"
/* Sharpening (CAS, non-scaling), vibrance, contrast, LUT, vignette, grain, gamma: as kEngHelperMSL's
 * eng_present_post_fs, line for line. */
"float4 post_ps(V i) {\n"
"    float4 c = S(i.uv);\n"
"    if (PA.y > 0.0) {\n"
"        float2 d = PA.zw;\n"
"        float3 a  = saturate(S(i.uv + float2(-d.x, -d.y)).rgb);\n"
"        float3 b  = saturate(S(i.uv + float2( 0.0, -d.y)).rgb);\n"
"        float3 cc = saturate(S(i.uv + float2( d.x, -d.y)).rgb);\n"
"        float3 l  = saturate(S(i.uv + float2(-d.x,  0.0)).rgb);\n"
"        float3 e  = saturate(c.rgb);\n"
"        float3 r  = saturate(S(i.uv + float2( d.x,  0.0)).rgb);\n"
"        float3 g  = saturate(S(i.uv + float2(-d.x,  d.y)).rgb);\n"
"        float3 h  = saturate(S(i.uv + float2( 0.0,  d.y)).rgb);\n"
"        float3 k  = saturate(S(i.uv + float2( d.x,  d.y)).rgb);\n"
"        float3 mn = min(min(min(l, e), min(r, b)), h);\n"
"        mn += min(mn, min(min(a, cc), min(g, k)));\n"
"        float3 mx = max(max(max(l, e), max(r, b)), h);\n"
"        mx += max(mx, max(max(a, cc), max(g, k)));\n"
"        float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-5)));\n"
"        float3 w = amp * (-1.0 / lerp(8.0, 5.0, saturate(PA.y)));\n"
"        c.rgb = saturate((b * w + l * w + r * w + h * w + e) / (1.0 + 4.0 * w));\n"
"    }\n"
"    if (PB.x != 0.0) {\n"
"        float y = dot(c.rgb, float3(0.299, 0.587, 0.114));\n"
"        float sat = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));\n"
"        c.rgb = saturate(lerp(float3(y, y, y), c.rgb, 1.0 + PB.x * (1.0 - sat)));\n"
"    }\n"
"    if (PB.y != 1.0) c.rgb = saturate((c.rgb - 0.5) * PB.y + 0.5);\n"
"    if (PC.z > 0.0) {\n"
"        float sz = PC.y;\n"
"        float3 q = saturate(c.rgb) * (sz - 1.0);\n"
"        float b0 = floor(q.b), b1 = min(b0 + 1.0, sz - 1.0);\n"
"        float2 u0 = float2((b0 * sz + q.r + 0.5) / (sz * sz), (q.g + 0.5) / sz);\n"
"        float2 u1 = float2((b1 * sz + q.r + 0.5) / (sz * sz), (q.g + 0.5) / sz);\n"
"        float3 lc = lerp(lut.SampleLevel(sl, u0, 0).rgb, lut.SampleLevel(sl, u1, 0).rgb, q.b - b0);\n"
"        c.rgb = lerp(c.rgb, lc, PC.z);\n"
"    }\n"
"    if (PB.z > 0.0) {\n"
"        float v = smoothstep(0.95, 0.35, length(i.uv - 0.5) * 1.35);\n"
"        c.rgb *= lerp(1.0, v, PB.z);\n"
"    }\n"
"    if (PB.w > 0.0) {\n"
"        float n = frac(sin(dot(floor(i.pos.xy) + PC.x * float2(37.0, 17.0), float2(12.9898, 78.233))) * 43758.5453);\n"
"        c.rgb = saturate(c.rgb + (n - 0.5) * 0.12 * PB.w);\n"
"    }\n"
"    if (PA.x != 1.0) c.rgb = pow(max(c.rgb, 0.0), float3(PA.x, PA.x, PA.x));\n"
"    return c;\n"
"}\n"
/* FXAA 3.11, quality preset 29 (Timothy Lottes, public domain), luma from RGB (the display buffer's
 * alpha is not luma, and it is kept): as kEngHelperMSL's eng_fxaa_fs. Linear sampler; rcp = PA.zw. */
"float fx_l(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
"float4 T(float2 p) { return src.SampleLevel(sl, p, 0); }\n"
"#define TO(p, o) src.SampleLevel(sl, p, 0, o)\n"   /* a macro: the offsets stay literal constants */
"float fx_p(int k) {\n"
"    return k < 1 ? 1.0 : k < 2 ? 1.5 : k < 10 ? 2.0 : k < 11 ? 4.0 : 8.0;\n"
"}\n"
"float4 fxaa_ps(V i) {\n"
"    const float subpix = 0.75, thr = 0.166, thr_min = 0.0833;\n"
"    float2 rcp = PA.zw;\n"
"    float2 posM = i.uv;\n"
"    float4 rgbyM = T(posM);\n"
"    float lumaM = fx_l(rgbyM.rgb);\n"
"    float lumaS = fx_l(TO(posM, int2( 0,  1)).rgb);\n"
"    float lumaE = fx_l(TO(posM, int2( 1,  0)).rgb);\n"
"    float lumaN = fx_l(TO(posM, int2( 0, -1)).rgb);\n"
"    float lumaW = fx_l(TO(posM, int2(-1,  0)).rgb);\n"
"    float rangeMax = max(max(lumaN, lumaW), max(lumaE, max(lumaS, lumaM)));\n"
"    float rangeMin = min(min(lumaN, lumaW), min(lumaE, min(lumaS, lumaM)));\n"
"    float range = rangeMax - rangeMin;\n"
"    if (range < max(thr_min, rangeMax * thr)) return rgbyM;\n"
"    float lumaNW = fx_l(TO(posM, int2(-1, -1)).rgb);\n"
"    float lumaSE = fx_l(TO(posM, int2( 1,  1)).rgb);\n"
"    float lumaNE = fx_l(TO(posM, int2( 1, -1)).rgb);\n"
"    float lumaSW = fx_l(TO(posM, int2(-1,  1)).rgb);\n"
"    float lumaNS = lumaN + lumaS, lumaWE = lumaW + lumaE;\n"
"    float subpixRcpRange = 1.0 / range;\n"
"    float subpixNSWE = lumaNS + lumaWE;\n"
"    float edgeHorz1 = -2.0 * lumaM + lumaNS, edgeVert1 = -2.0 * lumaM + lumaWE;\n"
"    float lumaNESE = lumaNE + lumaSE, lumaNWNE = lumaNW + lumaNE;\n"
"    float edgeHorz2 = -2.0 * lumaE + lumaNESE, edgeVert2 = -2.0 * lumaN + lumaNWNE;\n"
"    float lumaNWSW = lumaNW + lumaSW, lumaSWSE = lumaSW + lumaSE;\n"
"    float edgeHorz4 = abs(edgeHorz1) * 2.0 + abs(edgeHorz2);\n"
"    float edgeVert4 = abs(edgeVert1) * 2.0 + abs(edgeVert2);\n"
"    float edgeHorz3 = -2.0 * lumaW + lumaNWSW, edgeVert3 = -2.0 * lumaS + lumaSWSE;\n"
"    float edgeHorz = abs(edgeHorz3) + edgeHorz4, edgeVert = abs(edgeVert3) + edgeVert4;\n"
"    float subpixNWSWNESE = lumaNWSW + lumaNESE;\n"
"    float lengthSign = rcp.x;\n"
"    bool horzSpan = edgeHorz >= edgeVert;\n"
"    float subpixA = subpixNSWE * 2.0 + subpixNWSWNESE;\n"
"    if (!horzSpan) { lumaN = lumaW; lumaS = lumaE; }\n"
"    if (horzSpan) lengthSign = rcp.y;\n"
"    float subpixB = subpixA * (1.0 / 12.0) - lumaM;\n"
"    float gradientN = lumaN - lumaM, gradientS = lumaS - lumaM;\n"
"    float lumaNN = lumaN + lumaM, lumaSS = lumaS + lumaM;\n"
"    bool pairN = abs(gradientN) >= abs(gradientS);\n"
"    float gradient = max(abs(gradientN), abs(gradientS));\n"
"    if (pairN) lengthSign = -lengthSign;\n"
"    float subpixC = saturate(abs(subpixB) * subpixRcpRange);\n"
"    float2 posB = posM;\n"
"    float2 offNP = float2(horzSpan ? rcp.x : 0.0, horzSpan ? 0.0 : rcp.y);\n"
"    if (!horzSpan) posB.x += lengthSign * 0.5; else posB.y += lengthSign * 0.5;\n"
"    float2 posN = posB - offNP * fx_p(0), posP = posB + offNP * fx_p(0);\n"
"    float subpixD = -2.0 * subpixC + 3.0;\n"
"    float lumaEndN = fx_l(T(posN).rgb);\n"
"    float subpixE = subpixC * subpixC;\n"
"    float lumaEndP = fx_l(T(posP).rgb);\n"
"    if (!pairN) lumaNN = lumaSS;\n"
"    float gradientScaled = gradient * (1.0 / 4.0);\n"
"    float lumaMM = lumaM - lumaNN * 0.5;\n"
"    float subpixF = subpixD * subpixE;\n"
"    bool lumaMLTZero = lumaMM < 0.0;\n"
"    lumaEndN -= lumaNN * 0.5; lumaEndP -= lumaNN * 0.5;\n"
"    bool doneN = abs(lumaEndN) >= gradientScaled, doneP = abs(lumaEndP) >= gradientScaled;\n"
"    if (!doneN) posN -= offNP * fx_p(1);\n"
"    if (!doneP) posP += offNP * fx_p(1);\n"
"    [loop] for (int k = 2; k < 12 && (!doneN || !doneP); k++) {\n"
"        if (!doneN) lumaEndN = fx_l(T(posN).rgb) - lumaNN * 0.5;\n"
"        if (!doneP) lumaEndP = fx_l(T(posP).rgb) - lumaNN * 0.5;\n"
"        doneN = abs(lumaEndN) >= gradientScaled; doneP = abs(lumaEndP) >= gradientScaled;\n"
"        if (!doneN) posN -= offNP * fx_p(k);\n"
"        if (!doneP) posP += offNP * fx_p(k);\n"
"    }\n"
"    float dstN = horzSpan ? posM.x - posN.x : posM.y - posN.y;\n"
"    float dstP = horzSpan ? posP.x - posM.x : posP.y - posM.y;\n"
"    bool goodSpanN = (lumaEndN < 0.0) != lumaMLTZero;\n"
"    bool goodSpanP = (lumaEndP < 0.0) != lumaMLTZero;\n"
"    float spanLengthRcp = 1.0 / (dstP + dstN);\n"
"    bool directionN = dstN < dstP;\n"
"    float dst = min(dstN, dstP);\n"
"    bool goodSpan = directionN ? goodSpanN : goodSpanP;\n"
"    float subpixG = subpixF * subpixF;\n"
"    float pixelOffset = dst * (-spanLengthRcp) + 0.5;\n"
"    float subpixH = subpixG * subpix;\n"
"    float pixelOffsetSubpix = max(goodSpan ? pixelOffset : 0.0, subpixH);\n"
"    if (!horzSpan) posM.x += pixelOffsetSubpix * lengthSign;\n"
"    else           posM.y += pixelOffsetSubpix * lengthSign;\n"
"    return float4(T(posM).rgb, rgbyM.a);\n"
"}\n"
"#ifndef RSX_POST_VK\n"
"V vs(uint id : SV_VertexID) { return post_vs(id); }\n"
"float4 ps_post(V i) : SV_Target { return post_ps(i); }\n"
"float4 ps_fxaa(V i) : SV_Target { return fxaa_ps(i); }\n"
"#endif\n";

/* Vulkan: glslang compiles the entry point main; one of these goes after k_rsx_post_hlsl. */
static const char k_rsx_post_main_vs[]   = "V main(uint id : SV_VertexID) { return post_vs(id); }\n";
static const char k_rsx_post_main_post[] = "float4 main(V i) : SV_Target { return post_ps(i); }\n";
static const char k_rsx_post_main_fxaa[] = "float4 main(V i) : SV_Target { return fxaa_ps(i); }\n";
/* ...and after kSmaaHLSL (third_party/smaa/smaa_hlsl.h), for its three passes. */
static const char* const k_rsx_smaa_main[6] = {
    "V1 main(uint id : SV_VertexID) { return smaa_edge_vs(id); }\n",
    "float4 main(V1 i) : SV_Target { return smaa_edge_ps(i); }\n",
    "V2 main(uint id : SV_VertexID) { return smaa_weight_vs(id); }\n",
    "float4 main(V2 i) : SV_Target { return smaa_weight_ps(i); }\n",
    "V3 main(uint id : SV_VertexID) { return smaa_blend_vs(id); }\n",
    "float4 main(V3 i) : SV_Target { return smaa_blend_ps(i); }\n",
};
static const char* const k_rsx_smaa_entry[6] = { "smaa_edge_vs", "smaa_edge_ps", "smaa_weight_vs", "smaa_weight_ps",
                                                 "smaa_blend_vs", "smaa_blend_ps" };

#endif /* PS3RECOMP_RSX_POST_FX_H */
