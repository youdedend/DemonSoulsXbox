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
 *   SYNTH2_RAMP=0 / SYNTH2_MIX=0 turn each off (default on). SYNTH2_MIX_NATIVE=0 selects the portable mixer.
 *   The inputs must be word aligned and the LS diagnostics must be off (g_spu_ls_rdiag / g_spu_ls_wdiag == 0).
 *
 * The diagnostic gates start at -1 and the first quadword LS access settles them. Until then the fast path
 * stays off (the lifted loop runs), so the first pass is never skipped on an unknown diagnostic state.
 *
 * Reference semantics.
 *   - Ramp: the ops the lifted code calls (spu_fa, spu_fm, spu_fcgt, spu_selb). In SPU_FAST_AUDIO_FLOAT builds
 *     those are the fast SSE ops, and the ramp uses the same ones, so it matches its TU exactly.
 *   - Mix: the exact helper spu_fma_ref in both build modes. The x86-64 AVX2+FMA path uses round-toward-zero
 *     fused multiply-adds (one truncation; denormal inputs and results read as zero under MXCSR FTZ|DAZ), so it
 *     equals spu_fma_ref. In SPU_FAST_AUDIO_FLOAT builds that is the exact result, which can differ by an ulp
 *     from the plain-SSE spu_fma the lifted loop would otherwise run; the output is 16-bit PCM.
 *
 * Mixer, x86-64 AVX2+FMA: both buses (0x1000 and 0xC00) go through one 8-lane fused multiply-add per pass.
 * The LS bytes are big-endian; _mm256_shuffle_epi8 byte-swaps them in place. Overflow, NaN and Inf in any lane
 * send the whole pass to spu_fma_ref with the default MXCSR. Exponent-0 results are returned as +0.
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

/* One pass with the exact helper: the two quadwords in the order the lifted code runs them. */
static inline void spu_synth2_mix_exact_pass(spu_context* ctx, uint32_t pa, uint32_t pb, uint32_t sbits)
{
    const u128 s = spu_splat_u32(sbits);
    spu_ls_write128(ctx, pa, spu_fma_ref(s, ctx->gpr[9], spu_ls_read128(ctx, pa)));
    spu_ls_write128(ctx, pb, spu_fma_ref(s, ctx->gpr[10], spu_ls_read128(ctx, pb)));
}

/* The portable loop (any host): exact helper, one pass at a time. */
static inline void spu_synth2_mix_portable(spu_context* ctx, uint32_t a6, uint32_t a7, uint32_t k)
{
    for (uint32_t p = 0; p < k; p++) {
        const uint32_t sbits = spu_ls_read32(ctx, a7);
        const uint32_t pa = (a6 + 0x1000u) & SPU_SYNTH2_LS_QUAD_MASK;
        const uint32_t pb = (a6 + 0xC00u) & SPU_SYNTH2_LS_QUAD_MASK;
        spu_synth2_mix_exact_pass(ctx, pa, pb, sbits);
        a6 += 16u;
        a7 += 4u;
    }
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
#define SPU_SYNTH2_NATIVE_X86 1
#include <immintrin.h>
#include <xmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif

/* RZ 0x6000 | FTZ 0x8000 | DAZ 0x0040 | all exceptions masked 0x1F80. */
#define SPU_SYNTH2_MXCSR_FAST 0xFFC0u

/* Byte swap of each 32-bit word inside both 128-bit halves (the LS is big-endian; this is its own inverse). */
#define SPU_SYNTH2_BSWAP256()                                                                                      \
    _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,                                         \
                     3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)

/* AVX2 and FMA usable: CPUID bits, and the OS saves the YMM state (XCR0 bits 1 and 2). No __builtin_cpu_supports,
 * so no __cpu_model reference (clang-cl UWP links without it). */
static inline int spu_synth2_avx2_fma(void)
{
    static int have = -1;
    if (have < 0) {
        int ok = 0;
#if defined(_MSC_VER)
        int r0[4], r1[4], r7[4];
        __cpuid(r0, 0);
        if (r0[0] >= 7) {
            __cpuid(r1, 1);
            __cpuidex(r7, 7, 0);
            const unsigned c1 = (unsigned)r1[2];
            const int osxsave = (c1 >> 27) & 1, avx = (c1 >> 28) & 1, fma = (c1 >> 12) & 1;
            const int avx2 = ((unsigned)r7[1] >> 5) & 1;
            if (osxsave && avx && fma && avx2) {
#if defined(__clang__)
                unsigned lo, hi;
                __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
                ok = ((lo & 6u) == 6u);
#else
                ok = ((_xgetbv(0) & 6ull) == 6ull);
#endif
            }
        }
#else
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (__get_cpuid_max(0, 0) >= 7u && __get_cpuid(1, &a, &b, &c, &d)) {
            const int osxsave = (c >> 27) & 1, avx = (c >> 28) & 1, fma = (c >> 12) & 1;
            unsigned a7 = 0, b7 = 0, c7 = 0, d7 = 0;
            __cpuid_count(7, 0, a7, b7, c7, d7);
            const int avx2 = (b7 >> 5) & 1;
            if (osxsave && avx && fma && avx2) {
                unsigned lo, hi;
                __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
                ok = ((lo & 6u) == 6u);
            }
        }
#endif
        have = ok;
    }
    return have;
}

/* One pass, both buses in 8 lanes. Lanes 0..3 are the 0x1000 quad (gain gpr[9]), lanes 4..7 the 0xC00 quad
 * (gain gpr[10]). Both quads are read before either is written: they never overlap (the bases differ by
 * 0x400 mod the LS size), so this matches the lifted order. Returns 0 when any lane overflows, is NaN or Inf,
 * and then the pass is redone with spu_fma_ref. */
__attribute__((noinline, target("avx2,fma"))) static void spu_synth2_mix_native(spu_context* ctx, uint32_t a6,
                                                                                uint32_t a7, uint32_t k)
{
    const unsigned int saved = _mm_getcsr();
    const __m256 g = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(ctx->gpr[9]._f32)),
                                          _mm_loadu_ps(ctx->gpr[10]._f32), 1);
    const __m256i bs = SPU_SYNTH2_BSWAP256();
    uint8_t* const ls = ctx->ls;
    _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
    for (uint32_t p = 0; p < k; p++) {
        const uint32_t sbits = spu_ls_read32(ctx, a7);
        float sf;
        memcpy(&sf, &sbits, 4);
        const uint32_t pa = (a6 + 0x1000u) & SPU_SYNTH2_LS_QUAD_MASK;
        const uint32_t pb = (a6 + 0xC00u) & SPU_SYNTH2_LS_QUAD_MASK;
        const __m256i raw = _mm256_inserti128_si256(
            _mm256_castsi128_si256(_mm_loadu_si128((const __m128i*)(ls + pa))),
            _mm_loadu_si128((const __m128i*)(ls + pb)), 1);
        const __m256 av = _mm256_castsi256_ps(_mm256_shuffle_epi8(raw, bs));
        const __m256 rv = _mm256_fmadd_ps(_mm256_set1_ps(sf), g, av);
        __m256i bits = _mm256_castps_si256(rv);
        /* |r| > 0x7F7FFFFE: overflow (>= FLT_MAX), Inf or NaN in some lane. */
        const __m256i absb = _mm256_and_si256(bits, _mm256_set1_epi32(0x7FFFFFFF));
        const __m256i bad = _mm256_cmpgt_epi32(absb, _mm256_set1_epi32(0x7F7FFFFE));
        if (_mm256_movemask_ps(_mm256_castsi256_ps(bad)) == 0) {
            /* Exponent 0 (zero or denormal result): +0. */
            const __m256i expz = _mm256_cmpeq_epi32(_mm256_and_si256(bits, _mm256_set1_epi32(0x7F800000)),
                                                    _mm256_setzero_si256());
            bits = _mm256_andnot_si256(expz, bits);
            const __m256i out = _mm256_shuffle_epi8(bits, bs);
            _mm_storeu_si128((__m128i*)(ls + pa), _mm256_castsi256_si128(out));
            _mm_storeu_si128((__m128i*)(ls + pb), _mm256_extracti128_si256(out, 1));
        } else {
            _mm_setcsr(saved);
            spu_synth2_mix_exact_pass(ctx, pa, pb, sbits);   /* the LS is not yet written for this pass */
            _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
        }
        a6 += 16u;
        a7 += 4u;
    }
    _mm_setcsr(saved);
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
    if ((ctx->gpr[7]._u32[0] & 3) != 0) return;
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
