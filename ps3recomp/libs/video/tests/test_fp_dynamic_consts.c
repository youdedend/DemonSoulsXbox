/*
 * Dynamic FP constants: an inline constant patched in guest ucode must reach
 * the shader through the per-draw cbuffer (fp_constants[i]) WITHOUT changing
 * the compiled HLSL or the ucode code-hash -- i.e. without a PSO recompile.
 *
 * The failing production case (Demon's Souls): every Tutorial FP ends with
 * `h[0] * float4(exposure,2,0,1).xxxx`, the game patches `exposure` in the
 * ucode after the shader was compiled, and the non-buffered decompiler had
 * baked the dump-time value (0.0) into the cached pixel shader -- the world
 * multiplied by zero forever.
 *
 * This test builds one synthetic NV40 instruction (MUL, src0 = inline CONST,
 * exec unconditional) plus its 16-byte constant, then checks:
 *   1. non-buffered decompile BAKES `float4(0,2,0,1)`  (the bug, kept for
 *      legacy programs so their HLSL stays byte-identical),
 *   2. buffered decompile emits `fp_constants[0]` instead,
 *   3. rsx_fp_extract_consts returns the live values,
 *   4. patching the constant bytes -> extract returns the NEW value,
 *   5. rsx_fp_code_hash is UNCHANGED by the patch (PSO key invariant), and
 *   6. the buffered HLSL is byte-identical before/after the patch.
 *
 * Build (also wired into xbox/ci_check.py):
 *   cc -std=gnu17 -Wall -Wextra -I ps3recomp/include \
 *      -I ps3recomp/libs/video \
 *      ps3recomp/libs/video/tests/test_fp_dynamic_consts.c \
 *      ps3recomp/libs/video/rsx_fp_decompiler.c \
 *      -o /tmp/test_fp_dynamic_consts
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_fp_decompiler.h"

static int fails;
#define CHECK(cond, ...)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fails++;                                                      \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                          \
            printf("\n");                                                 \
        }                                                                 \
    } while (0)

/* Inverse of rsx_fp_read_word: BE load + 16-bit half-word swap. */
static void put_word(unsigned char* p, u32 w)
{
    u32 be = (w << 16) | (w >> 16);
    p[0] = (unsigned char)(be >> 24);
    p[1] = (unsigned char)(be >> 16);
    p[2] = (unsigned char)(be >> 8);
    p[3] = (unsigned char)be;
}

static void put_f32(unsigned char* p, float f)
{
    u32 w;
    memcpy(&w, &f, sizeof w);
    put_word(p, w);
}

/* One instruction: MUL r1(mask xyzw), src0 = CONST(xxxx), src1 = r0(xxxx),
 * exec_if = 0b111 (unconditional), END set. Followed by the inline float4
 * (0, 2, 0, 1) -- the Tutorial final-mul pattern with exposure = 0. */
static void build_ucode(unsigned char* b, float exposure)
{
    const u32 w0 = 1u /*FP_END*/ | (1u << 1) /*dst r1*/ |
                   (0xFu << 9) /*mask xyzw*/ | (2u << 24) /*OP_MUL*/;
    const u32 w1 = 2u /*FP_REG_TYPE_CONST*/ | (7u << 18) /*exec unconditional*/;
    const u32 w2 = 0u; /* src1: TEMP r0, swizzle xxxx, no scale */
    const u32 w3 = 0u;
    put_word(b + 0, w0);
    put_word(b + 4, w1);
    put_word(b + 8, w2);
    put_word(b + 12, w3);
    put_f32(b + 16, exposure); /* k[0] = x lane (.xxxx reads this) */
    put_f32(b + 20, 2.0f);
    put_f32(b + 24, 0.0f);
    put_f32(b + 28, 1.0f);
}

int main(void)
{
    unsigned char ucode[64];
    char hlsl_a[16384]; /* non-buffered */
    char hlsl_b[16384]; /* buffered, before patch */
    char hlsl_c[16384]; /* buffered, after patch */
    char hlsl_d[16384]; /* non-buffered, after patch */
    float out[256];
    u32 cnt = 0;
    int n;

    build_ucode(ucode, 0.0f);

    /* 1. Non-buffered (the shipped-bug path): the constant is baked. */
    memset(hlsl_a, 0, sizeof hlsl_a);
    n = rsx_fp_decompile(ucode, sizeof ucode, 0x40u /*32-bit exports*/,
                         hlsl_a, sizeof hlsl_a);
    CHECK(n > 0, "non-buffered decompile succeeds (n=%d)", n);
    CHECK(strstr(hlsl_a, "float4(0,2,0,1)") != NULL,
          "non-buffered bakes the dump-time literal float4(0,2,0,1)");

    /* 2. Buffered: indexed cbuffer read instead of a literal. */
    memset(hlsl_b, 0, sizeof hlsl_b);
    n = rsx_fp_decompile_buffered_ex(ucode, sizeof ucode, 0x40u, 0,
                                     hlsl_b, sizeof hlsl_b, &cnt);
    CHECK(n > 0, "buffered decompile succeeds (n=%d)", n);
    CHECK(cnt == 1, "one inline-constant slot (cnt=%u)", cnt);
    CHECK(strstr(hlsl_b, "fp_constants[0]") != NULL,
          "buffered reads fp_constants[0]");
    CHECK(strstr(hlsl_b, "float4(0,2,0,1)") == NULL,
          "buffered does NOT bake the literal");
    CHECK(strstr(hlsl_b, "fp_alpha") != NULL,
          "buffered declares fp_alpha beside fp_constants");

    /* 3. extract_consts mirrors the emit walk. */
    memset(out, 0, sizeof out);
    n = rsx_fp_extract_consts(ucode, sizeof ucode, out, 64);
    CHECK(n == 1, "extract returns one slot (n=%d)", n);
    CHECK(out[0] == 0.0f && out[1] == 2.0f && out[2] == 0.0f &&
          out[3] == 1.0f,
          "extracted values are (0,2,0,1), got (%g,%g,%g,%g)",
          out[0], out[1], out[2], out[3]);

    /* 4-6. Patch exposure in place (what the game does every frame). */
    {
        const u32 h1 = rsx_fp_code_hash(ucode, sizeof ucode);
        put_f32(ucode + 16, 2.5f); /* exposure 0 -> 2.5 */

        memset(out, 0, sizeof out);
        n = rsx_fp_extract_consts(ucode, sizeof ucode, out, 64);
        CHECK(n == 1, "extract after patch returns one slot (n=%d)", n);
        CHECK(out[0] == 2.5f && out[1] == 2.0f,
              "extract sees the PATCHED exposure (got %g, %g)",
              out[0], out[1]);

        CHECK(rsx_fp_code_hash(ucode, sizeof ucode) == h1,
              "code hash unchanged by the constant patch (no PSO recompile)");

        memset(hlsl_c, 0, sizeof hlsl_c);
        n = rsx_fp_decompile_buffered_ex(ucode, sizeof ucode, 0x40u, 0,
                                         hlsl_c, sizeof hlsl_c, &cnt);
        CHECK(n > 0, "buffered decompile after patch succeeds (n=%d)", n);
        CHECK(strcmp(hlsl_b, hlsl_c) == 0,
              "buffered HLSL byte-identical before/after the patch");

        memset(hlsl_d, 0, sizeof hlsl_d);
        n = rsx_fp_decompile(ucode, sizeof ucode, 0x40u,
                             hlsl_d, sizeof hlsl_d);
        CHECK(n > 0, "non-buffered decompile after patch succeeds (n=%d)", n);
        CHECK(strstr(hlsl_d, "float4(2.5,2,0,1)") != NULL,
              "non-buffered would bake the NEW value -- but only on a "
              "recompile, which is exactly why it must not be used");
    }

    /* ---- >64 constants: the X3504 regression guard ---------------------
     * fp=0x014A3C81 has more than 64 inline constants; a declaration capped
     * at 64 met fp_constants[64+] reads, D3DCompile failed with
     * "array index out of bounds", and the missing negative cache turned
     * that into 1048 retries / 15.25 s of pso time / 0.64 FPS. */
    {
        unsigned char big[3200];   /* 100 x (16-byte instr + 16-byte const) */
        char hb[16384], hc[16384];
        float big_out[512];
        u32 cnt2 = 0;
        memset(big, 0, sizeof big);
        for (int i = 0; i < 100; i++) {
            unsigned char* p = big + i * 32;
            const u32 w0 = ((i == 99) ? 1u : 0u) /* END on the last only */
                         | (1u << 1) /*dst r1*/ | (0xFu << 9) /*mask*/
                         | (2u << 24) /*OP_MUL*/;
            put_word(p + 0, w0);
            put_word(p + 4, 2u /*CONST*/ | (7u << 18) /*unconditional*/);
            put_word(p + 8, 0u);
            put_word(p + 12, 0u);
            put_f32(p + 16, (float)i);  /* k0 = slot index */
            put_f32(p + 20, 2.0f);
            put_f32(p + 24, 0.0f);
            put_f32(p + 28, 1.0f);
        }
        memset(hb, 0, sizeof hb);
        n = rsx_fp_decompile_buffered_ex(big, sizeof big, 0x40u, 0,
                                         hb, sizeof hb, &cnt2);
        CHECK(n > 0, "100-const decompile succeeds (n=%d)", n);
        CHECK(cnt2 == 100, "100 inline-constant slots (cnt=%u)", cnt2);
        CHECK(strstr(hb, "fp_constants[100]") != NULL,
              "declaration sized to the exact count (fp_constants[100])");
        /* Every emitted index must be < the declared length -- exactly the
         * X3504 condition when the declaration was clamped to 64. */
        { int oob = 0;
          for (const char* s = strstr(hb, "fp_constants["); s;
               s = strstr(s + 1, "fp_constants[")) {
              const char* endp = NULL;
              long idx = strtol(s + 13, (char**)&endp, 10);
              /* Skip the declaration itself: `fp_constants[100];` ends with
               * ';' right after ']', while every emitted READ is wrapped
               * `(fp_constants[i])...` and ends with ')' after ']'. */
              if (endp && endp[0] == ']' && endp[1] == ';') continue;
              if (idx < 0 || idx >= (long)cnt2) oob = 1;
          }
          CHECK(!oob, "no fp_constants index outside [0,%u)", cnt2); }
        memset(big_out, 0, sizeof big_out);
        n = rsx_fp_extract_consts(big, sizeof big, big_out, 128);
        CHECK(n == 100, "extract returns all 100 slots (n=%d)", n);
        CHECK(big_out[99 * 4] == 99.0f,
              "slot 99 k0 = 99 (got %g)", big_out[99 * 4]);
        /* Patch slot 99: extract follows, hash + HLSL do not. */
        { const u32 h1 = rsx_fp_code_hash(big, sizeof big);
          put_f32(big + 99 * 32 + 16, 123.5f);
          memset(big_out, 0, sizeof big_out);
          n = rsx_fp_extract_consts(big, sizeof big, big_out, 128);
          CHECK(n == 100 && big_out[99 * 4] == 123.5f,
                "patched slot 99 visible to extract (n=%d k0=%g)",
                n, big_out[99 * 4]);
          CHECK(rsx_fp_code_hash(big, sizeof big) == h1,
                "100-const code hash stable across the patch");
          memset(hc, 0, sizeof hc);
          rsx_fp_decompile_buffered_ex(big, sizeof big, 0x40u, 0,
                                       hc, sizeof hc, &cnt2);
          CHECK(strcmp(hb, hc) == 0,
                "100-const buffered HLSL byte-identical across the patch"); }
    }

    if (fails == 0) {
        printf("PASS dynamic FP constants: buffered read, live extract, "
               "hash + HLSL stable across an ucode patch\n");
        return 0;
    }
    printf("%d FAILURE(S)\n", fails);
    return 1;
}
