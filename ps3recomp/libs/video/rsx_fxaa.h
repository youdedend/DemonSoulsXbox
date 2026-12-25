/* Optional post-process anti-aliasing for the D3D12 backend: DES_AA=off|fxaa (des.ini).
 *
 * Default is off. Off means no shader, no texture, no pass: rsx_d3d12_backend.c never
 * calls the FXAA code. "fxaa" runs one fullscreen pass on the composed frame, before the
 * HUD and the image overlay, so text stays sharp.
 *
 * The shader is a self-contained FXAA 3.11-style quality pass (edge search along the
 * steepest axis with the quality-12 step table, sub-pixel trim 0.75, edge thresholds
 * 0.0312 / 0.125). It needs only SM 5.0 (feature level 11_0): no pipeline library, no
 * GetCompletedValue. Pure C, no D3D12 types, so tests/ can check the parser and the
 * source text on the host. */
#ifndef PS3RECOMP_RSX_FXAA_H
#define PS3RECOMP_RSX_FXAA_H

#include <string.h>

/* DES_AA value -> 1 for "fxaa", 0 for anything else (off, unset, unknown). */
static inline int rsx_fxaa_parse(const char* v)
{
    if (!v) return 0;
    return strcmp(v, "fxaa") == 0 || strcmp(v, "FXAA") == 0;
}

/* Fullscreen triangle from SV_VertexID (no vertex buffer). */
static const char RSX_FXAA_VS[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 p = float2((id << 1) & 2, id & 2);\n"
    "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";

/* FXAA 3.11-style quality pass. src is the copy of the swapchain; the output goes straight
 * to the backbuffer RTV, with no blending. */
static const char RSX_FXAA_PS[] =
    "Texture2D<float4> src : register(t0);\n"
    "SamplerState lin : register(s0);\n"
    "float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
    "float QStep(int i) {\n"
    "    if (i <= 4) return 1.0;\n"
    "    if (i == 5) return 1.5;\n"
    "    if (i <= 9) return 2.0;\n"
    "    if (i == 10) return 4.0;\n"
    "    return 8.0;\n"
    "}\n"
    "float3 S(float2 p) { return src.SampleLevel(lin, p, 0).rgb; }\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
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

#endif
