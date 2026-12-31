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
/* Lane decorrelation constants, shared by rsx_vc_hash_bytes and rsx_vc_hash_small (Round 33). */
#define RSX_VCH_L1 0x9E3779B97F4A7C15ull
#define RSX_VCH_L2 0xC2B2AE3D27D4EB4Full
#define RSX_VCH_L3 0x165667B19E3779F9ull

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
    uint64_t a1 = h ^ RSX_VCH_L1;
    uint64_t a2 = h ^ RSX_VCH_L2;
    uint64_t a3 = h ^ RSX_VCH_L3;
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

/* Round 33: inline fast path for the 4/8/12/16-byte attribute windows that vc_span_hash hashes ~16 times per draw.
 * Exactly rsx_vc_hash_bytes(p, nb, h) for nb in {4, 8, 12, 16} (no 32-byte block: lanes fold, then the tail). Any
 * other nb: the caller must use rsx_vc_hash_bytes. Loads go through memcpy, so any alignment is safe. */
static inline uint64_t rsx_vc_hash_small(const uint8_t* p, uint32_t nb, uint64_t h)
{
    uint64_t x = h;
    x = rsx_vch_step(x, h ^ RSX_VCH_L1);
    x = rsx_vch_step(x, h ^ RSX_VCH_L2);
    x = rsx_vch_step(x, h ^ RSX_VCH_L3);
    if (nb >= 16) {                       /* the 16-byte tail loop runs once */
        x = rsx_vch_step(x, rsx_vch_load64(p));
        x = rsx_vch_step(x, rsx_vch_load64(p + 8));
        p += 16; nb -= 16;
    }
    if (nb >= 8) { x = rsx_vch_step(x, rsx_vch_load64(p)); p += 8; nb -= 8; }
    if (nb >= 4) { uint32_t w; memcpy(&w, p, 4); x = rsx_vch_step(x, (uint64_t)w); }
    return x;
}

/* Round 31: sampled hash for long guest index buffers. n <= 256 is the exact full hash. Longer
 * inputs mix the length into the seed, then hash the first 64 B, the last 64 B and six evenly
 * spaced 32 B windows in between (at most 320 B read, whatever n is). Bytes outside those windows
 * do not change the result, so this is a key for a cache whose hit path does not re-verify the
 * bytes it was keyed on. Alignment-safe and UB-free (every load goes through rsx_vc_hash_bytes).
 * Interior window k starts at 64 + (n - 160) * k / 5, so the last one ends exactly at n - 64. */
static inline uint64_t rsx_vc_hash_sampled(const uint8_t* p, uint64_t n, uint64_t seed)
{
    if (n <= 256) return rsx_vc_hash_bytes(p, n, seed);
    uint64_t h = rsx_vch_step(seed, n);
    h = rsx_vc_hash_bytes(p, 64, h);                     /* head */
    h = rsx_vc_hash_bytes(p + (n - 64), 64, h);          /* tail */
    const uint64_t span = n - 160;                       /* window starts run 64 .. n - 96 */
    for (uint32_t k = 0; k < 6; k++)
        h = rsx_vc_hash_bytes(p + (64 + span * k / 5), 32, h);
    return h;
}

#endif /* PS3RECOMP_RSX_VC_HASH_H */
