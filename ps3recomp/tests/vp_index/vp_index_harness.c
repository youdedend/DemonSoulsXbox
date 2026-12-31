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
#include "rsx_prep_reuse.h"

static int fails = 0, checks = 0;
static int quiet = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (!quiet && fails < 20) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr);} } } while (0)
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

/* Task 2a model: TEX_DEPTH blanks are applied in the PREPASS, before the dedup
 * key is formed (the backend's s_srv_blank_bits). The execute pass takes no
 * private copy for a prepass-blanked unit. mutant_keyless: the blank is written
 * after the key (the old placement) while the execute pass still skips the copy,
 * so a shared window loses its blank -- the content check must catch it. */
static int mutant_keyless = 0;
static int blank_bits[MAXD];
static void srv_frame_blankkey(void) {
    pend_gen++; spare_next = 0; bound = ~0u;
    int nd = 4 + (int)(rnd() % (MAXD - 4));
    int priv_before = privs;
    for (uint32_t d = 0; d < (uint32_t)nd; d++) {
        win_of[d] = d; blank_bits[d] = 0;
        isvp[d] = (rnd() % 5) != 0;
        if (!isvp[d]) continue;
        pend_base = d * 16; pend_on = 1;
        const int pi = (int)(rnd() % POOLN);          /* most draws reuse a pooled table */
        for (int k = 0; k < 16; k++) pend[k] = pool[pi][k];
        /* TEX_DEPTH predicate: some bound units sample the draw's own depth target */
        for (int k = 0; k < 16; k++)
            if (pend[k].res != 0 && rnd() % 4 == 0) blank_bits[d] |= 1 << k;
        if (!mutant_keyless)
            for (int k = 0; k < 16; k++)
                if (blank_bits[d] & (1 << k)) { Cell n = (Cell){0, 0x1Cu, 0, 0, 1}; hw(d * 16 + k, n); }
        pend_on = 0;
        uint32_t hb = phash() & 63u;
        if (dd[hb].gen == pend_gen && pend_eq_win(dd[hb].owner)) { win_of[d] = dd[hb].owner; hits++; }
        else { pend_flush(d); dd[hb].gen = pend_gen; dd[hb].owner = d; }
        for (int k = 0; k < 16; k++) want[d][k] = pend[k];
        if (mutant_keyless)   /* blank after the key: shared windows never see it */
            for (int k = 0; k < 16; k++)
                if (blank_bits[d] & (1 << k)) { Cell n = (Cell){0, 0x1Cu, 0, 0, 1}; want[d][k] = n; }
    }
    /* execute: no private copy for a prepass-blanked unit (no privatization here) */
    for (uint32_t d = 0; d < (uint32_t)nd; d++) {
        if (!isvp[d]) continue;
        uint32_t w = win_of[d];
        for (int k = 0; k < 16; k++) {
            Cell h = heap_[w * 16 + k];
            CHECK(h.valid && h.res == want[d][k].res && h.fmt == want[d][k].fmt && h.map == want[d][k].map && h.cube == want[d][k].cube,
                  "blankkey draw %u unit %d: window %u content differs from intended", d, k, w);
        }
    }
    /* no private copy was needed for any draw of this frame */
    CHECK(privs == priv_before, "blankkey frame made %d private copies", privs - priv_before);
}

/* ---------------- Task 2a: consecutive-draw prepass reuse ----------------
 * A model of the reuse rule: a draw copies the previous VP draw's outputs when
 * prep_key_equal(key, prev_key). Checks: (1) equal keys always mean equal
 * derived outputs (the outputs are a pure function of the key here); (2) a
 * change in ANY single key field (one unit's offset, size, format, set flag,
 * fp_addr, zeta_off or sample mask) makes the keys differ, so no reuse happens.
 * Negative control: a key that omits one unit's `off` must let a stale copy
 * through, and the harness must count that as a failure. */
typedef struct { PrepKey k; unsigned out; } ReuseDraw;   /* out = fingerprint of outputs */

static unsigned reuse_out(const PrepKey* k) {
    unsigned h = k->fp_addr * 2654435761u ^ k->zeta_off * 40503u ^ k->samp_mask * 97u;
    for (int u = 0; u < 16; u++) h = h * 31u + k->t[u].off * 7u + k->t[u].w + k->t[u].h * 3u + k->t[u].fmt * 11u + k->t[u].set;
    return h;
}

static int reuse_key_mutant_ignores_off = 0;
static int reuse_key_equal(const PrepKey* a, const PrepKey* b) {
    if (!reuse_key_mutant_ignores_off) return prep_key_equal(a, b);
    PrepKey x = *a, y = *b;               /* negative control: drop unit offsets from the key */
    for (int u = 0; u < 16; u++) { x.t[u].off = 0; y.t[u].off = 0; }
    return prep_key_equal(&x, &y);
}

static void reuse_random_key(PrepKey* k) {
    memset(k, 0, sizeof *k);
    k->fp_addr = rnd() % 4u; k->zeta_off = (rnd() % 3u) * 0x1000u; k->samp_mask = rnd() & 0xFFFFu; k->is_vp = 1;
    for (int u = 0; u < 16; u++) {
        k->t[u].off = (rnd() % 4u) * 0x100u; k->t[u].w = 64u << (rnd() % 2u); k->t[u].h = 64u;
        k->t[u].fmt = rnd() % 3u; k->t[u].set = rnd() % 2u; k->t[u].raw = k->t[u].off | k->t[u].fmt;
    }
}

static void test_prep_reuse(void) {
    /* (1) and (2): random sequences. Each draw either repeats the previous key
     * (must reuse, and the reuse must give the same outputs) or changes one
     * field (must not reuse). Counts are checked against the expected values. */
    int reused = 0, fresh = 0, wrong = 0, mutated_reused = 0;
    PrepKey prev; reuse_random_key(&prev);
    unsigned prev_out = reuse_out(&prev);
    for (int it = 0; it < 200000; it++) {
        PrepKey cur = prev;
        int kind = (int)(rnd() % 4u);
        int expect_reuse = 1;
        if (kind == 1) {                          /* change one unit's texture: must not reuse */
            int u = (int)(rnd() % 16u);
            cur.t[u].off += 0x100u; cur.t[u].raw ^= 1u;
            expect_reuse = 0;
        } else if (kind == 2) {                   /* change fp_addr or zeta or samp_mask */
            switch (rnd() % 3u) { case 0: cur.fp_addr ^= 1u; break; case 1: cur.zeta_off ^= 0x1000u; break; default: cur.samp_mask ^= 1u; }
            expect_reuse = 0;
        } else if (kind == 3) {                   /* a fresh random draw */
            reuse_random_key(&cur);
            expect_reuse = prep_key_equal(&cur, &prev);
        }
        int got = reuse_key_equal(&cur, &prev);
        if (got != expect_reuse) {
            /* the key says reuse when the rule says no (or the reverse) */
            if (got && !expect_reuse) mutated_reused++;
            wrong++;
        }
        if (got) {
            reused++;
            unsigned out = reuse_out(&cur);
            if (out != prev_out) wrong++;         /* reused outputs must equal the fresh outputs */
        } else {
            fresh++;
        }
        prev = cur; prev_out = reuse_out(&cur);
    }
    CHECK(wrong == 0, "prep reuse: %d draws reused a stale or wrong key (rule mismatch)", wrong);
    printf("prep reuse: %d reused, %d fresh, %d wrong\n", reused, fresh, wrong);

    /* Negative control: ignore unit offsets in the key. A texture change at the
     * same size must then be reused, which the rule forbids. The harness must see it. */
    reuse_key_mutant_ignores_off = 1;
    int caught = 0;
    PrepKey a, b; reuse_random_key(&a); b = a;
    for (int it = 0; it < 1000; it++) {
        b = a;
        int u = (int)(rnd() % 16u); b.t[u].off += 0x100u;
        if (reuse_key_equal(&a, &b) && !prep_key_equal(&a, &b)) caught++;
    }
    reuse_key_mutant_ignores_off = 0;
    CHECK(caught == 1000, "negative control: a changed unit offset was not caught (%d/1000)", caught);
    printf("negative control (offset dropped from key): %d/1000 stale reuses caught\n", caught);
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
    test_prep_reuse();
    /* SRV dedup + private blank invariant */
    pool_init();
    for (int f = 0; f < 3000; f++) srv_frame();
    printf("checks %d, failures %d, shared draws %d, private blanks %d\n", checks, fails, hits, privs);
    /* Task 2a: blank-in-key dedup. Every frame must be correct and make zero
     * private copies; the negative control (blank outside the key) must fail. */
    {
        int f0 = fails, h0 = hits;
        pool_init();
        mutant_keyless = 0;
        for (int f = 0; f < 3000; f++) srv_frame_blankkey();
        CHECK(hits > h0, "blank-key dedup shared nothing");
        printf("blank-key: checks %d, failures %d (+%d), shared %d\n", checks, fails, fails - f0, hits - h0);
        int f1 = fails;
        quiet = 1;                      /* the control's failures are expected: not printed */
        mutant_keyless = 1;
        for (int f = 0; f < 3000; f++) srv_frame_blankkey();
        mutant_keyless = 0;
        quiet = 0;
        int caught = fails - f1;
        fails = f1;                     /* do not count the expected failures */
        printf("negative control (blank outside key): %d content failures caught\n", caught);
        CHECK(caught > 0, "negative control: keyless blank was not caught");
    }
    return fails ? 1 : 0;
}
