/* rsx_vf_cache.h -- per-draw vertex-fetch context with a generation-keyed fast path (Round 52, Task 2).
 *
 * vf_begin_draw used to run at every draw (2,500-3,200 a frame on the Xbox Series S): a 256-byte copy of
 * vertex_data4f, a 16-attribute loop that builds the active list, and an FNV-1a pass over the list and all 256
 * bytes of the constants. None of that changes while the attribute state and the constants stay the same.
 *
 * The state carries two generation stamps (rsx_commands.h): vf_attrib_gen (vertex_attribs[] and
 * frequency_divider_op) and vf_data4f_gen (vertex_data4f[]). rsx_commands.c takes a fresh stamp from one
 * process-wide counter at every write to what they cover, so an equal stamp means no write happened in between.
 *
 *   - tail memo: the vertex_data4f copy and its FNV-1a hash are kept for (state, vf_data4f_gen);
 *   - fast path: when the state pointer, attr_mask, both stamps and the nofreq switch are unchanged, the active
 *     list and the state hash of the last full pass are still the answer. Only the page memos are touched, and only
 *     when the DMA map generation changed (the memo is per map, not per draw);
 *   - full pass: the list is built again and the page memos are reset, as before.
 *
 * The backend (rsx_d3d12_backend.c, vf_begin_draw) and the host test (tests/test_vf_fastpath.c) call the same
 * functions, so the test checks the code that runs in the game.
 */
#ifndef RSX_VF_CACHE_H
#define RSX_VF_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "rsx_commands.h"
#include "rsx_vertex_fetch.h"   /* rsx_vf_page, RSX_VF_PAGE_INVALID */

typedef struct {
    uint32_t off_base;
    uint32_t stride;
    uint32_t freq;
    uint32_t page_key;
    uint32_t page_base;
    uint8_t  idx;
    uint8_t  type;
    uint8_t  size;
    uint8_t  dma_main;
    uint8_t  freq_mode;   /* 0 = plain, 1 = divide (vi / freq), 2 = modulo (vi % freq) */
} VFActiveAttr;

#define RSX_VF_HASH_BASIS 1469598103934665603ull
#define RSX_VF_HASH_PRIME 1099511628211ull

static inline uint64_t rsx_vf_fnv(uint64_t h, uint64_t x)
{
    h ^= x;
    h *= RSX_VF_HASH_PRIME;
    return h;
}

/* FNV-1a over n bytes: 8-byte words in memory order, then the tail bytes. */
static inline uint64_t rsx_vf_bytes_hash(const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    uint64_t h = RSX_VF_HASH_BASIS;
    size_t q = 0;
    for (; q + 8 <= n; q += 8) { uint64_t w; memcpy(&w, b + q, 8); h = rsx_vf_fnv(h, w); }
    for (; q < n; q++) h = rsx_vf_fnv(h, b[q]);
    return h;
}

/* The draw's active attributes: the enabled ones the vertex program reads, in index order. Returns the count. */
static inline uint32_t rsx_vf_build_active(const rsx_state* st, uint32_t mask, int nofreq,
                                           VFActiveAttr* out, int* has_freq)
{
    uint32_t n = 0;
    *has_freq = 0;
    for (int i = 0; i < RSX_MAX_VERTEX_ATTRIBS; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || a->stride == 0 || !((mask >> i) & 1u))
            continue;
        VFActiveAttr* e = &out[n++];
        e->idx = (uint8_t)i;
        e->type = (uint8_t)a->type;
        e->size = (uint8_t)(a->size ? (a->size > 4 ? 4 : a->size) : 4);
        e->dma_main = (a->offset & 0x80000000u) ? 1u : 0u;
        e->off_base = a->offset & 0x7FFFFFFFu;
        e->stride = a->stride;
        e->freq = a->frequency;
        e->page_key = RSX_VF_PAGE_INVALID;
        e->page_base = 0;
        const uint32_t mod = (st->frequency_divider_op >> i) & 1u;
        if (nofreq || a->frequency == 0 || (a->frequency == 1 && !mod))
            e->freq_mode = 0;
        else
            e->freq_mode = mod ? 2u : 1u;
        if (e->freq_mode != 0) *has_freq = 1;
    }
    return n;
}

/* Attribute-state hash of the draw: the fields the per-vertex fetch reads, and the constants (through their hash). */
static inline uint64_t rsx_vf_state_hash(uint32_t mask, uint32_t nactive, int has_freq,
                                         const VFActiveAttr* act, uint64_t base_hash)
{
    uint64_t h = RSX_VF_HASH_BASIS;
    h = rsx_vf_fnv(h, mask);
    h = rsx_vf_fnv(h, nactive);
    h = rsx_vf_fnv(h, has_freq ? 1u : 0u);
    for (uint32_t q = 0; q < nactive; q++) {
        const VFActiveAttr* e = &act[q];
        h = rsx_vf_fnv(h, e->idx); h = rsx_vf_fnv(h, e->type); h = rsx_vf_fnv(h, e->size);
        h = rsx_vf_fnv(h, e->dma_main); h = rsx_vf_fnv(h, e->off_base); h = rsx_vf_fnv(h, e->stride);
        h = rsx_vf_fnv(h, e->freq); h = rsx_vf_fnv(h, e->freq_mode);
    }
    return rsx_vf_fnv(h, base_hash);
}

typedef struct {
    /* The draw's attribute list and its hash (rebuilt, or kept on the fast path). */
    VFActiveAttr active[RSX_MAX_VERTEX_ATTRIBS];
    uint32_t     nactive;
    int          has_freq;
    uint64_t     state_hash;
    rsx_vf_page  page[RSX_MAX_VERTEX_ATTRIBS];   /* reset with the map generation */
    /* The vertex_data4f copy (16 vec4) and its hash, valid for (base_st, base_gen). */
    float        base[RSX_MAX_VERTEX_ATTRIBS][4];
    uint64_t     base_hash;
    const rsx_state* base_st;
    uint32_t     base_gen;
    int          base_ok;
    /* The fast-path key of the last full pass. */
    int          key_ok;
    const rsx_state* key_st;
    uint32_t     key_mask, key_attr_gen, key_data_gen, key_nofreq;
    /* The map generation the page memos were last reset under. */
    uint32_t     map_gen;
    int          map_ok;
    /* Counters for diagnostics and the test. */
    uint64_t     n_full, n_fast, n_base_copy;
} RsxVfCache;

/* Per-draw refresh. Returns 1 after a full pass, 0 on the fast path. want_hash = 0 leaves state_hash alone on a
 * full pass (the backend computes it only when its hash consumers are on). */
static inline int rsx_vf_begin(RsxVfCache* c, const rsx_state* st, uint32_t mask, int nofreq, int want_hash,
                               uint32_t map_gen)
{
    if (!c->base_ok || c->base_st != st || c->base_gen != st->vf_data4f_gen) {
        memcpy(c->base, st->vertex_data4f, sizeof c->base);
        c->base_hash = rsx_vf_bytes_hash(c->base, sizeof c->base);
        c->base_st = st;
        c->base_gen = st->vf_data4f_gen;
        c->base_ok = 1;
        c->n_base_copy++;
    }

    const int key_hit = c->key_ok && st == c->key_st && mask == c->key_mask
                     && st->vf_attrib_gen == c->key_attr_gen && st->vf_data4f_gen == c->key_data_gen
                     && (nofreq ? 1u : 0u) == c->key_nofreq;
    if (key_hit) {
        c->n_fast++;
        if (!c->map_ok || map_gen != c->map_gen) {
            for (int i = 0; i < RSX_MAX_VERTEX_ATTRIBS; i++) {
                c->page[i].key = RSX_VF_PAGE_INVALID;
                c->active[i].page_key = RSX_VF_PAGE_INVALID;
            }
            c->map_gen = map_gen;
            c->map_ok = 1;
        }
        return 0;
    }

    c->n_full++;
    for (int i = 0; i < RSX_MAX_VERTEX_ATTRIBS; i++)
        c->page[i].key = RSX_VF_PAGE_INVALID;
    c->nactive = rsx_vf_build_active(st, mask, nofreq, c->active, &c->has_freq);
    if (want_hash)
        c->state_hash = rsx_vf_state_hash(mask, c->nactive, c->has_freq, c->active, c->base_hash);
    c->map_gen = map_gen;
    c->map_ok = 1;
    c->key_ok = 1;
    c->key_st = st;
    c->key_mask = mask;
    c->key_attr_gen = st->vf_attrib_gen;
    c->key_data_gen = st->vf_data4f_gen;
    c->key_nofreq = (uint32_t)(nofreq ? 1 : 0);
    return 1;
}

/* Forget the fast-path key (the next call is a full pass). The base memo stays valid: it is keyed by its own stamp. */
static inline void rsx_vf_invalidate(RsxVfCache* c)
{
    c->key_ok = 0;
}

#endif /* RSX_VF_CACHE_H */
