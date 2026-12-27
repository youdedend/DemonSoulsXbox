/*
 * spu_synth2_fast.h - native passes for two loops of the lifted synth2 SPU image (NOTES fix 152).
 *
 *   spu_synth2_ramp_passes(ctx)  gain ramp at 00002C20: one LS word multiplied by a gain per pass
 *   spu_synth2_mix_passes(ctx)   voice-to-bus pan mixer at 000063C8: two quadword fused multiply-adds per pass
 *
 * Each function runs every pass but the last and leaves the registers exactly as the lifted loop would after
 * those passes, so the lifted code that follows runs the final pass and the loop exit unchanged. Any input the
 * fast path does not cover returns with no state change, and the lifted loop runs everything itself.
 *
 *   SYNTH2_RAMP=0 / SYNTH2_MIX=0 turn each off (default on). The inputs must be word aligned and the LS
 *   diagnostics must be off (g_spu_ls_rdiag / g_spu_ls_wdiag == 0).
 *
 * The diagnostic gates start at -1 and the first quadword LS access settles them. Until then the fast path
 * stays off (the lifted loop runs), so the first pass is never skipped on an unknown diagnostic state.
 *
 * Exactness. The reference for every operation is the spu_helpers.h helper the lifted code calls (spu_fa, spu_fm,
 * spu_fma, spu_selb, spu_fcgt), so the fast path follows whatever mode that TU is built in.
 *   - Ramp: pass k's gain depends only on the previous gain. Once a pass returns the gain it was given (all four
 *     lanes), every later pass multiplies by that same value, so the remaining words are multiplied in one run.
 *   - Mix: the x86-64 AVX2+FMA version uses round-toward-zero fused multiply-adds with MXCSR set to RZ|FTZ|DAZ.
 *     That matches spu_fma (one truncation, denormal inputs and results read as zero), but only when the reference
 *     is the exact helper, so it is compiled out of SPU_FAST_AUDIO_FLOAT builds. Overflow, NaN and Inf results go
 *     back to spu_fma with the default MXCSR; a zero result is returned as +0 (the helper's zero sign).
 *     Off x86-64, or without AVX2+FMA at run time, the portable loop calls spu_fma.
 */

#ifndef SPU_SYNTH2_FAST_H
#define SPU_SYNTH2_FAST_H

#include "spu_helpers.h"
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Kill switch, read once: "0" disables, anything else (or unset) enables. */
static inline int spu_synth2_flag(int* cache, const char* name)
{
    if (*cache < 0) {
        const char* e = getenv(name);
        *cache = !(e && e[0] == '0');
    }
    return *cache;
}

/* A word read/written big-endian in the LS (spu_ls_read32/write32), multiplied by `g` through the helper. */
static inline void spu_synth2_word_mul(spu_context* ctx, uint32_t lsa, uint32_t g)
{
    lsa &= SPU_LS_MASK & ~3u;
    const u128 r = spu_fm(spu_splat_u32(spu_ls_read32(ctx, lsa)), spu_splat_u32(g));
    spu_ls_write32(ctx, lsa, r._u32[0]);
}

/* Passes that all multiply by the same gain `g`, starting at lsa (word addresses lsa + 4i, wrapping in the LS).
 * Quadwords go through spu_fm four words at a time when the address is 16-byte aligned and four words remain. */
static inline void spu_synth2_tail_mul(spu_context* ctx, uint32_t lsa, uint32_t count, uint32_t g)
{
    uint32_t i = 0;
    while (i < count) {
        const uint32_t a = (lsa + 4u * i) & SPU_LS_MASK & ~3u;
        if ((a & 0xFu) == 0 && count - i >= 4u) {
            const u128 q = spu_fm(spu_ls_read128(ctx, a), spu_splat_u32(g));
            spu_ls_write128(ctx, a, q);
            i += 4;
        } else {
            spu_synth2_word_mul(ctx, a, g);
            i += 1;
        }
    }
}

/* ---------------------------------------------------------------------------------------------------------------
 * Gain ramp (00002C20). Per pass:  T = fa(S, G);  G = selb(T, C, fcgt(T, C));  LS word *= G[0].
 * Entry registers: gpr[5] = G, gpr[7] = word address p0, gpr[8] = pass count n, gpr[9] = S, gpr[13] = C.
 * -------------------------------------------------------------------------------------------------------------*/
static inline void spu_synth2_ramp_passes(spu_context* ctx)
{
    static int on = -1;
    if (!spu_synth2_flag(&on, "SYNTH2_RAMP")) return;
    const uint32_t n = ctx->gpr[8]._u32[0];
    const uint32_t p0 = ctx->gpr[7]._u32[0];
    if (n < 2u || n > 0x4000u || (p0 & 3u) != 0) return;
    if (g_spu_ls_rdiag != 0 || g_spu_ls_wdiag != 0) return;

    const uint32_t m = n - 1u;            /* the final pass stays in the lifted loop */
    const u128 S = ctx->gpr[9];
    const u128 C = ctx->gpr[13];
    u128 G = ctx->gpr[5];
    uint32_t k = 0;
    while (k < m) {
        const u128 T = spu_fa(S, G);
        const u128 Gn = spu_selb(T, C, spu_fcgt(T, C));
        const int settled = memcmp(&Gn, &G, sizeof G) == 0;   /* all four lanes returned their input */
        G = Gn;
        spu_synth2_word_mul(ctx, p0 + 4u * k, G._u32[0]);
        k++;
        if (settled) break;
    }
    if (k < m) {                           /* G is a fixed point: the rest of the passes share its gain */
        spu_synth2_tail_mul(ctx, p0 + 4u * k, m - k, G._u32[0]);
    }
    ctx->gpr[5] = G;
    for (int j = 0; j < 4; j++) {
        ctx->gpr[7]._u32[j] += 4u * m;
        ctx->gpr[8]._u32[j] -= m;
    }
}

/* ---------------------------------------------------------------------------------------------------------------
 * Voice-to-bus mixer (000063C8). Per pass, with s = BE float word at a7:
 *   LS[a6 + 0x1000] = fma(s, gpr[9], LS[a6 + 0x1000]);  LS[a6 + 0xC00] = fma(s, gpr[10], LS[a6 + 0xC00]);
 *   a6 += 16; a7 += 4.
 * Entry registers: gpr[6] = a6, gpr[7] = a7, gpr[8] = pass counter, gpr[82] = pass limit, gpr[9], gpr[10].
 * -------------------------------------------------------------------------------------------------------------*/
#define SPU_SYNTH2_LS_QUAD_MASK (SPU_LS_MASK & ~0xFu)

/* The portable loop: exact helpers, in the order the lifted code runs them. */
static inline void spu_synth2_mix_portable(spu_context* ctx, uint32_t a6, uint32_t a7, uint32_t k)
{
    const u128 g9 = ctx->gpr[9], g10 = ctx->gpr[10];
    for (uint32_t p = 0; p < k; p++) {
        const u128 s = spu_splat_u32(spu_ls_read32(ctx, a7));
        const uint32_t pa = (a6 + 0x1000u) & SPU_SYNTH2_LS_QUAD_MASK;
        spu_ls_write128(ctx, pa, spu_fma(s, g9, spu_ls_read128(ctx, pa)));
        const uint32_t pb = (a6 + 0xC00u) & SPU_SYNTH2_LS_QUAD_MASK;
        spu_ls_write128(ctx, pb, spu_fma(s, g10, spu_ls_read128(ctx, pb)));
        a6 += 16u;
        a7 += 4u;
    }
}

/* x86-64 AVX2 + FMA with round-toward-zero MXCSR. Compiled only when the reference is the exact helper
 * (SPU_FAST_AUDIO_FLOAT replaces spu_fma with plain mul+add, which this does not reproduce). */
#if !defined(SPU_FAST_AUDIO_FLOAT) && (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__clang__) || defined(__GNUC__))
#define SPU_SYNTH2_NATIVE_X86 1
#include <immintrin.h>
#include <xmmintrin.h>

/* RZ 0x6000 | FTZ 0x8000 | DAZ 0x0040 | all exceptions masked 0x1F80. */
#define SPU_SYNTH2_MXCSR_FAST 0xFFC0u

/* One quadword: r = fma(s, g, a) in round-toward-zero. Returns 0 when every lane is a finite, non-overflowing
 * result; otherwise the caller redoes the quadword with the exact helper. Exponent-0 lanes become +0. */
static __attribute__((always_inline, target("avx2,fma"))) inline int spu_synth2_fma_quad_rz(__m128 sv, __m128 gv, __m128 av, __m128* out)
{
    const __m128 r = _mm_fmadd_ps(sv, gv, av);
    const __m128i bits = _mm_castps_si128(r);
    const __m128i absb = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
    /* |r| > 0x7F7FFFFE: overflow (>= FLT_MAX), Inf or NaN. */
    const __m128i bad = _mm_cmpgt_epi32(absb, _mm_set1_epi32(0x7F7FFFFE));
    if (_mm_movemask_ps(_mm_castsi128_ps(bad)) != 0) return 0;
    /* Exponent 0 (zero or denormal result): +0. FTZ already flushed denormals; this clears the sign. */
    const __m128i expz = _mm_cmpeq_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    *out = _mm_castsi128_ps(_mm_andnot_si128(expz, bits));
    return 1;
}

__attribute__((noinline, target("avx2,fma"))) static void spu_synth2_mix_native(spu_context* ctx, uint32_t a6,
                                                                              uint32_t a7, uint32_t k)
{
    const unsigned int saved = _mm_getcsr();
    const __m128 g9 = _mm_loadu_ps(ctx->gpr[9]._f32);
    const __m128 g10 = _mm_loadu_ps(ctx->gpr[10]._f32);
    _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
    for (uint32_t p = 0; p < k; p++) {
        const uint32_t sbits = spu_ls_read32(ctx, a7);
        float sf;
        memcpy(&sf, &sbits, 4);
        const __m128 sv = _mm_set1_ps(sf);
        const u128 s128 = spu_splat_u32(sbits);
        const uint32_t pa = (a6 + 0x1000u) & SPU_SYNTH2_LS_QUAD_MASK;
        const u128 qa = spu_ls_read128(ctx, pa);
        __m128 ra = _mm_setzero_ps();
        if (spu_synth2_fma_quad_rz(sv, g9, _mm_loadu_ps(qa._f32), &ra)) {
            u128 o; _mm_storeu_ps(o._f32, ra);
            spu_ls_write128(ctx, pa, o);
        } else {
            _mm_setcsr(saved);
            spu_ls_write128(ctx, pa, spu_fma(s128, ctx->gpr[9], qa));
            _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
        }
        const uint32_t pb = (a6 + 0xC00u) & SPU_SYNTH2_LS_QUAD_MASK;
        const u128 qb = spu_ls_read128(ctx, pb);
        __m128 rb = _mm_setzero_ps();
        if (spu_synth2_fma_quad_rz(sv, g10, _mm_loadu_ps(qb._f32), &rb)) {
            u128 o; _mm_storeu_ps(o._f32, rb);
            spu_ls_write128(ctx, pb, o);
        } else {
            _mm_setcsr(saved);
            spu_ls_write128(ctx, pb, spu_fma(s128, ctx->gpr[10], qb));
            _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
        }
        a6 += 16u;
        a7 += 4u;
    }
    _mm_setcsr(saved);
}

static inline int spu_synth2_avx2_fma(void)
{
    static int have = -1;
    if (have < 0) have = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
    return have;
}
#endif /* x86-64 native */

static inline void spu_synth2_mix_run(spu_context* ctx, uint32_t a6, uint32_t a7, uint32_t k)
{
#ifdef SPU_SYNTH2_NATIVE_X86
    static int native = -1;
    if (native < 0) {
        const char* e = getenv("SYNTH2_MIX_NATIVE");
        native = !(e && e[0] == '0') && spu_synth2_avx2_fma();
    }
    if (native) { spu_synth2_mix_native(ctx, a6, a7, k); return; }
#endif
    spu_synth2_mix_portable(ctx, a6, a7, k);
}

static inline void spu_synth2_mix_passes(spu_context* ctx)
{
    static int on = -1;
    if (!spu_synth2_flag(&on, "SYNTH2_MIX")) return;
    if (g_spu_ls_rdiag != 0 || g_spu_ls_wdiag != 0) return;
    if (ctx->ls != ctx->ls_store) return;
    const uint32_t n = ctx->gpr[82]._u32[0] - ctx->gpr[8]._u32[0];
    if (n < 2u || n > 4096u) return;
    if ((ctx->gpr[7]._u32[0] & 3u) != 0) return;
    for (int j = 0; j < 4; j++)
        if (ctx->gpr[11]._u32[j] != 0x00010203u) return;

    const uint32_t k = n - 1u;            /* the final pass stays in the lifted loop */
    spu_synth2_mix_run(ctx, ctx->gpr[6]._u32[0], ctx->gpr[7]._u32[0], k);
    for (int j = 0; j < 4; j++) {
        ctx->gpr[6]._u32[j] += 16u * k;
        ctx->gpr[7]._u32[j] += 4u * k;
        ctx->gpr[8]._u32[j] += k;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* SPU_SYNTH2_FAST_H */
