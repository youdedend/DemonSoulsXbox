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
/* The resampler's hop gate (spu_synth2_hop_ok) is only open with SPU_DIRECT tail calls, which clang grants by
 * __has_attribute(musttail). This test opts in, so the gate reads g_spu_direct / the stack hint / steps like a
 * clang build does; the macro is used only by the hop gate here (nothing in this file expands SPU_DIRECT). */
#ifndef SPU_DIRECT_TAILCALLS
#define SPU_DIRECT_TAILCALLS 1
#endif
#include "spu_synth2_fast.h"
#include "../../../tests/spu_ls_watch_fixture.h"
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

volatile int g_spu_direct = 1;                  /* spu_context.h: extern, defined by spu_drain.c in the runtime */
spu_synth2_fast_stats g_spu_synth2_stats;   /* spu_synth2_stats.h: extern; this test is its definition */
uint8_t g_spu_stack_reset_hint[1024];          /* spu_channels.c in the runtime */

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


/* ---- resampler (lifted 1090 loop): native then portable vs portable ----------------------------------------- */

static float rs_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static uint32_t rs_fbits(uint32_t e_lo, uint32_t e_hi)
{
    return ((e_lo + rnd32() % (e_hi - e_lo + 1u)) << 23) | (rnd32() & 0x7FFFFFu);
}

/* A random case: LS and registers from base, then the loop's state made to look like a real synth2 run most of
 * the time, and off the expected shape the rest (guards, overlaps, bad exponents, NaN, Inf, zeros, huge samples). */
static void make_resample_case(spu_context* base, spu_context* c)
{
    copy_ctx(c, base);
    /* 4 in 5 cases are clean: a state the lifted loop reaches in practice, so the native loop runs most passes.
     * The rest are dirty: each guard is hit by some of them (steps 0, interrupts, odd regions, bad exponents, NaN,
     * Inf, huge samples, coefficients with bit 30 set, m 0, negative positions, unaligned or overlapping regions). */
    const int dirty = rnd32() % 5u == 0;
    c->steps = (dirty && rnd32() % 4u == 0) ? 0u : 1u;      /* steps == 0: hop gate closed */
    c->int_enable = dirty && (rnd32() % 4u == 0);
    c->event_mask = rnd32();
    c->event_status = (dirty && rnd32() % 4u == 0) ? rnd32() : 0u;

    /* regions: FIFO / A0 / 0x90 quads at r80, table at T, output at out0 */
    uint32_t r80 = 0x4000u + (rnd32() % 0x800u) * 16u;      /* 16-aligned: the index quad is the 0x90 quad */
    uint32_t T = 0x8000u + (rnd32() % 0x400u) * 16u;
    uint32_t out0 = 0xA000u + (rnd32() % 0x200u) * 4u;
    uint32_t r1 = 0x40000u - 0x10u * (rnd32() % 16u);       /* stack-like, r1 & 0xC == 0 */
    if (dirty) {
        r1 = (rnd32() % 4u) ? r1 : rnd32();
        if (rnd32() % 3u == 0) { r80 = (rnd32() % 0x3000u) * 4u; T = (rnd32() % 0x3000u) * 16u; out0 = (rnd32() % 0x3000u) * 4u; }
        if (rnd32() % 10u == 0) r80 = rnd32() & 0xFFFFu & ~3u;     /* near / past the end */
    }

    const uint32_t m = (dirty && rnd32() % 8u == 0) ? 0u : 1u + rnd32() % 300u;     /* passes before the r88 exit */
    const uint32_t r92 = rnd32();
    const uint32_t r85 = r92 + 1u + m;

    uint32_t step = rs_fbits(dirty ? 118u : 124u, dirty ? 131u : 127u) & 0x7FFFFFFFu;   /* clean: 1/16 .. 2 per pass */
    if (dirty && rnd32() % 6u == 0) step = rnd32() & 0x7FFFFFFFu;      /* any magnitude, zero, NaN, Inf */
    uint32_t pos0;
    {
        const uint32_t es = (step >> 23) & 0xFFu;
        const uint32_t ep = !dirty ? 138u + rnd32() % 9u          /* position 2^11 .. 2^19 */
                          : es ? (es - 2u + rnd32() % 10u) : 125u + rnd32() % 10u;
        pos0 = (ep << 23) | (rnd32() & 0x7FFFFFu);
        if (rnd32() % 25u == 0) pos0 = 0u;
        if (dirty && rnd32() % 6u == 0) pos0 |= 0x80000000u;             /* negative: guard */
    }
    const uint32_t ipv = (uint32_t)(int32_t)(rs_f(pos0) * 256.0f) >> 8;
    const uint32_t ip = (!dirty || rnd32() % 5u) ? ipv : rnd32() % 4096u;
    const uint32_t f = (!dirty || rnd32() % 4u) ? ((uint32_t)(int32_t)(rs_f(pos0) * 256.0f) & 255u) : rnd32() % 256u;

    for (int j = 0; j < 4; j++) {
        c->gpr[80]._u32[j] = r80; c->gpr[90]._u32[j] = T; c->gpr[81]._u32[j] = out0; c->gpr[1]._u32[j] = r1;
        c->gpr[85]._u32[j] = r85; c->gpr[92]._u32[j] = r92;
        c->gpr[88]._u32[j] = f; c->gpr[89]._u32[j] = pos0; c->gpr[91]._u32[j] = ip; c->gpr[93]._u32[j] = step;
    }
    /* history samples: moderate; lanes 1-3 random in some cases (only lane 0 is ever read) */
    for (int q = 0; q < 4; q++) {
        const uint32_t hv[4] = { 0, 0, 0, 0 };
        (void)hv;
        for (int j = 0; j < 4; j++) {
            uint32_t v = (rs_fbits(110u, 140u) & ~0x80000000u) | (rnd32() & 0x80000000u);
            if (dirty && rnd32() % 10u == 0) v = rnd32();                  /* huge / Inf / NaN / tiny */
            if (j > 0 && rnd32() % 2u) v = c->gpr[0]._u32[0];             /* leave lane j as the base state */
            if (q == 0) c->gpr[87]._u32[j] = v; else if (q == 1) c->gpr[86]._u32[j] = v;
            else if (q == 2) c->gpr[82]._u32[j] = v; else c->gpr[83]._u32[j] = v;
        }
    }
    if (!dirty) for (int j = 1; j < 4; j++) {                              /* splat history in clean cases */
        c->gpr[87]._u32[j] = c->gpr[87]._u32[0]; c->gpr[86]._u32[j] = c->gpr[86]._u32[0];
        c->gpr[82]._u32[j] = c->gpr[82]._u32[0]; c->gpr[83]._u32[j] = c->gpr[83]._u32[0];
    }

    /* table: coefficients with bit 30 clear (|c| < 2); dirty cases put bit 30 in some words (guard) */
    for (uint32_t i = 0; i < 0x810u; i += 4) {
        uint32_t w = rnd32();
        if (!dirty || rnd32() % 10u) w &= ~0x40000000u;
        spu_ls_write32(c, T + i, w);
    }
    /* FIFO: index word 0 of the 0x90 quad; samples in the ring */
    for (uint32_t i = 0x10u; i < 0x90u; i += 4) {
        uint32_t w = (rs_fbits(110u, 140u) & ~0x80000000u) | (rnd32() & 0x80000000u);
        if (dirty && rnd32() % 10u == 0) w = rnd32();
        spu_ls_write32(c, r80 + i, w);
    }
    const uint32_t q90 = (r80 + 0x90u) & ~15u;
    spu_ls_write32(c, q90, rnd32() % 28u);
    if (rnd32() % 8u == 0) spu_ls_write32(c, q90, 28u + rnd32() % 5u);   /* refill region */
}

/* The native loop, then the portable loop (what SYNTH2_RESAMPLE=2 runs), against the portable loop alone. */
static int same_resample_state(const spu_context* a, const spu_context* b)
{
    if (memcmp(a->ls_store, b->ls_store, sizeof a->ls_store) != 0) return 0;
    for (int j = 0; j < 128; j++)
        for (int q = 0; q < 4; q++) {
            if ((j == 13 || j == 7) && q != 0) continue;           /* dead lanes 1-3 */
            if (a->gpr[j]._u32[q] != b->gpr[j]._u32[q]) return 0;
        }
    return 1;
}

static void run_resample_cases(spu_context* base, int ncases, int* nnative, int* npasses)
{
    for (int i = 0; i < ncases; i++) {
        spu_context* A = new_ctx();
        spu_context* B = new_ctx();
        make_resample_case(base, A);
        copy_ctx(B, A);
        B->steps = A->steps; B->int_enable = A->int_enable; B->event_status = A->event_status; B->event_mask = A->event_mask;
#ifdef SPU_SYNTH2_NATIVE_X86
        const unsigned kn = spu_synth2_resample_native(A);
        if (kn) { (*nnative)++; *npasses += (int)kn; }
#else
        (void)nnative; (void)npasses;                     /* no native loop on this target: portable only */
#endif
        spu_synth2_resample_portable(A);
        spu_synth2_resample_portable(B);
        CHECK(same_resample_state(A, B));
        /* the dispatcher (SYNTH2_RESAMPLE unset: native then portable; =1: portable) equals the portable loop */
        spu_context* D = new_ctx();
        copy_ctx(D, base);
        make_resample_case(base, D);
        spu_context* E = new_ctx();
        copy_ctx(E, D);
        E->steps = D->steps; E->int_enable = D->int_enable; E->event_status = D->event_status; E->event_mask = D->event_mask;
        spu_synth2_resample_passes(D);
        spu_synth2_resample_portable(E);
        CHECK(same_resample_state(D, E));
        free(D); free(E);
        free(A); free(B);
    }
}

/* SYNTH2_RESAMPLE=0 (its own process): the dispatcher must leave the state alone. */
static int resample_off_check(spu_context* base)
{
    spu_context* c = new_ctx();
    spu_context* snap = new_ctx();
    for (int i = 0; i < 200; i++) {
        make_resample_case(base, c);
        copy_ctx(snap, c);
        snap->steps = c->steps; snap->int_enable = c->int_enable; snap->event_status = c->event_status; snap->event_mask = c->event_mask;
        spu_synth2_resample_passes(c);
        CHECK(same_resample_state(c, snap));
    }
    free(c); free(snap);
    return fails == 0;
}


/* ---- Fix 59: the byte-clear loop at 00000AC4 ----------------------------------------------------------------- */

/* The lifted loop, one byte per pass: LS[r4 + r5] = r7's preferred byte, r5 += 1, until r5 == 112. */
static void ref_clear_loop(spu_context* ctx)
{
    const uint8_t b = ctx->gpr[7]._u8[SPU_W(3)];
    while (ctx->gpr[5]._u32[0] < 112u) {
        ctx->ls[(ctx->gpr[4]._u32[0] + ctx->gpr[5]._u32[0]) & SPU_LS_MASK] = b;
        for (int j = 0; j < 4; j++) ctx->gpr[5]._u32[j] += 1u;
    }
}

static int same_full_state(const spu_context* a, const spu_context* b)
{
    return memcmp(a->ls_store, b->ls_store, sizeof a->ls_store) == 0 && memcmp(a->gpr, b->gpr, sizeof a->gpr) == 0;
}

/* One case: r5 in 0..112 (or random), a base that may wrap, a random byte in r7's preferred slot, and the
 * diagnostic gate either settled to 0 or armed. Fast path then the reference finish must equal the reference alone. */
static void run_clear_cases(spu_context* base, int ncases, int* nfast)
{
    for (int i = 0; i < ncases; i++) {
        spu_context* A = new_ctx();
        spu_context* B = new_ctx();
        copy_ctx(A, base);
        copy_ctx(B, base);
        uint32_t r5 = (i % 3 == 0) ? (uint32_t)(i / 3) % 113u : rnd32() % 113u;
        uint32_t base4 = (rnd32() % 3u == 0) ? (SPU_LS_MASK - (rnd32() % 40u)) : rnd32();
        if (rnd32() % 4u == 0) base4 &= ~0xFu;
        for (int j = 0; j < 4; j++) { A->gpr[5]._u32[j] = r5; B->gpr[5]._u32[j] = r5; }
        for (int j = 0; j < 4; j++) { A->gpr[4]._u32[j] = base4; B->gpr[4]._u32[j] = base4; }
        for (int q = 0; q < 4; q++) {
            const uint32_t w = rnd32();
            A->gpr[7]._u32[q] = w; B->gpr[7]._u32[q] = w;
        }
        g_spu_ls_wdiag = 0;
        spu_synth2_clear_passes(A);
        if (A->gpr[5]._u32[0] != r5) (*nfast)++;
        ref_clear_loop(A);
        ref_clear_loop(B);
        CHECK(same_full_state(A, B));
        free(A); free(B);
    }

    /* the write diagnostic armed: the fast path does nothing (the lifted loop runs every pass itself) */
    {
        spu_context* A = new_ctx();
        spu_context* snap = new_ctx();
        copy_ctx(A, base);
        for (int j = 0; j < 4; j++) A->gpr[5]._u32[j] = 3u;
        copy_ctx(snap, A);
        g_spu_ls_wdiag = 1;
        spu_synth2_clear_passes(A);
        CHECK(same_full_state(A, snap));
        g_spu_ls_wdiag = 0;
        free(A); free(snap);
    }
}

/* SYNTH2_CLEAR=0 (its own process): the clear pass leaves the state alone. */
static int clear_off_check(spu_context* base)
{
    spu_context* c = new_ctx();
    spu_context* snap = new_ctx();
    for (int i = 0; i < 200; i++) {
        copy_ctx(c, base);
        for (int j = 0; j < 4; j++) c->gpr[5]._u32[j] = rnd32() % 112u;
        copy_ctx(snap, c);
        spu_synth2_clear_passes(c);
        CHECK(same_full_state(c, snap));
    }
    free(c); free(snap);
    return fails == 0;
}

int main(int argc, char** argv)
{
    const char* mode = argc > 1 ? argv[1] : "";
    if (strcmp(mode, "clear-off") == 0) {
        setenv("SYNTH2_CLEAR", "0", 1);
        spu_context* base = new_ctx();
        for (uint32_t i = 0; i < sizeof base->ls_store; i += 4) spu_ls_write32(base, i, rnd32());
        for (int j = 0; j < 128; j++) for (int q = 0; q < 4; q++) base->gpr[j]._u32[q] = rnd32();
        g_spu_ls_rdiag = 0;
        g_spu_ls_wdiag = 0;
        CHECK(clear_off_check(base));
        free(base);
        printf("test_spu_synth2_fast clear-off: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
        return fails ? 1 : 0;
    }
    if (strcmp(mode, "resample-off") == 0) {
        setenv("SYNTH2_RESAMPLE", "0", 1);
        spu_context* base = new_ctx();
        for (uint32_t i = 0; i < sizeof base->ls_store; i += 4) spu_ls_write32(base, i, rnd32());
        for (int j = 0; j < 128; j++) for (int q = 0; q < 4; q++) base->gpr[j]._u32[q] = rnd32();
        g_spu_ls_rdiag = 0;
        g_spu_ls_wdiag = 0;
        CHECK(resample_off_check(base));
        free(base);
        printf("test_spu_synth2_fast resample-off: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
        return fails ? 1 : 0;
    }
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

    int nclr = 0, nclr_fast = 0;
    run_clear_cases(base, 6000, &nclr_fast);
    nclr = 6000;
    CHECK(nclr_fast > 0);                                  /* the fast path ran in some of the cases */

    int nres = 0, nres_native = 0, nres_passes = 0;
    run_resample_cases(base, 6000, &nres_native, &nres_passes);
    nres = 6000;
#ifdef SPU_SYNTH2_NATIVE_X86
    if (spu_synth2_avx2_fma()) CHECK(nres_native * 2 >= nres);   /* native must run in a good share of the cases */
#endif                       /* the native loop must run in a good share of the cases */

    /* The first line is matched verbatim by xbox/ci_check.py ("test_spu_synth2_fast: PASS"); keep its format. */
    printf("test_spu_synth2_fast: %s (%d checks, %d failures; %d ramp cases, %d mix cases)\n",
           fails ? "FAIL" : "PASS", checks, fails, nramp, nmix);
    printf("  clear: %d cases, fast path ran in %d\n", nclr, nclr_fast);
    printf("  resample: %d cases, native ran in %d (%d passes), native then portable == portable\n",
           nres, nres_native, nres_passes);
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
