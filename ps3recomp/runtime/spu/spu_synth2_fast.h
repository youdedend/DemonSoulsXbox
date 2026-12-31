/*
 * spu_synth2_fast.h - native passes for two loops of the lifted synth2 SPU image (NOTES fix 152).
 *
 *   spu_synth2_ramp_passes(ctx)  gain ramp at 00002C20: one LS word multiplied by a gain per pass
 *   spu_synth2_mix_passes(ctx)   voice-to-bus pan mixer at 000063C8: two quadword fused multiply-adds per pass
 *   spu_synth2_resample_passes(ctx)  resampler at 1090 -> 1120 -> FB0 -> 1090: one output sample per pass
 *                                (native x86-64 AVX2+FMA loop, then the portable loop; see the resampler section)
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
#include "spu_synth2_stats.h"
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

/* ---- settled gain ramp tail (x86-64 AVX2): 8 words per iteration -------------------------------------------------
 * Every word in the tail is multiplied by the same gain g, so each lane is the exact spu_fm of that word. The
 * exact path (SPU_SYNTH2_RAMP_FAST_OPS 0) runs the multiply as RZ | FTZ | DAZ and falls back to the portable loop
 * for any block with an overflow, Inf or NaN lane (those blocks are not stored), or a denormal / non-finite gain.
 * Exponent-0 results are +0, as spu_fm returns them. In SPU_FAST_AUDIO_FLOAT builds with AVX2, spu_fm is
 * _mm_mul_ps under the caller's MXCSR, so the vector loop is the same instruction and needs no fix-ups.
 * The one known exception is in those fast-float builds only: when both operands are NaN, the NaN payload that
 * comes out depends on operand order (IEEE leaves it open). Every other bit matches; test_spu_synth2_fast counts
 * the NaN-payload cases and skips the full compare only for ramp cases that start with a NaN gain or coefficient. */
#if defined(SPU_FAST_AUDIO_FLOAT) && defined(__AVX2__) && !defined(SPU_SCALAR_HELPERS)
#define SPU_SYNTH2_RAMP_FAST_OPS 1
#else
#define SPU_SYNTH2_RAMP_FAST_OPS 0
#endif

__attribute__((noinline, target("avx2,fma"))) static void spu_synth2_ramp_tail_native(spu_context* ctx, uint32_t lsa,
                                                                                   uint32_t count, uint32_t g)
{
    uint8_t* const ls = ctx->ls;
    const __m256i bs = SPU_SYNTH2_BSWAP256();
    float gf;
    memcpy(&gf, &g, 4);
    const __m256 vg = _mm256_set1_ps(gf);
    uint32_t i = 0;
#if !SPU_SYNTH2_RAMP_FAST_OPS
    const uint32_t gexp = (g >> 23) & 0xFFu, gman = g & 0x7FFFFFu;
    if (gexp == 0xFFu || (gexp == 0u && gman != 0u)) {          /* Inf / NaN / denormal gain: exact loop */
        spu_synth2_tail_mul(ctx, lsa, count, g);
        return;
    }
    const unsigned int saved = _mm_getcsr();
    _mm_setcsr(SPU_SYNTH2_MXCSR_FAST);
#endif
    while (count - i >= 8u) {
        const uint32_t a = (lsa + 4u * i) & SPU_LS_MASK & ~3u;
        if (a > SPU_LS_SIZE - 32u) break;                       /* the 32 bytes would wrap: exact loop below */
        const __m256i raw = _mm256_loadu_si256((const __m256i*)(ls + a));
        const __m256 v = _mm256_castsi256_ps(_mm256_shuffle_epi8(raw, bs));
        __m256i bits = _mm256_castps_si256(_mm256_mul_ps(v, vg));
#if !SPU_SYNTH2_RAMP_FAST_OPS
        /* |r| > 0x7F7FFFFE: overflow (>= FLT_MAX), Inf or NaN in some lane: this block goes to the exact loop. */
        const __m256i absb = _mm256_and_si256(bits, _mm256_set1_epi32(0x7FFFFFFF));
        const __m256i bad = _mm256_cmpgt_epi32(absb, _mm256_set1_epi32(0x7F7FFFFE));
        if (_mm256_movemask_ps(_mm256_castsi256_ps(bad)) != 0) break;
        const __m256i expz = _mm256_cmpeq_epi32(_mm256_and_si256(bits, _mm256_set1_epi32(0x7F800000)),
                                                _mm256_setzero_si256());
        bits = _mm256_andnot_si256(expz, bits);                 /* exponent 0 (zero or underflow): +0 */
#endif
        _mm256_storeu_si256((__m256i*)(ls + a), _mm256_shuffle_epi8(bits, bs));
        i += 8u;
    }
#if !SPU_SYNTH2_RAMP_FAST_OPS
    _mm_setcsr(saved);
#endif
    if (i < count) spu_synth2_tail_mul(ctx, lsa + 4u * i, count - i, g);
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
    if (native) { spu_synth2_mix_native(ctx, a6, a7, k); g_spu_synth2_stats.mix_nat_passes += k; return; }
#endif
    spu_synth2_mix_portable(ctx, a6, a7, k);
    g_spu_synth2_stats.mix_port_passes += k;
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

/* ---- gain ramp (00002C20). Per pass:  T = fa(S, G);  G = selb(T, C, fcgt(T, C));  LS word *= G[0]. ----------
 * Entry registers: gpr[5] = G, gpr[7] = word address p0, gpr[8] = pass count n, gpr[9] = S, gpr[13] = C.
 * The passes before G settles run with the exact helpers (a few per call). The settled tail is one gain for
 * every remaining word: spu_synth2_ramp_tail, AVX2 when available (SYNTH2_RAMP_NATIVE=0 selects the portable loop). */
static inline int spu_synth2_ramp_native_on(void)
{
    static int on = -1;
    return spu_synth2_flag(&on, "SYNTH2_RAMP_NATIVE");
}

static inline void spu_synth2_ramp_tail(spu_context* ctx, uint32_t lsa, uint32_t count, uint32_t g)
{
#ifdef SPU_SYNTH2_NATIVE_X86
    if (count >= 8u && ctx->ls == ctx->ls_store && spu_synth2_ramp_native_on() && spu_synth2_avx2_fma()) {
        spu_synth2_ramp_tail_native(ctx, lsa, count, g);
        return;
    }
#endif
    spu_synth2_tail_mul(ctx, lsa, count, g);
}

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
        spu_synth2_ramp_tail(ctx, p0 + 4u * k, m - k, G._u32[0]);
    }
    ctx->gpr[5] = G;
    g_spu_synth2_stats.ramp_passes += m;
    for (int j = 0; j < 4; j++) {
        ctx->gpr[7]._u32[j] += 4u * m;
        ctx->gpr[8]._u32[j] -= m;
    }
}

/* ---- resampler: the lifted 1090 -> 1120 -> FB0 -> 1090 loop (one output sample per pass) --------------------
 *
 * spu_synth2_resample_passes(ctx) runs the passes that come back to 1090 in C, then the lifted code runs the
 * rest. SYNTH2_RESAMPLE: 0 = off, 1 = portable loop only, 2 / unset / other = native (x86-64 AVX2+FMA) then
 * portable. The native loop stops whenever it cannot prove a pass equal to the portable one, and the
 * portable loop continues from that state. SYNTH2_RESAMPLE=0 leaves the lifted passes alone.
 *
 * Both loops use spu_fa_ref (exact SPU semantics, unaffected by SPU_FAST_AUDIO_FLOAT) for the position, so
 * n89 matches the native step in both build modes. The native loop runs with MXCSR round-toward-zero | FTZ |
 * DAZ, so IEEE single-precision multiply / fused multiply-add equal the SPU's fm / fma (one truncation).
 * Lane 0 only: r89, r91, r88, r93 are splats (checked at entry). Lanes 1-3 of r13 / r7 are dead (the next
 * pass rewrites them before any read). Build flags: no global -mfma; the native function carries its own
 * target("avx2,fma") attribute and is noinline. */

/* Fix 59 (NOTES): the lifted byte-clear loop at 00000AC4 (synth2 clears 112 bytes of a voice block, one byte
 * per pass; ~30% of synth2 with many voices). Its passes are plain byte stores up to the last one, so this runs
 * every pass but the last (r5 .. 110) in C and advances r5 to match; the lifted code then runs the final pass
 * (r5 = 111) and the loop exit, so LS and every register leave the loop exactly as before.
 * Skipped while an LS write diagnostic is armed or r5 is past the last pass. SYNTH2_CLEAR=0 turns it off. */
static inline void spu_synth2_clear_passes(spu_context* ctx)
{
    static int on = -1;
    if (!spu_synth2_flag(&on, "SYNTH2_CLEAR")) return;
    const uint32_t r5 = ctx->gpr[5]._u32[0];
    if (r5 >= 111u || g_spu_ls_wdiag != 0) return;
    const uint32_t base = ctx->gpr[4]._u32[0];
    const uint8_t b = ctx->gpr[7]._u8[SPU_W(3)];          /* cbx inserts r7's preferred byte */
    for (uint32_t i = r5; i < 111u; i++) ctx->ls[(base + i) & SPU_LS_MASK] = b;
    const uint32_t k = 111u - r5;
    for (int j = 0; j < 4; j++) ctx->gpr[5]._u32[j] += k;
    g_spu_synth2_stats.clear_calls++;
    g_spu_synth2_stats.clear_bytes += k;
}

/* Hop gate: the pass would tail-call 1120 / 1090 / FB0 through SPU_DIRECT. Without tail calls, always 0. */
/* Resampler decline reasons: spu_synth2_rs_dec(i) records guard i and returns 0. 1..14: entry guards in the
 * native loop; 15..20: the first pass stopped (the lifted code runs it); 21: no AVX2+FMA on this host (the
 * native loop is not tried). */
#define SPU_SYNTH2_RS_DEC_NO_AVX2 21u
static inline unsigned spu_synth2_rs_dec(unsigned reason)
{
    g_spu_synth2_stats.rs_nat_declines++;
    g_spu_synth2_stats.rs_dec_reason[reason < 24u ? reason : 0u]++;
    return 0;
}

static inline int spu_synth2_hop_ok(const spu_context* ctx, uint32_t pc)
{
#ifdef SPU_DIRECT_TAILCALLS
    return g_spu_direct > 0 && ctx->steps && !g_spu_stack_reset_hint[(pc >> 2) & 1023u] &&
           !(ctx->int_enable && (ctx->event_status & ctx->event_mask));
#else
    (void)ctx; (void)pc;
    return 0;
#endif
}

/* The portable loop: the lifted statements of each pass, in their order. Returns the number of passes run. */
static unsigned spu_synth2_resample_portable(spu_context* ctx)
{
    unsigned n = 0;
    for (;; n++) {
        /* does this pass come back to 1090? */
        if (ctx->gpr[85]._u32[0] == ctx->gpr[92]._u32[0] + 1u) return n;            /* r88: last sample -> 1260 */
        const u128 n89 = spu_fa_ref(ctx->gpr[93], ctx->gpr[89]);
        const u128 n65 = spu_cflts(n89, 165);
        const u128 n91 = spu_rotmai(n65, -8);
        const int32_t adv = (int32_t)(n91._u32[0] - ctx->gpr[91]._u32[0]);       /* r3 in 1120 (r11 = r91) */
        if (adv > 1) return n;                                                       /* FB0 -> 1178 / 11D4 / bulk */
        if (!spu_synth2_hop_ok(ctx, 0x1120) || !spu_synth2_hop_ok(ctx, 0x1090) || !spu_synth2_hop_ok(ctx, 0xFB0)) return n;
        if (adv == 1) {
            const uint32_t q = ctx->gpr[80]._u32[0] + 0x90;
            if (((ctx->gpr[81]._u32[0] ^ q) & SPU_LS_MASK & ~0xFu) == 0) return n;   /* output store hits it */
            if (spu_cgti(spu_ls_read128(ctx, q), 27)._u32[0] != 0) return n;        /* r66: refill -> 12B8 */
        }
        ctx->gpr[23] = spu_shli(ctx->gpr[88], 2);
        ctx->gpr[26] = spu_ls_read128(ctx, ctx->gpr[80]._u32[0] + 0xA0);
        ctx->gpr[28] = spu_sfi(ctx->gpr[88], 511);
        ctx->gpr[27] = spu_cwd(ctx->gpr[1], 12);
        ctx->gpr[25] = spu_sfi(ctx->gpr[88], 255);
        ctx->gpr[10] = spu_cwd(ctx->gpr[81], 0);
        ctx->gpr[22] = spu_shli(ctx->gpr[28], 2);
        ctx->gpr[11] = spu_shlqbyi(ctx->gpr[91], 0);
        ctx->gpr[8] = spu_a(ctx->gpr[23], ctx->gpr[90]);
        ctx->gpr[21] = spu_shli(ctx->gpr[25], 2);
        ctx->gpr[92] = spu_ai(ctx->gpr[92], 1);
        ctx->gpr[24] = spu_shufb(ctx->gpr[91], ctx->gpr[26], ctx->gpr[27]);
        ctx->gpr[17] = spu_a(ctx->gpr[22], ctx->gpr[90]);
        ctx->gpr[89] = n89;   /* spu_fa_ref(r93, r89), computed for the check */
        ctx->gpr[15] = spu_a(ctx->gpr[21], ctx->gpr[90]);
        ctx->gpr[88] = spu_ceq(ctx->gpr[85], ctx->gpr[92]);
        spu_ls_write128(ctx, ctx->gpr[80]._u32[0] + 0xA0, ctx->gpr[24]);
        ctx->gpr[20] = spu_ls_read128(ctx, ctx->gpr[8]._u32[0] + 0x400);
        ctx->gpr[18] = spu_ls_read128(ctx, ctx->gpr[23]._u32[0] + ctx->gpr[90]._u32[0]);
        ctx->gpr[16] = spu_ls_read128(ctx, ctx->gpr[22]._u32[0] + ctx->gpr[90]._u32[0]);
        ctx->gpr[5] = spu_ls_read128(ctx, ctx->gpr[21]._u32[0] + ctx->gpr[90]._u32[0]);
        ctx->gpr[12] = spu_ls_read128(ctx, ctx->gpr[81]._u32[0] + 0x0);
        ctx->gpr[19] = spu_rotqby(ctx->gpr[20], ctx->gpr[8]);
        ctx->gpr[14] = spu_rotqby(ctx->gpr[18], ctx->gpr[8]);
        ctx->gpr[4] = spu_rotqby(ctx->gpr[16], ctx->gpr[17]);
        ctx->gpr[9] = spu_rotqby(ctx->gpr[5], ctx->gpr[15]);
        /* the filter, lane 0 only */
        { const uint32_t f84 = spu__fm_any(ctx->gpr[86]._u32[0], ctx->gpr[19]._u32[0]);
          const uint32_t f13 = spu__fma_any(ctx->gpr[87]._u32[0], ctx->gpr[14]._u32[0], f84, 0, 0);
          const uint32_t f7 = spu__fma_any(ctx->gpr[82]._u32[0], ctx->gpr[4]._u32[0], f13, 0, 0);
          ctx->gpr[84]._u32[0] = f84; ctx->gpr[13]._u32[0] = f13; ctx->gpr[7]._u32[0] = f7;
          ctx->gpr[3]._u32[0] = spu__fma_any(ctx->gpr[83]._u32[0], ctx->gpr[9]._u32[0], f7, 0, 0); }
        ctx->gpr[91] = spu_shufb(ctx->gpr[3], ctx->gpr[12], ctx->gpr[10]);
        spu_ls_write128(ctx, ctx->gpr[81]._u32[0] + 0x0, ctx->gpr[91]);
        /* r88 is 0 here: checked before the pass */
        ctx->gpr[81] = spu_ai(ctx->gpr[81], 4);
        ctx->gpr[84] = spu_shlqbyi(ctx->gpr[82], 0);
        /* -> 1120 */
        ctx->gpr[65] = n65;   /* spu_cflts(r89, 165) */
        ctx->gpr[91] = n91;   /* spu_rotmai(r65, -8) */
        ctx->gpr[88] = spu_andi(ctx->gpr[65], 255);
        ctx->gpr[3] = spu_sf(ctx->gpr[11], ctx->gpr[91]);
        ctx->gpr[64] = spu_ceqi(ctx->gpr[3], 1);
        if (ctx->gpr[64]._u32[0] == 0) {   /* -> FB0 (r3 <= 0 here) -> 1090 */
            ctx->gpr[75] = spu_ceqi(ctx->gpr[3], 2);
            ctx->gpr[18] = spu_ceqi(ctx->gpr[3], 3);
            ctx->gpr[43] = spu_cgti(ctx->gpr[3], 3);
            continue;
        }
        ctx->gpr[5] = spu_ls_read128(ctx, ctx->gpr[80]._u32[0] + 0x90);
        ctx->gpr[66] = spu_cgti(ctx->gpr[5], 27);
        /* r66 is 0 here: checked before the pass */
        ctx->gpr[70] = spu_shli(ctx->gpr[5], 2);
        ctx->gpr[71] = spu_cwd(ctx->gpr[1], 0);
        ctx->gpr[72] = spu_ai(ctx->gpr[5], 1);
        ctx->gpr[87] = spu_shlqbyi(ctx->gpr[86], 0);
        ctx->gpr[86] = spu_ori(ctx->gpr[82], 0);
        ctx->gpr[82] = spu_shlqbyi(ctx->gpr[83], 0);
        ctx->gpr[68] = spu_a(ctx->gpr[70], ctx->gpr[80]);
        ctx->gpr[69] = spu_shufb(ctx->gpr[72], ctx->gpr[5], ctx->gpr[71]);
        ctx->gpr[67] = spu_ls_read128(ctx, ctx->gpr[68]._u32[0] + 0x10);
        spu_ls_write128(ctx, ctx->gpr[80]._u32[0] + 0x90, ctx->gpr[69]);
        ctx->gpr[83] = spu_rotqby(ctx->gpr[67], ctx->gpr[68]);
        /* -> 1090 */
    }
}

#if defined(SPU_SYNTH2_NATIVE_X86)

static inline uint32_t spu_synth2_rs_lw(const uint8_t* ls, uint32_t a)
{
    uint32_t w; memcpy(&w, ls + (a & (SPU_LS_MASK & ~3u)), 4); return SPU_BSWAP32(w);
}
static inline void spu_synth2_rs_sw(uint8_t* ls, uint32_t a, uint32_t v)
{
    v = SPU_BSWAP32(v); memcpy(ls + (a & (SPU_LS_MASK & ~3u)), &v, 4);
}
static inline u128 spu_synth2_rs_splat(uint32_t v) { u128 r; r._u32[0] = r._u32[1] = r._u32[2] = r._u32[3] = v; return r; }
static inline int spu_synth2_rs_is_splat(u128 v)
{
    return v._u32[0] == v._u32[1] && v._u32[0] == v._u32[2] && v._u32[0] == v._u32[3];
}
static inline u128 spu_synth2_rs_addk(u128 v, uint32_t k) { for (int i = 0; i < 4; i++) v._u32[i] += k; return v; }
static inline u128 spu_synth2_rs_with(u128 v, unsigned i, uint32_t w) { v._u32[i & 3u] = w; return v; }
static inline int spu_synth2_rs_ovl(uint32_t a, uint32_t n, uint32_t b, uint32_t m) { return a < b + m && b < a + n; }
static inline int spu_synth2_rs_samp_ok(uint32_t s) { return (s & 0x7FFFFFFFu) < 0x5F000000u; }   /* |s| < 2^63 */
static inline float spu_synth2_rs_bf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint32_t spu_synth2_rs_fb(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
/* -0 -> +0, as an integer test (the empty asm keeps the compiler from making it a float compare) */
static inline uint32_t spu_synth2_rs_canon(uint32_t w) { __asm__("" : "+r"(w)); return (w & 0x7FFFFFFFu) ? w : 0u; }
/* the rounding-sensitive ops: asm volatile, so they stay inside the RZ window */
static inline float spu_synth2_rs_mul(float a, float b) { __asm__ volatile("vmulss %1, %0, %0" : "+x"(a) : "x"(b)); return a; }
static inline float spu_synth2_rs_fma(float a, float b, float c)
{
    __asm__ volatile("vfmadd231ss %2, %1, %0" : "+x"(c) : "x"(a), "x"(b)); return c;
}
static inline uint32_t spu_synth2_rs_mxcsr_get(void) { uint32_t v; __asm__ volatile("stmxcsr %0" : "=m"(v)); return v; }
static inline void spu_synth2_rs_mxcsr_set(uint32_t v) { __asm__ volatile("ldmxcsr %0" : : "m"(v) : "memory"); }
/* r83 as an advance leaves it: rotqby(LS quad at r68 + 0x10, r68), r68 = r80 + 4 * idx */
static inline u128 spu_synth2_rs_fifo(const spu_context* ctx, uint32_t r80, uint32_t idx)
{
    const uint32_t r68 = r80 + 4u * idx;
    return spu_rotqby(spu_ls_read128(ctx, r68 + 0x10u), spu_synth2_rs_splat(r68));
}

/* The native loop. Returns the number of passes run (0 = nothing done, state untouched). */
__attribute__((noinline, target("avx2,fma")))
static unsigned spu_synth2_resample_native(spu_context* ctx)
{
    u128* const g = ctx->gpr;
    if (g_spu_ls_rdiag | g_spu_ls_wdiag) return spu_synth2_rs_dec(1);
    if (ctx->ls != ctx->ls_store) return spu_synth2_rs_dec(2);
    if (!spu_synth2_hop_ok(ctx, 0x1120) || !spu_synth2_hop_ok(ctx, 0x1090) || !spu_synth2_hop_ok(ctx, 0xFB0)) return spu_synth2_rs_dec(3);
    if (!spu_synth2_rs_is_splat(g[88]) || !spu_synth2_rs_is_splat(g[89]) ||
        !spu_synth2_rs_is_splat(g[91]) || !spu_synth2_rs_is_splat(g[93])) return spu_synth2_rs_dec(4);
    const uint32_t r80 = g[80]._u32[0], T = g[90]._u32[0], r1 = g[1]._u32[0], out0 = g[81]._u32[0];
    const uint32_t m = g[85]._u32[0] - g[92]._u32[0] - 1u;         /* passes before the r88 exit */
    if (m == 0 || m > 4096u) return spu_synth2_rs_dec(5);
    if ((r80 & 3u) | (T & 3u) | (r1 & 0xCu) | (out0 & 3u)) return spu_synth2_rs_dec(6);
    if (r80 > SPU_LS_SIZE - 0xB0u || T > SPU_LS_SIZE - 0x810u || out0 > SPU_LS_SIZE - 16u - 4u * m) return spu_synth2_rs_dec(7);
    const uint32_t qA0 = (r80 + 0xA0u) & ~15u, q90 = (r80 + 0x90u) & ~15u, qT = T & ~15u;
    const uint32_t oq = out0 & ~15u, on = ((out0 + 4u * m + 15u) & ~15u) - oq;
    if (spu_synth2_rs_ovl(oq, on, qT, 0x810u) || spu_synth2_rs_ovl(oq, on, (r80 + 0x10u) & ~15u, 0x90u) ||
        spu_synth2_rs_ovl(oq, on, qA0, 16u) || spu_synth2_rs_ovl(oq, on, q90, 16u) ||
        spu_synth2_rs_ovl(qT, 0x810u, qA0, 16u) || spu_synth2_rs_ovl(qT, 0x810u, q90, 16u)) return spu_synth2_rs_dec(8);
    const uint32_t step = g[93]._u32[0], pos0 = g[89]._u32[0];
    const uint32_t es = step >> 23 & 0xFFu, ep = pos0 >> 23 & 0xFFu;
    if ((step | pos0) >> 31) return spu_synth2_rs_dec(9);                                /* +0 or positive only */
    if (step && (es == 0 || es == 255)) return spu_synth2_rs_dec(10);
    if (pos0 && (ep == 0 || ep == 255)) return spu_synth2_rs_dec(10);
    if (step && pos0 && (ep > es + 29u || es > ep + 29u)) return spu_synth2_rs_dec(11);
    double lim = 8388608.0;                                           /* cflts: pos * 256 < 2^31 */
    if (step && es < 120u) { const uint64_t b = (uint64_t)(es + 926u) << 52; memcpy(&lim, &b, 8); }  /* 2^(es-127+30) */
    uint32_t f = g[88]._u32[0];
    if (f > 255u) return spu_synth2_rs_dec(12);
    uint8_t* const ls = ctx->ls;
    uint32_t idx = spu_synth2_rs_lw(ls, q90);
    if ((int32_t)idx < 0) return spu_synth2_rs_dec(13);
    uint32_t h87 = g[87]._u32[0], h86 = g[86]._u32[0], h82 = g[82]._u32[0], h83 = g[83]._u32[0];
    if (!spu_synth2_rs_samp_ok(h87) || !spu_synth2_rs_samp_ok(h86) || !spu_synth2_rs_samp_ok(h82) || !spu_synth2_rs_samp_ok(h83)) return spu_synth2_rs_dec(14);
    const double dstep = step ? (double)spu_synth2_rs_bf(step) : 0.0;
    double dpos = pos0 ? (double)spu_synth2_rs_bf(pos0) : 0.0;
    uint32_t ip = g[91]._u32[0];
    const uint32_t a0w = qA0 + 12u, fifo = r80 + 0x10u;
    uint32_t a0cur = spu_synth2_rs_lw(ls, a0w), a0prev = 0, out = out0, old_out = 0, pf = 0, pip = 0, nadv = 0, nfb0 = 0;
    float f13 = 0.0f, f7 = 0.0f;
    const volatile uint32_t* const v_ie = &ctx->int_enable;
    const volatile uint32_t* const v_es = &ctx->event_status;
    const volatile uint32_t* const v_em = &ctx->event_mask;
    /* int_enable changes only through this SPU thread's own instructions, never from another thread: read once. */
    const uint32_t ie = *v_ie;
    unsigned k = 0;
    unsigned why = 0;                                              /* first-pass break reason */
    const uint32_t csr = spu_synth2_rs_mxcsr_get();
    spu_synth2_rs_mxcsr_set(csr | 0xE040u);                           /* RZ | FTZ | DAZ */
    for (; k < m; k++) {
        if (ie && (*v_es & *v_em)) { why = 15; break; }
        double np = dpos + dstep;
        { uint64_t u; memcpy(&u, &np, 8); u &= ~0x1FFFFFFFull; memcpy(&np, &u, 8); }   /* truncate to 24 bits */
        if (np >= lim) { why = 16; break; }
        const uint32_t fixed = (uint32_t)(int32_t)(np * 256.0);      /* cflts(r89, 165) */
        const uint32_t nip = (uint32_t)((int32_t)fixed >> 8), adv = nip - ip;
        if (adv > 1u) { why = 17; break; }                                           /* 2+ (or negative): portable */
        if (adv && (int32_t)idx > 27) { why = 18; break; }                           /* refill -> 12B8 */
        const uint32_t r8 = T + 4u * f, r17 = T + 4u * (511u - f), r15 = T + 4u * (255u - f);
        const uint32_t c19 = spu_synth2_rs_lw(ls, r8 + 0x400u), c14 = spu_synth2_rs_lw(ls, r8);
        const uint32_t c4 = spu_synth2_rs_lw(ls, r17), c9 = spu_synth2_rs_lw(ls, r15);
        const uint32_t snew = spu_synth2_rs_lw(ls, fifo + 4u * idx);
        if ((c19 | c14 | c4 | c9) & 0x40000000u) { why = 19; break; }              /* |c| >= 2 or exponent 255 */
        if (adv && !spu_synth2_rs_samp_ok(snew)) { why = 20; break; }
        /* 1090: the A0 word, the filter, the output word */
        a0prev = a0cur; a0cur = ip;                                   /* the A0 word is written after the loop */
        const float f84 = spu_synth2_rs_mul(spu_synth2_rs_bf(h86), spu_synth2_rs_bf(c19));
        f13 = spu_synth2_rs_fma(spu_synth2_rs_bf(h87), spu_synth2_rs_bf(c14), f84);
        f7 = spu_synth2_rs_fma(spu_synth2_rs_bf(h82), spu_synth2_rs_bf(c4), f13);
        const uint32_t f3 = spu_synth2_rs_canon(spu_synth2_rs_fb(spu_synth2_rs_fma(spu_synth2_rs_bf(h83), spu_synth2_rs_bf(c9), f7)));
        old_out = spu_synth2_rs_lw(ls, out); spu_synth2_rs_sw(ls, out, f3);
        out += 4u;
        /* 1120 (-> FB0 when adv == 0) */
        pf = f; pip = ip;
        dpos = np; ip = nip; f = fixed & 255u;
        if (adv) { h87 = h86; h86 = h82; h82 = h83; h83 = snew; }
        idx += adv; nadv += adv; nfb0 += adv ^ 1u;
    }
    spu_synth2_rs_mxcsr_set(csr);
    if (!k) return spu_synth2_rs_dec(why);
    /* The A0 word and the q90 index word, written once: neither a0w (inside qA0) nor q90 is read in the loop, and the
     * guards keep the output stores and the T table clear of both quads, so this matches a store per pass. */
    spu_synth2_rs_sw(ls, a0w, a0cur);
    spu_synth2_rs_sw(ls, q90, idx);
    /* write-back: what the lifted statements of the last pass leave */
    const uint32_t Ladv = ip - pip;
    u128 hv[8]; unsigned nh = 0;
    hv[nh++] = g[87]; hv[nh++] = g[86]; hv[nh++] = g[82]; hv[nh++] = g[83];
    const uint32_t na = nadv < 4u ? nadv : 4u;
    for (uint32_t j = 0; j < na; j++) hv[nh++] = spu_synth2_rs_fifo(ctx, r80, idx - na + j);
    const u128 H87 = hv[nh - 4], H86 = hv[nh - 3], H82 = hv[nh - 2], H83 = hv[nh - 1];
    const u128 R88in = spu_synth2_rs_splat(pf), R91in = spu_synth2_rs_splat(pip), R81in = spu_synth2_rs_addk(g[81], 4u * (k - 1u));
    g[23] = spu_shli(R88in, 2);
    g[26] = spu_synth2_rs_with(spu_ls_read128(ctx, qA0), 3, a0prev);
    g[28] = spu_sfi(R88in, 511);
    g[27] = spu_cwd(g[1], 12);
    g[25] = spu_sfi(R88in, 255);
    g[10] = spu_cwd(R81in, 0);
    g[22] = spu_shli(g[28], 2);
    g[11] = R91in;
    g[8] = spu_a(g[23], g[90]);
    g[21] = spu_shli(g[25], 2);
    g[92] = spu_synth2_rs_addk(g[92], k);
    g[24] = spu_shufb(R91in, g[26], g[27]);
    g[17] = spu_a(g[22], g[90]);
    g[89] = spu_synth2_rs_splat(dpos == 0.0 ? 0u : spu_synth2_rs_fb((float)dpos));   /* 24-bit value: exact */
    g[15] = spu_a(g[21], g[90]);
    g[20] = spu_ls_read128(ctx, g[8]._u32[0] + 0x400);
    g[18] = spu_ls_read128(ctx, g[23]._u32[0] + g[90]._u32[0]);
    g[16] = spu_ls_read128(ctx, g[22]._u32[0] + g[90]._u32[0]);
    g[5] = spu_ls_read128(ctx, g[21]._u32[0] + g[90]._u32[0]);
    g[12] = spu_synth2_rs_with(spu_ls_read128(ctx, R81in._u32[0]), R81in._u32[0] >> 2, old_out);
    g[19] = spu_rotqby(g[20], g[8]);
    g[14] = spu_rotqby(g[18], g[8]);
    g[4] = spu_rotqby(g[16], g[17]);
    g[9] = spu_rotqby(g[5], g[15]);
    g[13]._u32[0] = spu_synth2_rs_canon(spu_synth2_rs_fb(f13));       /* lanes 1-3: dead */
    g[7]._u32[0] = spu_synth2_rs_canon(spu_synth2_rs_fb(f7));
    g[81] = spu_synth2_rs_addk(g[81], 4u * k);
    g[84] = Ladv ? H86 : H82;                                         /* r82 before L's shift */
    g[65] = spu_synth2_rs_splat((ip << 8) + f);
    g[91] = spu_synth2_rs_splat(ip);
    g[88] = spu_synth2_rs_splat(f);
    g[3] = spu_synth2_rs_splat(Ladv);
    g[64] = spu_synth2_rs_splat(Ladv ? 0xFFFFFFFFu : 0u);
    if (nfb0) { g[75] = spu_synth2_rs_splat(0); g[43] = spu_synth2_rs_splat(0); }
    if (!Ladv) g[18] = spu_synth2_rs_splat(0);
    if (nadv) {                                                       /* the last advance's 1120 */
        const u128 r5a = spu_synth2_rs_with(spu_ls_read128(ctx, q90), 0, idx - 1u);
        if (Ladv) g[5] = r5a;
        g[66] = spu_cgti(r5a, 27);
        g[70] = spu_shli(r5a, 2);
        g[71] = spu_cwd(g[1], 0);
        g[72] = spu_ai(r5a, 1);
        g[68] = spu_a(g[70], g[80]);
        g[69] = spu_shufb(g[72], r5a, g[71]);
        g[67] = spu_ls_read128(ctx, g[68]._u32[0] + 0x10);
    }
    g[87] = H87; g[86] = H86; g[82] = H82; g[83] = H83;
    g_spu_synth2_stats.rs_nat_passes += k;
    return k;
}

#endif /* SPU_SYNTH2_NATIVE_X86 */

/* SYNTH2_RESAMPLE: 0 off, 1 portable only, unset or any other value: native, then portable. Settled on the
 * first call. The LS diagnostics and the lifted loop's own checks make the fast path decline; the portable
 * loop then runs the same passes as the lifted code. */
static inline void spu_synth2_resample_passes(spu_context* ctx)
{
    static int mode = -1;   /* 0 off, 1 portable, 2 native + portable */
    if (mode < 0) {
        const char* e = getenv("SYNTH2_RESAMPLE");
        if (e && e[0] == '0' && e[1] == 0) mode = 0;
        else if (e && e[0] == '1' && e[1] == 0) mode = 1;
        else mode = 2;
#ifndef SPU_SYNTH2_NATIVE_X86
        if (mode == 2) mode = 1;
#endif
    }
    if (mode == 0) return;
#ifdef SPU_SYNTH2_NATIVE_X86
    if (mode == 2) {
        if (spu_synth2_avx2_fma()) (void)spu_synth2_resample_native(ctx);
        else (void)spu_synth2_rs_dec(SPU_SYNTH2_RS_DEC_NO_AVX2);   /* portable only on this host */
    }
#endif
    g_spu_synth2_stats.rs_port_passes += spu_synth2_resample_portable(ctx);
}

#ifdef __cplusplus
}
#endif

#endif /* SPU_SYNTH2_FAST_H */
