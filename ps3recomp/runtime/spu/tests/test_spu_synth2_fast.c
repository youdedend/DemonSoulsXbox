/* test_spu_synth2_fast.c - spu_synth2_fast.h (NOTES fix 152) against the reference loops.
 *
 * The reference is the per-pass loop the lifted code runs: spu_fa / spu_selb / spu_fcgt / spu_fm (or spu__fm_any
 * for the word), spu_fma, spu_ls_read32/write32, spu_ls_read128/write128, one pass at a time, to the end of the loop.
 * The fast path runs its passes, then the same reference loop finishes the rest (the lifted final pass). The
 * registers and the whole local store must then match the all-reference run bit for bit.
 *
 * Randomized cases (>= 10,000 per pass kind) mix normal, near-1, exponent 253/254 (overflow candidates), FLT_MAX
 * neighbours, Inf, NaN, subnormals, zeros and tiny values, unaligned and guarded inputs, and diagnostics armed.
 * The mix runs the dispatcher, the explicit native (x86-64 AVX2 + FMA, MXCSR RZ) variant and the portable variant
 * separately. Kill switches are checked in their own processes (the env value is cached on the first call):
 *   test_spu_synth2_fast            full run
 *   test_spu_synth2_fast ramp-off   SYNTH2_RAMP=0 must leave ramp state untouched
 *   test_spu_synth2_fast mix-off    SYNTH2_MIX=0 must leave mix state untouched
 */
#include "spu_synth2_fast.h"
#include "../../../tests/spu_ls_watch_fixture.h"
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; if (fails < 40) printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd64(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17; return rng_state; }
static uint32_t rnd32(void) { return (uint32_t)rnd64(); }

/* A float bit pattern from one of the classes listed in the header comment. */
static uint32_t float_bits(void)
{
    const uint32_t s = rnd32() & 0x80000000u, m = rnd32() & 0x7FFFFFu;
    switch (rnd32() % 12) {
    case 0: case 1: case 2: { const uint32_t e = 1u + rnd32() % 254u; return s | (e << 23) | m; }   /* normal */
    case 3: { const uint32_t e = 126u + rnd32() % 5u; return s | (e << 23) | m; }                   /* near 1 */
    case 4: { const uint32_t e = 253u + rnd32() % 2u; return s | (e << 23) | m; }                   /* overflow */
    case 5: return s | m;                                                                             /* subnormal / zero */
    case 6: return s;                                                                                 /* +-0 */
    case 7: return s | (0x7F7FFFFFu - rnd32() % 4u);                                                  /* FLT_MAX region */
    case 8: return s | 0x7F800000u | ((rnd32() % 3u) ? 0u : m);                                       /* Inf / NaN */
    case 9: { const uint32_t e = 1u + rnd32() % 20u; return s | (e << 23) | m; }                    /* tiny normal */
    case 10: return rnd32() & 0xFFFFFFFFu;                                                             /* any bits */
    default: { const uint32_t e = 124u + rnd32() % 8u; return s | (e << 23) | m; }                   /* around 2^-3..2^4 */
    }
}

static void set_word_be(spu_context* ctx, uint32_t lsa, uint32_t v) { spu_ls_write32(ctx, lsa, v); }

/* ---- reference passes (the lifted loop body, one pass each) ------------------------------------------------ */

/* 00002C20: T = fa(S,G); G = selb(T, C, fcgt(T,C)); LS word at p0 *= G[0]; p0 += 4; n -= 1. */
static void ref_ramp_pass(spu_context* ctx)
{
    const u128 S = ctx->gpr[9], C = ctx->gpr[13];
    const u128 T = spu_fa(S, ctx->gpr[5]);
    ctx->gpr[5] = spu_selb(T, C, spu_fcgt(T, C));
    const uint32_t a = ctx->gpr[7]._u32[0] & SPU_LS_MASK & ~3u;
    const uint32_t v = spu_ls_read32(ctx, a);
    spu_ls_write32(ctx, a, spu_fm(spu_splat_u32(v), spu_splat_u32(ctx->gpr[5]._u32[0]))._u32[0]);
    for (int j = 0; j < 4; j++) { ctx->gpr[7]._u32[j] += 4u; ctx->gpr[8]._u32[j] -= 1u; }
}

static void ref_ramp_all(spu_context* ctx)
{
    while (ctx->gpr[8]._u32[0] != 0u) ref_ramp_pass(ctx);
}

/* 000063C8: s = BE float at a7; LS[a6+0x1000] = fma(s, g9, LS[..]); LS[a6+0xC00] = fma(s, g10, LS[..]);
 * a6 += 16; a7 += 4; counter += 1. */
static void ref_mix_pass(spu_context* ctx)
{
    const u128 s = spu_splat_u32(spu_ls_read32(ctx, ctx->gpr[7]._u32[0]));
    const uint32_t pa = (ctx->gpr[6]._u32[0] + 0x1000u) & SPU_SYNTH2_LS_QUAD_MASK;
    spu_ls_write128(ctx, pa, spu_fma_ref(s, ctx->gpr[9], spu_ls_read128(ctx, pa)));
    const uint32_t pb = (ctx->gpr[6]._u32[0] + 0xC00u) & SPU_SYNTH2_LS_QUAD_MASK;
    spu_ls_write128(ctx, pb, spu_fma_ref(s, ctx->gpr[10], spu_ls_read128(ctx, pb)));
    for (int j = 0; j < 4; j++) { ctx->gpr[6]._u32[j] += 16u; ctx->gpr[7]._u32[j] += 4u; ctx->gpr[8]._u32[j] += 1u; }
}

static void ref_mix_all(spu_context* ctx)
{
    while (ctx->gpr[8]._u32[0] != ctx->gpr[82]._u32[0]) ref_mix_pass(ctx);
}

/* The fast path's register effect for an explicit variant (mirrors spu_synth2_mix_passes, after its guards). */
static void mix_variant(spu_context* ctx, int which)
{
    const uint32_t n = ctx->gpr[82]._u32[0] - ctx->gpr[8]._u32[0];
    const uint32_t k = n - 1u;
    const uint32_t a6 = ctx->gpr[6]._u32[0], a7 = ctx->gpr[7]._u32[0];
#ifdef SPU_SYNTH2_NATIVE_X86
    if (which == 0) spu_synth2_mix_native(ctx, a6, a7, k);
    else
#endif
    spu_synth2_mix_portable(ctx, a6, a7, k);
    for (int j = 0; j < 4; j++) {
        ctx->gpr[6]._u32[j] += 16u * k;
        ctx->gpr[7]._u32[j] += 4u * k;
        ctx->gpr[8]._u32[j] += k;
    }
}

/* ---- state helpers ------------------------------------------------------------------------------------------ */

static spu_context* new_ctx(void)
{
    spu_context* c = (spu_context*)calloc(1, sizeof(spu_context));
    c->ls = c->ls_store;
    return c;
}

static void copy_ctx(spu_context* dst, const spu_context* src)
{
    /* LS and registers only; the ls pointer stays at this context's store. */
    memcpy(dst->ls_store, src->ls_store, sizeof dst->ls_store);
    memcpy(dst->gpr, src->gpr, sizeof dst->gpr);
}

static int same_state(const spu_context* a, const spu_context* b)
{
    return memcmp(a->ls_store, b->ls_store, sizeof a->ls_store) == 0 && memcmp(a->gpr, b->gpr, sizeof a->gpr) == 0;
}

/* ---- ramp ---------------------------------------------------------------------------------------------------- */

static void make_ramp_case(spu_context* base, spu_context* c, int* out_n, uint32_t* out_p0)
{
    copy_ctx(c, base);
    uint32_t n;
    switch (rnd32() % 10u) {
    case 0: n = rnd32() % 2u; break;                      /* 0 or 1: guard */
    case 1: n = 0x4001u; break;                           /* above the cap: guard */
    case 2: n = 2u + rnd32() % 4u; break;                 /* short */
    default: n = 2u + rnd32() % 600u; break;
    }
    uint32_t p0 = (rnd32() & (SPU_LS_MASK & ~3u));
    if (rnd32() % 8u == 0) p0 = (SPU_LS_MASK - 4u * (n % 64u)) & ~3u;   /* wraps at the LS end */
    if (rnd32() % 10u == 0) p0 |= 1u + rnd32() % 3u;                    /* unaligned: guard */
    const uint32_t mode = rnd32() % 4u;
    for (int j = 0; j < 4; j++) c->gpr[8]._u32[j] = n;
    c->gpr[7] = spu_splat_u32(p0);
    c->gpr[9] = spu_splat_u32(float_bits());
    c->gpr[13] = spu_splat_u32(float_bits());
    c->gpr[5] = spu_splat_u32(float_bits());
    if (mode == 0) {                                      /* per-lane values */
        for (int j = 0; j < 4; j++) { c->gpr[9]._u32[j] = float_bits(); c->gpr[13]._u32[j] = float_bits(); c->gpr[5]._u32[j] = float_bits(); }
    }
    if (mode == 1) {                                      /* settles quickly: C well above anything reachable */
        for (int j = 0; j < 4; j++) { c->gpr[13]._u32[j] = 0x7F000000u; c->gpr[9]._u32[j] = 0x3F800000u; }
    }
    *out_n = (int)n;
    *out_p0 = p0;
}

static spu_context *gF, *gR, *gN, *gP, *gB;

static void release_ctxs(void)
{
    free(gF); free(gR); free(gN); free(gP); free(gB);
    gF = gR = gN = gP = gB = NULL;
}

static void run_ramp_case(spu_context* base, int* ncase)
{
    if (!gF) gF = new_ctx();
    if (!gR) gR = new_ctx();
    spu_context *F = gF, *R = gR;
    int n; uint32_t p0;
    make_ramp_case(base, F, &n, &p0);
    copy_ctx(R, F);
    const int guarded = (n < 2 || n > 0x4000 || (p0 & 3u));
    spu_context* snap = new_ctx();
    copy_ctx(snap, F);

    spu_synth2_ramp_passes(F);
    if (guarded) CHECK(same_state(F, snap));          /* guard: no state change at all */
    while (F->gpr[8]._u32[0] != 0u) ref_ramp_pass(F); /* the lifted loop's remaining passes */
    ref_ramp_all(R);
    CHECK(same_state(F, R));
    (*ncase)++;
    free(snap);
}

/* ---- mix ----------------------------------------------------------------------------------------------------- */

static void make_mix_case(spu_context* base, spu_context* c)
{
    copy_ctx(c, base);
    uint32_t n;
    switch (rnd32() % 10u) {
    case 0: n = rnd32() % 2u; break;                       /* 0 or 1: guard */
    case 1: n = 4097u + rnd32() % 4u; break;               /* above the cap: guard */
    default: n = 2u + rnd32() % 400u; break;
    }
    const uint32_t a6 = rnd32() & SPU_LS_MASK;
    uint32_t a7 = rnd32() & (SPU_LS_MASK & ~3u);
    if (rnd32() % 10u == 0) a7 = (rnd32() % (SPU_LS_SIZE / 2u - 64u)) | (1u + rnd32() % 3u);  /* unaligned: guard;
        kept in the lower half so the word walk never straddles the end of ls_store */
    c->gpr[6] = spu_splat_u32(a6);
    c->gpr[7] = spu_splat_u32(a7);
    c->gpr[8] = spu_splat_u32(rnd32() % 1000u);
    c->gpr[82] = spu_splat_u32(c->gpr[8]._u32[0] + n);
    c->gpr[9] = spu_splat_u32(float_bits());
    c->gpr[10] = spu_splat_u32(float_bits());
    if (rnd32() % 3u == 0) for (int j = 0; j < 4; j++) { c->gpr[9]._u32[j] = float_bits(); c->gpr[10]._u32[j] = float_bits(); }
    for (int j = 0; j < 4; j++) c->gpr[11]._u32[j] = (rnd32() % 16u == 0) ? 0x00010203u ^ (1u << (rnd32() % 8u)) : 0x00010203u;
    /* The s words: class-chosen values at a7 .. a7 + 4n, so the fast path sees every class. */
    for (uint32_t i = 0; i <= n; i++) set_word_be(c, (a7 + 4u * i) & SPU_LS_MASK & ~3u, float_bits());
}

static void run_mix_case(spu_context* base, int* ncase)
{
    if (!gF) gF = new_ctx();
    if (!gR) gR = new_ctx();
    if (!gN) gN = new_ctx();
    if (!gP) gP = new_ctx();
    spu_context *F = gF, *N = gN, *P = gP, *R = gR;
    make_mix_case(base, F);
    copy_ctx(R, F);
    const uint32_t n = F->gpr[82]._u32[0] - F->gpr[8]._u32[0];
    const int guarded = (n < 2u || n > 4096u || (F->gpr[7]._u32[0] & 3u) ||
                         F->gpr[11]._u32[0] != 0x00010203u || F->gpr[11]._u32[1] != 0x00010203u ||
                         F->gpr[11]._u32[2] != 0x00010203u || F->gpr[11]._u32[3] != 0x00010203u);
    spu_context* snap = new_ctx();
    copy_ctx(snap, F);

    /* Dispatcher. */
    spu_synth2_mix_passes(F);
    if (guarded) CHECK(same_state(F, snap));
    while (F->gpr[8]._u32[0] != F->gpr[82]._u32[0]) ref_mix_pass(F);
    ref_mix_all(R);
    CHECK(same_state(F, R));

    /* The two variants, each run for the same k passes, then the same tail. Only for unguarded cases. */
    if (!guarded) {
        copy_ctx(N, snap); copy_ctx(P, snap);
#ifdef SPU_SYNTH2_NATIVE_X86
        if (spu_synth2_avx2_fma()) {
            mix_variant(N, 0);
            while (N->gpr[8]._u32[0] != N->gpr[82]._u32[0]) ref_mix_pass(N);
            CHECK(same_state(N, R));
        }
#endif
        mix_variant(P, 1);
        while (P->gpr[8]._u32[0] != P->gpr[82]._u32[0]) ref_mix_pass(P);
        CHECK(same_state(P, R));
    }
    (*ncase)++;
    free(snap);
}

/* ---- deterministic edge cases ------------------------------------------------------------------------------- */

static void edge_mix(spu_context* base)
{
    /* Overflow, NaN, Inf, FLT_MAX, the smallest normal, a denormal, and a value that rounds at the boundary. */
    static const uint32_t vals[] = { 0x7F7FFFFFu, 0x7F800000u, 0x7FC00000u, 0x00800000u, 0x00000001u, 0x3F800000u,
                                     0xBF800000u, 0x80000000u, 0x7F000000u, 0x00000000u, 0x7F7FFFFEu, 0xFF7FFFFFu };
    const int nv = (int)(sizeof vals / sizeof vals[0]);
    spu_context *F = new_ctx(), *R = new_ctx();
    for (int i = 0; i < nv; i++) for (int j = 0; j < nv; j++) {
        copy_ctx(F, base); copy_ctx(R, base);
        F->gpr[6] = spu_splat_u32(0x100u); F->gpr[7] = spu_splat_u32(0x2000u);
        F->gpr[8] = spu_splat_u32(0u); F->gpr[82] = spu_splat_u32(5u);
        F->gpr[9] = spu_splat_u32(vals[i]); F->gpr[10] = spu_splat_u32(vals[j]);
        for (int q = 0; q < 4; q++) F->gpr[11]._u32[q] = 0x00010203u;
        for (int q = 0; q < 4; q++) { F->gpr[9]._u32[q] = vals[(i + q) % nv]; F->gpr[10]._u32[q] = vals[(j + 3 * q) % nv]; }
        for (uint32_t w = 0; w < 5; w++) set_word_be(F, 0x2000u + 4u * w, vals[(i * 7 + (int)w) % nv]);
        copy_ctx(R, F);
        spu_synth2_mix_passes(F);
        while (F->gpr[8]._u32[0] != F->gpr[82]._u32[0]) ref_mix_pass(F);
        ref_mix_all(R);
        CHECK(same_state(F, R));
    }
    free(F); free(R);
}

/* Running `ramp-off` / `mix-off` with the env set: the pass must not touch state. */
static int kill_switch_check(spu_context* base, int which)
{
    spu_context* F = new_ctx();
    copy_ctx(F, base);
    spu_context* snap = new_ctx();
    if (which == 0) {
        F->gpr[8] = spu_splat_u32(10u); F->gpr[7] = spu_splat_u32(0x40u);
        copy_ctx(snap, F);
        spu_synth2_ramp_passes(F);
    } else {
        F->gpr[6] = spu_splat_u32(0x80u); F->gpr[7] = spu_splat_u32(0x3000u);
        F->gpr[8] = spu_splat_u32(0u); F->gpr[82] = spu_splat_u32(9u);
        for (int q = 0; q < 4; q++) F->gpr[11]._u32[q] = 0x00010203u;
        copy_ctx(snap, F);
        spu_synth2_mix_passes(F);
    }
    const int ok = same_state(F, snap);
    free(F); free(snap);
    return ok;
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "";
    if (strcmp(mode, "ramp-off") == 0) {
        setenv("SYNTH2_RAMP", "0", 1);
        spu_context* base = new_ctx();
        for (uint32_t i = 0; i < sizeof base->ls_store; i += 4) spu_ls_write32(base, i, rnd32());
        CHECK(kill_switch_check(base, 0));
        free(base);
        printf("test_spu_synth2_fast ramp-off: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
        return fails ? 1 : 0;
    }
    if (strcmp(mode, "mix-off") == 0) {
        setenv("SYNTH2_MIX", "0", 1);
        spu_context* base = new_ctx();
        for (uint32_t i = 0; i < sizeof base->ls_store; i += 4) spu_ls_write32(base, i, rnd32());
        CHECK(kill_switch_check(base, 1));
        free(base);
        printf("test_spu_synth2_fast mix-off: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
        return fails ? 1 : 0;
    }

    /* A random local store (the same base for every case), with the diagnostic gates settled to 0. */
    spu_context* base = new_ctx();
    for (uint32_t i = 0; i < sizeof base->ls_store; i += 4) spu_ls_write32(base, i, rnd32());
    for (int j = 0; j < 128; j++) for (int q = 0; q < 4; q++) base->gpr[j]._u32[q] = rnd32();
    g_spu_ls_rdiag = 0;
    g_spu_ls_wdiag = 0;

    int nramp = 0, nmix = 0;
    for (int i = 0; i < 10000; i++) run_ramp_case(base, &nramp);
    for (int i = 0; i < 10000; i++) run_mix_case(base, &nmix);
    edge_mix(base);

    /* Diagnostics armed: the fast paths must not run. */
    {
        spu_context* F = new_ctx(); copy_ctx(F, base);
        F->gpr[8] = spu_splat_u32(10u); F->gpr[7] = spu_splat_u32(0x40u);
        spu_context* snap = new_ctx(); copy_ctx(snap, F);
        g_spu_ls_rdiag = 1;
        spu_synth2_ramp_passes(F);
        CHECK(same_state(F, snap));
        g_spu_ls_rdiag = 0;
        g_spu_ls_wdiag = 1;
        spu_synth2_ramp_passes(F);
        CHECK(same_state(F, snap));
        spu_synth2_mix_passes(F);
        CHECK(same_state(F, snap));
        g_spu_ls_wdiag = 0;
        free(F); free(snap);
    }

    /* The first line is matched verbatim by xbox/ci_check.py ("test_spu_synth2_fast: PASS"); keep its format. */
    printf("test_spu_synth2_fast: %s (%d checks, %d failures; %d ramp cases, %d mix cases)\n",
           fails ? "FAIL" : "PASS", checks, fails, nramp, nmix);
    printf("  mode: %s, %s\n",
#ifdef SPU_FAST_AUDIO_FLOAT
           "fast-float",
#else
           "exact",
#endif
#ifdef SPU_SYNTH2_NATIVE_X86
           spu_synth2_avx2_fma() ? "native x86 AVX2+FMA variant checked" : "no AVX2+FMA: native variant not run");
#else
           "portable only");
#endif
    free(base);
    release_ctxs();
    return fails ? 1 : 0;
}
