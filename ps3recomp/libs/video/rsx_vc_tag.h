/* rsx_vc_tag.h -- hot tag array for the VCACHE table (Round 52, Task 1).
 *
 * The table entries (VCEntry in rsx_d3d12_backend.c) are about 528 bytes each, so a 32768-entry table
 * is about 17 MB and does not fit the 4 MB L3 of the Xbox Series S. A 4-way probe that reads whole
 * entries touches about four cache lines that miss the L3. This file defines a parallel array of compact
 * tags, one per entry, 32 bytes each. A 4-way set is 128 bytes (two cache lines), and the whole tag table
 * is 1 MB. The probe reads tags only; it dereferences the full entry only on a tag match.
 *
 * Sync rule: a tag mirrors the key fields and the used/dynamic flags of its entry. Every change to those
 * fields in the backend goes through the helpers below (vc_tag_set, vc_tag_clear, vc_tag_mark_dynamic), so
 * the two arrays cannot drift apart. The host test (ps3recomp/libs/video/tests/test_vc_tag.c) checks it.
 */
#ifndef RSX_VC_TAG_H
#define RSX_VC_TAG_H

#include <stdint.h>
#include <string.h>

#define VCTAG_WAYS 4u   /* must equal VC_WAYS in rsx_d3d12_backend.c (the backend asserts it) */

typedef struct {
    uint64_t st, ix;                /* attribute-state hash, index-sequence hash */
    uint32_t first, count;
    uint8_t  used, kind, dynamic, pad;
} VCTag;

/* Fails to compile unless the tag is exactly 32 bytes (4 ways = two 64-byte cache lines). */
typedef char vc_tag_size_is_32[(sizeof(VCTag) == 32u) ? 1 : -1];

static inline int vc_tag_match(const VCTag* t, uint32_t kind, uint64_t st, uint64_t ix,
                               uint32_t first, uint32_t count)
{
    return t->used && t->st == st && t->ix == ix && (uint32_t)t->kind == kind
        && t->first == first && t->count == count;
}

/* Way (0..VCTAG_WAYS-1) of the set that holds the key, or -1. The first match wins, as before. */
static inline int vc_tag_probe(const VCTag* set, uint32_t kind, uint64_t st, uint64_t ix,
                               uint32_t first, uint32_t count)
{
    for (uint32_t w = 0; w < VCTAG_WAYS; w++)
        if (vc_tag_match(&set[w], kind, st, ix, first, count)) return (int)w;
    return -1;
}

/* First unused way of the set, or -1. */
static inline int vc_tag_free_way(const VCTag* set)
{
    for (uint32_t w = 0; w < VCTAG_WAYS; w++)
        if (!set[w].used) return (int)w;
    return -1;
}

static inline void vc_tag_set(VCTag* t, uint32_t kind, uint64_t st, uint64_t ix,
                              uint32_t first, uint32_t count)
{
    t->st = st; t->ix = ix; t->first = first; t->count = count;
    t->kind = (uint8_t)kind; t->used = 1; t->dynamic = 0; t->pad = 0;
}

static inline void vc_tag_clear(VCTag* t)
{
    memset(t, 0, sizeof *t);
}

/* The entry became a 0-byte tombstone: the key stays, the probe reports a miss. */
static inline void vc_tag_mark_dynamic(VCTag* t)
{
    t->dynamic = 1;
}

/* Round 55 (Task 3): the hot record for one VCACHE entry. It carries exactly the fields a staggered hit reads, so a
 * hit can be served without dereferencing the 528-byte VCEntry (17 MB table, far larger than the Series S L3).
 * Parallel to VCEntry: one VCHitHot per entry, 32 bytes each, 1 MB for the 32768-entry table. The backend keeps it in
 * sync at every mutation site (store, free, tombstone, full hit). last_frame is the LRU clock for the set; a fast hit
 * updates it here only, so vc_hot_lru_way is the authority for eviction. */
typedef struct {
    uint32_t vb_off, ib_off, icount, kept;
    uint32_t map_gen, last_frame;
    uint8_t  n_attr, stable, has_bytes, pad;
    uint32_t pad2;
} VCHitHot;

/* What a hit consumer reads from an entry (the arena offsets and the counts). Shared by the backend and the host test. */
typedef struct VCHit { uint32_t vb_off, ib_off, icount, kept; } VCHit;

/* Fails to compile unless the hot record is exactly 32 bytes. */
typedef char vc_hot_size_is_32[(sizeof(VCHitHot) == 32u) ? 1 : -1];

static inline void vc_hot_set(VCHitHot* h, uint32_t vb_off, uint32_t ib_off, uint32_t icount, uint32_t kept,
                              uint32_t map_gen, uint32_t last_frame, uint8_t n_attr, uint8_t stable, uint8_t has_bytes)
{
    h->vb_off = vb_off; h->ib_off = ib_off; h->icount = icount; h->kept = kept;
    h->map_gen = map_gen; h->last_frame = last_frame;
    h->n_attr = n_attr; h->stable = stable; h->has_bytes = has_bytes; h->pad = 0;
    h->pad2 = 0;
}

static inline void vc_hot_clear(VCHitHot* h)
{
    memset(h, 0, sizeof *h);
}

/* Way (0..VCTAG_WAYS-1) with the smallest last_frame; the first one wins a tie, as the old scan did. Reads only the hot
 * records, so an eviction never touches the cold entries. */
static inline uint32_t vc_hot_lru_way(const VCHitHot* set)
{
    uint32_t w = 0;
    for (uint32_t i = 1; i < VCTAG_WAYS; i++)
        if (set[i].last_frame < set[w].last_frame) w = i;
    return w;
}

/* A staggered hit may be served from the hot record when the map generation and the attribute count still match the
 * stored ones. stag is the stagger decision for this frame (rsx_vc_stagger_skip). */
static inline int vc_hot_can_fast_hit(const VCHitHot* h, int stag, uint32_t map_gen, uint32_t nactive)
{
    return stag && h->map_gen == map_gen && (uint32_t)h->n_attr == nactive;
}

#endif /* RSX_VC_TAG_H */
