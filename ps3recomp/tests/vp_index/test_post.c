/* Host ASan/UBSan check for the post-process suite (rsx_post.h, Round 28).
 * Build & run (not part of CMake):
 *   gcc -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Ips3recomp/libs/video -o test_post ps3recomp/tests/vp_index/test_post.c -lm && ./test_post
 * Checks:
 *   - DES_AA / DES_SHARPEN / DES_COLOR parse to their levels; unset, empty and unknown values are off;
 *   - DES_GAMMA parses, clamps to [0.50, 2.00], and falls back to 1.00 for junk, NaN and empty input;
 *   - rsx_post_active() is 0 for the defaults and 1 for each stage, with the 0.001 gamma tolerance;
 *   - the root constants and the pass plan (1 or 2 passes, shader variants) for every combination;
 *   - every composed pixel shader is complete, balanced, binds t0/s0/b0 and has the right entry logic;
 *   - the CPU reference maths (gamma, CAS, colour grade) hold the properties the shader relies on;
 *   - DES_COLOR noir/sepia/dark/autumn (modes 4..7), DES_FRACTURED (parser, rc.w, the grade-pass-only x flip). */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "rsx_post.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static int has(const char* hay, const char* needle) { return strstr(hay, needle) != NULL; }
static int count_char(const char* s, char c) { int n = 0; for (; *s; s++) if (*s == c) n++; return n; }
static int near(float a, float b, float eps) { return fabsf(a - b) <= eps; }

static char ps[16384];

static void test_parsers(void)
{
    CHECK(rsx_post_parse_aa(NULL) == 0);
    CHECK(rsx_post_parse_aa("") == 0);
    CHECK(rsx_post_parse_aa("off") == 0);
    CHECK(rsx_post_parse_aa("msaa") == 0);
    CHECK(rsx_post_parse_aa("1") == 0);
    CHECK(rsx_post_parse_aa("fxaa") == 1);
    CHECK(rsx_post_parse_aa("FXAA") == 1);
    CHECK(rsx_post_parse_aa("Fxaa") == 1);
    CHECK(rsx_post_parse_aa("fxaax") == 0);

    CHECK(rsx_post_parse_sharpen(NULL) == 0);
    CHECK(rsx_post_parse_sharpen("off") == 0);
    CHECK(rsx_post_parse_sharpen("max") == 0);
    CHECK(rsx_post_parse_sharpen("") == 0);
    CHECK(rsx_post_parse_sharpen("low") == 1);
    CHECK(rsx_post_parse_sharpen("med") == 2);
    CHECK(rsx_post_parse_sharpen("medium") == 2);
    CHECK(rsx_post_parse_sharpen("high") == 3);
    CHECK(rsx_post_parse_sharpen("HIGH") == 3);

    CHECK(near(rsx_post_sharpen_strength(0), 0.0f, 1e-6f));
    CHECK(near(rsx_post_sharpen_strength(1), 0.25f, 1e-6f));
    CHECK(near(rsx_post_sharpen_strength(2), 0.50f, 1e-6f));
    CHECK(near(rsx_post_sharpen_strength(3), 0.80f, 1e-6f));
    CHECK(near(rsx_post_sharpen_strength(9), 0.0f, 1e-6f));     /* out of range: off */
    CHECK(near(rsx_post_sharpen_strength(-1), 0.0f, 1e-6f));

    CHECK(rsx_post_parse_color(NULL) == 0);
    CHECK(rsx_post_parse_color("off") == 0);
    CHECK(rsx_post_parse_color("bogus") == 0);
    CHECK(rsx_post_parse_color("subtle") == 1);
    CHECK(rsx_post_parse_color("vivid") == 2);
    CHECK(rsx_post_parse_color("REMAKE") == 3);
}

static void test_gamma_parse(void)
{
    CHECK(near(rsx_post_parse_gamma(NULL), 1.0f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma(""), 1.0f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("   "), 1.0f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("abc"), 1.0f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("1.2x"), 1.0f, 1e-6f));     /* trailing junk: default */
    CHECK(near(rsx_post_parse_gamma("nan"), 1.0f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("0.80"), 0.80f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("1.40"), 1.40f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("1.00"), 1.00f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma(" 1.2 "), 1.20f, 1e-6f));   /* surrounding blanks are fine */
    CHECK(near(rsx_post_parse_gamma("0.1"), 0.50f, 1e-6f));     /* clamps low */
    CHECK(near(rsx_post_parse_gamma("-3"), 0.50f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("5"), 2.00f, 1e-6f));       /* clamps high */
    CHECK(near(rsx_post_parse_gamma("inf"), 2.00f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("1e0"), 1.00f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("2.00"), 2.00f, 1e-6f));
    CHECK(near(rsx_post_parse_gamma("0.50"), 0.50f, 1e-6f));
}

static void test_active_and_consts(void)
{
    RsxPostCfg c;
    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, NULL);
    CHECK(c.aa == 0 && c.sharpen == 0 && c.color == 0 && near(c.gamma, 1.0f, 1e-6f));
    CHECK(rsx_post_active(&c) == 0);                                    /* defaults: zero overhead */

    rsx_post_cfg_from_env(&c, "fxaa", NULL, NULL, NULL);  CHECK(rsx_post_active(&c) == 1);
    rsx_post_cfg_from_env(&c, NULL, "low", NULL, NULL);   CHECK(rsx_post_active(&c) == 1);
    rsx_post_cfg_from_env(&c, NULL, NULL, "1.20", NULL);  CHECK(rsx_post_active(&c) == 1);
    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, "vivid"); CHECK(rsx_post_active(&c) == 1);
    rsx_post_cfg_from_env(&c, NULL, NULL, "1.0005", NULL); CHECK(rsx_post_active(&c) == 0); /* within 0.001 */
    rsx_post_cfg_from_env(&c, NULL, NULL, "1.002", NULL);  CHECK(rsx_post_active(&c) == 1);
    rsx_post_cfg_from_env(&c, "off", "off", "junk", "off"); CHECK(rsx_post_active(&c) == 0);

    rsx_post_cfg_from_env(&c, "fxaa", "high", "0.80", "remake");
    float rc[4];
    rsx_post_consts(&c, rc);
    CHECK(near(rc[0], 0.80f, 1e-6f));
    CHECK(near(rc[1], 1.0f / 0.80f, 1e-5f));
    CHECK(near(rc[2], 3.0f, 1e-6f));
    CHECK(near(rc[3], 0.0f, 1e-6f));

    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, NULL);
    rsx_post_consts(&c, rc);
    CHECK(near(rc[0], 0.0f, 1e-6f) && near(rc[1], 1.0f, 1e-6f) && near(rc[2], 0.0f, 1e-6f));

    /* names used by the launch log */
    CHECK(strcmp(rsx_post_aa_name(0), "off") == 0 && strcmp(rsx_post_aa_name(1), "fxaa") == 0);
    CHECK(strcmp(rsx_post_sharpen_name(2), "med") == 0 && strcmp(rsx_post_sharpen_name(7), "off") == 0);
    CHECK(strcmp(rsx_post_color_name(3), "remake") == 0 && strcmp(rsx_post_color_name(-1), "off") == 0);
}

static void test_plan(void)
{
    RsxPostCfg c;
    RsxPostPlan p;
    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, NULL);
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 0);

    rsx_post_cfg_from_env(&c, "fxaa", NULL, NULL, NULL);            /* FXAA alone: one pass */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == (RSX_POST_V_FXAA | RSX_POST_V_GRADE));

    rsx_post_cfg_from_env(&c, NULL, "med", NULL, NULL);             /* CAS alone: one pass */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == (RSX_POST_V_CAS | RSX_POST_V_GRADE));

    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, "subtle");          /* colour only: grade pass */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == RSX_POST_V_GRADE);

    rsx_post_cfg_from_env(&c, NULL, NULL, "0.9", NULL);             /* gamma only: grade pass */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == RSX_POST_V_GRADE);

    rsx_post_cfg_from_env(&c, "fxaa", NULL, NULL, "vivid");         /* FXAA + colour: still one pass */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == (RSX_POST_V_FXAA | RSX_POST_V_GRADE));

    rsx_post_cfg_from_env(&c, "fxaa", "low", "1.1", "remake");      /* FXAA + CAS: two passes */
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 2);
    CHECK(p.v1 == RSX_POST_V_FXAA);                                 /* pass 1: FXAA -> mid */
    CHECK(p.v2 == (RSX_POST_V_CAS | RSX_POST_V_GRADE));             /* pass 2: CAS + grade -> backbuffer */
    CHECK((p.v1 & RSX_POST_V_CAS) == 0 && (p.v2 & RSX_POST_V_FXAA) == 0);
}

static void test_compose(void)
{
    const unsigned variants[] = { RSX_POST_V_FXAA, RSX_POST_V_FXAA | RSX_POST_V_GRADE,
                                  RSX_POST_V_CAS, RSX_POST_V_CAS | RSX_POST_V_GRADE,
                                  RSX_POST_V_GRADE };
    for (size_t i = 0; i < sizeof variants / sizeof variants[0]; i++) {
        const size_t n = rsx_post_compose_ps(ps, sizeof ps, variants[i]);
        CHECK(n > 0 && n == strlen(ps) && n < sizeof ps);
        CHECK(has(ps, "float4 main(float4 pos : SV_Position) : SV_Target"));
        CHECK(has(ps, "Texture2D<float4> src : register(t0)"));
        CHECK(has(ps, "SamplerState lin : register(s0)"));
        CHECK(has(ps, "cbuffer PostRC : register(b0)"));
        CHECK(count_char(ps, '{') == count_char(ps, '}'));
        CHECK(count_char(ps, '(') == count_char(ps, ')'));
        CHECK(count_char(ps, '[') == count_char(ps, ']'));
        CHECK(!has(ps, "PipelineLibrary") && !has(ps, "GetCompletedValue"));   /* Xbox rules */
        CHECK(!has(ps, "GetCachedBlob") && !has(ps, "CreatePipelineLibrary"));
    }

    /* FXAA variant: the quality-12 search, no CAS, grade only when asked */
    rsx_post_compose_ps(ps, sizeof ps, RSX_POST_V_FXAA);
    CHECK(has(ps, "float4 o = FxaaTap(pos);"));
    CHECK(has(ps, "[loop] for (int i = 2; i < 12; i++)"));
    CHECK(has(ps, "if (range < max(0.0312, rangeMax * 0.125))"));
    CHECK(!has(ps, "CasTap(") && !has(ps, "Grade(o.rgb"));           /* identity grade is not compiled in */
    CHECK(!has(ps, "rc.y != 1.0"));

    rsx_post_compose_ps(ps, sizeof ps, RSX_POST_V_FXAA | RSX_POST_V_GRADE);
    CHECK(has(ps, "float4 o = FxaaTap(pos);"));
    CHECK(has(ps, "Grade(o.rgb, rc.z)") && has(ps, "pow(max(o.rgb, 0.0), rc.y)"));

    /* CAS variant: 5 taps, the min/max clamp, the sharpen strength from rc.x */
    rsx_post_compose_ps(ps, sizeof ps, RSX_POST_V_CAS | RSX_POST_V_GRADE);
    CHECK(has(ps, "float4 o = CasTap(pos);"));
    CHECK(has(ps, "o = clamp(o, mn, mx);"));
    CHECK(has(ps, "float wgt = -amp * (rc.x * 0.2);"));
    CHECK(!has(ps, "FxaaTap(pos)"));

    /* grade only: pass-through source sample, no filter */
    rsx_post_compose_ps(ps, sizeof ps, RSX_POST_V_GRADE);
    CHECK(has(ps, "float4 o = float4(S(pos.xy / float2(w, h)), 1);"));
    CHECK(!has(ps, "CasTap(") && !has(ps, "FxaaTap("));

    /* invalid and too small */
    CHECK(rsx_post_compose_ps(ps, sizeof ps, RSX_POST_V_FXAA | RSX_POST_V_CAS) == 0);
    CHECK(ps[0] == '\0');
    CHECK(rsx_post_compose_ps(ps, 64, RSX_POST_V_FXAA | RSX_POST_V_GRADE) == 0);
    CHECK(ps[0] == '\0');
    CHECK(rsx_post_compose_ps(NULL, 16, RSX_POST_V_GRADE) == 0);

    /* the vertex shader: fullscreen triangle */
    CHECK(has(RSX_POST_VS, "SV_VertexID") && has(RSX_POST_VS, "SV_Position"));
    CHECK(count_char(RSX_POST_VS, '{') == count_char(RSX_POST_VS, '}'));
}

static void test_gamma_ref(void)
{
    CHECK(near(rsx_post_gamma_ref(0.0f, 1.4f), 0.0f, 1e-6f));
    CHECK(near(rsx_post_gamma_ref(1.0f, 1.4f), 1.0f, 1e-6f));
    CHECK(near(rsx_post_gamma_ref(0.37f, 1.0f), 0.37f, 0.0f));  /* gamma 1.0: exact identity */
    CHECK(rsx_post_gamma_ref(0.25f, 1.4f) > 0.25f);             /* > 1.00 brightens */
    CHECK(rsx_post_gamma_ref(0.25f, 0.8f) < 0.25f);             /* < 1.00 darkens */
    CHECK(near(rsx_post_gamma_ref(0.25f, 2.0f), 0.5f, 1e-5f));  /* pow(0.25, 1/2) */
    CHECK(rsx_post_gamma_ref(-0.5f, 1.4f) == 0.0f);             /* negative input: max(x,0) */
}

static void test_cas_ref(void)
{
    const float g[3] = { 0.5f, 0.5f, 0.5f };
    float o[3];
    /* flat field: sharpening changes nothing, at any strength */
    rsx_post_cas_ref(g, g, g, g, g, 0.8f, o);
    CHECK(near(o[0], 0.5f, 1e-6f) && near(o[1], 0.5f, 1e-6f) && near(o[2], 0.5f, 1e-6f));
    /* strength 0 is exact identity */
    const float n[3] = { 0.4f, 0.4f, 0.4f };
    rsx_post_cas_ref(g, n, n, n, n, 0.0f, o);
    CHECK(o[0] == 0.5f && o[1] == 0.5f && o[2] == 0.5f);
    /* a local peak is clamped to its own maximum: no overshoot, so no ringing */
    rsx_post_cas_ref(g, n, n, n, n, 0.8f, o);
    CHECK(o[0] == 0.5f);
    /* a mid tone is pushed away from the average of its neighbours (local contrast), inside the taps */
    const float up[3] = { 0.5f, 0.5f, 0.5f };
    const float hiN[3] = { 0.6f, 0.6f, 0.6f }, loN[3] = { 0.4f, 0.4f, 0.4f };
    rsx_post_cas_ref(up, hiN, loN, loN, loN, 0.8f, o);   /* neighbours average below the centre */
    CHECK(o[0] > 0.5f && o[0] <= 0.6f + 1e-6f);
    rsx_post_cas_ref(up, loN, hiN, hiN, hiN, 0.8f, o);   /* neighbours average above the centre */
    CHECK(o[0] < 0.5f && o[0] >= 0.4f - 1e-6f);
    /* no halo: a dark centre inside a bright neighbourhood never goes below the neighbourhood minimum */
    const float bright[3] = { 0.9f, 0.9f, 0.9f };
    const float dark[3] = { 0.1f, 0.1f, 0.1f };
    rsx_post_cas_ref(dark, bright, bright, bright, bright, 0.8f, o);
    CHECK(o[0] >= 0.1f - 1e-6f && o[0] <= 0.9f + 1e-6f);
    /* randomised: output finite and within the 5-tap min/max for every strength */
    unsigned seed = 12345u;
    int bad = 0;
    for (int it = 0; it < 4000; it++) {
        float cc[3], nn[3], ss[3], ww[3], ee[3];
        for (int k = 0; k < 3; k++) {
            seed = seed * 1664525u + 1013904223u; cc[k] = (float)(seed >> 8) / 16777216.0f;
            seed = seed * 1664525u + 1013904223u; nn[k] = (float)(seed >> 8) / 16777216.0f;
            seed = seed * 1664525u + 1013904223u; ss[k] = (float)(seed >> 8) / 16777216.0f;
            seed = seed * 1664525u + 1013904223u; ww[k] = (float)(seed >> 8) / 16777216.0f;
            seed = seed * 1664525u + 1013904223u; ee[k] = (float)(seed >> 8) / 16777216.0f;
        }
        const float strengths[3] = { 0.25f, 0.5f, 0.8f };
        const float st = strengths[it % 3];
        rsx_post_cas_ref(cc, nn, ss, ww, ee, st, o);
        for (int k = 0; k < 3; k++) {
            float mn = cc[k], mx = cc[k];
            const float nb[4] = { nn[k], ss[k], ww[k], ee[k] };
            for (int i = 0; i < 4; i++) { if (nb[i] < mn) mn = nb[i]; if (nb[i] > mx) mx = nb[i]; }
            if (!(o[k] == o[k]) || o[k] < mn - 1e-5f || o[k] > mx + 1e-5f) bad++;
        }
    }
    CHECK(bad == 0);
}

static void test_grade_ref(void)
{
    float c[3];
    /* mode 0: identity */
    c[0] = 0.3f; c[1] = 0.6f; c[2] = 0.2f;
    rsx_post_grade_ref(c, 0);
    CHECK(c[0] == 0.3f && c[1] == 0.6f && c[2] == 0.2f);

    /* neutral grey stays grey under vibrance (no saturation to boost) */
    c[0] = c[1] = c[2] = 0.5f;
    rsx_post_grade_ref(c, 1);
    CHECK(near(c[0], 0.5f, 1e-6f) && near(c[1], 0.5f, 1e-6f) && near(c[2], 0.5f, 1e-6f));

    /* vibrance boosts a muted colour... */
    const float in[3] = { 0.50f, 0.45f, 0.45f };
    c[0] = in[0]; c[1] = in[1]; c[2] = in[2];
    rsx_post_grade_ref(c, 1);
    const float satIn = in[0] - in[1], satOut = c[0] - c[1];
    CHECK(satOut > satIn);
    /* ...and protects an already saturated red (fire, blood) far more */
    float red[3] = { 1.0f, 0.1f, 0.1f }, redOut[3] = { 1.0f, 0.1f, 0.1f };
    rsx_post_grade_ref(redOut, 1);
    CHECK(fabsf(redOut[0] - red[0]) < 1e-6f && fabsf(redOut[1] - red[1]) < 0.02f);
    /* vivid boosts a mid tone more than subtle does */
    float mid[3] = { 0.5f, 0.4f, 0.35f }, sub[3], viv[3];
    memcpy(sub, mid, sizeof mid); memcpy(viv, mid, sizeof mid);
    rsx_post_grade_ref(sub, 1); rsx_post_grade_ref(viv, 2);
    CHECK(viv[0] - viv[1] > sub[0] - sub[1]);
    /* vivid's highlight protection: a near-white pixel moves less under vivid than under subtle */
    float hi[3] = { 0.95f, 0.94f, 0.90f }, hs[3], hv[3];
    memcpy(hs, hi, sizeof hi); memcpy(hv, hi, sizeof hi);
    rsx_post_grade_ref(hs, 1); rsx_post_grade_ref(hv, 2);
    float ds = 0.0f, dv = 0.0f;
    for (int k = 0; k < 3; k++) { ds += fabsf(hs[k] - hi[k]); dv += fabsf(hv[k] - hi[k]); }
    CHECK(dv < ds);

    /* remake: darks are not crushed (within 0.02 of the input) */
    const float dk[3] = { 0.10f, 0.10f, 0.10f };
    float rd[3] = { dk[0], dk[1], dk[2] };
    rsx_post_grade_ref(rd, 3);
    CHECK(fabsf(rd[0] - dk[0]) <= 0.02f && fabsf(rd[1] - dk[1]) <= 0.02f && fabsf(rd[2] - dk[2]) <= 0.02f);
    /* remake: a gentle S-curve lifts the highlights of a grey */
    float hg[3] = { 0.70f, 0.70f, 0.70f };
    rsx_post_grade_ref(hg, 3);
    CHECK(hg[0] > 0.70f);
    /* remake: cool shadows (blue above red) and warm highlights (red above blue) */
    float cs[3] = { 0.10f, 0.10f, 0.10f }, wh[3] = { 0.90f, 0.90f, 0.90f };
    rsx_post_grade_ref(cs, 3);
    rsx_post_grade_ref(wh, 3);
    CHECK(cs[2] > cs[0]);
    CHECK(wh[0] > wh[2]);
    /* every mode keeps values in [0, 1] over a sweep */
    int range_bad = 0;
    for (int m = 1; m <= 3; m++)
        for (int i = 0; i <= 20; i++)
            for (int j = 0; j <= 20; j += 4) {
                float v[3] = { i / 20.0f, j / 20.0f, (20 - i) / 20.0f };
                rsx_post_grade_ref(v, m);
                for (int k = 0; k < 3; k++) if (!(v[k] >= 0.0f && v[k] <= 1.0f)) range_bad++;
            }
    CHECK(range_bad == 0);
}

static int count_sub(const char* hay, const char* needle)
{
    int n = 0;
    const size_t len = strlen(needle);
    for (const char* p = hay; (p = strstr(p, needle)) != NULL; p += len) n++;
    return n;
}

static void test_filters_and_fractured(void)
{
    /* DES_COLOR: the four new modes, and the old names keep their numbers */
    CHECK(rsx_post_parse_color("noir") == 4);
    CHECK(rsx_post_parse_color("SEPIA") == 5);
    CHECK(rsx_post_parse_color("dark") == 6);
    CHECK(rsx_post_parse_color("Autumn") == 7);
    CHECK(rsx_post_parse_color("sepiaa") == 0 && rsx_post_parse_color("nope") == 0);
    CHECK(rsx_post_parse_color("remake") == 3 && rsx_post_parse_color("vivid") == 2);
    CHECK(strcmp(rsx_post_color_name(4), "noir") == 0 && strcmp(rsx_post_color_name(5), "sepia") == 0);
    CHECK(strcmp(rsx_post_color_name(6), "dark") == 0 && strcmp(rsx_post_color_name(7), "autumn") == 0);
    CHECK(strcmp(rsx_post_color_name(8), "off") == 0 && strcmp(rsx_post_color_name(3), "remake") == 0);

    /* DES_FRACTURED: "1" and "on" (any case) are on; everything else is off */
    CHECK(rsx_post_parse_fractured(NULL) == 0);
    CHECK(rsx_post_parse_fractured("") == 0);
    CHECK(rsx_post_parse_fractured("0") == 0);
    CHECK(rsx_post_parse_fractured("1") == 1);
    CHECK(rsx_post_parse_fractured("on") == 1);
    CHECK(rsx_post_parse_fractured("ON") == 1 && rsx_post_parse_fractured("On") == 1);
    CHECK(rsx_post_parse_fractured("off") == 0 && rsx_post_parse_fractured("yes") == 0);
    CHECK(rsx_post_parse_fractured("11") == 0 && rsx_post_parse_fractured("true") == 0);

    /* config: the old entry point sets fractured = 0; the _ex entry point reads it */
    RsxPostCfg c;
    rsx_post_cfg_from_env(&c, NULL, NULL, NULL, NULL);
    CHECK(c.fractured == 0);
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, NULL, NULL);
    CHECK(c.fractured == 0 && rsx_post_active(&c) == 0);          /* defaults stay zero overhead */
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, NULL, "1");
    CHECK(c.fractured == 1 && rsx_post_active(&c) == 1);          /* fractured alone turns the pass on */
    rsx_post_cfg_from_env_ex(&c, "off", "off", "1", "off", "0");
    CHECK(c.fractured == 0 && rsx_post_active(&c) == 0);
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, "noir", "on");
    CHECK(c.color == 4 && c.fractured == 1);

    /* root constants: rc.w carries the flag, the other slots are unchanged */
    float rc[4];
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, "autumn", "1");
    rsx_post_consts(&c, rc);
    CHECK(near(rc[2], 7.0f, 1e-6f) && near(rc[3], 1.0f, 1e-6f));
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, "autumn", NULL);
    rsx_post_consts(&c, rc);
    CHECK(near(rc[2], 7.0f, 1e-6f) && near(rc[3], 0.0f, 1e-6f));

    /* plan: fractured alone is one grade pass (identity grade, the flip lives there) */
    RsxPostPlan p;
    rsx_post_cfg_from_env_ex(&c, NULL, NULL, NULL, NULL, "1");
    rsx_post_plan(&c, &p);
    CHECK(p.passes == 1 && p.v1 == RSX_POST_V_GRADE);

    /* shader: the flip is in the grade pass only, first in main, exactly once */
    const char* flip = "rc.w > 0.5";
    const char* flipLine = "pos.x = float(fw) - pos.x;";
    char ps[16384];
    const unsigned gradeVariants[] = { RSX_POST_V_GRADE, RSX_POST_V_FXAA | RSX_POST_V_GRADE,
                                       RSX_POST_V_CAS | RSX_POST_V_GRADE };
    for (size_t i = 0; i < sizeof gradeVariants / sizeof gradeVariants[0]; i++) {
        const size_t n = rsx_post_compose_ps(ps, sizeof ps, gradeVariants[i]);
        CHECK(n > 0 && n == strlen(ps));
        CHECK(count_sub(ps, flip) == 1 && count_sub(ps, flipLine) == 1);
        const char* mainp = strstr(ps, "float4 main(float4 pos : SV_Position)");
        const char* fp = strstr(ps, flip);
        const char* tap = strstr(ps, "    float4 o = ");
        CHECK(mainp && fp && tap && mainp < fp && fp < tap);      /* before any tap reads pos */
        CHECK(!has(ps, "fma("));
    }
    /* the non-grade pass (pass 1 of FXAA + CAS) never flips */
    const unsigned plainVariants[] = { RSX_POST_V_FXAA, RSX_POST_V_CAS, 0u };
    for (size_t i = 0; i < sizeof plainVariants / sizeof plainVariants[0]; i++) {
        const size_t n = rsx_post_compose_ps(ps, sizeof ps, plainVariants[i]);
        CHECK(n > 0);
        CHECK(!has(ps, flip) && !has(ps, "pos.x = float(fw)"));
        CHECK(!has(ps, "rc.w"));
    }
    /* the grade body: every new mode has its own exact branch; the old ones keep theirs */
    const char* branches[] = { "mode > 0.5 && mode < 3.5", "mode > 2.5 && mode < 3.5",
                               "mode > 3.5 && mode < 4.5", "mode > 4.5 && mode < 5.5",
                               "mode > 5.5 && mode < 6.5", "mode > 6.5" };
    for (size_t i = 0; i < sizeof branches / sizeof branches[0]; i++)
        CHECK(has(RSX_POST_GRADE_CORE, branches[i]));
    CHECK(!has(RSX_POST_GRADE_CORE, "fma(") && !has(RSX_POST_GRADE_CORE, "PipelineLibrary"));
    CHECK(!has(RSX_POST_GRADE_CORE, "GetCachedBlob") && !has(RSX_POST_GRADE_CORE, "GetCompletedValue"));

    /* CPU reference, noir: monochrome (fixed channel ratio for any input) and a cool silver tint */
    float g[3] = { 0.5f, 0.5f, 0.5f };
    rsx_post_grade_ref(g, 4);
    CHECK(g[2] > g[1] && g[1] > g[0]);
    float col[3] = { 0.9f, 0.2f, 0.1f };
    rsx_post_grade_ref(col, 4);
    CHECK(near(col[0] / col[1], 0.975f / 0.990f, 1e-4f));
    CHECK(near(col[2] / col[1], 1.035f / 0.990f, 1e-4f));
    float nd[3] = { 0.2f, 0.2f, 0.2f }, nb[3] = { 0.8f, 0.8f, 0.8f };
    rsx_post_grade_ref(nd, 4);
    rsx_post_grade_ref(nb, 4);
    CHECK(nd[1] < 0.2f);                                  /* S-curve: darks go down */
    CHECK(nb[1] > 0.8f);                                  /* S-curve: brights go up */

    /* sepia: warm, with the R:G:B ratio of the parchment tint for a mid grey */
    float sp[3] = { 0.5f, 0.5f, 0.5f };
    rsx_post_grade_ref(sp, 5);
    CHECK(near(sp[0], 0.535f, 1e-4f) && near(sp[1], 0.475f, 1e-4f) && near(sp[2], 0.390f, 1e-4f));
    CHECK(sp[0] > sp[1] && sp[1] > sp[2]);

    /* dark: 35% desaturation (saturation falls well below the input), darker shadows, cool shadow cast */
    float dk[3] = { 0.8f, 0.3f, 0.2f };
    const float satIn = 0.8f - 0.2f;
    rsx_post_grade_ref(dk, 6);
    const float satOut = fmaxf(dk[0], fmaxf(dk[1], dk[2])) - fminf(dk[0], fminf(dk[1], dk[2]));
    CHECK(satOut < satIn * 0.75f);
    float dsh[3] = { 0.2f, 0.2f, 0.2f };
    rsx_post_grade_ref(dsh, 6);
    CHECK(dsh[0] < 0.2f && dsh[2] > dsh[0]);            /* deeper shadows, slate blue lift */
    float dhi[3] = { 0.9f, 0.9f, 0.9f };
    rsx_post_grade_ref(dhi, 6);
    CHECK(dhi[0] > 0.9f);                               /* crisp highlights */

    /* autumn: golden highlights (red over blue), ochre midtones (red > green > blue), teal shadows */
    float ah[3] = { 0.9f, 0.9f, 0.9f }, am[3] = { 0.5f, 0.5f, 0.5f }, as[3] = { 0.1f, 0.1f, 0.1f };
    rsx_post_grade_ref(ah, 7);
    rsx_post_grade_ref(am, 7);
    rsx_post_grade_ref(as, 7);
    CHECK(ah[0] > ah[2]);
    CHECK(am[0] > am[1] && am[1] > am[2]);
    CHECK(as[2] > as[0]);

    /* every mode 0..7 keeps values in [0, 1] over a sweep; out-of-range modes are identity */
    int bad = 0;
    for (int m = 0; m <= 7; m++)
        for (int i = 0; i <= 20; i++)
            for (int j = 0; j <= 20; j += 4) {
                float v[3] = { i / 20.0f, j / 20.0f, (20 - i) / 20.0f };
                rsx_post_grade_ref(v, m);
                for (int k = 0; k < 3; k++) if (!(v[k] >= 0.0f && v[k] <= 1.0f)) bad++;
            }
    CHECK(bad == 0);
    float idv[3] = { 0.3f, 0.6f, 0.2f };
    rsx_post_grade_ref(idv, 8);
    CHECK(idv[0] == 0.3f && idv[1] == 0.6f && idv[2] == 0.2f);
}

int main(void)
{
    test_parsers();
    test_gamma_parse();
    test_active_and_consts();
    test_plan();
    test_compose();
    test_gamma_ref();
    test_cas_ref();
    test_grade_ref();
    test_filters_and_fractured();
    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
