/* rsx_texpack.h -- pure helpers for the HD texture pack loader (DES_TEXPACK).
 *
 * A pack is a folder (DES_TEXPACK_DIR) of files named <hash16>.dds, where hash16 is the 64-bit
 * content hash of a guest texture (rsx_texpack_hash, printed as 16 lowercase hex digits by
 * DES_TEXDUMP=1). This header holds only the rules: name -> hash, the sorted index, the hash
 * itself, and the VRAM budget. No I/O and no D3D, so the host harness tests the same code the
 * render thread runs. */
#ifndef RSX_TEXPACK_H
#define RSX_TEXPACK_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RSX_TEXPACK_MB_DEFAULT 1024u
#define RSX_TEXPACK_MB_MAX     16384u

/* 64-bit content hash of a guest texture: level-0 bytes plus the texture's dimensions and
 * format, so identical bytes with a different shape do not share a replacement. Deterministic
 * and alignment-safe (memcpy reads); not cryptographic. */
static inline uint64_t rsx_texpack_hash(const uint8_t* p, size_t n, uint32_t w, uint32_t h, uint32_t fmt)
{
    const uint64_t K = 0x9E3779B97F4A7C15ull;
    uint64_t x = 0xCBF29CE484222325ull ^ ((uint64_t)w << 32 | h) ^ ((uint64_t)fmt * K);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        x ^= v;
        x *= K;
        x ^= x >> 29;
    }
    for (; i < n; i++) {
        x ^= p[i];
        x *= K;
    }
    x ^= (uint64_t)n;
    x ^= x >> 33; x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33; x *= 0xC4CEB9FE1A85EC53ull;
    x ^= x >> 33;
    return x;
}

static inline int rsx_texpack_hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "<16 hex>.dds" (extension case-insensitive) -> hash. Returns 1 and sets *out, or 0. */
static inline int rsx_texpack_name_hash(const char* name, uint64_t* out)
{
    if (!name || !out) return 0;
    if (strlen(name) != 20) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 16; i++) {
        int d = rsx_texpack_hexval(name[i]);
        if (d < 0) return 0;
        v = (v << 4) | (uint64_t)d;
    }
    const char* ext = name + 16;
    if (ext[0] != '.' || (ext[1] | 0x20) != 'd' || (ext[2] | 0x20) != 'd' || (ext[3] | 0x20) != 's')
        return 0;
    *out = v;
    return 1;
}

/* Sorted hash index. Built once at init (single-threaded), then read-only. */
typedef struct {
    uint64_t* h;
    uint32_t  n, cap;
} rsx_texpack_index;

static inline int rsx_texpack_index_add(rsx_texpack_index* ix, uint64_t hash)
{
    if (ix->n == ix->cap) {
        uint32_t nc = ix->cap ? ix->cap * 2u : 256u;
        uint64_t* nh = (uint64_t*)realloc(ix->h, (size_t)nc * sizeof(uint64_t));
        if (!nh) return 0;
        ix->h = nh; ix->cap = nc;
    }
    ix->h[ix->n++] = hash;
    return 1;
}

static inline void rsx_texpack_index_sort(rsx_texpack_index* ix)
{
    /* insertion sort then dedupe: packs are a few thousand names at most */
    for (uint32_t i = 1; i < ix->n; i++) {
        uint64_t v = ix->h[i];
        uint32_t j = i;
        while (j > 0 && ix->h[j - 1] > v) { ix->h[j] = ix->h[j - 1]; j--; }
        ix->h[j] = v;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < ix->n; i++)
        if (w == 0 || ix->h[w - 1] != ix->h[i]) ix->h[w++] = ix->h[i];
    ix->n = w;
}

static inline int rsx_texpack_index_find(const rsx_texpack_index* ix, uint64_t hash)
{
    uint32_t lo = 0, hi = ix->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (ix->h[mid] == hash) return 1;
        if (ix->h[mid] < hash) lo = mid + 1; else hi = mid;
    }
    return 0;
}

static inline void rsx_texpack_index_free(rsx_texpack_index* ix)
{
    free(ix->h);
    ix->h = NULL; ix->n = ix->cap = 0;
}

/* Would `need` more bytes fit in the budget? Overflow-safe. */
static inline int rsx_texpack_budget_fits(uint64_t used, uint64_t need, uint64_t cap)
{
    if (need > cap) return 0;
    if (used > cap - need) return 0;
    return 1;
}

/* DES_TEXPACK_MB text -> cap in bytes. NULL, empty, non-numeric -> default 1024 MB. Clamped to
 * [0, RSX_TEXPACK_MB_MAX]; 0 means no replacement can be loaded. */
static inline uint64_t rsx_texpack_cap_bytes(const char* s)
{
    uint64_t mb = RSX_TEXPACK_MB_DEFAULT;
    if (s && *s) {
        uint64_t v = 0; int ok = 1; int any = 0;
        for (const char* p = s; *p; p++) {
            if (*p < '0' || *p > '9') { ok = 0; break; }
            any = 1;
            if (v < 100000u) v = v * 10u + (uint64_t)(*p - '0');
        }
        if (ok && any) mb = v;
    }
    if (mb > RSX_TEXPACK_MB_MAX) mb = RSX_TEXPACK_MB_MAX;
    return mb * 1024ull * 1024ull;
}

#endif /* RSX_TEXPACK_H */
