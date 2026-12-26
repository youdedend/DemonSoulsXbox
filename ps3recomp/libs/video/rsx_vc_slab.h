/* rsx_vc_slab.h -- decisions for the VCACHE arena slabs (Round 26).
 *
 * The arena is cut into equal slabs. An entry lives wholly inside one slab (its VB and IB),
 * so a slab is the unit of reuse. The backend keeps the state and does the waits and the
 * evictions; these helpers only decide, so the rules can be tested on the host:
 *   - the next slab is the least recently used eligible slab (LRU), never the one the frame
 *     uses; a slab whose last job is the frame being recorded is never chosen (Round 27);
 *   - a slab is reused only after its last job (the wait the caller performs);
 *   - an entry fits a slab, or it is refused; it is never split across two slabs;
 *   - an entry is evicted only when it lies in the slab being recycled.
 */
#ifndef RSX_VC_SLAB_H
#define RSX_VC_SLAB_H

#include <stdint.h>

/* Next slab to recycle. Scans every other slab and returns the least recently used one
 * (smallest seq[s]). A slab stamped with cur_job is skipped: this frame reads it. A never-used
 * slab (seq 0) is taken first with *wait_job = 0. Otherwise *wait_job is the job that last
 * used the slab, and the caller waits for it. Ties go to the first slab in ring order after
 * cur. Returns -1 only when every other slab is stamped with cur_job.
 *
 * Round 27 fix: the earlier version looked only at (cur + 1) % nslabs, so one static draw
 * hit in that slab wedged the arena (stored=0, rej_mem every frame). This version never
 * decides on one slab alone. */
static inline int vc_slab_next(const uint64_t* seq, uint32_t nslabs, uint32_t cur,
                               uint64_t cur_job, uint64_t* wait_job)
{
    int best = -1;
    uint64_t best_seq = 0;
    for (uint32_t off = 1; off < nslabs; off++) {
        const uint32_t s = (cur + off) % nslabs;
        const uint64_t last = seq[s];
        if (last == cur_job) continue;            /* read by the frame being recorded */
        if (best < 0 || last < best_seq) { best = (int)s; best_seq = last; }
    }
    if (best < 0) return -1;
    *wait_job = best_seq;
    return best;
}

/* Does an entry of nv verts / ni indices fit the free space of the current slab? */
static inline int vc_slab_fits(uint32_t nv, uint32_t ni, uint32_t slab_vb, uint32_t slab_ib,
                               uint32_t used_vb, uint32_t used_ib)
{
    if (nv > slab_vb || ni > slab_ib) return 0;          /* can never fit a slab */
    return used_vb + nv <= slab_vb && used_ib + ni <= slab_ib;
}

/* Does an arena VB offset (in verts) lie in `slab`? Entries are evicted only on this test. */
static inline int vc_slab_owns(uint32_t vb_off, uint32_t slab_vb, uint32_t slab)
{
    return slab_vb != 0u && vb_off / slab_vb == slab;
}

#endif /* RSX_VC_SLAB_H */
