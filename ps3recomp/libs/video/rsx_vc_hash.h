/* VCACHE byte hash (Round 30, Task 2).
 *
 * The VCACHE keys hash the guest index bytes (~700 KB per frame on Nexus) and the sampled
 * attribute windows (~86k small spans per frame). The old loop was one serial multiply chain
 * over 8-byte words. This version runs four independent 64-bit lanes over 32-byte blocks, so
 * the multiplies overlap, then folds a 16/8/4-byte tail and at most three single bytes.
 *
 * Properties kept: deterministic for identical input bytes and seed; the seed is chained across
 * calls like before (h = hash(p, n, h)); loads go through memcpy, so any alignment is safe and
 * there is no UB. The hash is only compared inside one process (the cache is in memory), so its
 * exact values may change. Pure C. Tested by tests/vp_index/test_vc_hash.c. */
#ifndef PS3RECOMP_RSX_VC_HASH_H
#define PS3RECOMP_RSX_VC_HASH_H

#include <stdint.h>
#include <string.h>

#define RSX_VCH_PRIME 1099511628211ull   /* FNV-1a 64-bit prime (odd: a bijection mod 2^64) */

static inline uint64_t rsx_vch_load64(const uint8_t* p)
{
    uint64_t w;
    memcpy(&w, p, 8);
    return w;
}

static inline uint64_t rsx_vch_step(uint64_t a, uint64_t w)
{
    a ^= w;
    a *= RSX_VCH_PRIME;
    return a ^ (a >> 29);
}

static inline uint64_t rsx_vc_hash_bytes(const uint8_t* p, uint64_t n, uint64_t h)
{
    /* Four lanes seeded from h, decorrelated by odd constants. */
    uint64_t a0 = h;
    uint64_t a1 = h ^ 0x9E3779B97F4A7C15ull;
    uint64_t a2 = h ^ 0xC2B2AE3D27D4EB4Full;
    uint64_t a3 = h ^ 0x165667B19E3779F9ull;
    while (n >= 32) {
        a0 = rsx_vch_step(a0, rsx_vch_load64(p));
        a1 = rsx_vch_step(a1, rsx_vch_load64(p + 8));
        a2 = rsx_vch_step(a2, rsx_vch_load64(p + 16));
        a3 = rsx_vch_step(a3, rsx_vch_load64(p + 24));
        p += 32; n -= 32;
    }
    /* Fold the lanes in a fixed order. */
    uint64_t x = a0;
    x = rsx_vch_step(x, a1);
    x = rsx_vch_step(x, a2);
    x = rsx_vch_step(x, a3);
    /* Tail: 16 bytes, then 8, then 4, then single bytes. */
    while (n >= 16) {
        x = rsx_vch_step(x, rsx_vch_load64(p));
        x = rsx_vch_step(x, rsx_vch_load64(p + 8));
        p += 16; n -= 16;
    }
    if (n >= 8) {
        x = rsx_vch_step(x, rsx_vch_load64(p));
        p += 8; n -= 8;
    }
    if (n >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);
        x = rsx_vch_step(x, (uint64_t)w);
        p += 4; n -= 4;
    }
    while (n--) {
        x ^= *p++;
        x *= RSX_VCH_PRIME;
    }
    return x;
}

#endif /* PS3RECOMP_RSX_VC_HASH_H */
