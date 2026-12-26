/* Host test for the SPU coherency range test (spu_coh_bitmap.h, spu_coh_range_bits) and the SPU worker
 * FTZ/DAZ helper (spu_fp_env.h). No guest, no threads, no runtime link: both helpers are header-only.
 *
 * Build and run (not part of CMake; ci_check runs it through its own host gate):
 *   cc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -I ps3recomp/runtime/spu ps3recomp/runtime/spu/tests/test_spu_range_ftz.c -o /tmp/test_spu_range_ftz -lm
 *
 * Checks:
 *  - spu_coh_range_bits matches a brute-force per-line scan on random bitmaps and random inclusive ranges,
 *    including single lines, byte and bitmap edges, the top of the 32-bit space, NULL, and wrapped ranges
 *    (a1 < a0 answers 1, the conservative side);
 *  - a range over 64 KiB of bitmap answers 1 (conservative), and an empty set of bits answers 0;
 *  - spu_fp_env_enter_spu_thread sets MXCSR FTZ and DAZ (0x8040) and keeps every other bit;
 *  - DES_SPU_FTZ=0 leaves MXCSR alone; unset or any other value sets it;
 *  - with FTZ on, a denormal product flushes to zero, and with it off it does not.
 * The exported spu_coh_range_reserved in spu_coherency.c is a one-line call to spu_coh_range_bits over
 * g_spu_coh_bits; spu_coherency.c is not linked here (its runtime dependencies are not host-test-sized). */

#define _POSIX_C_SOURCE 200809L   /* setenv / unsetenv */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "spu_coh_bitmap.h"
#include "spu_fp_env.h"

static int g_pass = 0, g_fail = 0;
static void check(const char* name, int ok)
{
    if (ok) { g_pass++; printf("  PASS %s\n", name); }
    else    { g_fail++; printf("  FAIL %s\n", name); }
}

/* Reference: walk every line in [a0>>7, a1>>7] and test its bit. */
static int range_ref(const unsigned char* bits, uint32_t a0, uint32_t a1)
{
    if (!bits) return 0;
    if (a1 < a0) return 1;   /* the documented conservative answer for a wrapped range */
    const uint32_t l0 = a0 >> 7, l1 = a1 >> 7;
    for (uint64_t l = l0; l <= l1; l++)
        if ((bits[l >> 3] >> (l & 7)) & 1) return 1;
    return 0;
}

static uint32_t lcg_state = 0x9E3779B9u;
static uint32_t rnd32(void) { lcg_state = lcg_state * 1664525u + 1013904223u; return lcg_state; }

/* A bitmap covering the whole 32-bit space would be 4 MiB; the brute-force check uses a small slice of lines
 * starting at a random base so the reference stays fast and the byte-boundary cases still come up. */
#define SLICE_BYTES 1024u                       /* 8192 lines = 1 MiB of guest space */
static unsigned char g_map[SLICE_BYTES];
static uint32_t g_base_line;                    /* first line the slice covers */

static int check_random_slices(void)
{
    int ok = 1;
    for (int trial = 0; trial < 4000; trial++) {
        /* Fresh random bitmap, sparse most of the time so both answers occur. */
        const int density = (int)(rnd32() % 4u);   /* 0: empty .. 3: dense */
        for (uint32_t i = 0; i < SLICE_BYTES; i++) {
            unsigned char b = 0;
            if (density == 1) b = (rnd32() % 97u == 0) ? (unsigned char)(1u << (rnd32() % 8u)) : 0;
            else if (density >= 2) b = (unsigned char)rnd32();
            g_map[i] = b;
        }
        g_base_line = rnd32() & ~((uint32_t)SLICE_BYTES * 8u - 1u);   /* byte-aligned slice base */
        for (int q = 0; q < 64; q++) {
            /* A random inclusive range inside the slice, in guest addresses. */
            /* Half the queries are short (1..16 lines): a long range almost always holds a set bit, so only
             * short ones can tell a boundary mask from a missing one. */
            const uint32_t span_lines = (rnd32() & 1u) ? 1u + rnd32() % 16u : 1u + rnd32() % (SLICE_BYTES * 8u);
            const uint32_t l0 = g_base_line + rnd32() % (SLICE_BYTES * 8u);
            uint32_t l1 = l0 + span_lines - 1u;
            if (l1 >= g_base_line + SLICE_BYTES * 8u) l1 = g_base_line + SLICE_BYTES * 8u - 1u;
            const uint32_t a0 = (l0 << 7) | (rnd32() & 127u);   /* any byte inside the first line */
            const uint32_t a1 = (l1 << 7) | (rnd32() & 127u);   /* any byte inside the last line */
            /* Reference and fast path index the slice through the same line offset. The slice is at
             * g_base_line, so shift the guest range down to slice-relative lines for both. */
            const uint32_t r0 = (a0 >> 7) - g_base_line, r1 = (a1 >> 7) - g_base_line;
            const uint32_t s0 = r0 << 7, s1 = (r1 << 7) | 127u;
            const int got = spu_coh_range_bits(g_map, s0, s1);
            const int want = range_ref(g_map, s0, s1);
            if (got != want) {
                ok = 0;
                if (g_fail < 8) printf("    mismatch trial %d: [0x%08X,0x%08X] got %d want %d\n",
                                       trial, s0, s1, got, want);
            }
        }
    }
    return ok;
}

static int check_edges(void)
{
    /* The full 4 MiB bitmap (2^25 lines), so every range below stays inside it. */
    unsigned char* map = (unsigned char*)calloc(0x400000u, 1);
    int ok = 1;
    if (!map) return 0;

    /* NULL bitmap: never reserved. */
    ok &= spu_coh_range_bits(NULL, 0, 0xFFFFFFFFu) == 0;

    /* Empty bitmap: 0 for in-bitmap ranges. */
    ok &= spu_coh_range_bits(map, 0, 127) == 0;
    ok &= spu_coh_range_bits(map, 0, 16u * 1024u - 1u) == 0;

    /* One reserved line: byte 2, bit 4 = line 2*8 + 4 = 20. */
    map[2] = 0x10;
    ok &= spu_coh_range_bits(map, 20u << 7, 20u << 7) == 1;                 /* exactly that line */
    ok &= spu_coh_range_bits(map, (20u << 7) | 127u, (20u << 7) | 127u) == 1; /* any byte in it */
    ok &= spu_coh_range_bits(map, 19u << 7, 19u << 7) == 0;                 /* line before */
    ok &= spu_coh_range_bits(map, 21u << 7, 21u << 7) == 0;                 /* line after */
    ok &= spu_coh_range_bits(map, 0, 20u << 7) == 1;                        /* range ending on it */
    ok &= spu_coh_range_bits(map, 21u << 7, 0x3FFFFFu) == 0;                /* range starting past it */
    ok &= spu_coh_range_bits(map, 19u << 7, 21u << 7) == 1;                 /* range over it */
    map[2] = 0;

    /* Byte boundary: line 7 (bit 7 of byte 0) and line 8 (bit 0 of byte 1). */
    map[0] = 0x80;
    ok &= spu_coh_range_bits(map, 6u << 7, 6u << 7) == 0;
    ok &= spu_coh_range_bits(map, 7u << 7, 7u << 7) == 1;
    ok &= spu_coh_range_bits(map, 8u << 7, 8u << 7) == 0;
    ok &= spu_coh_range_bits(map, 8u << 7, 9u << 7) == 0;
    map[1] = 0x01;
    ok &= spu_coh_range_bits(map, 8u << 7, 8u << 7) == 1;
    map[0] = 0; map[1] = 0;

    /* A wrapped range (a1 < a0) answers 1, whatever the bits. */
    ok &= spu_coh_range_bits(map, 0x1000u, 0x0FFFu) == 1;

    /* A range spanning 2^26 bytes of guest space, which is 64 KiB of bitmap, answers 1 without reading the
     * bitmap at all. One byte short of that is still read exactly. */
    ok &= spu_coh_range_bits(map, 0, 0x04000000u) == 1;
    ok &= spu_coh_range_bits(map, 0, 0x03FFFFFFu) == 0;

    /* Top of the 32-bit space: line 0x1FFFFFF is bit 7 of the last byte (0x3FFFFF). */
    map[0x3FFFFFu] = 0x80;
    ok &= spu_coh_range_bits(map, 0xFFFFFF80u, 0xFFFFFFFFu) == 1;
    ok &= spu_coh_range_bits(map, 0xFFFFFF80u, 0xFFFFFF80u) == 1;
    ok &= spu_coh_range_bits(map, 0xFFFFFF00u, 0xFFFFFF7Fu) == 0;
    free(map);
    return ok;
}

static void check_ftz(void)
{
    /* Save and restore the calling thread's MXCSR, so the test leaves no state behind. */
#if SPU_FP_ENV_X86
    const unsigned saved = _mm_getcsr();
    const unsigned ftz_daz = SPU_FP_FTZ_DAZ_MASK;

    /* Off: DES_SPU_FTZ=0 leaves the bits alone. */
    _mm_setcsr(saved & ~ftz_daz);
    setenv("DES_SPU_FTZ", "0", 1);
    spu_fp_env_enter_spu_thread();
    check("ftz_off_leaves_mxcsr", (_mm_getcsr() & ftz_daz) == 0);

    /* On: unset sets FTZ and DAZ, and every other bit stays as it was. */
    _mm_setcsr(saved & ~ftz_daz);
    unsetenv("DES_SPU_FTZ");
    const unsigned before = _mm_getcsr();
    spu_fp_env_enter_spu_thread();
    const unsigned after = _mm_getcsr();
    check("ftz_default_sets_ftz_daz", (after & ftz_daz) == ftz_daz);
    check("ftz_keeps_other_bits", (after & ~ftz_daz) == (before & ~ftz_daz));

    /* Any non-zero value also enables it. */
    _mm_setcsr(saved & ~ftz_daz);
    setenv("DES_SPU_FTZ", "1", 1);
    spu_fp_env_enter_spu_thread();
    check("ftz_value_1_sets", (_mm_getcsr() & ftz_daz) == ftz_daz);

    /* Behaviour: a product that is a denormal without FTZ is zero with it. The volatile operands keep the
     * compiler from folding it at build time. */
    volatile float a = 1e-20f, b = 1e-20f;   /* product 1e-40: denormal in single precision */
    /* _mm_setcsr is not a barrier for FP arithmetic, so the compiler may move a multiply past it. Pin each product
     * into volatile memory with a compiler barrier on each side of the MXCSR change, and read the result as
     * integer bits: an integer compare is unaffected by DAZ, a float compare is not. */
    _mm_setcsr(saved & ~ftz_daz);
    volatile float no_ftz_v = a * b;
    __asm__ __volatile__("" ::: "memory");
    uint32_t no_bits;
    memcpy(&no_bits, (const void*)&no_ftz_v, sizeof no_bits);
    const int kept = no_bits != 0u;
    _mm_setcsr(saved | ftz_daz);
    volatile float with_ftz_v = a * b;
    __asm__ __volatile__("" ::: "memory");
    uint32_t with_bits;
    memcpy(&with_bits, (const void*)&with_ftz_v, sizeof with_bits);
    const int flushed = with_bits == 0u;
    check("denormal_kept_without_ftz", kept);
    check("denormal_flushed_with_ftz", flushed);

    unsetenv("DES_SPU_FTZ");
    _mm_setcsr(saved);
#else
    printf("  skip ftz: host is not x86\n");
#endif
}

int main(void)
{
    printf("== SPU coherency range test (spu_coh_range_bits) ==\n");
    check("range_matches_reference_random", check_random_slices());
    check("range_edges_and_wrap", check_edges());
    printf("== SPU worker FTZ/DAZ (spu_fp_env_enter_spu_thread) ==\n");
    check_ftz();
    printf("spu_range_ftz: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
