/* vp_index.h -- O(1) candidate index for the VP texture-slot and PSO caches
 * in rsx_d3d12_backend.c. Header-only, plain C, so the host ASan/UBSan harness
 * compiles this very code.
 *
 * A bucket chain lists entry indices in ASCENDING order (vpidx_rebuild pushes
 * from the back). A caller walks the chain and verifies every candidate
 * against the live entry, so a stale chain can cost time but can never change
 * a result: the first verified candidate is the entry a front-to-back linear
 * scan would have returned. Membership changes (insert, evict, slot re-key)
 * must set the owner's dirty flag so the chains are rebuilt before the next
 * lookup. */
#ifndef VP_INDEX_H
#define VP_INDEX_H

#include <string.h>

/* Entry index + 1 as stored in head[]/next[]; 0 terminates a chain. */
typedef unsigned short vpidx_link;

static inline void vpidx_rebuild(vpidx_link* head, vpidx_link* next,
                                 unsigned nbuckets, const unsigned* bucket_of,
                                 int n)
{
    memset(head, 0, sizeof(vpidx_link) * (size_t)nbuckets);
    for (int i = n - 1; i >= 0; i--) {           /* back-to-front push: ascending chains */
        const unsigned b = bucket_of[i] & (nbuckets - 1u);
        next[i] = head[b];
        head[b] = (vpidx_link)(i + 1);
    }
}

/* Walk a chain:  for (vpidx_link c = head[b]; c; c = next[c - 1]) { int i = c - 1; ... } */

#endif /* VP_INDEX_H */
