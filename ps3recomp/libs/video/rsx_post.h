/* Post-process suite for the D3D12 backend (Round 28): DES_AA, DES_SHARPEN, DES_GAMMA, DES_COLOR.
 *
 * One fullscreen pass (or two) on the composed guest frame, after the frame is presented to the
 * backbuffer and before the HUD and Mod Menu, in this order:  FXAA -> CAS sharpening -> colour -> gamma.
 *
 *   DES_AA      off | fxaa                      default off
 *   DES_SHARPEN off | low (0.25) | med (0.50) | high (0.80)   AMD FidelityFX-style CAS, 5 taps
 *   DES_GAMMA   0.50..2.00 (strings 0.80..1.40 in the UI)     default 1.00, pow(rgb, 1/gamma)
 *   DES_COLOR   off | subtle (+0.15 vibrance) | vivid (+0.30, highlight protection)
 *               | remake (+0.18 vibrance, gentle S-curve, cool shadows / warm highlights)
 *               | noir (monochrome S-curve, cool silver) | sepia (warm parchment)
 *               | dark (35% desaturation, moody shadows) | autumn (golden highlights, ochre mids)
 *   DES_FRACTURED 0 | 1 (or "on")  horizontal world mirror: the final pass flips x (rc.w); the HUD
 *               and Mod Menu are drawn after it and stay unmirrored. Zero cost when off.
 *
 * Zero overhead: rsx_post_active() == 0 for the defaults, and the backend then makes no texture,
 * PSO, root signature, heap, copy or draw. Pure C (no D3D12 types) so tests/ can check the parsers,
 * the plan, the composed shader text and the CPU reference maths on the host.
 *
 * Shaders need SM 5.0 (feature level 11_0): no pipeline library, no GetCompletedValue. Root
 * constants carry the parameters (rc.x sharpen strength, rc.y 1/gamma, rc.z colour mode, rc.w
 * reserved), so no constant buffer is allocated. */
#ifndef PS3RECOMP_RSX_POST_H
#define PS3RECOMP_RSX_POST_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- configuration ------------------------------------------------------------------------ */

typedef struct RsxPostCfg {
    int   aa;        /* 0 off, 1 FXAA */
    int   sharpen;   /* 0 off, 1 low, 2 med, 3 high */
    int   color;     /* 0 off, 1 subtle, 2 vivid, 3 remake, 4 noir, 5 sepia, 6 dark, 7 autumn */
    float gamma;     /* clamped to [0.50, 2.00]; 1.0 = identity */
    int   fractured; /* 0 off, 1 horizontal world mirror (DES_FRACTURED) */
} RsxPostCfg;

/* ASCII case-insensitive equality (the parsers accept "FXAA" as well as "fxaa"). */
static inline int rsx_post_ieq(const char* a, const char* b)
{
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        if (ca == 0) return 1;
    }
}

/* DES_AA -> 1 for "fxaa", 0 for anything else (off, unset, unknown). */
static inline int rsx_post_parse_aa(const char* v)
{
    if (!v) return 0;
    return rsx_post_ieq(v, "fxaa");
}

/* DES_SHARPEN -> level 0..3. Unset, empty and unknown values are off. */
static inline int rsx_post_parse_sharpen(const char* v)
{
    if (!v) return 0;
    if (rsx_post_ieq(v, "low")) return 1;
    if (rsx_post_ieq(v, "med") || rsx_post_ieq(v, "medium")) return 2;
    if (rsx_post_ieq(v, "high")) return 3;
    return 0;
}

/* DES_COLOR -> mode 0..7. Unset, empty and unknown values are off. */
static inline int rsx_post_parse_color(const char* v)
{
    if (!v) return 0;
    if (rsx_post_ieq(v, "subtle")) return 1;
    if (rsx_post_ieq(v, "vivid")) return 2;
    if (rsx_post_ieq(v, "remake")) return 3;
    if (rsx_post_ieq(v, "noir")) return 4;
    if (rsx_post_ieq(v, "sepia")) return 5;
    if (rsx_post_ieq(v, "dark")) return 6;
    if (rsx_post_ieq(v, "autumn")) return 7;
    return 0;
}

/* DES_FRACTURED -> 1 for "1" or "on" (case-insensitive), 0 for anything else (off, unset, unknown). */
static inline int rsx_post_parse_fractured(const char* v)
{
    if (!v) return 0;
    if (strcmp(v, "1") == 0) return 1;
    return rsx_post_ieq(v, "on");
}

/* DES_GAMMA -> gamma in [0.50, 2.00]. Empty, non-numeric, trailing junk and NaN give 1.00.
 * Out-of-range numbers (including infinity) clamp to the nearest end. */
static inline float rsx_post_parse_gamma(const char* v)
{
    if (!v) return 1.0f;
    while (*v == ' ' || *v == '\t') v++;
    if (!*v) return 1.0f;
    char* end = NULL;
    const double d = strtod(v, &end);
    if (end == v) return 1.0f;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return 1.0f;
    if (d != d) return 1.0f;                 /* NaN */
    if (d < 0.5) return 0.5f;
    if (d > 2.0) return 2.0f;
    return (float)d;
}

/* CAS strength for a sharpen level: 0, 0.25, 0.50, 0.80. */
static inline float rsx_post_sharpen_strength(int level)
{
    switch (level) {
    case 1: return 0.25f;
    case 2: return 0.50f;
    case 3: return 0.80f;
    default: return 0.0f;
    }
}

/* Build the config from the four DES_ values (NULL = unset). */
static inline void rsx_post_cfg_from_env(RsxPostCfg* c, const char* aa, const char* sharpen,
                                         const char* gamma, const char* color)
{
    c->aa      = rsx_post_parse_aa(aa);
    c->sharpen = rsx_post_parse_sharpen(sharpen);
    c->gamma   = rsx_post_parse_gamma(gamma);
    c->color   = rsx_post_parse_color(color);
    c->fractured = 0;
}

/* The same, with DES_FRACTURED as well. */
static inline void rsx_post_cfg_from_env_ex(RsxPostCfg* c, const char* aa, const char* sharpen,
                                            const char* gamma, const char* color, const char* fractured)
{
    rsx_post_cfg_from_env(c, aa, sharpen, gamma, color);
    c->fractured = rsx_post_parse_fractured(fractured);
}

/* Names for the launch log. */
static inline const char* rsx_post_aa_name(int aa)  { return aa ? "fxaa" : "off"; }
static inline const char* rsx_post_sharpen_name(int l)
{
    static const char* const n[4] = { "off", "low", "med", "high" };
    return n[(l >= 0 && l <= 3) ? l : 0];
}
static inline const char* rsx_post_color_name(int m)
{
    static const char* const n[8] = { "off", "subtle", "vivid", "remake", "noir", "sepia", "dark", "autumn" };
    return n[(m >= 0 && m <= 7) ? m : 0];
}

/* 0 when every stage is off: aa==off && sharpen==off && color==off && gamma == 1.0 (within 0.001)
 * && fractured==0. */
static inline int rsx_post_active(const RsxPostCfg* c)
{
    if (c->aa == 0 && c->sharpen == 0 && c->color == 0 && fabsf(c->gamma - 1.0f) < 0.001f && c->fractured == 0) return 0;
    return 1;
}

/* Root constants: rc[0] sharpen strength, rc[1] 1/gamma, rc[2] colour mode, rc[3] fractured flag (1 = mirror). */
static inline void rsx_post_consts(const RsxPostCfg* c, float rc[4])
{
    const float g = (c->gamma >= 0.5f && c->gamma <= 2.0f) ? c->gamma : 1.0f;
    rc[0] = rsx_post_sharpen_strength(c->sharpen);
    rc[1] = 1.0f / g;
    rc[2] = (float)c->color;
    rc[3] = c->fractured ? 1.0f : 0.0f;
}

/* ---- passes ------------------------------------------------------------------------------- */

/* Shader variant bits. FXAA and CAS together never happen in one shader (two passes instead). */
#define RSX_POST_V_FXAA  1u
#define RSX_POST_V_CAS   2u
#define RSX_POST_V_GRADE 4u

typedef struct RsxPostPlan {
    int      passes;   /* 0 none, 1 one pass to the backbuffer, 2 FXAA to mid then CAS to the backbuffer */
    unsigned v1;       /* variant of the first pass */
    unsigned v2;       /* variant of the second pass (two-pass only) */
} RsxPostPlan;

/* FXAA on, CAS off:       1 pass  FXAA + grade.
 * FXAA on, CAS on:        2 passes FXAA -> mid, then CAS + grade -> backbuffer (mid allocated).
 * CAS only, or colour/gamma only: 1 pass  CAS + grade, or grade only. */
static inline void rsx_post_plan(const RsxPostCfg* c, RsxPostPlan* p)
{
    p->passes = 0; p->v1 = 0; p->v2 = 0;
    if (!rsx_post_active(c)) return;
    const int fxaa = c->aa != 0, cas = c->sharpen > 0;
    if (fxaa && cas) {
        p->passes = 2;
        p->v1 = RSX_POST_V_FXAA;
        p->v2 = RSX_POST_V_CAS | RSX_POST_V_GRADE;
        return;
    }
    p->passes = 1;
    p->v1 = RSX_POST_V_GRADE | (fxaa ? RSX_POST_V_FXAA : 0u) | (cas ? RSX_POST_V_CAS : 0u);
}

/* ---- shader text ---------------------------------------------------------------------------- */

/* Fullscreen triangle from SV_VertexID (no vertex buffer). */
static const char RSX_POST_VS[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 p = float2((id << 1) & 2, id & 2);\n"
    "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";

/* Shared head: source at t0, linear clamp at s0, root constants at b0, luma and tap helpers. */
static const char RSX_POST_HEAD[] =
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState lin : register(s0);\n"
    "cbuffer PostRC : register(b0) { float4 rc; };\n"
    "float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float3 S(float2 p) { return src.SampleLevel(lin, p, 0).rgb; }\n";

/* FXAA 3.11-style quality pass, body only (the entry point is the composed main). */
static const char RSX_POST_FXAA_CORE[] =
    "float QStep(int i) {\n"
    "    if (i <= 4) return 1.0;\n"
    "    if (i == 5) return 1.5;\n"
    "    if (i <= 9) return 2.0;\n"
    "    if (i == 10) return 4.0;\n"
    "    return 8.0;\n"
    "}\n"
    "float4 FxaaTap(float4 pos) {\n"
    "    uint w, h;\n"
    "    src.GetDimensions(w, h);\n"
    "    float2 rcp = 1.0 / float2(w, h);\n"
    "    float2 uv = pos.xy * rcp;\n"
    "    float3 rgbM = S(uv);\n"
    "    float lumaM = Luma(rgbM);\n"
    "    float lumaN = Luma(S(uv + float2(0, -rcp.y)));\n"
    "    float lumaS = Luma(S(uv + float2(0, rcp.y)));\n"
    "    float lumaW = Luma(S(uv + float2(-rcp.x, 0)));\n"
    "    float lumaE = Luma(S(uv + float2(rcp.x, 0)));\n"
    "    float rangeMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));\n"
    "    float rangeMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));\n"
    "    float range = rangeMax - rangeMin;\n"
    "    if (range < max(0.0312, rangeMax * 0.125)) return float4(rgbM, 1);\n"
    "    float lumaNW = Luma(S(uv + float2(-rcp.x, -rcp.y)));\n"
    "    float lumaNE = Luma(S(uv + float2(rcp.x, -rcp.y)));\n"
    "    float lumaSW = Luma(S(uv + float2(-rcp.x, rcp.y)));\n"
    "    float lumaSE = Luma(S(uv + float2(rcp.x, rcp.y)));\n"
    "    float lumaDownUp = lumaS + lumaN;\n"
    "    float lumaLeftRight = lumaW + lumaE;\n"
    "    float lumaLeftCorners = lumaSW + lumaNW;\n"
    "    float lumaDownCorners = lumaSW + lumaSE;\n"
    "    float lumaRightCorners = lumaSE + lumaNE;\n"
    "    float lumaUpCorners = lumaNE + lumaNW;\n"
    "    float edgeHorz = abs(-2.0 * lumaW + lumaLeftCorners) + abs(-2.0 * lumaM + lumaDownUp) * 2.0\n"
    "                   + abs(-2.0 * lumaE + lumaRightCorners);\n"
    "    float edgeVert = abs(-2.0 * lumaN + lumaUpCorners) + abs(-2.0 * lumaM + lumaLeftRight) * 2.0\n"
    "                   + abs(-2.0 * lumaS + lumaDownCorners);\n"
    "    bool isHorz = edgeHorz >= edgeVert;\n"
    "    float stepLength = isHorz ? rcp.y : rcp.x;\n"
    "    float luma1 = isHorz ? lumaS : lumaW;\n"
    "    float luma2 = isHorz ? lumaN : lumaE;\n"
    "    float grad1 = luma1 - lumaM;\n"
    "    float grad2 = luma2 - lumaM;\n"
    "    bool is1Steepest = abs(grad1) >= abs(grad2);\n"
    "    float gradScaled = 0.25 * max(abs(grad1), abs(grad2));\n"
    "    float lumaLocalAvg;\n"
    "    if (is1Steepest) { stepLength = -stepLength; lumaLocalAvg = 0.5 * (luma1 + lumaM); }\n"
    "    else { lumaLocalAvg = 0.5 * (luma2 + lumaM); }\n"
    "    float2 cur = uv;\n"
    "    if (isHorz) cur.y += stepLength * 0.5; else cur.x += stepLength * 0.5;\n"
    "    float2 off = isHorz ? float2(rcp.x, 0) : float2(0, rcp.y);\n"
    "    float2 uv1 = cur - off;\n"
    "    float2 uv2 = cur + off;\n"
    "    float lumaEnd1 = Luma(S(uv1)) - lumaLocalAvg;\n"
    "    float lumaEnd2 = Luma(S(uv2)) - lumaLocalAvg;\n"
    "    bool reached1 = abs(lumaEnd1) >= gradScaled;\n"
    "    bool reached2 = abs(lumaEnd2) >= gradScaled;\n"
    "    bool reachedBoth = reached1 && reached2;\n"
    "    if (!reached1) uv1 -= off;\n"
    "    if (!reached2) uv2 += off;\n"
    "    if (!reachedBoth) {\n"
    "        [loop] for (int i = 2; i < 12; i++) {\n"
    "            if (!reached1) lumaEnd1 = Luma(S(uv1)) - lumaLocalAvg;\n"
    "            if (!reached2) lumaEnd2 = Luma(S(uv2)) - lumaLocalAvg;\n"
    "            reached1 = abs(lumaEnd1) >= gradScaled;\n"
    "            reached2 = abs(lumaEnd2) >= gradScaled;\n"
    "            reachedBoth = reached1 && reached2;\n"
    "            if (!reached1) uv1 -= off * QStep(i);\n"
    "            if (!reached2) uv2 += off * QStep(i);\n"
    "            if (reachedBoth) break;\n"
    "        }\n"
    "    }\n"
    "    float dist1 = isHorz ? (uv.x - uv1.x) : (uv.y - uv1.y);\n"
    "    float dist2 = isHorz ? (uv2.x - uv.x) : (uv2.y - uv.y);\n"
    "    bool isDir1 = dist1 < dist2;\n"
    "    float distFinal = min(dist1, dist2);\n"
    "    float edgeThickness = dist1 + dist2;\n"
    "    float pixelOff = -distFinal / edgeThickness + 0.5;\n"
    "    bool isLumaCenterSmaller = lumaM < lumaLocalAvg;\n"
    "    bool correctVar = ((isDir1 ? lumaEnd1 : lumaEnd2) < 0.0) != isLumaCenterSmaller;\n"
    "    pixelOff = correctVar ? pixelOff : 0.0;\n"
    "    float lumaAvg = (1.0 / 12.0) * (2.0 * (lumaDownUp + lumaLeftRight) + lumaLeftCorners + lumaRightCorners);\n"
    "    float subOff1 = saturate(abs(lumaAvg - lumaM) / range);\n"
    "    float subOff2 = (-2.0 * subOff1 + 3.0) * subOff1 * subOff1;\n"
    "    float subOffFinal = subOff2 * subOff2 * 0.75;\n"
    "    pixelOff = max(pixelOff, subOffFinal);\n"
    "    float2 fuv = uv;\n"
    "    if (isHorz) fuv.y += pixelOff * stepLength; else fuv.x += pixelOff * stepLength;\n"
    "    return float4(S(fuv), 1);\n"
    "}\n";

/* CAS (contrast-adaptive sharpening), 5-tap cross. The sharpen lobe is -strength*0.2 (at most
 * -0.16), so the normalising divisor 1 + 4*w stays above 0.36. The result is clamped to the
 * min/max of the five taps: no overshoot, so no halo or ringing. */
static const char RSX_POST_CAS_CORE[] =
    "float4 CasTap(float4 pos) {\n"
    "    uint w, h;\n"
    "    src.GetDimensions(w, h);\n"
    "    float2 r = 1.0 / float2(w, h);\n"
    "    float2 uv = pos.xy * r;\n"
    "    float3 c = S(uv);\n"
    "    if (rc.x <= 0.0) return float4(c, 1);\n"
    "    float3 n = S(uv + float2(0, -r.y));\n"
    "    float3 s = S(uv + float2(0, r.y));\n"
    "    float3 wv = S(uv + float2(-r.x, 0));\n"
    "    float3 e = S(uv + float2(r.x, 0));\n"
    "    float3 mn = min(min(min(n, s), min(wv, e)), c);\n"
    "    float3 mx = max(max(max(n, s), max(wv, e)), c);\n"
    "    float3 amp = sqrt(saturate(min(mn, 1.0 - mx) / max(mx, 1e-4)));\n"
    "    float wgt = -amp * (rc.x * 0.2);\n"
    "    float3 o = (c + wgt * (n + s + wv + e)) / (1.0 + 4.0 * wgt);\n"
    "    o = clamp(o, mn, mx);\n"
    "    return float4(o, 1);\n"
    "}\n";

/* Colour and gamma grade, applied last. mode 1 subtle, 2 vivid, 3 remake, 4 noir, 5 sepia, 6 dark,
 * 7 autumn (0 = identity). Each mode runs only its own branch: the ranges are exact, so modes 1..3 are
 * unchanged. Plain multiply-add only (no fma), SM 5.0 intrinsics only. */
static const char RSX_POST_GRADE_CORE[] =
    "float3 Grade(float3 c, float mode) {\n"
    "    if (mode > 0.5 && mode < 3.5) {\n"
    "        float vib = mode < 1.5 ? 0.15 : (mode < 2.5 ? 0.30 : 0.18);\n"
    "        float mx = max(c.r, max(c.g, c.b));\n"
    "        float mn = min(c.r, min(c.g, c.b));\n"
    "        float sat = mx - mn;\n"
    "        float Y = Luma(c);\n"
    "        float k = vib * (1.0 - sat);\n"
    "        k *= 1.0 - 0.5 * saturate((c.r - max(c.g, c.b)) * 2.0);\n"
    "        if (mode > 1.5 && mode < 2.5) k *= 1.0 - smoothstep(0.6, 1.0, Y);\n"
    "        c = saturate(Y + (c - Y) * (1.0 + k));\n"
    "    }\n"
    "    if (mode > 2.5 && mode < 3.5) {\n"
    "        float Y2 = Luma(c);\n"
    "        float3 sc = c * c * (3.0 - 2.0 * c);\n"
    "        c = lerp(c, sc, 0.20 * smoothstep(0.25, 0.75, Y2));\n"
    "        float sh = 1.0 - smoothstep(0.0, 0.5, Y2);\n"
    "        float hi = smoothstep(0.5, 1.0, Y2);\n"
    "        c += float3(-0.010, 0.0, 0.012) * sh + float3(0.012, 0.004, -0.010) * hi;\n"
    "        c = saturate(c);\n"
    "    }\n"
    "    if (mode > 3.5 && mode < 4.5) {\n"
    "        float Yn = Luma(c);\n"
    "        float sn = lerp(Yn, smoothstep(0.0, 1.0, Yn), 0.50);\n"
    "        c = saturate(sn * float3(0.975, 0.990, 1.035));\n"
    "    }\n"
    "    if (mode > 4.5 && mode < 5.5) {\n"
    "        float Ys = Luma(c);\n"
    "        float ss = lerp(Ys, smoothstep(0.0, 1.0, Ys), 0.25);\n"
    "        c = saturate(ss * float3(1.07, 0.95, 0.78));\n"
    "    }\n"
    "    if (mode > 5.5 && mode < 6.5) {\n"
    "        float Yd = Luma(c);\n"
    "        c = lerp(c, float3(Yd, Yd, Yd), 0.35);\n"
    "        float shd = 1.0 - smoothstep(0.0, 0.6, Yd);\n"
    "        float hid = smoothstep(0.6, 1.0, Yd);\n"
    "        c *= 1.0 - 0.20 * shd;\n"
    "        c = saturate(c + (c - 0.5) * 0.15 * hid);\n"
    "        c += float3(-0.012, 0.0, 0.018) * shd;\n"
    "        c = saturate(c);\n"
    "    }\n"
    "    if (mode > 6.5) {\n"
    "        float Ya = Luma(c);\n"
    "        float sha = 1.0 - smoothstep(0.0, 0.45, Ya);\n"
    "        float hia = smoothstep(0.55, 1.0, Ya);\n"
    "        float mida = 1.0 - abs(Ya * 2.0 - 1.0);\n"
    "        c = Ya + (c - Ya) * (1.0 + 0.15 * mida);\n"
    "        c += float3(0.045, 0.020, -0.040) * hia;\n"
    "        c += float3(0.030, 0.015, -0.010) * mida;\n"
    "        c += float3(-0.020, 0.010, 0.030) * sha;\n"
    "        c = saturate(c);\n"
    "    }\n"
    "    return c;\n"
    "}\n";

/* Compose the pixel shader for a variant: head + the cores it uses + main. Returns the length, or
 * 0 when the variant is invalid (FXAA with CAS) or the text does not fit in cap. */
static inline size_t rsx_post_compose_ps(char* out, size_t cap, unsigned v)
{
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    const int fxaa = (v & RSX_POST_V_FXAA) != 0, cas = (v & RSX_POST_V_CAS) != 0;
    const int grade = (v & RSX_POST_V_GRADE) != 0;
    if (fxaa && cas) return 0;
    const char* core = "";
    const char* pick = "";
    if (fxaa) core = RSX_POST_FXAA_CORE;
    if (cas) core = RSX_POST_CAS_CORE;
    if (fxaa) pick = "    float4 o = FxaaTap(pos);\n";
    else if (cas) pick = "    float4 o = CasTap(pos);\n";
    else pick = "    uint w, h;\n    src.GetDimensions(w, h);\n    float4 o = float4(S(pos.xy / float2(w, h)), 1);\n";
    /* Fractured Mode: only the grade pass (the last pass) mirrors x, once. Pass 1 of a two-pass plan has
     * no grade and never flips. Runs before any tap reads pos. */
    const char* flip = grade
        ? "    if (rc.w > 0.5) { uint fw, fh; src.GetDimensions(fw, fh); pos.x = float(fw) - pos.x; }\n"
        : "";
    const char* gr = grade
        ? "    if (rc.z > 0.5) o.rgb = Grade(o.rgb, rc.z);\n"
          "    if (rc.y != 1.0) o.rgb = pow(max(o.rgb, 0.0), rc.y);\n"
        : "";
    const int n = snprintf(out, cap, "%s%s%s%s%s%s%s%s",
        RSX_POST_HEAD, core,
        grade ? RSX_POST_GRADE_CORE : "",
        "float4 main(float4 pos : SV_Position) : SV_Target {\n", flip, pick, gr,
        "    return o;\n}\n");
    if (n <= 0 || (size_t)n >= cap) { out[0] = '\0'; return 0; }
    return (size_t)n;
}

/* Variant id of each pass of a plan. Returns the composed length, 0 if it does not fit. */
static inline size_t rsx_post_compose_plan_pass(char* out, size_t cap, const RsxPostPlan* p, int second)
{
    if (!p || p->passes == 0) return 0;
    return rsx_post_compose_ps(out, cap, second ? p->v2 : p->v1);
}

/* ---- CPU reference (mirrors the shader maths; the host tests check the properties) ---------- */

/* pow(max(x, 0), 1/gamma) as the shader does it; gamma is the clamped DES_GAMMA value. */
static inline float rsx_post_gamma_ref(float x, float gamma)
{
    const float g = (gamma >= 0.5f && gamma <= 2.0f) ? gamma : 1.0f;
    if (g == 1.0f) return x;
    return powf(x > 0.0f ? x : 0.0f, 1.0f / g);
}

static inline float rsx_post_luma_ref(const float c[3])
{
    return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
}

static inline float rsx_post_sat01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static inline float rsx_post_smoothstep_ref(float a, float b, float x)
{
    float t = rsx_post_sat01((x - a) / (b - a));
    return t * t * (3.0f - 2.0f * t);
}

/* CAS on one pixel: c is the centre, n/s/w/e the 4 neighbours. Writes out[3]. */
static inline void rsx_post_cas_ref(const float c[3], const float n[3], const float s[3],
                                    const float w[3], const float e[3], float strength, float out[3])
{
    for (int k = 0; k < 3; k++) {
        float mn = c[k], mx = c[k];
        const float nb[4] = { n[k], s[k], w[k], e[k] };
        for (int i = 0; i < 4; i++) { if (nb[i] < mn) mn = nb[i]; if (nb[i] > mx) mx = nb[i]; }
        if (strength <= 0.0f) { out[k] = c[k]; continue; }
        const float mxs = mx > 1e-4f ? mx : 1e-4f;
        const float a1 = (1.0f - mx) < mn ? (1.0f - mx) : mn;
        const float amp = sqrtf(rsx_post_sat01(a1 / mxs));
        const float wgt = -amp * (strength * 0.2f);
        float o = (c[k] + wgt * (n[k] + s[k] + w[k] + e[k])) / (1.0f + 4.0f * wgt);
        if (o < mn) o = mn;
        if (o > mx) o = mx;
        out[k] = o;
    }
}

/* Colour grade on one pixel, mirroring Grade() in the shader. rgb is updated in place. */
static inline void rsx_post_grade_ref(float rgb[3], int mode)
{
    if (mode <= 0 || mode > 7) return;
    if (mode <= 3) {
        const float vib = mode == 1 ? 0.15f : (mode == 2 ? 0.30f : 0.18f);
        float mx = rgb[0], mn = rgb[0];
        for (int k = 1; k < 3; k++) { if (rgb[k] > mx) mx = rgb[k]; if (rgb[k] < mn) mn = rgb[k]; }
        const float sat = mx - mn;
        const float Y = rsx_post_luma_ref(rgb);
        const float gmax = rgb[1] > rgb[2] ? rgb[1] : rgb[2];
        float k = vib * (1.0f - sat);
        k *= 1.0f - 0.5f * rsx_post_sat01((rgb[0] - gmax) * 2.0f);
        if (mode == 2) k *= 1.0f - rsx_post_smoothstep_ref(0.6f, 1.0f, Y);
        for (int i = 0; i < 3; i++) rgb[i] = rsx_post_sat01(Y + (rgb[i] - Y) * (1.0f + k));
    }
    if (mode == 3) {
        const float Y2 = rsx_post_luma_ref(rgb);
        const float bl = 0.20f * rsx_post_smoothstep_ref(0.25f, 0.75f, Y2);
        const float sh = 1.0f - rsx_post_smoothstep_ref(0.0f, 0.5f, Y2);
        const float hi = rsx_post_smoothstep_ref(0.5f, 1.0f, Y2);
        const float tint[3] = { -0.010f * sh + 0.012f * hi, 0.004f * hi, 0.012f * sh - 0.010f * hi };
        for (int i = 0; i < 3; i++) {
            const float x = rgb[i];
            const float sc = x * x * (3.0f - 2.0f * x);
            rgb[i] = rsx_post_sat01((x + (sc - x) * bl) + tint[i]);
        }
    }
    if (mode == 4) {
        const float Y = rsx_post_luma_ref(rgb);
        const float sn = Y + (rsx_post_smoothstep_ref(0.0f, 1.0f, Y) - Y) * 0.50f;
        rgb[0] = rsx_post_sat01(sn * 0.975f);
        rgb[1] = rsx_post_sat01(sn * 0.990f);
        rgb[2] = rsx_post_sat01(sn * 1.035f);
    }
    if (mode == 5) {
        const float Y = rsx_post_luma_ref(rgb);
        const float ss = Y + (rsx_post_smoothstep_ref(0.0f, 1.0f, Y) - Y) * 0.25f;
        rgb[0] = rsx_post_sat01(ss * 1.07f);
        rgb[1] = rsx_post_sat01(ss * 0.95f);
        rgb[2] = rsx_post_sat01(ss * 0.78f);
    }
    if (mode == 6) {
        const float Yd = rsx_post_luma_ref(rgb);
        const float shd = 1.0f - rsx_post_smoothstep_ref(0.0f, 0.6f, Yd);
        const float hid = rsx_post_smoothstep_ref(0.6f, 1.0f, Yd);
        const float tint[3] = { -0.012f * shd, 0.0f, 0.018f * shd };
        for (int i = 0; i < 3; i++) {
            float x = rgb[i] + (Yd - rgb[i]) * 0.35f;   /* 35% desaturation */
            x *= 1.0f - 0.20f * shd;                     /* deeper shadows */
            x = rsx_post_sat01(x + (x - 0.5f) * 0.15f * hid);
            rgb[i] = rsx_post_sat01(x + tint[i]);
        }
    }
    if (mode == 7) {
        const float Ya = rsx_post_luma_ref(rgb);
        const float sha = 1.0f - rsx_post_smoothstep_ref(0.0f, 0.45f, Ya);
        const float hia = rsx_post_smoothstep_ref(0.55f, 1.0f, Ya);
        const float mida = 1.0f - fabsf(Ya * 2.0f - 1.0f);
        const float tint[3] = { 0.045f * hia + 0.030f * mida - 0.020f * sha,
                                0.020f * hia + 0.015f * mida + 0.010f * sha,
                                -0.040f * hia - 0.010f * mida + 0.030f * sha };
        for (int i = 0; i < 3; i++)
            rgb[i] = rsx_post_sat01(Ya + (rgb[i] - Ya) * (1.0f + 0.15f * mida) + tint[i]);
    }
}

#endif
