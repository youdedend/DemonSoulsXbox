/* Host test: VCACHE byte hash (rsx_vc_hash.h). Round 30, Task 2.
 * Checks determinism, seed chaining, that every single-bit change of the input changes the
 * hash (each step is a bijection in each input word), unaligned loads under ASan, and reports the
 * speed against the previous serial 8-byte loop. Round 31: rsx_vc_hash_sampled checks. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>   /* clock(): portable across mingw and MSVC */
#include "rsx_vc_hash.h"

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t rng = 0x243F6A8885A308D3ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

/* The previous implementation, kept as the timing reference. */
static uint64_t old_hash_bytes(const uint8_t* p, uint64_t n, uint64_t h)
{
    while (n >= 8) {
        uint64_t w; memcpy(&w, p, 8);
        h ^= w; h *= 1099511628211ull; h ^= h >> 29;
        p += 8; n -= 8;
    }
    while (n--) { h ^= *p++; h *= 1099511628211ull; }
    return h;
}

static double now_s(void)
{
    return (double)clock() / (double)CLOCKS_PER_SEC;
}

int main(void)
{
    /* Determinism: same bytes, same seed, same result; and it is a pure function. */
    uint8_t buf[512];
    for (unsigned i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)rnd();
    CHECK(rsx_vc_hash_bytes(buf, 300, 77) == rsx_vc_hash_bytes(buf, 300, 77));
    CHECK(rsx_vc_hash_bytes(buf, 0, 5) == rsx_vc_hash_bytes(buf + 100, 0, 5));  /* empty: pointer unused */

    /* Seed matters, and the seed is chained across calls. */
    CHECK(rsx_vc_hash_bytes(buf, 64, 1) != rsx_vc_hash_bytes(buf, 64, 2));
    uint64_t c1 = rsx_vc_hash_bytes(buf, 40, 9);
    uint64_t c2 = rsx_vc_hash_bytes(buf + 40, 24, c1);
    CHECK(c2 == rsx_vc_hash_bytes(buf + 40, 24, rsx_vc_hash_bytes(buf, 40, 9)));

    /* Every single-bit flip changes the hash, for every length 1..200 and every bit position. */
    int flips_ok = 1;
    for (unsigned n = 1; n <= 200 && flips_ok; n++) {
        uint8_t* b = malloc(n);
        for (unsigned i = 0; i < n; i++) b[i] = (uint8_t)rnd();
        const uint64_t base = rsx_vc_hash_bytes(b, n, 0x1234u);
        for (unsigned i = 0; i < n && flips_ok; i++)
            for (unsigned bit = 0; bit < 8; bit++) {
                b[i] ^= (uint8_t)(1u << bit);
                if (rsx_vc_hash_bytes(b, n, 0x1234u) == base) flips_ok = 0;
                b[i] ^= (uint8_t)(1u << bit);
            }
        free(b);
    }
    CHECK(flips_ok);

    /* Unaligned starts: every offset 0..7 into a larger block, lengths around the block sizes.
     * Under ASan this checks the loads stay in bounds; the memcpy loads are alignment-safe. */
    uint8_t* big = malloc(4096);
    for (unsigned i = 0; i < 4096; i++) big[i] = (uint8_t)rnd();
    int same = 1;
    for (unsigned off = 0; off < 8; off++)
        for (unsigned n = 0; n <= 130; n++) {
            uint8_t* copy = malloc(n ? n : 1);
            memcpy(copy, big + off, n);
            if (rsx_vc_hash_bytes(big + off, n, 3) != rsx_vc_hash_bytes(copy, n, 3)) same = 0;
            free(copy);
        }
    CHECK(same);
    free(big);

    /* Spread: 20000 random 36-byte spans (the attribute-sample size) give no collisions. */
    enum { NS = 20000 };
    uint64_t* hs = malloc(sizeof(uint64_t) * NS);
    for (int i = 0; i < NS; i++) {
        uint8_t s[36];
        for (unsigned k = 0; k < sizeof s; k++) s[k] = (uint8_t)rnd();
        hs[i] = rsx_vc_hash_bytes(s, sizeof s, 0);
    }
    int coll = 0;
    for (int i = 0; i < NS && !coll; i++)
        for (int j = i + 1; j < NS; j++) if (hs[i] == hs[j]) { coll = 1; break; }
    CHECK(!coll);
    free(hs);

    /* Speed: the 700 KB index-sized buffer of a frame, both hashes, best of 5. */
    enum { BIG = 700 * 1024 };
    uint8_t* ib = malloc(BIG);
    for (unsigned i = 0; i < BIG; i++) ib[i] = (uint8_t)rnd();
    volatile uint64_t sink = 0;
    double best_old = 1e9, best_new = 1e9;
    for (int r = 0; r < 5; r++) {
        double t0 = now_s(); sink ^= old_hash_bytes(ib, BIG, 1); double t1 = now_s();
        if (t1 - t0 < best_old) best_old = t1 - t0;
        t0 = now_s(); sink ^= rsx_vc_hash_bytes(ib, BIG, 1); t1 = now_s();
        if (t1 - t0 < best_new) best_new = t1 - t0;
    }
    free(ib);
    /* Round 31: rsx_vc_hash_sampled. */
    {
        /* n <= 256 is exactly the full hash, for every length and seed. */
        uint8_t* sb = malloc(256 + 8);
        for (unsigned i = 0; i < 256 + 8; i++) sb[i] = (uint8_t)rnd();
        int exact = 1;
        for (unsigned n = 0; n <= 256; n++)
            for (unsigned off = 0; off < 3; off++)
                if (rsx_vc_hash_sampled(sb + off, n, 0x77u + n) != rsx_vc_hash_bytes(sb + off, n, 0x77u + n))
                    exact = 0;
        CHECK(exact);
        free(sb);
    }
    {
        /* n > 256: the length is mixed in, so a prefix of a longer buffer does not alias it. */
        enum { SN = 4096 };
        uint8_t* sb = malloc(SN);
        for (unsigned i = 0; i < SN; i++) sb[i] = (uint8_t)rnd();
        CHECK(rsx_vc_hash_sampled(sb, 1000, 5) != rsx_vc_hash_sampled(sb, 1001, 5));
        CHECK(rsx_vc_hash_sampled(sb, 1000, 5) == rsx_vc_hash_sampled(sb, 1000, 5));
        CHECK(rsx_vc_hash_sampled(sb, 1000, 5) != rsx_vc_hash_sampled(sb, 1000, 6));

        /* Mutation: every sampled byte must move the hash. Head 0..63, tail n-64..n-1, and each
         * interior window (start 64 + (n-160)*k/5, 32 bytes) at its first and last byte. */
        int det_ok = 1; int checked = 0;
        const unsigned ns[] = { 257, 300, 1000, 4096 };
        for (unsigned q = 0; q < sizeof ns / sizeof ns[0]; q++) {
            const unsigned n = ns[q];
            uint8_t* b = malloc(n);
            for (unsigned i = 0; i < n; i++) b[i] = (uint8_t)rnd();
            const uint64_t base = rsx_vc_hash_sampled(b, n, 0xABCDu);
            unsigned pos[64 + 64 + 12 + 2];
            unsigned np = 0;
            for (unsigned i = 0; i < 64; i++) pos[np++] = i;
            for (unsigned i = n - 64; i < n; i++) pos[np++] = i;
            for (unsigned k = 0; k < 6; k++) {
                const unsigned st = 64 + (unsigned)(((uint64_t)(n - 160) * k) / 5);
                pos[np++] = st; pos[np++] = st + 31;
            }
            for (unsigned j = 0; j < np; j++) {
                for (unsigned bit = 0; bit < 8; bit += 3) {     /* bits 0,3,6 */
                    b[pos[j]] ^= (uint8_t)(1u << bit);
                    checked++;
                    if (rsx_vc_hash_sampled(b, n, 0xABCDu) == base) det_ok = 0;
                    b[pos[j]] ^= (uint8_t)(1u << bit);
                }
            }
            free(b);
        }
        CHECK(det_ok);
        CHECK(checked > 0);

        /* Unaligned starts over the sampled path: ASan checks every window stays in bounds. */
        uint8_t* big = malloc(4096 + 8);
        for (unsigned i = 0; i < 4096 + 8; i++) big[i] = (uint8_t)rnd();
        int ua_ok = 1;
        for (unsigned off = 0; off < 8; off++)
            for (unsigned n = 250; n <= 2000; n += 37) {
                uint8_t* copy = malloc(n);
                memcpy(copy, big + off, n);
                if (rsx_vc_hash_sampled(big + off, n, 9) != rsx_vc_hash_sampled(copy, n, 9)) ua_ok = 0;
                free(copy);
            }
        CHECK(ua_ok);
        free(big);
        free(sb);
    }
    {
        /* Benchmark: 700 KB (one frame of index bytes). Full loop vs sampled, best of 5. */
        enum { BIGS = 700 * 1024 };
        uint8_t* ib = malloc(BIGS);
        for (unsigned i = 0; i < BIGS; i++) ib[i] = (uint8_t)rnd();
        volatile uint64_t sink2 = 0;
        /* Batches of 2000 sampled calls, so the clock resolution does not read the 320-byte hash as 0. */
        enum { BATCH = 2000 };
        double bf = 1e9, bs = 1e9;
        for (int r = 0; r < 5; r++) {
            double t0 = now_s(); sink2 ^= rsx_vc_hash_bytes(ib, BIGS, 1); double t1 = now_s();
            if (t1 - t0 < bf) bf = t1 - t0;
            t0 = now_s();
            for (int k = 0; k < BATCH; k++) sink2 ^= rsx_vc_hash_sampled(ib, BIGS, (uint64_t)k);
            t1 = now_s();
            if ((t1 - t0) / BATCH < bs) bs = (t1 - t0) / BATCH;
        }
        free(ib);
        printf("sampled vs full on 700 KB: full %.4f ms per call, sampled %.6f ms per call, speed-up %.0fx (sampled reads at most 320 B)\n",
               bf * 1e3, bs * 1e3, bs > 0 ? bf / bs : 0.0);
        CHECK(bs < bf);
    }
    printf("hash 700 KB: old %.3f ms (%.0f MB/s), new %.3f ms (%.0f MB/s), speed-up %.2fx (ASan/UBSan build: indicative only)\n",
           best_old * 1e3, BIG / best_old / 1e6, best_new * 1e3, BIG / best_new / 1e6, best_old / best_new);

    /* Round 33: rsx_vc_hash_small must equal rsx_vc_hash_bytes for nb 4/8/12/16, at every alignment and seed. */
    {
        static uint8_t buf[64];
        uint64_t seed_s = 0x1234567ull;
        int eq = 1;
        for (unsigned trial = 0; trial < 2000; trial++) {
            for (unsigned i = 0; i < sizeof buf; i++) { seed_s = seed_s * 6364136223846793005ull + 1442695040888963407ull; buf[i] = (uint8_t)(seed_s >> 56); }
            const uint32_t nbs[4] = { 4, 8, 12, 16 };
            for (unsigned k = 0; k < 4; k++)
                for (unsigned off = 0; off < 8; off++) {
                    const uint64_t h0 = (uint64_t)trial * 0x9E3779B97F4A7C15ull ^ off;
                    if (rsx_vc_hash_small(buf + off, nbs[k], h0) != rsx_vc_hash_bytes(buf + off, nbs[k], h0)) eq = 0;
                }
        }
        CHECK(eq);
        CHECK(rsx_vc_hash_small(buf, 4, 0) == rsx_vc_hash_bytes(buf, 4, 0));
        CHECK(rsx_vc_hash_small(buf, 16, 7) == rsx_vc_hash_bytes(buf, 16, 7));
    }

    printf("test_vc_hash: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
