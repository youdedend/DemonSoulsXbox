/* Host check for the batched sampler table slots (rsx_samp_table.h). No D3D12: the test keeps its own model of the
 * sampler heap (128 slots x 16 entries) and checks that every draw sees its own 16 samplers, that a slot is never
 * rewritten while a job still in flight may read it, and that the default and fallback paths behave as specified.
 * Build (also wired into xbox/ci_check.py):
 *   cc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -I ps3recomp/libs/video ps3recomp/libs/video/tests/test_samp_table.c -o /tmp/test_samp_table
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rsx_samp_table.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define NBANK 3u

/* The sampler heap as the GPU would see it: heap[s][u] is the sampler id at slot s, entry u. */
static uint16_t heap[RSX_SAMP_TBL_SLOTS][RSX_SAMP_TBL_UNITS];
/* The last job each slot was used by, tracked here, not by the header. */
static uint64_t last_use[RSX_SAMP_TBL_SLOTS];
static int used[RSX_SAMP_TBL_SLOTS];

static uint64_t rng = 0x2545F4914F6CDD1Dull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 11); }

/* One lookup through the header, then the model: heap write on need_write, and the in-flight check. */
static unsigned request(rsx_samp_tbl* t, uint32_t mask, const uint16_t sid[16], uint64_t job, int* wrote)
{
    int nw = 0;
    const unsigned s = rsx_samp_tbl_pick(t, mask, sid, job, NBANK, &nw);
    if (nw) {
        /* A rewrite is legal only when no job in flight can still read the slot. */
        CHECK(s != 0);
        CHECK(!used[s] || (job >= NBANK && last_use[s] <= job - NBANK));
        for (unsigned u = 0; u < 16; u++) heap[s][u] = t->slot[s].sid[u];
    }
    if (s != 0 || mask == 0) { used[s] = 1; last_use[s] = job; }
    if (wrote) *wrote = nw;
    return s;
}

static void test_basics(void)
{
    rsx_samp_tbl t;
    rsx_samp_tbl_init(&t);
    CHECK(t.slot[0].valid && t.slot[0].hash == rsx_samp_hash(t.slot[0].sid));
    CHECK(t.slot[0].sid[0] == 0);
    int ok = 1;
    for (unsigned u = 1; u < 16; u++) if (t.slot[0].sid[u] != 1) ok = 0;
    CHECK(ok);

    /* tex_set_mask == 0: slot 0, O(1), no counter or slot touched */
    uint16_t junk[16]; memset(junk, 0xAB, sizeof junk);
    int nw = 7;
    const rsx_samp_slot before = t.slot[1];
    CHECK(rsx_samp_tbl_pick(&t, 0u, junk, 5, NBANK, &nw) == 0 && nw == 0);
    CHECK(t.hits == 0 && t.misses == 0 && t.full == 0);
    CHECK(memcmp(&before, &t.slot[1], sizeof before) == 0);

    /* a set bit whose sampler is the default: matches slot 0, no write */
    uint16_t dflt[16];
    for (unsigned u = 0; u < 16; u++) dflt[u] = rsx_samp_default_sid(u);
    CHECK(rsx_samp_tbl_pick(&t, 0x0001u, dflt, 6, NBANK, &nw) == 0 && nw == 0);

    /* a new table: a miss into a free slot, then the same table hits the same slot */
    uint16_t a[16]; for (unsigned u = 0; u < 16; u++) a[u] = (uint16_t)(u + 2);
    const unsigned sa = rsx_samp_tbl_pick(&t, 0xFFFFu, a, 7, NBANK, &nw);
    CHECK(sa >= 1 && nw == 1 && t.misses == 1);
    CHECK(memcmp(t.slot[sa].sid, a, sizeof a) == 0);
    /* hits: the default-sampler match above, then this one */
    CHECK(rsx_samp_tbl_pick(&t, 0xFFFFu, a, 8, NBANK, &nw) == sa && nw == 0 && t.hits == 2);

    /* one unit differs: a different table, a different slot */
    uint16_t b[16]; memcpy(b, a, sizeof b); b[9] = 99;
    const unsigned sb = rsx_samp_tbl_pick(&t, 0xFFFFu, b, 8, NBANK, &nw);
    CHECK(sb != sa && sb >= 1 && nw == 1);

    /* unset units ignore sid_in: the same set bits with different junk in unset units is the same table */
    uint16_t c1[16], c2[16];
    for (unsigned u = 0; u < 16; u++) { c1[u] = (uint16_t)(u + 2); c2[u] = (uint16_t)(u + 2); }
    c2[3] = 1234;                                   /* unit 3 is unset in the mask below */
    const uint32_t m = 0xFFFFu & ~(1u << 3);
    const unsigned s1 = rsx_samp_tbl_pick(&t, m, c1, 9, NBANK, &nw);
    const unsigned s2 = rsx_samp_tbl_pick(&t, m, c2, 9, NBANK, &nw);
    CHECK(s1 == s2 && nw == 0);
}

static void test_eviction(void)
{
    /* fill all 127 non-default slots at job 20 with distinct tables */
    rsx_samp_tbl t;
    rsx_samp_tbl_init(&t);
    memset(heap, 0, sizeof heap); memset(used, 0, sizeof used);
    memcpy(heap[0], t.slot[0].sid, sizeof t.slot[0].sid);
    uint16_t sid[16];
    unsigned slots[128];
    for (unsigned i = 0; i < 127; i++) {
        for (unsigned u = 0; u < 16; u++) sid[u] = (uint16_t)(2 + i);
        int nw = 0;
        slots[i] = request(&t, 0xFFFFu, sid, 20, &nw);
        CHECK(nw == 1 && slots[i] >= 1);
    }
    CHECK(t.misses == 127);

    /* job 22: everything is still in flight (last 20 > 22-3): no slot is free or eligible */
    for (unsigned u = 0; u < 16; u++) sid[u] = 500;
    int nw = 9;
    CHECK(rsx_samp_tbl_pick(&t, 0xFFFFu, sid, 22, NBANK, &nw) == 0);
    CHECK(nw == 0 && t.full == 1);

    /* job 23: last 20 <= 23-3 is eligible, the header evicts a slot and reports the write */
    const unsigned s23 = rsx_samp_tbl_pick(&t, 0xFFFFu, sid, 23, NBANK, &nw);
    CHECK(s23 >= 1 && nw == 1);

    /* LRU: at job 30, touch every slot except the one touched longest ago; that one must be evicted */
    rsx_samp_tbl t2;
    rsx_samp_tbl_init(&t2);
    for (unsigned i = 0; i < 127; i++) {
        for (unsigned u = 0; u < 16; u++) sid[u] = (uint16_t)(2 + i);
        int w = 0; rsx_samp_tbl_pick(&t2, 0xFFFFu, sid, 40, NBANK, &w);
    }
    for (unsigned i = 0; i < 127; i++) {
        if (i == 50) continue;                       /* the one left behind */
        for (unsigned u = 0; u < 16; u++) sid[u] = (uint16_t)(2 + i);
        int w = 0; rsx_samp_tbl_pick(&t2, 0xFFFFu, sid, 45, NBANK, &w);   /* touch: hits */
    }
    unsigned victim = 0;
    for (unsigned s = 1; s < 128; s++) if (t2.slot[s].last_job == 40) { victim = s; break; }
    for (unsigned u = 0; u < 16; u++) sid[u] = 777;
    int w = 0;
    const unsigned got = rsx_samp_tbl_pick(&t2, 0xFFFFu, sid, 45, NBANK, &w);
    CHECK(w == 1 && got == victim);
}

static void test_random(void)
{
    rsx_samp_tbl t;
    rsx_samp_tbl_init(&t);
    memset(heap, 0, sizeof heap); memset(used, 0, sizeof used);
    memcpy(heap[0], t.slot[0].sid, sizeof t.slot[0].sid);
    long long calls = 0, nz = 0, wr = 0, fb = 0;
    uint64_t job = 0;
    /* a pool of 300 sampler tables: about 2.3x the slots, so hits, evictions and in-flight fallbacks all occur */
    static uint16_t pool[300][16];
    static uint32_t pmask[300];
    for (unsigned k = 0; k < 300; k++) {
        for (unsigned u = 0; u < 16; u++) pool[k][u] = (uint16_t)(rnd() % 40u);
        pmask[k] = rnd() & 0xFFFFu;                      /* a table is (mask, ids): the same index, the same table */
    }
    for (int it = 0; it < 200000; it++) {
        if (rnd() % 150 == 0) job++;                     /* ~150 draws per job: 3 jobs in flight hold more than 127 tables */
        uint16_t sid[16];
        const unsigned k = rnd() % 300u;
        memcpy(sid, pool[k], sizeof sid);
        uint32_t mask = (rnd() % 20u == 0) ? 0u : pmask[k];
        int w = 0;
        const unsigned s = request(&t, mask, sid, job, &w);
        calls++;
        if (mask) nz++;
        if (w) wr++;
        if (mask && s == 0) fb++;
        /* the table the draw uses must hold this draw's samplers on its set units (defaults elsewhere) */
        if (mask && s != 0) {
            int ok = 1;
            for (unsigned u = 0; u < 16; u++) {
                const uint16_t want = (mask & (1u << u)) ? sid[u] : rsx_samp_default_sid(u);
                if (heap[s][u] != want) ok = 0;
            }
            CHECK(ok);
        }
        if (mask == 0) CHECK(s == 0);
    }
    CHECK(t.hits + t.misses + t.full == (uint32_t)nz);  /* every non-empty mask is exactly one of hit/miss/fallback */
    CHECK(wr == t.misses);
    CHECK(calls == 200000);
    printf("random: %lld draws, %lld non-empty masks, %u hits, %u misses, %u fallbacks\n",
           calls, nz, t.hits, t.misses, t.full);
    CHECK(t.hits > 1000 && t.misses > 300 && t.full > 0);
    (void)fb;
}

int main(void)
{
    test_basics();
    test_eviction();
    test_random();
    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
