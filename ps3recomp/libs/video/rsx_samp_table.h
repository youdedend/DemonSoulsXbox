/* Batched sampler tables (Round 29B). The VP root signature binds one 16-wide sampler table (s0..s15) per draw
 * instead of sixteen one-descriptor tables. This header is the slot bookkeeping, pure C with no D3D12 calls, so
 * it is host-tested (ps3recomp/libs/video/tests/test_samp_table.c). The backend writes the 16 heap entries of a
 * slot and binds the table.
 *
 * Slot 0 is the default table: unit 0 uses sampler 0 (point/clamp), every other unit uses sampler 1
 * (linear/wrap). A draw with tex_set_mask == 0 uses slot 0 at O(1), with no state touched.
 *
 * Otherwise the draw's table is built from the default with only the set units overridden, so only the set bits
 * are read. It is looked up by hash, then by an exact match of all 16 sampler ids, across the 128 slots. A miss
 * takes a free slot, or evicts the least recently used slot whose last use is at least nbank jobs old. A slot
 * used by a job still in flight is never rewritten. If every slot is in flight, the draw falls back to slot 0. */
#ifndef PS3RECOMP_RSX_SAMP_TABLE_H
#define PS3RECOMP_RSX_SAMP_TABLE_H

#include <stdint.h>
#include <string.h>

#define RSX_SAMP_TBL_SLOTS 128u   /* 128 x 16 = 2048 descriptors: the sampler heap */
#define RSX_SAMP_TBL_UNITS 16u

typedef struct {
    uint16_t sid[RSX_SAMP_TBL_UNITS];   /* sampler id per unit (an index into the CPU sampler-desc array) */
    uint32_t hash;
    uint64_t last_job;                  /* job of the most recent use */
    int      valid;
} rsx_samp_slot;

typedef struct {
    rsx_samp_slot slot[RSX_SAMP_TBL_SLOTS];
    uint32_t hits, misses, full;        /* counters: lookups served, slots written, fallbacks to slot 0 */
} rsx_samp_tbl;

/* The sampler id a unit has when the guest set no state for it. */
static inline uint16_t rsx_samp_default_sid(unsigned u) { return u == 0 ? 0 : 1; }

/* FNV-1a over the 32 bytes of the 16 ids. */
static inline uint32_t rsx_samp_hash(const uint16_t sid[RSX_SAMP_TBL_UNITS])
{
    uint32_t h = 2166136261u;
    const unsigned char* p = (const unsigned char*)sid;
    for (unsigned i = 0; i < RSX_SAMP_TBL_UNITS * 2u; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static inline void rsx_samp_tbl_init(rsx_samp_tbl* t)
{
    memset(t, 0, sizeof *t);
    for (unsigned u = 0; u < RSX_SAMP_TBL_UNITS; u++) t->slot[0].sid[u] = rsx_samp_default_sid(u);
    t->slot[0].hash = rsx_samp_hash(t->slot[0].sid);
    t->slot[0].valid = 1;
    t->slot[0].last_job = UINT64_MAX;   /* the default table is never evicted */
}

/* The slot for a draw. sid_in[u] is consulted only for the units set in set_mask. *need_write is 1 when the slot
 * was just (re)assigned: the caller must then write the 16 heap entries from t->slot[s].sid. Returns 0 with
 * *need_write = 0 when every slot is in flight (the draw takes the default table). */
static inline unsigned rsx_samp_tbl_pick(rsx_samp_tbl* t, uint32_t set_mask,
                                         const uint16_t sid_in[RSX_SAMP_TBL_UNITS],
                                         uint64_t cur_job, unsigned nbank, int* need_write)
{
    *need_write = 0;
    if (set_mask == 0) return 0;                       /* the default table: O(1), nothing touched */

    uint16_t want[RSX_SAMP_TBL_UNITS];
    for (unsigned u = 0; u < RSX_SAMP_TBL_UNITS; u++)
        want[u] = (set_mask & (1u << u)) ? sid_in[u] : rsx_samp_default_sid(u);
    const uint32_t h = rsx_samp_hash(want);

    for (unsigned s = 0; s < RSX_SAMP_TBL_SLOTS; s++) {
        rsx_samp_slot* sl = &t->slot[s];
        if (sl->valid && sl->hash == h && memcmp(sl->sid, want, sizeof want) == 0) {
            sl->last_job = cur_job;
            t->hits++;
            return s;
        }
    }

    /* Miss: a free slot first, else the least recently used slot that no job in flight can still read. */
    int pick = -1;
    for (unsigned s = 1; s < RSX_SAMP_TBL_SLOTS; s++)
        if (!t->slot[s].valid) { pick = (int)s; break; }
    if (pick < 0) {
        uint64_t best = UINT64_MAX;
        for (unsigned s = 1; s < RSX_SAMP_TBL_SLOTS; s++) {
            const rsx_samp_slot* sl = &t->slot[s];
            const int eligible = cur_job >= (uint64_t)nbank && sl->last_job <= cur_job - (uint64_t)nbank;
            if (eligible && sl->last_job < best) { best = sl->last_job; pick = (int)s; }
        }
    }
    if (pick < 0) { t->full++; return 0; }

    rsx_samp_slot* sl = &t->slot[pick];
    memcpy(sl->sid, want, sizeof want);
    sl->hash = h;
    sl->last_job = cur_job;
    sl->valid = 1;
    t->misses++;
    *need_write = 1;
    return (unsigned)pick;
}

#endif /* PS3RECOMP_RSX_SAMP_TABLE_H */
