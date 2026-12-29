/* Round 38 (Task 1): pure policy helpers for the converted-draw vertex cache (rsx_d3d12_backend.c).
 * No D3D, no globals, no getenv: the backend holds the state and the switches, and the host test
 * (tests/vp_index/test_vc_policy.c) drives these functions directly.
 *
 * VCACHE_ADMIT2 (DES_VCACHE_ADMIT2, default 0, opt-in =1): a miss on a new key is stored only on its
 * second sighting. A direct-mapped ring of 16384 64-bit signatures remembers the first sighting.
 * Round 39: 2048 slots thrashed on a 4,000-draw frame (survival ~e^-2 per frame, most first sightings
 * were lost before their second), so vertex fills rose 40x. 16384 keeps ~78% of a 4,000-key frame. A mesh drawn
 * once (a transient, a one-shot particle or UI quad) then never reaches the 32 slabs, so it cannot
 * evict a mesh that is drawn every frame.
 *
 * VC_SKIPHASH (DES_VCACHE_SKIPHASH, default 1): an entry whose content hash passed in the current sync
 * epoch is not hashed again in that epoch. The epoch advances on every frame flip and on the vertex
 * cache invalidate methods (NV4097 0x1710 and 0x1714). */
#ifndef RSX_VC_POLICY_H
#define RSX_VC_POLICY_H

#include <stdint.h>

#define RSX_VC_SIGHT_BITS  14
#define RSX_VC_SIGHT_SLOTS (1u << RSX_VC_SIGHT_BITS)   /* direct-mapped: index = top bits of the mixed signature */

typedef struct rsx_vc_sight_ring {
    uint64_t sig[RSX_VC_SIGHT_SLOTS];   /* 0 = empty; a real signature is never 0 */
} rsx_vc_sight_ring;

/* Signature of one cache key. Mixes every field that picks the entry or its extent, so two draws
 * that differ in any of them never share a sighting. */
static inline uint64_t rsx_vc_sight_sig(uint64_t st, uint64_t ix, uint32_t kind, uint32_t first,
                                        uint32_t count, uint32_t vmin, uint32_t vmax)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t v[7] = {st, ix, kind, first, count, vmin, vmax};
    for (int i = 0; i < 7; i++) {
        h ^= v[i] + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        h *= 0x100000001b3ull;
    }
    return h ? h : 1u;   /* 0 means empty in the ring */
}

/* Returns 1 when the draw has been seen before (admit it), 0 on its first sighting (record it and
 * reject). A later sighting of a different key in the same slot evicts the old record. */
static inline uint32_t rsx_vc_sight_index(uint64_t sig)
{
    return (uint32_t)((sig * 0x9e3779b97f4a7c15ull) >> (64 - RSX_VC_SIGHT_BITS));
}

static inline int rsx_vc_sight_admit(rsx_vc_sight_ring* r, uint64_t sig)
{
    const uint32_t idx = rsx_vc_sight_index(sig);
    if (r->sig[idx] == sig) return 1;
    r->sig[idx] = sig;
    return 0;
}

/* The next epoch value: never 0, so a zeroed entry (verified_epoch = 0) is never verified. */
static inline uint32_t rsx_vc_epoch_next(uint32_t e)
{
    e++;
    return e ? e : 1u;
}

/* 1 when an entry whose content was verified in epoch `verified` may skip the hash now. */
static inline int rsx_vc_epoch_verified(uint32_t verified, uint32_t cur)
{
    return cur != 0u && verified == cur;
}

/* Round 54 (TASK 4A): staggered verification of a stable vertex-cache entry. Returns 1 when this frame skips the
 * sample content hash (the map-generation and attribute checks still run), 0 when it runs the full check.
 *   kind 0 (non-indexed) is never staggered; stable < 4 is not yet stable; stable_mask 0 disables stagger.
 *   stable >= 8: mask = stable_mask (default 15, DES_VC_STAGGER_MASK), so one frame in 16 is a full check.
 *   stable 4..7: mask = min(stable_mask, 7), so one frame in 8.
 * Each slot is offset by its index, so the full checks of different entries land on different frames. */
static inline int rsx_vc_stagger_skip(uint32_t kind, uint32_t stable, uint32_t slot_idx, uint32_t frame,
                                      uint32_t stable_mask)
{
    if (kind == 0u || stable < 4u || stable_mask == 0u) return 0;
    const uint32_t mask = (stable >= 8u) ? stable_mask : (stable_mask < 7u ? stable_mask : 7u);
    return ((slot_idx + frame) & mask) != 0u;
}

#endif /* RSX_VC_POLICY_H */
