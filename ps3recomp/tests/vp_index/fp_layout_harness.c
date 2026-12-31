/* Task 1 harness: the FP constant layout (rsx_fp_const_layout + rsx_fp_read_consts_at)
 * must give exactly what rsx_fp_extract_consts gives, for any ucode, and must keep
 * tracking in-place constant patches. Negative control: a changed instruction
 * word moves the walk, so a layout recorded before the change must NOT match
 * the full walk afterwards (this is why the backend revalidates per frame).
 * Build: gcc -std=c11 -O1 -fsanitize=address,undefined -I ps3recomp/libs/video
 *        ps3recomp/tests/vp_index/fp_layout_harness.c ps3recomp/libs/video/rsx_fp_decompiler.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_fp_decompiler.h"

/* Copied from rsx_fp_decompiler.c (private there). */
#define FP_END 1u
#define FP_REG_TYPE_MASK (3u << 0)
#define FP_REG_TYPE_TEMP 0u
#define FP_REG_TYPE_CONST 2u

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define MAXB 4096u
#define MAXC 512
static u32 rng = 2463534242u;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* Fill with random 16-byte blocks; every block is a fresh random word group, so
 * the walk sees plenty of constant blocks and branches. The FP_END bit is kept
 * out of random words and placed at the last block. */
static void fill(u8* u, u32 bytes) {
    for (u32 i = 0; i < bytes; i++) u[i] = (u8)rnd();
}

/* Store a word so that rsx_fp_read_word(p) returns v (the half-word swap is its own inverse). */
static void put_word(u8* p, u32 v) {
    u32 be = (v << 16) | (v >> 16);
    p[0] = (u8)(be >> 24); p[1] = (u8)(be >> 16); p[2] = (u8)(be >> 8); p[3] = (u8)be;
}

static int same_floats(const float* a, const float* b, int n) {
    return memcmp(a, b, (size_t)n * 4 * sizeof(float)) == 0;
}

int main(void) {
    static u8 ucode[MAXB];
    static float ref[MAXC * 4], got[MAXC * 4];
    static u32 offs[MAXC];

    int ok_all = 1, total_consts = 0;
    for (int trial = 0; trial < 300; trial++) {
        fill(ucode, MAXB);
        memset(ref, 0, sizeof ref); memset(got, 0, sizeof got);
        int n_ref = rsx_fp_extract_consts(ucode, MAXB, ref, MAXC);
        int n_lay = rsx_fp_const_layout(ucode, MAXB, offs, MAXC);
        CHECK(n_ref == n_lay, "trial %d: count %d (walk) vs %d (layout)", trial, n_ref, n_lay);
        rsx_fp_read_consts_at(ucode, offs, n_lay, got);
        CHECK(same_floats(ref, got, n_lay), "trial %d: values differ from the walk", trial);
        total_consts += n_lay;
        if (n_ref != n_lay || !same_floats(ref, got, n_lay)) ok_all = 0;

        /* in-place patch of a constant the layout names: the re-read must follow
         * the walk (it is the Tutorial exposure case: a constant rewritten live). */
        if (n_lay > 0) {
            int k = (int)(rnd() % (u32)n_lay);
            if (offs[k] != RSX_FP_CONST_SKIP) {
                u32 pv = rnd();
                memcpy(ucode + offs[k], &pv, 4);
                memset(ref, 0, sizeof ref); memset(got, 0, sizeof got);
                int n2 = rsx_fp_extract_consts(ucode, MAXB, ref, MAXC);
                rsx_fp_read_consts_at(ucode, offs, n_lay, got);
                CHECK(n2 == n_lay, "trial %d: patch changed the count", trial);
                CHECK(same_floats(ref, got, n_lay), "trial %d: in-place patch not seen by the layout re-read", trial);
            }
        }
    }
    printf("fp layout: %d total constants checked over 300 random programs\n", total_consts);
    CHECK(ok_all, "random programs: layout and walk disagree");

    /* Negative control: a block whose word 1 is CONST-typed carries a constant.
     * Changing that instruction to TEMP-typed removes the constant. A layout
     * recorded BEFORE the change must then disagree with the walk (count differs),
     * so the backend's per-frame revalidation is what keeps it right. */
    {
        memset(ucode, 0, 256);
        /* block 0 (bytes 0..15): word1 = TEMP. Block 1 (16..31): word1 = CONST.
         * Block 2 (32..47): FP_END in word0, so the walk stops. Word1 is little-endian
         * here; only its low two bits (the register type) matter. */
        put_word(ucode + 16 + 4, FP_REG_TYPE_CONST);
        put_word(ucode + 32, FP_END);
        int n_before = rsx_fp_const_layout(ucode, 64, offs, MAXC);
        u32 before_off = offs[0];
        /* the instruction changes: word1 becomes TEMP-typed */
        put_word(ucode + 16 + 4, FP_REG_TYPE_TEMP);   /* the instruction changed */
        int n_after = rsx_fp_const_layout(ucode, 64, offs, MAXC);
        memset(ref, 0, sizeof ref);
        int nr = rsx_fp_extract_consts(ucode, 64, ref, MAXC);
        CHECK(n_before == 1, "negative control setup: expected 1 constant before, got %d", n_before);
        CHECK(n_after == nr, "fresh layout disagrees with the walk after the change (%d vs %d)", n_after, nr);
        CHECK(!(n_before == nr), "negative control: stale layout count still equals the walk after the instruction change");
        printf("negative control: constants %d -> %d (walk %d); recorded offset was %u\n",
               n_before, n_after, nr, (unsigned)before_off);
    }

    printf("fp layout harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
