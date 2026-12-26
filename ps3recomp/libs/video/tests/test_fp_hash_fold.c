/* Host check: rsx_fp_code_hash_sized() (one walk) returns exactly what rsx_fp_code_hash() and
 * rsx_fp_program_size() return on the same bytes. Random programs in four modes: raw random bytes
 * (short programs, branch and CONST words all occur), END bits cleared (long programs, the bound is
 * hit), all zero, all 0xFF.
 * Build (also wired into xbox/ci_check.py):
 *   cc -std=gnu17 -Wall -Wextra -Werror -fsanitize=address,undefined -I ps3recomp/include \
 *      -I ps3recomp/libs/video ps3recomp/libs/video/tests/test_fp_hash_fold.c \
 *      ps3recomp/libs/video/rsx_fp_decompiler.c -o /tmp/test_fp_hash_fold
 */
#include <stdio.h>
#include <string.h>
#include "rsx_fp_decompiler.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static unsigned long long rng = 0x9E3779B97F4A7C15ull;
static unsigned rnd(void)
{
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(rng >> 33);
}

#define BUF (16384u + 64u)
static unsigned char buf[BUF];

int main(void)
{
    /* NULL input: the basis hash and no span */
    {
        u32 sz = 99;
        u32 h = rsx_fp_code_hash_sized(NULL, 16384u, &sz);
        CHECK(h == rsx_fp_code_hash(NULL, 16384u));
        CHECK(sz == 0);
    }

    /* Random programs in four modes. */
    long long n_span = 0, n_nospan = 0, n_long = 0;
    for (int it = 0; it < 20000; it++) {
        const int mode = it & 3;
        for (u32 i = 0; i < BUF; i++) {
            if (mode == 0 || mode == 1) buf[i] = (unsigned char)rnd();
            else buf[i] = (unsigned char)(mode == 2 ? 0x00 : 0xFF);
        }
        if (mode == 1) {                       /* clear END on every word start, then one END far in */
            for (u32 i = 1; i < BUF; i += 16) buf[i] &= 0xFEu;
            buf[(rnd() % 1024u) * 16u + 1u] |= 1u;
        }
        const u32 max = (it % 5 == 0) ? 16384u : (u32)(rnd() % 16385u);
        const u32 hr = rsx_fp_code_hash(buf, max);
        const u32 sr = rsx_fp_program_size(buf, max);
        u32 ss = 0xDEADBEEFu;
        const u32 hf = rsx_fp_code_hash_sized(buf, max, &ss);
        CHECK(hf == hr);
        CHECK(ss == sr);
        if (ss) n_span++; else n_nospan++;
        if (ss > 4096u) n_long++;
        if (hf != hr || ss != sr) break;      /* first mismatch is enough to report */
    }
    /* the sweep must have exercised both outcomes and long programs */
    CHECK(n_span > 1000 && n_nospan > 1000 && n_long > 100);

    /* ---- Round 29B: instruction-only snapshot and gamma candidates ----
     * The test walks the program with its own copy of the rule (instruction block, then a literal slot when
     * the instruction reads a CONST, stop at END), so it checks the rule, not the implementation. */
    {
        enum { T_END = 1, T_BRANCH = 1u << 31, T_TYPE_MASK = 3u, T_CONST = 2u };
        static u32 ioff[1100], loff[1100];
        long long eq_ok = 0, lit_mut = 0, op_miss = 0, gam_ok = 0, tail_ok = 0, run_n = 0;
        for (int it = 0; it < 6000; it++) {
            const int mode = it % 3;
            for (u32 i = 0; i < BUF; i++)
                buf[i] = (unsigned char)(mode == 0 ? rnd() : (mode == 1 ? 0x00 : rnd() & 0xFF));
            if (mode == 0) for (u32 i = 1; i < BUF; i += 16) buf[i] &= 0xFEu;   /* long programs, END rare */
            const u32 max = (it % 4 == 0) ? 16384u : (u32)(rnd() % 16385u);

            /* the test's own walk: instruction offsets and literal-slot offsets */
            u32 ni = 0, nl = 0, off = 0;
            for (;;) {
                if (off + 16 > max) break;
                const u32 w0 = rsx_fp_read_word(buf + off), w1 = rsx_fp_read_word(buf + off + 4);
                const u32 w2 = rsx_fp_read_word(buf + off + 8), w3 = rsx_fp_read_word(buf + off + 12);
                ioff[ni++] = off;
                off += 16;
                const int br = (w2 & T_BRANCH) != 0;
                const int lit = !br && (((w1 & T_TYPE_MASK) == T_CONST) || ((w2 & T_TYPE_MASK) == T_CONST) ||
                                        ((w3 & T_TYPE_MASK) == T_CONST));
                if (lit) { if (off + 16 <= max) loff[nl++] = off; off += 16; }
                if (w0 & T_END) break;
            }
            const u32 walk_end = off;

            static u8 snap[16384];
            const u32 nb = rsx_fp_instr_copy(buf, max, snap, 1024u);
            CHECK(nb != RSX_FP_INSTR_OVERFLOW && nb == ni);
            CHECK(rsx_fp_instr_equal(buf, max, snap, nb) == 1);     /* the copy matches its source */
            if (nb != ni) break;
            eq_ok++;
            if (ni == 0) continue;     /* under one block: no instruction to mutate */
            run_n++;

            /* (1) inline-constant mutation: literal slots change, the snapshot and the hash do not */
            if (nl) {
                static u8 orig[16384];
                memcpy(orig, buf, max);
                const u32 h_before = rsx_fp_code_hash(buf, max);
                for (u32 k = 0; k < nl; k++)
                    for (u32 b = 0; b < 16; b++) buf[loff[k] + b] = (unsigned char)rnd();
                u32 ssz = 0;
                CHECK(rsx_fp_instr_equal(buf, max, snap, nb) == 1);
                CHECK(rsx_fp_code_hash(buf, max) == h_before);
                CHECK(rsx_fp_code_hash_sized(buf, max, &ssz) == h_before);
                /* the full-span memcmp that used to gate the memo misses on the same bytes */
                if (memcmp(buf, orig, walk_end < max ? walk_end : max) != 0) lit_mut++;
                memcpy(buf, orig, max);
            }

            /* (2) opcode-bit mutation in a walked instruction block: the snapshot must miss */
            {
                const u32 k = (u32)(rnd() % ni);
                const u32 bit = rnd() % 128u;
                buf[ioff[k] + bit / 8u] ^= (unsigned char)(1u << (bit % 8u));
                const int same = rsx_fp_instr_equal(buf, max, snap, nb);
                CHECK(same == 0);
                if (same == 0) op_miss++;
                buf[ioff[k] + bit / 8u] ^= (unsigned char)(1u << (bit % 8u));
                CHECK(rsx_fp_instr_equal(buf, max, snap, nb) == 1);
            }

            /* (3) bytes past the walked end are not part of the snapshot: changing them keeps it equal */
            if (walk_end < max) {
                const u32 at = walk_end + (u32)(rnd() % (max - walk_end));
                const unsigned char keep = buf[at];
                buf[at] ^= 0x5Au;
                CHECK(rsx_fp_instr_equal(buf, max, snap, nb) == 1);
                buf[at] = keep;
                tail_ok++;
            }

            /* (4) gamma candidates: units(masks) == candidates & nonzero(masks), for any masks */
            {
                const u32 cand = rsx_fp_texture_gamma_candidates(buf, max);
                u8 masks[16];
                u32 nz = 0;
                for (u32 u = 0; u < 16; u++) {
                    masks[u] = (rnd() % 3u == 0) ? 0u : (u8)(1u + rnd() % 15u);
                    if (masks[u]) nz |= 1u << u;
                }
                const u32 want = cand & nz;
                CHECK(rsx_fp_texture_gamma_units(buf, max, masks) == want);
                u8 zero[16] = {0};
                CHECK(rsx_fp_texture_gamma_units(buf, max, zero) == 0);
                if (rsx_fp_texture_gamma_units(buf, max, masks) == want) gam_ok++;
            }
        }
        CHECK(eq_ok == 6000);
        CHECK(lit_mut > 500);          /* literal mutations really did change the raw span bytes */
        CHECK(run_n > 5000);
        CHECK(op_miss == run_n);       /* every opcode-bit mutation in a walked block missed */
        CHECK(tail_ok > 1000);
        CHECK(gam_ok == run_n);
        printf("instruction snapshot: %lld programs, %lld literal-mutated spans, %lld opcode misses, %lld tail edits, %lld gamma sets\n",
               eq_ok, lit_mut, op_miss, tail_ok, gam_ok);
    }

    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
