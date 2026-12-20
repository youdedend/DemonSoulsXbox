/* Host ASan/UBSan harness for libs/video/vp_index.h and the SRV dedup model.
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o vp_index_harness ps3recomp/tests/vp_index/vp_index_harness.c && ./vp_index_harness
 * The texture/PSO index logic is mirrored from rsx_d3d12_backend.c, not linked to it. */
/* Host harness: O(1) indexes and SRV dedup, checked against the linear/naive
 * reference. Compiles vp_index.h itself; the caller logic is mirrored from
 * rsx_d3d12_backend.c (vti_*, vpfi_*, vpfp_key_eq, SRV dedup + private blank). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "vp_index.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (fails < 20) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr);} } } while (0)
static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* ---------------- texture slots ---------------- */
#define NSLOT 192
typedef struct { void* res; uint32_t key, w, h, fmt; int cube; int used; uint32_t last_frame; uint32_t csum; } Slot;
static Slot tex[NSLOT];
static vpidx_link th[1024], tn[NSLOT];
static unsigned tb[NSLOT];
static int tdirty = 1;
static unsigned tbucket(uint32_t key) { uint32_t h = key * 2654435761u; return (h ^ (h >> 15)) & 1023u; }
static void tensure(void) {
    if (!tdirty) return;
    for (int i = 0; i < NSLOT; i++) tb[i] = tbucket(tex[i].key);
    vpidx_rebuild(th, tn, 1024u, tb, NSLOT);
    tdirty = 0;
}
/* reference: the original linear scan's slot choice (match part only; the
 * freeslot part is copied verbatim below in both paths). */
static int ref_match(uint32_t key, uint32_t w, uint32_t h, uint32_t fmt, int cube) {
    for (int i = 0; i < NSLOT; i++) {
        Slot* c = &tex[i];
        if (c->res && c->key == key && c->w == w && c->h == h && c->fmt == fmt && c->cube == cube) return i;
    }
    return -1;
}
static int idx_match(uint32_t key, uint32_t w, uint32_t h, uint32_t fmt, int cube) {
    tensure();
    for (vpidx_link c = th[tbucket(key)]; c; c = tn[c - 1]) {
        int i = (int)c - 1;
        Slot* s = &tex[i];
        if (s->res && s->key == key && s->w == w && s->h == h && s->fmt == fmt && s->cube == cube) return i;
    }
    return -1;
}
static void tex_mutate(void) {        /* mirrors the mutation path of vp_upload_tex_slot */
    int i = (int)(rnd() % NSLOT);
    tdirty = 1;                        /* set right after slot selection in the backend */
    Slot* t = &tex[i];
    if (rnd() % 4 == 0) { t->res = NULL; }
    else {
        t->res = (void*)(uintptr_t)(0x1000 + (rnd() % 64));
        t->key = rnd() % 40; t->w = 4 + rnd() % 3; t->h = 4; t->fmt = rnd() % 2; t->cube = (int)(rnd() % 2);
    }
}

/* ---------------- PSO entries ---------------- */
#define NFP 1024
typedef struct { uint32_t uh, vs, gen, mut_key; int blend; } Fp;
static Fp fp[NFP]; static int fpn = 0;
static vpidx_link fh[4096], fnx[NFP]; static unsigned fb[NFP];
static int fdirty = 1, fn_built = -1;
static uint32_t fmut = 0;
static unsigned fbucket(uint32_t h) { return (h ^ (h >> 12)) & 4095u; }
static void fensure(void) {
    if (!fdirty && fn_built == fpn) return;
    for (int i = 0; i < fpn; i++) fb[i] = fbucket(fp[i].uh);
    vpidx_rebuild(fh, fnx, 4096u, fb, fpn);
    fn_built = fpn; fdirty = 0;
}
static int fkey_eq(const Fp* a, const Fp* b) { return a->uh == b->uh && a->vs == b->vs && a->gen == b->gen && a->blend == b->blend; }
static int fref(const Fp* w) { for (int i = 0; i < fpn; i++) if (fkey_eq(&fp[i], w)) return i; return -1; }
static int last_idx = -1; static uint32_t last_mut = 0; static Fp last_key; static uint32_t cur_gen = 1;
static int fidx(const Fp* want) {
    if (last_idx >= 0 && last_idx < fpn && last_mut == fmut && fkey_eq(&last_key, want)) return last_idx;
    fensure();
    for (vpidx_link c = fh[fbucket(want->uh)]; c; c = fnx[c - 1]) {
        int i = (int)c - 1;
        if (fp[i].uh != want->uh || !fkey_eq(&fp[i], want)) continue;
        last_idx = i; last_mut = fmut; last_key = *want;
        return i;
    }
    return -1;
}
static void fp_insert(Fp e) {        /* mirrors the insert block incl. LRU eviction (memmove) */
    fmut++; fdirty = 1;
    if (fpn >= NFP) { int oi = 0; if (oi) {} memmove(&fp[0], &fp[1], sizeof(Fp) * (NFP - 1)); fpn = NFP - 1; }
    fp[fpn++] = e;
}

/* ---------------- SRV dedup model ---------------- */
#define MAXD 48
#define SPARE MAXD      /* one spare per draw, as in the backend */
#define WINS (MAXD + SPARE)
typedef struct { int res; uint32_t fmt, map; int cube, valid; } Cell;
static Cell cache[WINS * 16], heap_[WINS * 16];
static uint32_t win_of[MAXD];
static uint32_t pend_gen = 0; static int spare_next = 0;
typedef struct { uint32_t gen, owner; } De; static De dd[64];
static Cell pend[16]; static int pend_on = 0; static uint32_t pend_base = 0;
static uint32_t bound = ~0u;
static int hits = 0, privs = 0;
static void hw(uint32_t slot, Cell v) {     /* srv_write_ex: capture or cache-compared write */
    if (pend_on && slot >= pend_base && slot < pend_base + 16) { pend[slot - pend_base] = v; pend[slot - pend_base].valid = 1; return; }
    Cell* c = &cache[slot];
    if (c->valid && c->res == v.res && c->fmt == v.fmt && c->map == v.map && c->cube == v.cube) return;
    heap_[slot] = v; heap_[slot].valid = 1;
    *c = v; c->valid = 1;
}
static uint32_t phash(void) {
    uint64_t h = 1469598103934665603ull;
    for (int k = 0; k < 16; k++) { h ^= (uint64_t)(size_t)(intptr_t)pend[k].res; h *= 1099511628211ull;
        h ^= ((uint64_t)pend[k].fmt << 40) ^ ((uint64_t)pend[k].map << 8) ^ (uint64_t)(uint32_t)pend[k].cube; h *= 1099511628211ull; }
    return (uint32_t)(h ^ (h >> 32));
}
static int pend_eq_win(uint32_t w) {
    for (int k = 0; k < 16; k++) { Cell* c = &cache[w * 16 + k]; Cell* p = &pend[k];
        if (!c->valid || c->res != p->res || c->fmt != p->fmt || c->map != p->map || c->cube != p->cube) return 0; }
    return 1;
}
static void pend_flush(uint32_t w) { for (int k = 0; k < 16; k++) hw(w * 16 + k, pend[k]); }
static uint32_t private_win(uint32_t d) {
    uint32_t src = win_of[d];
    if (src >= MAXD) return src;
    if (spare_next >= SPARE) return src;               /* overflow: counted in the backend */
    uint32_t w = MAXD + (uint32_t)spare_next++;
    for (int k = 0; k < 16; k++) { Cell* c = &cache[src * 16 + k];
        Cell v = c->valid ? *c : (Cell){0, 0, 0, 0, 0}; hw(w * 16 + k, v); }
    win_of[d] = w; privs++;
    return w;
}
#define POOLN 6
static Cell pool[POOLN][16];
static void pool_init(void) {
    for (int p = 0; p < POOLN; p++) for (int k = 0; k < 16; k++) {
        if (rnd() % 3 == 0) pool[p][k] = (Cell){0, 0x1Cu, 0, 0, 1};
        else pool[p][k] = (Cell){1 + (int)(rnd() % 40), 10 + (uint32_t)(rnd() % 4), 0, (int)(rnd() % 2), 1};
    }
}
/* One prepass + execute over a random frame. want[d][k] = intended final content. */
static Cell want[MAXD][16];
static int isvp[MAXD];
static void srv_frame(void) {
    pend_gen++; spare_next = 0; bound = ~0u;
    int nd = 4 + (int)(rnd() % (MAXD - 4));
    /* pool of resources so that equal tables actually occur */
    for (uint32_t d = 0; d < (uint32_t)nd; d++) {
        win_of[d] = d;
        isvp[d] = (rnd() % 5) != 0;
        if (!isvp[d]) continue;
        int mode = (rnd() % 10 == 0) ? 2 : (int)(rnd() % 2);   /* 0/1 = bound tables, 2 = all NULL (rare) */
        for (int k = 0; k < 16; k++) { pend[k] = (Cell){0, 0x1Cu, 0, 0, 1}; }
        pend_base = d * 16; pend_on = 1;
        if (rnd() % 4 != 0) {                 /* most draws reuse a pooled table: shared, non-NULL */
            const int pi = (int)(rnd() % POOLN);
            for (int k = 0; k < 16; k++) hw(d * 16 + k, pool[pi][k]);
        } else
        for (int k = 0; k < 16; k++) {
            if (rnd() % 3 == 0) continue;     /* unit not bound: stays NULL */
            Cell v;
            if (mode == 2) v = (Cell){0, 0x1Cu, 0, 0, 1};
            else if (mode == 0) v = (Cell){1 + (int)(rnd() % 3), 10 + (uint32_t)(rnd() % 2), 0, 0, 1};
            else v = (Cell){1 + (int)(rnd() % 40), 10 + (uint32_t)(rnd() % 4), 0, (int)(rnd() % 2), 1};
            hw(d * 16 + k, v);   /* captured into pend */
        }
        pend_on = 0;
        uint32_t hb = phash() & 63u;
        if (dd[hb].gen == pend_gen && pend_eq_win(dd[hb].owner)) { win_of[d] = dd[hb].owner; hits++; }
        else { pend_flush(d); dd[hb].gen = pend_gen; dd[hb].owner = d; }
        for (int k = 0; k < 16; k++) want[d][k] = pend[k];   /* intended table */
    }
    /* execute: TEX_DEPTH-style blanks on random draws, then the bind check */
    for (uint32_t d = 0; d < (uint32_t)nd; d++) {
        if (!isvp[d]) continue;
        if (rnd() % 6 == 0) {
            int k = (int)(rnd() % 16);
            for (int t = 0; t < 16 && want[d][k].res == 0; t++) k = (k + 1) % 16;   /* aim at a bound unit */
            Cell null = (Cell){0, 0x1Cu, 0, 0, 1};
            hw(private_win(d) * 16 + k, null);   /* blank the unit in the draw's own window */
            want[d][k] = null;
        }
        /* bind: the draw's effective table must equal its intended table */
        uint32_t w = win_of[d];
        for (int k = 0; k < 16; k++) {
            Cell h = heap_[w * 16 + k];
            CHECK(h.valid && h.res == want[d][k].res && h.fmt == want[d][k].fmt && h.map == want[d][k].map && h.cube == want[d][k].cube,
                  "draw %u unit %d: window %u content differs from intended", d, k, w);
        }
    }
    /* sharers must still see THEIR intended table after every blank of the frame */
    for (uint32_t d = 0; d < (uint32_t)nd; d++) if (isvp[d]) {
        uint32_t w = win_of[d];
        for (int k = 0; k < 16; k++) {
            Cell h = heap_[w * 16 + k];
            CHECK(h.res == want[d][k].res && h.fmt == want[d][k].fmt && h.cube == want[d][k].cube,
                  "post-frame draw %u unit %d differs", d, k);
        }
    }
    /* heap == cache for every written window (invariant the dedup relies on) */
    for (int s = 0; s < WINS * 16; s++) if (cache[s].valid)
        CHECK(heap_[s].res == cache[s].res && heap_[s].fmt == cache[s].fmt && heap_[s].map == cache[s].map && heap_[s].cube == cache[s].cube,
              "cache != heap at slot %d", s);
}

int main(void) {
    /* texture index vs linear scan, with mutations and key collisions */
    for (int it = 0; it < 200000; it++) {
        if (rnd() % 3 == 0) tex_mutate();
        uint32_t key = rnd() % 40, w = 4 + rnd() % 3, h = 4, fmt = rnd() % 2; int cube = (int)(rnd() % 2);
        int a = ref_match(key, w, h, fmt, cube), b = idx_match(key, w, h, fmt, cube);
        CHECK(a == b, "tex lookup it=%d key=%u ref=%d idx=%d", it, key, a, b);
    }
    /* PSO index vs linear scan, with inserts (evicting the oldest at capacity) */
    for (int it = 0; it < 200000; it++) {
        if (rnd() % 4 == 0) {
            Fp e = { rnd() % 300, rnd() % 3, cur_gen, 0, (int)(rnd() % 2) };
            if (rnd() % 50 == 0) cur_gen++;
            fp_insert(e);
        }
        Fp want_ = { rnd() % 300, rnd() % 3, cur_gen, 0, (int)(rnd() % 2) };
        if (rnd() % 3 == 0 && fpn) want_ = fp[rnd() % fpn];   /* re-lookups hit */
        int a = fref(&want_), b = fidx(&want_);
        CHECK(a == b, "pso lookup it=%d ref=%d idx=%d", it, a, b);
    }
    /* SRV dedup + private blank invariant */
    pool_init();
    for (int f = 0; f < 3000; f++) srv_frame();
    printf("checks %d, failures %d, shared draws %d, private blanks %d\n", checks, fails, hits, privs);
    return fails ? 1 : 0;
}
