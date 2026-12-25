/* rsx_vc_slab.h -- decisions for the VCACHE arena slabs (Round 26).
 *
 * The arena is cut into equal slabs. An entry lives wholly inside one slab (its VB and IB),
 * so a slab is the unit of reuse. The backend keeps the state and does the waits and the
 * evictions; these helpers only decide, so the rules can be tested on the host:
 *   - the next slab is the one after the current slab, never the one the frame uses;
 *   - a slab is reused only after its last job (the wait the caller performs);
 *   - an entry fits a slab, or it is refused; it is never split across two slabs;
 *   - an entry is evicted only when it lies in the slab being recycled.
 */
#ifndef RSX_VC_SLAB_H
#define RSX_VC_SLAB_H

#include <stdint.h>

/* Next slab after `cur`. Returns -1 when the frame being recorded (`cur_job`) already reads
 * that slab: the store is refused, and the producer never waits on its own job. Otherwise
 * returns the slab index and sets *wait_job to the job that last used it (0 = never used). */
static inline int vc_slab_next(const uint64_t* seq, uint32_t nslabs, uint32_t cur,
                               uint64_t cur_job, uint64_t* wait_job)
{
    const uint32_t nxt = (cur + 1u) % nslabs;
    const uint64_t last = seq[nxt];
    if (last == cur_job) return -1;
    *wait_job = last;
    return (int)nxt;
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
