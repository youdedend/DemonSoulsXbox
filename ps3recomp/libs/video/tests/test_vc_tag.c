/* Host test: VCACHE tags and hot records (rsx_vc_tag.h), Round 52 Task 1 and Round 55 Task 3C.
 *
 * The backend (rsx_d3d12_backend.c) cannot be built on the host, so the sync protocol is exercised here
 * on a model table with the same shape: a set of VCTAG_WAYS entries per slot, a tag array next to the
 * entries, a VCHitHot record per entry, and the same mutation sites as the backend (store, hit, LRU eviction,
 * slab free, dynamic tombstone, full hit). Every mutation goes through the rsx_vc_tag.h helpers, exactly as in the backend.
 *
 * After every operation the test checks:
 *   - tag and entry agree on used, the key fields and dynamic (the sync invariant);
 *   - the hot record agrees with the cold entry on every field a fast hit reads (Round 55: hot sync);
 *   - the tag probe returns the same way as a full scan of the entries (the old probe), for hits and misses.
 *
 * Round 55 (Task 3C) adds:
 *   - staggered fast-hit parity: a fast hit returns the same four fields as the cold VCEntry and never touches it;
 *   - map-generation change: the fast hit falls back to the exact path, which refreshes the hot record;
 *   - attribute-count change: the fast hit is refused;
 *   - dynamic tombstone: the hot record is cleared and a fast hit is refused;
 *   - vc_hot_lru_way picks the least recently used way (first one on a tie);
 *   - a negative control: skipping the hot clear on free is detected by the sync check.
 *
 * Build (ASan + UBSan, -Werror):
 *   cc -std=gnu17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1 \
 *      -I ps3recomp/libs/video ps3recomp/libs/video/tests/test_vc_tag.c -o vc_tag_test
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_vc_tag.h"
#include "rsx_vc_policy.h"

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define NSLOTS   256u                    /* sets; the table holds NSLOTS * VCTAG_WAYS entries */
#define NTABLE   (NSLOTS * VCTAG_WAYS)

/* The fields of the backend VCEntry that the sync protocol depends on. */
typedef struct {
    int      used;
    uint64_t st, ix;
    uint32_t kind, first, count;
    uint32_t dynamic;
    uint32_t last_frame;
    uint32_t vb_off, ib_off, icount, kept;
    uint32_t n_attr, map_gen, stable, chk_frame, hits;
    uint32_t run_open, run_seg, run_last0, run_last1, run_apex;   /* Round 56: kind-3 carried strip run */
} MEntry;

static MEntry    ents[NTABLE];
static VCTag     tags[NTABLE];
static VCHitHot  hot[NTABLE];
static uint32_t  frame;
static uint32_t  gen = 1, nattr = 2;          /* the GCM map generation and the attribute count of the draw */
static uint32_t  stagger_on = 0, stagger_mask = 15;
static int       g_mutate_no_hot_clear = 0;   /* negative control: free_entry forgets to clear the hot record */
static uint32_t  n_dyn_marks, n_evict, n_slab_freed, n_fast, n_fallback;

/* Same shape as the backend's vc_slot: first way of the set. */
static uint32_t slot_of(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    uint64_t h = st ^ (ix * 0x9E3779B97F4A7C15ull) ^ (((uint64_t)first << 32) | count) ^ (uint64_t)kind;
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (uint32_t)(h & (NSLOTS - 1u)) * VCTAG_WAYS;
}

/* The stagger decision for an entry (backend: rsx_vc_stagger_skip with vc_stagger_on and vc_stagger_mask). */
static int stag_of(uint32_t kind, uint32_t stable, uint32_t idx)
{
    return stagger_on && rsx_vc_stagger_skip(kind, stable, idx, frame, stagger_mask);
}

/* Mirror of vc_free_entry: the entry, its tag and its hot record are cleared together. */
static void free_entry(uint32_t idx)
{
    memset(&ents[idx], 0, sizeof ents[idx]);
    vc_tag_clear(&tags[idx]);
    if (!g_mutate_no_hot_clear) vc_hot_clear(&hot[idx]);
}

/* Way index of a live tag (dynamic or not), or -1. */
static int find_idx(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    const int w = vc_tag_probe(&tags[base], kind, st, ix, first, count);
    return w < 0 ? -1 : (int)(base + (uint32_t)w);
}

/* Mirror of the exact path, vc_lookup_impl + vc_check. content_changed simulates guest bytes moving in place. When
 * the stagger skips the hash this frame, vc_check does not look at the bytes, so content_changed is not seen. */
static MEntry* lookup(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, int content_changed)
{
    const int idx = find_idx(kind, st, ix, first, count);
    if (idx < 0) return NULL;
    if (tags[idx].dynamic) return NULL;                 /* tombstone: the entry is not dereferenced */
    MEntry* e = &ents[idx];
    const int stag = stag_of(kind, e->stable, (uint32_t)idx);
    if (e->n_attr != nattr || (content_changed && !stag)) {
        e->dynamic = 1;
        vc_tag_mark_dynamic(&tags[idx]);
        vc_hot_clear(&hot[idx]);
        n_dyn_marks++;
        return NULL;
    }
    if (e->map_gen != gen) e->map_gen = gen;            /* every attribute re-resolved to the stored address */
    if (!stag && e->chk_frame != frame) {               /* a full check, once per frame */
        e->chk_frame = frame;
        if (e->stable < 255) e->stable++;
    }
    e->hits++;
    e->last_frame = frame;
    hot[idx].map_gen = e->map_gen;                      /* Round 55: the full hit refreshes the hot record */
    hot[idx].stable = (uint8_t)e->stable;
    hot[idx].last_frame = frame;
    return e;
}

/* Mirror of vc_lookup_hit_impl. Returns 0 miss, 1 exact hit (the cold entry was read), 2 fast hit (hot record only). */
static int hit_fast(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, VCHit* out)
{
    const int idx = find_idx(kind, st, ix, first, count);
    if (idx < 0 || tags[idx].dynamic) return 0;
    const int stag = stag_of(kind, hot[idx].stable, (uint32_t)idx);
    if (vc_hot_can_fast_hit(&hot[idx], stag, gen, nattr)) {
        hot[idx].last_frame = frame;                    /* the hot record owns the LRU clock for a fast hit */
        out->vb_off = hot[idx].vb_off; out->ib_off = hot[idx].ib_off;
        out->icount = hot[idx].icount; out->kept = hot[idx].kept;
        out->run_open = hot[idx].run_open; out->run_seg = hot[idx].run_seg;
        out->run_last0 = hot[idx].run_last0; out->run_last1 = hot[idx].run_last1; out->run_apex = hot[idx].run_apex;
        return 2;
    }
    if (stag) n_fallback++;
    const MEntry* e = lookup(kind, st, ix, first, count, 0);
    if (!e) return 0;
    out->vb_off = e->vb_off; out->ib_off = e->ib_off;
    out->icount = e->icount; out->kept = e->kept;
    out->run_open = e->run_open; out->run_seg = e->run_seg;
    out->run_last0 = e->run_last0; out->run_last1 = e->run_last1; out->run_apex = e->run_apex;
    return 1;
}

/* Mirror of vc_store. */
static void store_full(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count,
                       uint32_t vb_off, uint32_t ib_off, uint32_t icount, uint32_t kept)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    MEntry* e = NULL;
    const int hw = vc_tag_probe(&tags[base], kind, st, ix, first, count);
    if (hw >= 0) e = &ents[base + (uint32_t)hw];
    if (hw >= 0 && tags[base + (uint32_t)hw].dynamic) return;      /* tombstone: store skipped */
    if (!e) {
        const int fw = vc_tag_free_way(&tags[base]);
        if (fw >= 0) e = &ents[base + (uint32_t)fw];
    }
    if (!e) {
        /* Round 55: the LRU way comes from the hot records, not the cold entries. */
        e = &ents[base + vc_hot_lru_way(&hot[base])];
        n_evict++;
    }
    const uint32_t idx = (uint32_t)(e - ents);
    if (e->used) free_entry(idx);
    MEntry tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.used = 1; tmp.st = st; tmp.ix = ix; tmp.kind = kind; tmp.first = first; tmp.count = count;
    tmp.last_frame = frame; tmp.vb_off = vb_off; tmp.ib_off = ib_off; tmp.icount = icount; tmp.kept = kept;
    tmp.n_attr = nattr; tmp.map_gen = gen; tmp.stable = 0; tmp.chk_frame = 0;
    *e = tmp;
    vc_tag_set(&tags[idx], kind, st, ix, first, count);
    vc_hot_set(&hot[idx], vb_off, ib_off, icount, kept, gen, frame, (uint8_t)nattr, 0, 1);
}

static void store(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, uint32_t vb_off)
{
    store_full(kind, st, ix, first, count, vb_off, vb_off + 4u, count, 3u);
}

/* Round 56: mirror of the k3 store in strip_ix_emit: vc_store, then the run fields go to the cold entry and, through
 * vc_hot_set_run, to the hot record. */
static void store_run(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, uint32_t vb_off,
                      uint32_t open, uint32_t seg, uint32_t l0, uint32_t l1, uint32_t apex)
{
    store_full(kind, st, ix, first, count, vb_off, vb_off + 4u, count, 3u);
    const int idx = find_idx(kind, st, ix, first, count);
    if (idx < 0) return;
    MEntry* e = &ents[idx];
    e->run_open = open ? 1u : 0u; e->run_seg = seg; e->run_last0 = l0; e->run_last1 = l1; e->run_apex = apex;
    vc_hot_set_run(&hot[idx], open, seg, l0, l1, apex);
}

/* Mirror of vc_slab_advance's sweep: free every live entry whose VB offset lies in [lo, hi). */
static void slab_free(uint32_t lo, uint32_t hi)
{
    for (uint32_t i = 0; i < NTABLE; i++) {
        if (!tags[i].used) continue;
        if (ents[i].vb_off >= lo && ents[i].vb_off < hi) { free_entry(i); n_slab_freed++; }
    }
}

/* Reference: the pre-Round-52 probe. Full entry scan, first match, dynamic reported as a miss. */
static int ref_probe(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    for (uint32_t w = 0; w < VCTAG_WAYS; w++) {
        const MEntry* e = &ents[base + w];
        if (e->used && e->st == st && e->ix == ix && e->kind == kind && e->first == first && e->count == count)
            return (int)w;
    }
    return -1;
}

/* Hot sync invariant. A used, live entry: the hot record matches the cold entry on every field a fast hit reads.
 * last_frame may run ahead of the cold entry (a fast hit moves only the hot clock). A free or tombstoned slot: the
 * hot record is all zero. Returns 1 when in sync. */
static int hot_in_sync(void)
{
    for (uint32_t i = 0; i < NTABLE; i++) {
        const MEntry* e = &ents[i];
        const VCHitHot* h = &hot[i];
        if (!e->used || tags[i].dynamic) {
            const uint8_t* b = (const uint8_t*)h;
            for (size_t k = 0; k < sizeof *h; k++) if (b[k]) return 0;
            continue;
        }
        if (h->vb_off != e->vb_off || h->ib_off != e->ib_off || h->icount != e->icount || h->kept != e->kept) return 0;
        if (h->map_gen != e->map_gen || h->n_attr != e->n_attr || h->stable != e->stable) return 0;
        if (h->has_bytes != 1) return 0;
        /* Round 56: the run fields mirror the cold entry (the kind-3 carried strip run). */
        if (h->run_open != e->run_open || h->run_seg != e->run_seg || h->run_last0 != e->run_last0) return 0;
        if (h->run_last1 != e->run_last1 || h->run_apex != e->run_apex) return 0;
        if (h->last_frame < e->last_frame) return 0;
    }
    return 1;
}

static void check_sync(void)
{
    int ok = 1;
    for (uint32_t i = 0; i < NTABLE && ok; i++) {
        const MEntry* e = &ents[i];
        const VCTag* t = &tags[i];
        if ((int)t->used != e->used) { ok = 0; break; }
        if (!e->used) { if (t->dynamic || e->dynamic) ok = 0; continue; }
        if (t->st != e->st || t->ix != e->ix || t->kind != e->kind || t->first != e->first
            || t->count != e->count || t->dynamic != e->dynamic) ok = 0;
    }
    CHECK(ok);
    CHECK(hot_in_sync());
}

static void check_probe(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    const int w = vc_tag_probe(&tags[base], kind, st, ix, first, count);
    const int r = ref_probe(kind, st, ix, first, count);
    /* The probe finds the way of a tombstone too; lookup is what reports it as a miss. */
    CHECK(w == r);
}

/* Fast-hit check for one key: a fast hit must return the cold entry's four fields, and it must not touch the cold
 * entry (no last_frame, no hits, no map_gen, no stable). Returns the hit kind (see hit_fast). */
static int check_fast(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    const int idx = find_idx(kind, st, ix, first, count);
    const MEntry before = idx >= 0 ? ents[idx] : (MEntry){ 0 };
    VCHit h;
    memset(&h, 0, sizeof h);
    const int r = hit_fast(kind, st, ix, first, count, &h);
    if (r == 2) {
        n_fast++;
        const MEntry* c = &ents[idx];
        CHECK(h.vb_off == c->vb_off && h.ib_off == c->ib_off && h.icount == c->icount && h.kept == c->kept);
        CHECK(c->last_frame == before.last_frame && c->hits == before.hits);
        CHECK(c->map_gen == before.map_gen && c->stable == before.stable);
    }
    return r;
}

/* ---- scripted cases: each one is named after the sync rule it checks ------------------------------- */

static void reset_all(void)
{
    memset(ents, 0, sizeof ents);
    memset(tags, 0, sizeof tags);
    memset(hot, 0, sizeof hot);
    frame = 0; gen = 1; nattr = 2; stagger_on = 0; stagger_mask = 15;
    n_dyn_marks = n_evict = n_slab_freed = n_fast = n_fallback = 0;
}

static void case_store_and_hit(void)
{
    reset_all();
    store(0, 0x1111, 0, 0, 64, 1000);
    check_sync();
    CHECK(lookup(0, 0x1111, 0, 0, 64, 0) != NULL);      /* hit: the entry is dereferenced */
    CHECK(lookup(0, 0x1111, 0, 0, 65, 0) == NULL);      /* count differs: miss */
    CHECK(lookup(1, 0x1111, 0, 0, 64, 0) == NULL);      /* kind differs: miss */
    CHECK(lookup(0, 0x1111, 1, 0, 64, 0) == NULL);      /* ix differs: miss */
    check_probe(0, 0x1111, 0, 0, 64);
    check_sync();
}

static void case_store_same_key_rebuild(void)
{
    reset_all();
    store(0, 0x2222, 0, 8, 16, 2000);
    check_sync();
    store(0, 0x2222, 0, 8, 16, 3000);                   /* same key: the way is reused, no second entry */
    check_sync();
    uint32_t n = 0;
    for (uint32_t i = 0; i < NTABLE; i++) if (tags[i].used && tags[i].st == 0x2222) n++;
    CHECK(n == 1);
    MEntry* e = lookup(0, 0x2222, 0, 8, 16, 0);
    CHECK(e != NULL && e->vb_off == 3000);
    check_sync();
}

static void case_eviction_lru(void)
{
    reset_all();
    /* Fill one set with five keys that share the slot, then a fifth: the least recently used way goes. */
    uint64_t k[5]; uint32_t n = 0;
    uint32_t target = 0;
    for (uint64_t st = 1; n < 5; st++) {
        const uint32_t s = slot_of(0, st, 0, 0, 3);
        if (n == 0) target = s;
        if (s == target) k[n++] = st;
    }
    frame = 10;
    for (int i = 0; i < 4; i++) { frame = 10 + (uint32_t)i; store(0, k[i], 0, 0, 3, 100u + (uint32_t)i); }
    check_sync();
    frame = 20;
    CHECK(lookup(0, k[1], 0, 0, 3, 0) != NULL);         /* k[1] is used now: not the LRU */
    frame = 21;
    store(0, k[4], 0, 0, 3, 500);                       /* set full: evicts the oldest (k[0]) */
    check_sync();
    CHECK(n_evict == 1);
    CHECK(lookup(0, k[0], 0, 0, 3, 0) == NULL);
    CHECK(lookup(0, k[4], 0, 0, 3, 0) != NULL);
    CHECK(lookup(0, k[1], 0, 0, 3, 0) != NULL);
    check_probe(0, k[0], 0, 0, 3);
    check_probe(0, k[4], 0, 0, 3);
    check_sync();
}

static void case_slab_free(void)
{
    reset_all();
    store(2, 0x3333, 0x44, 0, 9, 65536u * 2u + 4u);     /* lies in slab [131072, 196608) */
    store(2, 0x3334, 0x44, 0, 9, 10u);                  /* elsewhere */
    check_sync();
    slab_free(131072u, 196608u);
    check_sync();
    CHECK(lookup(2, 0x3333, 0x44, 0, 9, 0) == NULL);    /* freed: tag and hot record cleared with the entry */
    CHECK(lookup(2, 0x3334, 0x44, 0, 9, 0) != NULL);    /* kept */
    check_probe(2, 0x3333, 0x44, 0, 9);
    check_sync();
}

static void case_dynamic_tombstone(void)
{
    reset_all();
    store(3, 0x5555, 0x66, 0, 12, 40);
    check_sync();
    CHECK(lookup(3, 0x5555, 0x66, 0, 12, 1) == NULL);   /* content changed: tombstone */
    check_sync();
    const int idx = find_idx(3, 0x5555, 0x66, 0, 12);
    CHECK(idx >= 0 && tags[idx].dynamic == 1);
    CHECK(hot[idx].vb_off == 0 && hot[idx].icount == 0 && hot[idx].has_bytes == 0);   /* hot record cleared */
    CHECK(lookup(3, 0x5555, 0x66, 0, 12, 0) == NULL);   /* a tombstone stays a miss, the entry is not read */
    VCHit h;
    CHECK(hit_fast(3, 0x5555, 0x66, 0, 12, &h) == 0);   /* and the fast path refuses it */
    store(3, 0x5555, 0x66, 0, 12, 99);                  /* store of a tombstoned key is skipped */
    check_sync();
    const MEntry* e = &ents[idx];
    CHECK(e->vb_off == 40 && e->dynamic == 1);
    check_probe(3, 0x5555, 0x66, 0, 12);
    check_sync();
}

/* Round 55 (3C): a staggered fast hit returns the cold entry's fields and leaves the cold entry alone. */
static void case_staggered_parity(void)
{
    reset_all();
    stagger_on = 1;
    for (uint32_t k = 1; k <= 16; k++)
        store_full(2, 0x100u + k, k, 0, 9, 1000u + k * 16u, 2000u + k * 8u, 9u + k, 5u + k);
    for (frame = 1; frame <= 64; frame++) {
        for (uint32_t k = 1; k <= 16; k++) {
            CHECK(check_fast(2, 0x100u + k, k, 0, 9) != 0);   /* exact or fast: always a hit */
        }
        if ((frame & 7u) == 0u) check_sync();
    }
    CHECK(n_fast > 0);
    /* After many frames the entries are stable and most hits are fast. */
    CHECK(n_fast > 16u * 40u);
    /* The fields round-trip: a fast hit reads what was stored. */
    VCHit h;
    CHECK(hit_fast(2, 0x100u + 3u, 3u, 0, 9, &h) != 0);
    CHECK(h.vb_off == 1000u + 3u * 16u && h.ib_off == 2000u + 3u * 8u && h.icount == 12u && h.kept == 8u);
    check_sync();
}

/* Round 55 (3C): a map-generation change makes the fast hit fall back; the exact path refreshes the hot record. */
static void case_map_gen_fallback(void)
{
    reset_all();
    stagger_on = 1;
    store(2, 0x7777, 0x9, 0, 9, 4000);
    /* Make the entry stable and find a frame where the stagger skips the hash (a fast-hit frame). */
    int idx = find_idx(2, 0x7777, 0x9, 0, 9);
    VCHit h;
    for (frame = 1; frame < 200; frame++) if (hit_fast(2, 0x7777, 0x9, 0, 9, &h) == 2) break;
    CHECK(idx >= 0 && hot[idx].stable >= 4);
    while (!stag_of(2, hot[idx].stable, (uint32_t)idx)) { frame++; hit_fast(2, 0x7777, 0x9, 0, 9, &h); }
    CHECK(check_fast(2, 0x7777, 0x9, 0, 9) == 2);      /* fast before the change */
    gen++;                                              /* GCM map changed */
    CHECK(check_fast(2, 0x7777, 0x9, 0, 9) == 1);      /* not fast: exact fallback */
    CHECK(hot[idx].map_gen == gen && ents[idx].map_gen == gen);
    CHECK(check_fast(2, 0x7777, 0x9, 0, 9) == 2);      /* fast again on the new generation */
    check_sync();
}

/* Round 55 (3C): an attribute-count change makes vc_check refuse the entry (a tombstone), and the fast hit is refused first. */
static void case_nattr_change(void)
{
    reset_all();
    stagger_on = 1;
    store(2, 0x8888, 0xA, 0, 9, 5000);
    const int idx = find_idx(2, 0x8888, 0xA, 0, 9);
    VCHit h;
    for (frame = 1; frame < 200; frame++) {             /* stabilise the entry on the exact path */
        hit_fast(2, 0x8888, 0xA, 0, 9, &h);
        if (hot[idx].stable >= 4 && stag_of(2, hot[idx].stable, (uint32_t)idx)) break;
    }
    CHECK(hot[idx].stable >= 4);
    CHECK(check_fast(2, 0x8888, 0xA, 0, 9) == 2);      /* fast before the attribute change */
    nattr = 3;                                          /* the draw now has three attributes */
    CHECK(!vc_hot_can_fast_hit(&hot[idx], 1, gen, nattr));
    CHECK(check_fast(2, 0x8888, 0xA, 0, 9) == 0);      /* refused: the exact check drops it */
    CHECK(tags[idx].dynamic == 1);
    check_sync();
    nattr = 2;
}

/* Round 55 (3C): vc_hot_lru_way returns the least recently used way; a tie goes to the first way. */
static void case_hot_lru_way(void)
{
    VCHitHot set[VCTAG_WAYS];
    memset(set, 0, sizeof set);
    for (uint32_t i = 0; i < VCTAG_WAYS; i++) set[i].last_frame = VCTAG_WAYS - i;   /* decreasing: last way is oldest */
    CHECK(vc_hot_lru_way(set) == VCTAG_WAYS - 1u);
    for (uint32_t i = 0; i < VCTAG_WAYS; i++) set[i].last_frame = 7u;               /* all equal: first way */
    CHECK(vc_hot_lru_way(set) == 0u);
    for (uint32_t i = 0; i < VCTAG_WAYS; i++) set[i].last_frame = 100u + i;         /* increasing: first way */
    CHECK(vc_hot_lru_way(set) == 0u);
    /* Random sets against a plain argmin (first on a tie). */
    uint64_t r = 0x2545F4914F6CDD1Dull;
    for (int t = 0; t < 2000; t++) {
        uint32_t best = 0;
        for (uint32_t i = 0; i < VCTAG_WAYS; i++) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            set[i].last_frame = (uint32_t)(r % 9u);
            if (set[i].last_frame < set[best].last_frame) best = i;
        }
        CHECK(vc_hot_lru_way(set) == best);
    }
}

/* Round 55 (3C): the hot record is 32 bytes; the helpers keep it in sync. */
static void case_hot_helpers(void)
{
    VCHitHot h;
    /* Round 56: the run fields are cleared by vc_hot_set and set by vc_hot_set_run (open normalised to 0/1). */
    vc_hot_set(&h, 1, 2, 3, 4, 5, 6, 2, 1, 1);
    vc_hot_set_run(&h, 7u, 8u, 9u, 10u, 11u);
    CHECK(h.run_open == 1u && h.run_seg == 8u && h.run_last0 == 9u && h.run_last1 == 10u && h.run_apex == 11u);
    vc_hot_set_run(&h, 0u, 0u, 0u, 0u, 0u);
    CHECK(h.run_open == 0u && h.run_seg == 0u && h.run_apex == 0u);
    vc_hot_set_run(&h, 5u, 1u, 2u, 3u, 4u);
    CHECK(h.run_open == 1u);
    vc_hot_set(&h, 1, 2, 3, 4, 5, 6, 2, 1, 1);
    CHECK(h.run_open == 0u && h.run_seg == 0u && h.run_last0 == 0u && h.run_last1 == 0u && h.run_apex == 0u);
    vc_hot_set(&h, 1, 2, 3, 4, 5, 6, 2, 1, 1);
    CHECK(h.vb_off == 1 && h.ib_off == 2 && h.icount == 3 && h.kept == 4);
    CHECK(h.map_gen == 5 && h.last_frame == 6 && h.n_attr == 2 && h.stable == 1 && h.has_bytes == 1);
    CHECK(vc_hot_can_fast_hit(&h, 1, 5, 2));
    CHECK(!vc_hot_can_fast_hit(&h, 0, 5, 2));           /* not staggered: exact path */
    CHECK(!vc_hot_can_fast_hit(&h, 1, 6, 2));           /* map generation moved */
    CHECK(!vc_hot_can_fast_hit(&h, 1, 5, 3));           /* attribute count moved */
    vc_hot_clear(&h);
    CHECK(h.vb_off == 0 && h.icount == 0 && h.has_bytes == 0 && h.n_attr == 0);
}

/* Round 55 (3C): negative control. Skipping the hot clear on free must be seen by the sync check. */
static void case_negative_control(void)
{
    reset_all();
    store(0, 0xABCD, 0x1, 0, 4, 77);
    check_sync();
    g_mutate_no_hot_clear = 1;
    slab_free(0u, 0x1000u);                             /* frees the entry; the mutation leaves its hot record */
    g_mutate_no_hot_clear = 0;
    CHECK(!hot_in_sync());                              /* detected */
    memset(hot, 0, sizeof hot);                         /* clean up the injected stale record */
    check_sync();
}

/* Round 56: the run fields the k3 consumer reads come back identical from the fast path and from the exact path, across
 * stagger decisions and a map-generation change (which forces the exact path to refresh the hot record). */
static void case_run_parity(void)
{
    reset_all();
    stagger_on = 1;
    store_run(3, 0x5151, 0x7, 16, 24, 4096, 1u, 9u, 3u, 5u, 11u);
    uint32_t fast = 0, exact = 0;
    for (uint32_t f = 0; f < 64; f++) {
        frame = f;
        if (f == 40) gen++;                             /* the map moves: the stored address is re-resolved */
        VCHit h;
        memset(&h, 0, sizeof h);
        const int r = hit_fast(3, 0x5151, 0x7, 16, 24, &h);
        CHECK(r != 0);
        if (r == 2) fast++;
        if (r == 1) exact++;
        CHECK(h.run_open == 1u && h.run_seg == 9u && h.run_last0 == 3u && h.run_last1 == 5u && h.run_apex == 11u);
        CHECK(h.vb_off == 4096u && h.icount == 24u);
        check_sync();
    }
    CHECK(fast > 0);                                    /* the fast path was exercised */
    CHECK(exact > 0);                                   /* and so was the exact one */
    /* A rebuild with a different run replaces the carried run: no stale run field survives. */
    store_run(3, 0x5151, 0x7, 16, 24, 8192, 0u, 2u, 1u, 1u, 1u);
    VCHit h2;
    CHECK(hit_fast(3, 0x5151, 0x7, 16, 24, &h2) != 0);
    CHECK(h2.run_open == 0u && h2.run_seg == 2u && h2.run_last0 == 1u && h2.run_last1 == 1u && h2.run_apex == 1u);
    check_sync();
    stagger_on = 0;
}

/* Round 56: a dynamic tombstone clears the whole hot record, run fields included, and a fast hit is refused. A later
 * store of the same key is skipped (the tombstone keeps the key), so the run cannot come back. */
static void case_run_tombstone(void)
{
    reset_all();
    stagger_on = 0;
    store_run(3, 0x6161, 0x2, 0, 8, 512, 1u, 7u, 2u, 4u, 6u);
    frame = 1;
    CHECK(lookup(3, 0x6161, 0x2, 0, 8, 1) == NULL);     /* the bytes changed in place: tombstone */
    const int idx = find_idx(3, 0x6161, 0x2, 0, 8);
    CHECK(idx >= 0);                                    /* the key stays as a tombstone */
    if (idx >= 0) {
        CHECK(tags[idx].dynamic == 1);
        const uint8_t* b = (const uint8_t*)&hot[idx];
        int zero = 1;
        for (size_t k = 0; k < sizeof hot[idx]; k++) if (b[k]) zero = 0;
        CHECK(zero);                                    /* hot record cleared, run fields included */
    }
    VCHit h;
    memset(&h, 0, sizeof h);
    CHECK(hit_fast(3, 0x6161, 0x2, 0, 8, &h) == 0);     /* a tombstone is a miss */
    store_run(3, 0x6161, 0x2, 0, 8, 512, 0u, 0u, 0u, 0u, 0u);   /* skipped: the tombstone stays */
    CHECK(hit_fast(3, 0x6161, 0x2, 0, 8, &h) == 0);
    check_sync();
}

/* ---- randomized sequence: store / hit / content change / fast hit / slab free / map change ----------- */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng % n); }

static void case_random(void)
{
    reset_all();
    stagger_on = 1;
    for (uint32_t op = 0; op < 60000; op++) {
        frame = op / 16u;
        const uint32_t kind = rnd(4);
        const uint64_t st = 1u + rnd(900);
        const uint64_t ix = rnd(3) ? 0u : (uint64_t)rnd(4);
        const uint32_t first = rnd(4) * 8u, count = 1u + rnd(12);
        switch (rnd(14)) {
        case 0: case 1: case 2: case 3:
            store(kind, st, ix, first, count, rnd(1u << 20));
            break;
        case 4: case 5: case 6:
            lookup(kind, st, ix, first, count, rnd(20) == 0);
            break;
        case 7:
            check_probe(kind, st, ix, first, count);
            break;
        case 8: case 9: case 10:
            /* A small pool of staggerable keys, hit often enough to stabilise: exercises the fast path. */
            (void)check_fast(2u + rnd(2), 1u + rnd(24), 0u, 0u, 9u);
            break;
        case 11:
            if (rnd(40) == 0) gen++;                    /* the map changes now and then */
            if (rnd(8) == 0) store(2u + rnd(2), 1u + rnd(24), 0u, 0u, 9u, rnd(1u << 20));
            break;
        default:
            if (rnd(50) == 0) slab_free(rnd(1u << 20), (rnd(1u << 20)) + (1u << 16));
            break;
        }
        if ((op & 255u) == 0) check_sync();
    }
    check_sync();
    /* Every key that the scan finds is found by the tag probe, and the reverse. */
    for (uint64_t st = 1; st <= 900; st++)
        for (uint32_t kind = 0; kind < 4; kind++)
            check_probe(kind, st, 0, 0, 1);
    CHECK(n_dyn_marks > 0);
    CHECK(n_evict > 0);
    CHECK(n_slab_freed > 0);
    CHECK(n_fast > 0);
    CHECK(n_fallback > 0);
}

static void case_layout(void)
{
    CHECK(sizeof(VCTag) == 32u);
    CHECK(VCTAG_WAYS * sizeof(VCTag) == 128u);          /* one set = two 64-byte cache lines (VCTAG_WAYS = 4) */
    CHECK(sizeof(VCHitHot) == 64u);                     /* Round 56: the hot record is 64 bytes, one cache line */
    CHECK(offsetof(VCHitHot, run_open) == 27u);         /* run_open lives in the old pad byte */
    CHECK(32768u * sizeof(VCTag) == 1u << 20);          /* the backend table (VC_TABLE = 32768): 1 MB of tags */
    CHECK(32768u * sizeof(VCHitHot) == 2u << 20);       /* and 2 MB of hot records (Round 56) */
}

int main(void)
{
    case_layout();
    case_store_and_hit();
    case_store_same_key_rebuild();
    case_eviction_lru();
    case_slab_free();
    case_dynamic_tombstone();
    case_staggered_parity();
    case_map_gen_fallback();
    case_nattr_change();
    case_hot_lru_way();
    case_hot_helpers();
    case_run_parity();
    case_run_tombstone();
    case_negative_control();
    case_random();
    printf("test_vc_tag: %s (%d checks, %d failures)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
