/*
 * rsx_pso_recipe.h -- pure description of one guest-FP pipeline state object
 * ("recipe") and its on-disk record codec. Round 42: the backend records every
 * PSO it creates for a guest fragment program into <DES_SHADER_CACHE_DIR>/
 * pso_recipes.bin, and at startup recreates them from the cached DXBC so the
 * first frame of a level does not build pipelines on the render thread.
 *
 * Nothing here touches D3D12 or the backend state; the host test
 * (tests/test_pso_recipe.c) builds this header alone under ASan+UBSan.
 *
 * Record layout (fixed size, little-endian, 64 bytes):
 *   u32 magic 'PSOR'  | u32 version | payload (48 bytes) | u64 checksum
 *   payload: u64 vs_key, u64 ps_key, u64 zs, u64 po, u32 blend, u32 rtfmt,
 *            u8 nrt, u8 cmask, u8 cull, u8 vbkt, u8 pad[4] (written as 0)
 *   checksum: FNV-1a 64 over the 56 bytes before it (magic..payload).
 * A fixed record size means a corrupt record costs exactly one slot: the
 * loader skips it and keeps reading. A short tail is a truncation and stops
 * the stream.
 */
#ifndef RSX_PSO_RECIPE_H
#define RSX_PSO_RECIPE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_PSO_RECIPE_MAGIC   0x524F5350u   /* bytes "PSOR" read little-endian */
#define RSX_PSO_RECIPE_VERSION 1u
#define RSX_PSO_RECIPE_BYTES   64u           /* one encoded record */
#define RSX_PSO_RECIPE_PAYLOAD 48u
#define RSX_PSO_RECIPE_CAP     2048u         /* loader cap (Round 42) */

typedef struct RsxPsoRecipe {
    uint64_t vs_key;   /* DXBC cache key of the vertex shader (sc_key of "vs_5_0" + HLSL) */
    uint64_t ps_key;   /* DXBC cache key of the fragment shader ("ps_5_0" + HLSL) */
    uint64_t zs;       /* rsx_zs_key depth/stencil word */
    uint64_t po;       /* polygon offset: factor<<32 | bias, 0 = off */
    uint32_t blend;    /* rsx_blend_key */
    uint32_t rtfmt;    /* DXGI_FORMAT of RT0 */
    uint8_t  nrt;      /* 0..4 render targets */
    uint8_t  cmask;    /* RGBA write mask nibble */
    uint8_t  cull;     /* bit0 enable, bit1 back/front, bit2 winding */
    uint8_t  vbkt;     /* vertex-buffer bucket (input layout) */
    uint8_t  pad[4];   /* zero; part of the equality and hash only as zero */
} RsxPsoRecipe;

/* FNV-1a 64 over bytes. Exposed so the backend can key other data the same way. */
static inline uint64_t rsx_pso_fnv1a64(const void* p, size_t n, uint64_t h)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

/* Canonical 48-byte payload, little-endian, every field in a fixed slot. */
static inline void rsx_pso_recipe_payload(const RsxPsoRecipe* r, uint8_t* o)
{
    uint64_t v[4] = { r->vs_key, r->ps_key, r->zs, r->po };
    for (int i = 0; i < 4; i++)
        for (int b = 0; b < 8; b++) o[i * 8 + b] = (uint8_t)(v[i] >> (8 * b));
    uint32_t w[2] = { r->blend, r->rtfmt };
    for (int i = 0; i < 2; i++)
        for (int b = 0; b < 4; b++) o[32 + i * 4 + b] = (uint8_t)(w[i] >> (8 * b));
    o[40] = r->nrt; o[41] = r->cmask; o[42] = r->cull; o[43] = r->vbkt;
    o[44] = o[45] = o[46] = o[47] = 0;
}

static inline void rsx_pso_u32_put(uint8_t* o, uint32_t v)
{
    for (int b = 0; b < 4; b++) o[b] = (uint8_t)(v >> (8 * b));
}
static inline uint32_t rsx_pso_u32_get(const uint8_t* i)
{
    return (uint32_t)i[0] | ((uint32_t)i[1] << 8) | ((uint32_t)i[2] << 16) | ((uint32_t)i[3] << 24);
}
static inline uint64_t rsx_pso_u64_get(const uint8_t* i)
{
    return (uint64_t)rsx_pso_u32_get(i) | ((uint64_t)rsx_pso_u32_get(i + 4) << 32);
}

static inline uint64_t rsx_pso_recipe_hash(const RsxPsoRecipe* r)
{
    uint8_t pl[RSX_PSO_RECIPE_PAYLOAD];
    rsx_pso_recipe_payload(r, pl);
    return rsx_pso_fnv1a64(pl, sizeof pl, 14695981039346656037ull);
}

static inline int rsx_pso_recipe_eq(const RsxPsoRecipe* a, const RsxPsoRecipe* b)
{
    return a->vs_key == b->vs_key && a->ps_key == b->ps_key && a->zs == b->zs && a->po == b->po &&
           a->blend == b->blend && a->rtfmt == b->rtfmt && a->nrt == b->nrt && a->cmask == b->cmask &&
           a->cull == b->cull && a->vbkt == b->vbkt;
}

static inline void rsx_pso_recipe_encode(const RsxPsoRecipe* r, uint8_t out[RSX_PSO_RECIPE_BYTES])
{
    rsx_pso_u32_put(out, RSX_PSO_RECIPE_MAGIC);
    rsx_pso_u32_put(out + 4, RSX_PSO_RECIPE_VERSION);
    rsx_pso_recipe_payload(r, out + 8);
    const uint64_t ck = rsx_pso_fnv1a64(out, 8 + RSX_PSO_RECIPE_PAYLOAD, 14695981039346656037ull);
    for (int b = 0; b < 8; b++) out[56 + b] = (uint8_t)(ck >> (8 * b));
}

static inline int rsx_pso_recipe_decode(const uint8_t in[RSX_PSO_RECIPE_BYTES], RsxPsoRecipe* out)
{
    if (rsx_pso_u32_get(in) != RSX_PSO_RECIPE_MAGIC || rsx_pso_u32_get(in + 4) != RSX_PSO_RECIPE_VERSION)
        return 0;
    const uint64_t ck = rsx_pso_fnv1a64(in, 8 + RSX_PSO_RECIPE_PAYLOAD, 14695981039346656037ull);
    if (ck != rsx_pso_u64_get(in + 56)) return 0;
    const uint8_t* p = in + 8;
    out->vs_key = rsx_pso_u64_get(p);
    out->ps_key = rsx_pso_u64_get(p + 8);
    out->zs     = rsx_pso_u64_get(p + 16);
    out->po     = rsx_pso_u64_get(p + 24);
    out->blend  = rsx_pso_u32_get(p + 32);
    out->rtfmt  = rsx_pso_u32_get(p + 36);
    out->nrt    = p[40]; out->cmask = p[41]; out->cull = p[42]; out->vbkt = p[43];
    out->pad[0] = out->pad[1] = out->pad[2] = out->pad[3] = 0;
    return 1;
}

static inline size_t rsx_pso_recipe_stream_load(const uint8_t* buf, size_t len,
                                                RsxPsoRecipe* out, size_t cap, size_t* rejected)
{
    size_t n = 0, bad = 0;
    size_t off = 0;
    while (off < len) {
        if (len - off < RSX_PSO_RECIPE_BYTES) { bad++; break; }   /* truncated tail */
        RsxPsoRecipe r;
        if (!rsx_pso_recipe_decode(buf + off, &r)) { bad++; off += RSX_PSO_RECIPE_BYTES; continue; }
        off += RSX_PSO_RECIPE_BYTES;
        int dup = 0;
        for (size_t i = 0; i < n && !dup; i++) dup = rsx_pso_recipe_eq(&out[i], &r);
        if (dup) continue;
        if (n < cap) out[n++] = r;
    }
    if (rejected) *rejected = bad;
    return n;
}

#ifdef __cplusplus
}
#endif

#endif /* RSX_PSO_RECIPE_H */
