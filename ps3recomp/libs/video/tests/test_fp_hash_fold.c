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

    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
