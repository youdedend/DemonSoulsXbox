/* Host ASan/UBSan harness for the kind-3 VCACHE raw-index key and the DMA
 * map-generation skip in rsx_d3d12_backend.c (Task 1).
 *
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o vcache_raw_harness ps3recomp/tests/vp_index/vcache_raw_harness.c && ./vcache_raw_harness
 *
 * What is checked:
 *  1. Raw-key replay: for random chunked strip runs (restart on/off, strip and
 *     fan, carry across chunks, random restart values), a cache keyed on the RAW
 *     guest index bytes + prim/restart config + cap + carry-in run, storing the
 *     corner count and carry-out run, replays exactly what a fresh
 *     rsx_expand_strip_chunk() produces. The expansion itself is the real header.
 *  2. Key sensitivity: changing any single key input (one index, restart flag,
 *     restart value, fan flag, cap, a carry-in field) changes the key.
 *  3. Map-generation skip: a model of the DMA resolve table with the writer
 *     sites from cellGcmSys.c. Whenever the stored generation still matches,
 *     the cached address equals a fresh resolve. A negative control drops one
 *     writer's bump and must be caught.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint8_t u8;

#include "rsx_strip_restart.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 20) { \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
    fprintf(stderr, "\n"); } } } while (0)

static u32 rng = 2463534242u;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* Same mixing as vc_mix in rsx_d3d12_backend.c (FNV-1a over 64-bit words). */
static u64 vc_mix(u64 h, u64 v) { h ^= v; h *= 1099511628211ull; return h; }

static u64 raw_key(const u32* seq, u32 n, int rst, u32 rv, int fan, u32 cap,
                   const rsx_strip_run* run) {
    u64 h = 1469598103934665603ull;
    h = vc_mix(h, (u64)(rst ? 1u : 0u));
    h = vc_mix(h, rv);
    h = vc_mix(h, (u64)(fan ? 1u : 0u));
    h = vc_mix(h, cap);
    h = vc_mix(h, (u64)(run->open ? 1u : 0u));
    h = vc_mix(h, run->seg_len);
    h = vc_mix(h, run->last0);
    h = vc_mix(h, run->last1);
    h = vc_mix(h, run->apex);
    h = vc_mix(h, n);
    for (u32 k = 0; k < n; k++) h = vc_mix(h, seq[k]);
    return h;
}

/* ---------------- 1 + 2: raw-key replay ---------------- */
#define CACHE_N 4096
typedef struct {
    int used; u64 key;
    u32 icount;                 /* corners written by the chunk */
    rsx_strip_run run_out;      /* carry-out after the chunk */
    u32* corners;               /* stored expansion (the arena copy) */
} RawEnt;
static RawEnt cache[CACHE_N];

static void run_eq(const rsx_strip_run* a, const rsx_strip_run* b, int* ok) {
    *ok = (a->open == b->open) && (a->seg_len == b->seg_len) && (a->last0 == b->last0) &&
          (a->last1 == b->last1) && (a->apex == b->apex);
}

#define POOL_N 48
typedef struct { u32 n, rv, cap; int rst, fan; u32 ix[240]; } PoolReq;
static PoolReq pool[POOL_N];

static void test_replay(void) {
    static u32 ix[300], out_fresh[1024], out_hit[1024];
    for (int i = 0; i < POOL_N; i++) {
        pool[i].n = 1 + rnd() % 240;
        pool[i].rst = (rnd() & 3) != 0;
        pool[i].rv = (rnd() & 1) ? 0xFFFFu : (rnd() % 8);
        pool[i].fan = (rnd() & 3) == 0;
        pool[i].cap = ((rnd() % 3) == 0) ? (1u + rnd() % 60) * 3u : 1024u;
        for (u32 k = 0; k < pool[i].n; k++)
            pool[i].ix[k] = (rnd() % 9 == 0) ? pool[i].rv : (rnd() % 12);
    }
    rsx_strip_run cont = {0, 0, 0, 0, 0};
    int carry = 0;
    for (int iter = 0; iter < 20000; iter++) {
        /* Half the requests repeat a pooled chunk (the real case: the same
         * strip is drawn again, frame after frame), so hits are exercised. */
        u32 n, rv, cap; int rst, fan;
        if (rnd() & 1) {
            const u32 pi = rnd() % POOL_N;
            n = pool[pi].n; rst = pool[pi].rst; rv = pool[pi].rv; fan = pool[pi].fan; cap = pool[pi].cap;
            memcpy(ix, pool[pi].ix, sizeof(u32) * n);
        } else {
            n = 1 + rnd() % 240;
            rst = (rnd() & 3) != 0;
            rv = (rnd() & 1) ? 0xFFFFu : (rnd() % 8);
            fan = (rnd() & 3) == 0;
            cap = ((rnd() % 3) == 0) ? (1u + rnd() % 60) * 3u : 1024u;
            for (u32 k = 0; k < n; k++) {
                /* small value range so repeats, seams and sentinels are common */
                ix[k] = (rnd() % 9 == 0) ? rv : (rnd() % 12);
            }
        }
        if (!carry) { cont.open = 0; cont.seg_len = 0; cont.last0 = cont.last1 = cont.apex = 0; }
        rsx_strip_run run_fresh = cont;
        u32 w_fresh = rsx_expand_strip_chunk(ix, n, rst, rv, fan, &run_fresh, out_fresh, cap);

        /* cache lookup keyed on the raw inputs, taken before expansion */
        u64 key = raw_key(ix, n, rst, rv, fan, cap, &cont);
        RawEnt* e = &cache[key & (CACHE_N - 1)];
        if (e->used && e->key == key) {
            /* hit: replay the stored corners and carry-out run */
            CHECK(e->icount == w_fresh, "hit count %u vs fresh %u (iter %d)", e->icount, w_fresh, iter);
            int same = 1;
            if (e->icount <= 1024) {
                for (u32 k = 0; k < e->icount; k++) if (e->corners[k] != out_fresh[k]) { same = 0; break; }
            }
            CHECK(same, "hit corners differ (iter %d)", iter);
            int rok; run_eq(&e->run_out, &run_fresh, &rok);
            CHECK(rok, "hit carry-out differs (iter %d)", iter);
            memcpy(out_hit, e->corners, sizeof(u32) * e->icount);
            (void)out_hit;
        } else {
            /* miss: store under the raw key */
            if (e->used) free(e->corners);
            e->used = 1; e->key = key; e->icount = w_fresh; e->run_out = run_fresh;
            e->corners = (u32*)malloc(sizeof(u32) * (w_fresh ? w_fresh : 1));
            if (e->corners) memcpy(e->corners, out_fresh, sizeof(u32) * w_fresh);
        }
        /* chain: continue the strip into the next chunk on some iterations */
        carry = (rnd() & 1);
        cont = run_fresh;
    }
    for (int i = 0; i < CACHE_N; i++) if (cache[i].used) free(cache[i].corners);
}

static void test_key_sensitivity(void) {
    u32 seq[64];
    for (u32 k = 0; k < 64; k++) seq[k] = rnd() % 100;
    rsx_strip_run run = {1, 5, 7, 9, 3};
    u64 base = raw_key(seq, 64, 1, 0xFFFF, 0, 384, &run);
    for (int trial = 0; trial < 2000; trial++) {
        u32 s2[64]; memcpy(s2, seq, sizeof s2);
        int field = (int)(rnd() % 10);
        int rst = 1, fan = 0; u32 rv = 0xFFFF, cap = 384; rsx_strip_run r2 = run;
        switch (field) {
        case 0: s2[rnd() % 64] ^= 1u; break;
        case 1: rst = 0; break;
        case 2: rv ^= 1u; break;
        case 3: fan = 1; break;
        case 4: cap += 3; break;
        case 5: r2.open ^= 1; break;
        case 6: r2.seg_len += 1; break;
        case 7: r2.last0 ^= 1u; break;
        case 8: r2.last1 ^= 1u; break;
        default: r2.apex ^= 1u; break;
        }
        u64 k2 = raw_key(s2, 64, rst, rv, fan, cap, &r2);
        if (field == 0 && memcmp(s2, seq, sizeof s2) == 0) continue;
        CHECK(k2 != base, "key unchanged when field %d changed", field);
    }
}

/* ---------------- 3: DMA map-generation skip ---------------- */
/* Model of the resolve table and the writer sites in cellGcmSys.c. */
#define PAGES 256
static u32 table[PAGES];
static u32 gen = 1;
static int drop_bump_mutant = 0;      /* negative control: one writer forgets to bump */

static u32 resolve(u32 page) { return table[page]; }

static void map_write(u32 page, u32 val, int bump) {
    table[page] = val;
    if (bump && !(drop_bump_mutant && page == 7)) gen++;
}

typedef struct { int valid; u32 gen; u32 page; u32 cached; } MapEnt;

/* vc_check's skip: only re-resolve when the generation moved. */
static int check_entry(MapEnt* e, int* skipped) {
    *skipped = 0;
    if (e->gen == gen) { *skipped = 1; return e->cached == resolve(e->page); }
    e->gen = gen;
    e->cached = resolve(e->page);
    return 1;   /* the resolve was just repeated: nothing to verify against */
}

static void test_map_gen(int negative) {
    drop_bump_mutant = negative;
    memset(table, 0, sizeof table);
    gen = 1;
    MapEnt ents[32];
    for (int i = 0; i < 32; i++) {
        ents[i].valid = 1; ents[i].page = (i < 4) ? 7u : rnd() % PAGES; ents[i].gen = 0; ents[i].cached = 0;
        map_write(ents[i].page, rnd(), 1);
        ents[i].gen = 0;
    }
    int bad = 0;
    for (int step = 0; step < 200000; step++) {
        u32 op = rnd() % 10;   /* 9 = quiet window */
        if (op == 9) {
            /* quiet window: one writer, then every entry is checked before any
             * other write. A writer that forgets its bump is caught here. */
            map_write((rnd() % 4 == 0) ? 7u : rnd() % PAGES, rnd(), 1);
            for (int i = 0; i < 32; i++) {
                int skipped;
                if (!check_entry(&ents[i], &skipped) && skipped) bad++;
            }
        } else if (op < 2) {
            /* map / unmap a page, as cellGcmMapEaIoAddress / Unmap do */
            map_write(rnd() % PAGES, (rnd() & 1) ? 0xFFFFu : rnd(), 1);
        } else if (op == 2) {
            /* full reset (init / reset memsets) */
            memset(table, 0xFF, sizeof table);
            gen++;
        } else {
            MapEnt* e = &ents[rnd() % 32];
            int skipped;
            int ok = check_entry(e, &skipped);
            if (skipped && !ok) bad++;   /* stale address served under an unchanged generation */
        }
    }
    if (negative) CHECK(bad > 0, "negative control: stale skip was not detected");
    else CHECK(bad == 0, "map_gen skip served %d stale addresses", bad);
    drop_bump_mutant = 0;
}

int main(void) {
    test_key_sensitivity();
    test_replay();
    test_map_gen(0);
    test_map_gen(1);
    printf("vcache_raw_harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
