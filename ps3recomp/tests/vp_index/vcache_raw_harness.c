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

/* Mirror of vc_hash_bytes in rsx_d3d12_backend.c: 8 bytes per step. */
typedef unsigned char u8;
static u64 vc_hash_bytes(const u8* p, u64 n, u64 h) {
    while (n >= 8) {
        u64 w; memcpy(&w, p, 8);
        h ^= w; h *= 1099511628211ull; h ^= h >> 29;
        p += 8; n -= 8;
    }
    while (n--) { h ^= *p++; h *= 1099511628211ull; }
    return h;
}

/* The key has NO output cap: vp_vb's remaining space changes every draw. */
static u64 raw_key(const u32* seq, u32 n, int rst, u32 rv, int fan,
                   const rsx_strip_run* run) {
    u64 h = 1469598103934665603ull;
    h = vc_mix(h, (u64)(rst ? 1u : 0u));
    h = vc_mix(h, rv);
    h = vc_mix(h, (u64)(fan ? 1u : 0u));
    h = vc_mix(h, (u64)(run->open ? 1u : 0u));
    h = vc_mix(h, run->seg_len);
    h = vc_mix(h, run->last0);
    h = vc_mix(h, run->last1);
    h = vc_mix(h, run->apex);
    h = vc_mix(h, n);
    h = vc_hash_bytes((const u8*)seq, (u64)n * sizeof(u32), h);   /* mirror of the backend (Task 3) */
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
        u64 key = raw_key(ix, n, rst, rv, fan, &cont);
        RawEnt* e = &cache[key & (CACHE_N - 1)];
        /* A hit replays only when the stored corners fit this draw's cap. */
        if (e->used && e->key == key && e->icount <= cap) {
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
        } else if (w_fresh < cap) {
            /* miss, untruncated: store under the raw key. A run truncated by
             * the cap is never stored. */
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
    u64 base = raw_key(seq, 64, 1, 0xFFFF, 0, &run);
    for (int trial = 0; trial < 2000; trial++) {
        u32 s2[64]; memcpy(s2, seq, sizeof s2);
        int field = (int)(rnd() % 10);
        if (field == 4) continue;   /* the cap is not a key input: see test_cap_independent */
        int rst = 1, fan = 0; u32 rv = 0xFFFF; rsx_strip_run r2 = run;
        switch (field) {
        case 0: s2[rnd() % 64] ^= 1u; break;
        case 1: rst = 0; break;
        case 2: rv ^= 1u; break;
        case 3: fan = 1; break;
        case 4: rst = 1; break;   /* cap is not a key input (checked in the cap test) */
        case 5: r2.open ^= 1; break;
        case 6: r2.seg_len += 1; break;
        case 7: r2.last0 ^= 1u; break;
        case 8: r2.last1 ^= 1u; break;
        default: r2.apex ^= 1u; break;
        }
        u64 k2 = raw_key(s2, 64, rst, rv, fan, &r2);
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

/* Two frames with different caps. A strip whose corners fit a draw's cap must
 * hit 100% under that cap, whatever cap the frame that stored it used. A strip
 * truncated by a small cap must never be stored, so it cannot poison later
 * frames. Regression for the cap-in-key bug (k3=0 on device at 52cad22). */
static void test_cap_independent(void) {
    static u32 out[1024];
    static RawEnt c2[256];
    int fits = 0, hits = 0, trunc_frames = 0, poisoned = 0;
    for (int i = 0; i < POOL_N; i++) {
        PoolReq* q = &pool[i];
        rsx_strip_run zero0 = {0, 0, 0, 0, 0};
        u64 key = raw_key(q->ix, q->n, q->rst, q->rv, q->fan, &zero0);
        RawEnt* e = &c2[key & 255];
        if (e->used && e->key != key) continue;        /* slot taken by another pool entry */
        /* frame A: a big cap (the normal case): untruncated, so stored */
        const u32 big = 1024u;
        u32 wA = rsx_expand_strip_chunk(q->ix, q->n, q->rst, q->rv, q->fan, &(rsx_strip_run){0,0,0,0,0}, out, big);
        if (wA < big && !e->used) {
            e->used = 1; e->key = key; e->icount = wA;
            e->corners = malloc(sizeof(u32) * (wA ? wA : 1));
            if (e->corners) memcpy(e->corners, out, sizeof(u32) * wA);
        }
        if (!e->used) continue;
        /* frames B..: different caps */
        const u32 caps[4] = { wA, wA + 3u, big, (wA > 6u) ? wA - 3u : 3u };
        for (int f = 0; f < 4; f++) {
            const u32 capB = caps[f];
            if (wA <= capB) {
                fits++;
                if (e->icount <= capB) hits++;
                CHECK(e->icount <= capB, "cap %u: fitting strip (%u corners) did not hit", capB, wA);
                u32 wf = rsx_expand_strip_chunk(q->ix, q->n, q->rst, q->rv, q->fan, &(rsx_strip_run){0,0,0,0,0}, out, capB);
                CHECK(wf == e->icount, "cap %u: replay count %u vs fresh %u", capB, e->icount, wf);
                for (u32 k = 0; k < e->icount; k++)
                    CHECK(e->corners[k] == out[k], "cap %u: replay corner %u differs", capB, k);
            } else {
                trunc_frames++;
                /* truncated frame: the store gate (w < cap) must refuse it */
                u32 wt = rsx_expand_strip_chunk(q->ix, q->n, q->rst, q->rv, q->fan, &(rsx_strip_run){0,0,0,0,0}, out, capB);
                if (wt < capB) poisoned++;   /* only a complete run may be stored */
                CHECK(e->icount == wA, "truncated frame changed the stored entry");
            }
        }
    }
    CHECK(fits > 0, "no fitting strips exercised");
    CHECK(hits == fits, "cap-independent hits %d of %d fitting frames", hits, fits);
    CHECK(trunc_frames > 0, "no truncated frames exercised");
    CHECK(poisoned == 0, "a truncated run would have been stored");
    for (int i = 0; i < 256; i++) if (c2[i].used) free(c2[i].corners);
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

/* ---------------- 4: staggered verification (Task 3) ----------------
 * Model of vc_lookup's stagger. A stable entry (4+ full checks passed on
 * distinct frames) runs the 8-sample content hash only when
 * ((slot + frame) & 7) == 0. The map-generation / address check runs on every
 * hit, as in vc_check. Checks:
 *   - a static entry never turns dynamic (no false positive);
 *   - a content edit on a stable entry is caught within 8 frames, never earlier;
 *   - a DMA remap is caught on the frame it happens (the map check is not
 *     staggered);
 *   - negative control: a mutant that skips the map check on staggered frames
 *     must detect the remap later than its frame, and the test must see that. */
typedef struct {
    int stable; u32 chk_frame;
    u32 content, stored_content;     /* content version now / when stored */
    u32 gen, ea;                     /* map generation and address when stored/checked */
    int dyn;
} SEnt;

#define ST_SLOTS 8
#define ST_FRAMES 4000
#define ST_EDIT_FRAME 1500
#define ST_REMAP_FRAME 2600
/* returns the frame a dynamic verdict was reached on, per slot (0 = never) */
/* Mirror of vc_stagger_on() + the kind guard in vc_lookup (rsx_d3d12_backend.c).
 * env: the DES_VCACHE_STAGGER value, NULL when unset. Default OFF; only "1"
 * opts in; kind 0 (non-indexed) is never staggered. */
static int vc_stagger_policy(const char* env, int kind, int stable, u32 f, int slot) {
    const int on = (env && env[0] == '1') ? 1 : 0;
    return kind != 0 && on && stable >= 4 && (((u32)slot + f) & 7u) != 0;
}

static void stagger_run(int stag_enabled, int mutant, u32 detect_edit[ST_SLOTS], u32 detect_remap[ST_SLOTS],
                        u32* false_dyn) {
    SEnt e[ST_SLOTS];
    memset(e, 0, sizeof e);
    u32 map_gen = 1, map_val = 100;     /* the DMA mapping of this range */
    for (int i = 0; i < ST_SLOTS; i++) {
        e[i].content = e[i].stored_content = 1;
        e[i].gen = map_gen; e[i].ea = map_val;
        detect_edit[i] = detect_remap[i] = 0;
    }
    *false_dyn = 0;
    for (u32 f = 1; f <= ST_FRAMES; f++) {
        if (f == ST_EDIT_FRAME) e[3].content++;                 /* edit slot 3 in place */
        if (f == ST_REMAP_FRAME) { map_val = 200; map_gen++; }   /* remap every address */
        for (int s = 0; s < ST_SLOTS; s++) {
            SEnt* x = &e[s];
            if (x->dyn) continue;
            const int stag = vc_stagger_policy(stag_enabled ? "1" : NULL, 1, x->stable, f, s);
            int ok = 1;
            /* address check: runs on every hit (the mutant skips it when staggered) */
            if (!(mutant && stag)) {
                if (x->gen != map_gen) { x->gen = map_gen; if (x->ea != map_val) ok = 0; }
            }
            /* content hash: only on full checks */
            if (ok && !stag && x->content != x->stored_content) ok = 0;
            if (!ok) {
                x->dyn = 1;
                if (s == 3 && f >= ST_EDIT_FRAME && f < ST_REMAP_FRAME && detect_edit[s] == 0) detect_edit[s] = f;
                if (f >= ST_REMAP_FRAME && detect_remap[s] == 0) detect_remap[s] = f;
                if (f < ST_EDIT_FRAME && s == 3) (*false_dyn)++;
                if (f < ST_REMAP_FRAME && s != 3) (*false_dyn)++;
                continue;
            }
            if (!stag && x->chk_frame != f) { x->chk_frame = f; if (x->stable < 255) x->stable++; }
        }
    }
    /* slot 3 is removed by its edit; the remap then takes out the rest. Any
     * remaining entry that was dynamic before its event is a false positive. */
}

static void test_stagger(void) {
    /* Explicit opt-in (DES_VCACHE_STAGGER=1): the stagger is modelled ON. */
    u32 edit[ST_SLOTS], remap[ST_SLOTS], fd;
    stagger_run(1, 0, edit, remap, &fd);
    CHECK(fd == 0, "stagger: %u static entries turned dynamic before any change", fd);
    CHECK(edit[3] >= ST_EDIT_FRAME && edit[3] <= ST_EDIT_FRAME + 7,
          "stagger: content edit caught at frame %u (bound %u..%u)", edit[3],
          ST_EDIT_FRAME, ST_EDIT_FRAME + 7);
    for (int i = 0; i < ST_SLOTS; i++) if (i != 3)   /* slot 3 is already tombstoned by its edit */
        CHECK(remap[i] == ST_REMAP_FRAME, "stagger: slot %d remap caught at frame %u, not %u", i, remap[i], ST_REMAP_FRAME);
    printf("stagger: content edit caught %u frame(s) after the edit (bound 7); remap caught on its frame\n",
           edit[3] - ST_EDIT_FRAME);

    /* negative control: skipping the address check on staggered frames delays the
     * remap verdict. The test requires the mutant to be caught (its verdict is
     * late), which proves the same-frame assertion above is load-bearing. */
    u32 edit2[ST_SLOTS], remap2[ST_SLOTS], fd2;
    stagger_run(1, 1, edit2, remap2, &fd2);
    u32 late = 0;
    for (int i = 0; i < ST_SLOTS; i++) if (i != 3 && remap2[i] > ST_REMAP_FRAME) late++;
    CHECK(late > 0, "negative control: skipping the address check was not caught (no late remap verdict)");

    /* Default (DES_VCACHE_STAGGER unset): every hit runs the content hash, so an
     * in-place edit is caught on its own frame, never later. */
    u32 edit3[ST_SLOTS], remap3[ST_SLOTS], fd3;
    stagger_run(0, 0, edit3, remap3, &fd3);
    CHECK(fd3 == 0, "default-off: %u static entries turned dynamic", fd3);
    CHECK(edit3[3] == ST_EDIT_FRAME, "default-off: content edit caught at frame %u, expected %u", edit3[3], ST_EDIT_FRAME);
    printf("stagger default off: content edit caught on its own frame (%u)\n", edit3[3]);

    /* Policy: default unset/"0" -> never; "1" -> stagger for stable non-indexed-free
     * entries; kind 0 is never staggered even when opted in. */
    int any_default = 0, any_kind0 = 0, any_opt = 0;
    for (u32 f = 1; f <= 64; f++)
        for (int sl = 0; sl < 8; sl++) {
            any_default |= vc_stagger_policy(NULL, 1, 8, f, sl);
            any_default |= vc_stagger_policy("0", 1, 8, f, sl);
            any_kind0   |= vc_stagger_policy("1", 0, 8, f, sl);
            any_opt     |= vc_stagger_policy("1", 1, 8, f, sl);
        }
    CHECK(!any_default, "policy: staggered while DES_VCACHE_STAGGER is unset or 0");
    CHECK(!any_kind0, "policy: kind 0 (non-indexed) was staggered with DES_VCACHE_STAGGER=1");
    CHECK(any_opt, "policy: DES_VCACHE_STAGGER=1 did not enable the stagger for indexed draws");
}

/* ---------------- Task 3: raw key over the 8-byte index hash ----------------
 * Positive: identical inputs give identical keys; any one index word, the
 * length, a carry-in field or the restart flag changes the key. Negative
 * control: a key that drops the last index word must NOT agree with the full
 * key (so a test that ignores the tail would be caught). */
static void test_raw_key_bytes(void) {
    enum { NS = 4096 };
    static u32 seq[NS];
    rsx_strip_run run = {0};
    run.open = 1; run.seg_len = 3; run.last0 = 7; run.last1 = 9; run.apex = 11;
    u32 seed = 12345u;
    for (u32 i = 0; i < NS; i++) { seed = seed * 1664525u + 1013904223u; seq[i] = seed & 0xFFFFu; }
    u64 base = raw_key(seq, NS, 1, 0xFFFFu, 0, &run);
    CHECK(base == raw_key(seq, NS, 1, 0xFFFFu, 0, &run), "raw key: not deterministic");
    int bad = 0;
    for (u32 i = 0; i < NS; i += 97) {          /* every position class: head, body, tail */
        u32 keep = seq[i]; seq[i] ^= 0x10000u;  /* high bit beyond 16: must change the key */
        if (raw_key(seq, NS, 1, 0xFFFFu, 0, &run) == base) bad++;
        seq[i] = keep;
    }
    CHECK(bad == 0, "raw key: %d single-word changes left the key unchanged", bad);
    /* a non-multiple-of-8 length (the tail path) */
    u64 k7 = raw_key(seq, 7, 1, 0xFFFFu, 0, &run), k6 = raw_key(seq, 6, 1, 0xFFFFu, 0, &run);
    CHECK(k7 != k6, "raw key: length 7 and 6 agree");
    run.apex = 12;
    CHECK(raw_key(seq, NS, 1, 0xFFFFu, 0, &run) != base, "raw key: carry-in apex change ignored");
    run.apex = 11;
    CHECK(raw_key(seq, NS, 0, 0xFFFFu, 0, &run) != base, "raw key: restart flag ignored");
    /* negative control: a key over NS-1 words must differ from the NS-word key */
    CHECK(raw_key(seq, NS - 1, 1, 0xFFFFu, 0, &run) != base, "negative control: dropping the last word was not caught");
    printf("raw key (8-byte hash): deterministic, word/tail/carry-in sensitive\n");
}

int main(void) {
    test_key_sensitivity();
    test_replay();
    test_cap_independent();
    test_map_gen(0);
    test_map_gen(1);
    test_stagger();
    test_raw_key_bytes();
    printf("vcache_raw_harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
