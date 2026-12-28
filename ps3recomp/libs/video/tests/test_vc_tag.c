/* Host test: VCACHE hot tags (rsx_vc_tag.h), Round 52 Task 1.
 *
 * The backend (rsx_d3d12_backend.c) cannot be built on the host, so the sync protocol is exercised here
 * on a model table with the same shape: a set of VCTAG_WAYS entries per slot, a tag array next to the
 * entries, and the same mutation sites as the backend (store, hit, LRU eviction, slab free, dynamic
 * tombstone). Every mutation goes through the rsx_vc_tag.h helpers, exactly as in the backend.
 *
 * After every operation the test checks:
 *   - tag and entry agree on used, the key fields and dynamic (the sync invariant);
 *   - the tag probe returns the same way as a full scan of the entries (the old probe), for hits and misses.
 *
 * Build (ASan + UBSan, -Werror):
 *   cc -std=gnu17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1 \
 *      -I ps3recomp/libs/video ps3recomp/libs/video/tests/test_vc_tag.c -o vc_tag_test
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_vc_tag.h"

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
    uint32_t vb_off;
} MEntry;

static MEntry  ents[NTABLE];
static VCTag   tags[NTABLE];
static uint32_t frame;
static uint32_t n_dyn_marks, n_evict, n_slab_freed;

/* Same shape as the backend's vc_slot: first way of the set. */
static uint32_t slot_of(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    uint64_t h = st ^ (ix * 0x9E3779B97F4A7C15ull) ^ (((uint64_t)first << 32) | count) ^ (uint64_t)kind;
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (uint32_t)(h & (NSLOTS - 1u)) * VCTAG_WAYS;
}

/* Mirror of vc_free_entry: the entry and its tag are cleared together. */
static void free_entry(uint32_t idx)
{
    memset(&ents[idx], 0, sizeof ents[idx]);
    vc_tag_clear(&tags[idx]);
}

/* Mirror of vc_lookup_impl. content_changed simulates vc_check failing (guest bytes moved). */
static MEntry* lookup(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, int content_changed)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    const int w = vc_tag_probe(&tags[base], kind, st, ix, first, count);
    if (w < 0) return NULL;
    const uint32_t idx = base + (uint32_t)w;
    VCTag* tag = &tags[idx];
    if (tag->dynamic) return NULL;                       /* tombstone: the entry is not dereferenced */
    MEntry* e = &ents[idx];
    if (content_changed) {
        e->dynamic = 1;
        vc_tag_mark_dynamic(tag);
        n_dyn_marks++;
        return NULL;
    }
    e->last_frame = frame;
    return e;
}

/* Mirror of vc_store (way choice, dynamic skip, eviction, arena refusal not modelled). */
static void store(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count, uint32_t vb_off)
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
        e = &ents[base];
        for (uint32_t w = 1; w < VCTAG_WAYS; w++)
            if (ents[base + w].last_frame < e->last_frame) e = &ents[base + w];
        n_evict++;
    }
    const uint32_t idx = (uint32_t)(e - ents);
    if (e->used) free_entry(idx);
    MEntry tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.used = 1; tmp.st = st; tmp.ix = ix; tmp.kind = kind; tmp.first = first; tmp.count = count;
    tmp.last_frame = frame; tmp.vb_off = vb_off;
    *e = tmp;
    vc_tag_set(&tags[idx], kind, st, ix, first, count);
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
}

static void check_probe(uint32_t kind, uint64_t st, uint64_t ix, uint32_t first, uint32_t count)
{
    const uint32_t base = slot_of(kind, st, ix, first, count);
    const int w = vc_tag_probe(&tags[base], kind, st, ix, first, count);
    const int r = ref_probe(kind, st, ix, first, count);
    /* The probe finds the way of a tombstone too; lookup is what reports it as a miss. */
    CHECK(w == r);
}

/* ---- scripted cases: each one is named after the sync rule it checks ------------------------------- */

static void case_store_and_hit(void)
{
    memset(ents, 0, sizeof ents);
    memset(tags, 0, sizeof tags);
    store(0, 0x1111, 0, 0, 64, 1000);
    check_sync();
    CHECK(lookup(0, 0x1111, 0, 0, 64, 0) != NULL);      /* hit: the entry is dereferenced */
    CHECK(lookup(0, 0x1111, 0, 0, 65, 0) == NULL);      /* count differs: miss */
    CHECK(lookup(1, 0x1111, 0, 0, 64, 0) == NULL);      /* kind differs: miss */
    CHECK(lookup(0, 0x1111, 1, 0, 64, 0) == NULL);      /* ix differs: miss */
    check_probe(0, 0x1111, 0, 0, 64);
}

static void case_store_same_key_rebuild(void)
{
    store(0, 0x2222, 0, 8, 16, 2000);
    check_sync();
    store(0, 0x2222, 0, 8, 16, 3000);                   /* same key: the way is reused, no second entry */
    check_sync();
    uint32_t n = 0;
    for (uint32_t i = 0; i < NTABLE; i++) if (tags[i].used && tags[i].st == 0x2222) n++;
    CHECK(n == 1);
    MEntry* e = lookup(0, 0x2222, 0, 8, 16, 0);
    CHECK(e != NULL && e->vb_off == 3000);
}

static void case_eviction_lru(void)
{
    /* Fill one set with four keys that share the slot, then a fifth: the least recently used way goes. */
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
    CHECK(lookup(0, k[0], 0, 0, 3, 0) == NULL);
    CHECK(lookup(0, k[4], 0, 0, 3, 0) != NULL);
    CHECK(lookup(0, k[1], 0, 0, 3, 0) != NULL);
    check_probe(0, k[0], 0, 0, 3);
    check_probe(0, k[4], 0, 0, 3);
}

static void case_slab_free(void)
{
    store(2, 0x3333, 0x44, 0, 9, 65536u * 2u + 4u);     /* lies in slab [131072, 196608) */
    store(2, 0x3334, 0x44, 0, 9, 10u);                  /* elsewhere */
    check_sync();
    slab_free(131072u, 196608u);
    check_sync();
    CHECK(lookup(2, 0x3333, 0x44, 0, 9, 0) == NULL);    /* freed: tag cleared with the entry */
    CHECK(lookup(2, 0x3334, 0x44, 0, 9, 0) != NULL);    /* kept */
    check_probe(2, 0x3333, 0x44, 0, 9);
}

static void case_dynamic_tombstone(void)
{
    store(3, 0x5555, 0x66, 0, 12, 40);
    check_sync();
    CHECK(lookup(3, 0x5555, 0x66, 0, 12, 1) == NULL);   /* content changed: tombstone */
    check_sync();
    const uint32_t b = slot_of(3, 0x5555, 0x66, 0, 12);
    const int w = vc_tag_probe(&tags[b], 3, 0x5555, 0x66, 0, 12);
    CHECK(w >= 0 && tags[b + (uint32_t)w].dynamic == 1);
    CHECK(lookup(3, 0x5555, 0x66, 0, 12, 0) == NULL);   /* a tombstone stays a miss, the entry is not read */
    store(3, 0x5555, 0x66, 0, 12, 99);                  /* store of a tombstoned key is skipped */
    check_sync();
    const MEntry* e = &ents[b + (uint32_t)w];
    CHECK(e->vb_off == 40 && e->dynamic == 1);
    check_probe(3, 0x5555, 0x66, 0, 12);
}

/* ---- randomized sequence: store / hit / content change / slab free over a small key universe ------- */

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng % n); }

static void case_random(void)
{
    memset(ents, 0, sizeof ents);
    memset(tags, 0, sizeof tags);
    n_dyn_marks = n_evict = n_slab_freed = 0;
    for (uint32_t op = 0; op < 60000; op++) {
        frame = op / 16u;
        const uint32_t kind = rnd(4);
        const uint64_t st = 1u + rnd(900);
        const uint64_t ix = rnd(3) ? 0u : (uint64_t)rnd(4);
        const uint32_t first = rnd(4) * 8u, count = 1u + rnd(12);
        switch (rnd(10)) {
        case 0: case 1: case 2: case 3:
            store(kind, st, ix, first, count, rnd(1u << 20));
            break;
        case 4: case 5: case 6: case 7:
            lookup(kind, st, ix, first, count, rnd(20) == 0);
            break;
        case 8:
            check_probe(kind, st, ix, first, count);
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
}

static void case_layout(void)
{
    CHECK(sizeof(VCTag) == 32u);
    CHECK(VCTAG_WAYS * sizeof(VCTag) == 128u);          /* one set = two 64-byte cache lines */
    CHECK(32768u * sizeof(VCTag) == 1u << 20);          /* the backend table (VC_TABLE = 32768): 1 MB of tags */
}

int main(void)
{
    case_layout();
    case_store_and_hit();
    case_store_same_key_rebuild();
    case_eviction_lru();
    case_slab_free();
    case_dynamic_tombstone();
    case_random();
    printf("test_vc_tag: %s (%d checks, %d failures)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
