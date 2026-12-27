/*
 * Host test (ASan+UBSan, x86_64 SSSE3): the lift_opt.py memory model (`mem` pass) and VBYTE helpers,
 * against an independent reference.
 *
 *  - ppu_pgcls_value(): the classification boundaries (null page, SPU windows, end of mapping, the
 *    GCM ref-poll page, reservation on the first and last line of a page, the watch and sweep flags).
 *  - vm_*_mm / vm_raw_*_mm: each access takes the fast path exactly when its page-class bit is clear and
 *    the access is naturally aligned; every access returns what the big-endian reference model says.
 *  - VBYTE_HELPERS (the SSSE3 branch): bit-identical to the scalar loops the lifter emitted, for every
 *    shift, every alignment and random data.
 *
 * Built by ps3recomp/tests/ppu_pgcls/run.sh (or ci_check.py) with gen_inc.py's output directory on the
 * include path.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ppu_pgcls.h"

/* ---- the guest memory the helpers address: one 1 MiB buffer at vm_base ---- */
static uint8_t g_mem[1u << 20];
static int g_slow_ld, g_slow_st;

static uint64_t be_read(uint32_t a, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | g_mem[(uint32_t)(a + i)];
    return v;
}
static void be_write(uint32_t a, int n, uint64_t v)
{
    for (int i = 0; i < n; i++) g_mem[(uint32_t)(a + n - 1 - i)] = (uint8_t)(v >> (8 * i));
}

/* the out-of-line accessors the memory model falls back to */
static uint8_t  vm_read8(uint64_t a)  { g_slow_ld++; return (uint8_t)be_read((uint32_t)a, 1); }
static uint16_t vm_read16(uint64_t a) { g_slow_ld++; return (uint16_t)be_read((uint32_t)a, 2); }
static uint32_t vm_read32(uint64_t a) { g_slow_ld++; return (uint32_t)be_read((uint32_t)a, 4); }
static uint64_t vm_read64(uint64_t a) { g_slow_ld++; return be_read((uint32_t)a, 8); }
static void vm_write8(uint64_t a, uint8_t v)   { g_slow_st++; be_write((uint32_t)a, 1, v); }
static void vm_write16(uint64_t a, uint16_t v) { g_slow_st++; be_write((uint32_t)a, 2, v); }
static void vm_write32(uint64_t a, uint32_t v) { g_slow_st++; be_write((uint32_t)a, 4, v); }
static void vm_write64(uint64_t a, uint64_t v) { g_slow_st++; be_write((uint32_t)a, 8, v); }

extern "C" {
uint8_t* vm_base = g_mem;                 /* what the lifted helpers address */
uint8_t ppu_pgcls[PPU_PGCLS_PAGES];       /* the table the memory model reads */
}

/* The production memory model and the VBYTE helpers, as lift_opt.py emits them. */
#include "lift_opt_mem_v2.inc"
#include "lift_opt_vbyte.inc"

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return g_rng;
}

/* ---------------- 1. classification ---------------- */
static void test_classification(void)
{
    ppu_pgcls_in in = { 0, 0x20000000u, 1, 1, 0, 0, NULL };
    /* default: whole space backed, inline on: valid pages 16..0xDFFFF are 0 */
    CHECK(ppu_pgcls_value(&in, 0x0) == 3, "null page");
    CHECK(ppu_pgcls_value(&in, 0xF) == 3, "page below 0x10000");
    CHECK(ppu_pgcls_value(&in, 0x10) == 0, "first valid page");
    CHECK(ppu_pgcls_value(&in, 0xDFFFF) == 0, "last valid page of the default space");
    CHECK(ppu_pgcls_value(&in, 0xE0000) == 3, "page at 0xE0000000");
    CHECK(ppu_pgcls_value(&in, 0xFFFFF) == 3, "top page");
    /* the GCM ref-poll word's page: ppu_hle_inject_base + 0x2008 */
    CHECK(ppu_pgcls_value(&in, (0x20000000u + 0x2008u) >> 12) == 3, "gcm ref-poll page");
    CHECK(ppu_pgcls_value(&in, (0x20000000u + 0x3000u) >> 12) == 0, "page next to the ref-poll page");

    /* a mapping that ends mid-page: the page holding the end is out of line */
    ppu_pgcls_in m = { 0x80800u, 0, 1, 1, 0, 0, NULL };
    CHECK(ppu_pgcls_hi(0x80800u) == 0x80800u, "hi for a mapping that ends mid-page");
    CHECK(ppu_pgcls_hi(0) == PPU_PGCLS_TOP, "hi for an unbacked size");
    CHECK(ppu_pgcls_hi(0xF0000000u) == PPU_PGCLS_TOP, "hi above the top is clamped");
    CHECK(ppu_pgcls_value(&m, 0x7F) == 0, "last full page below the end");
    CHECK(ppu_pgcls_value(&m, 0x80) == 3, "page holding the end (0x80000..0x80FFF)");

    /* loads and stores: inline loads off sets both bits (the classifier's rule), inline stores off sets the store bit */
    ppu_pgcls_in lo = { 0, 0, 0, 1, 0, 0, NULL };
    CHECK(ppu_pgcls_value(&lo, 0x40) == PPU_PGCLS_ALL, "inline loads off: both bits");
    ppu_pgcls_in so = { 0, 0, 1, 0, 0, 0, NULL };
    CHECK(ppu_pgcls_value(&so, 0x40) == PPU_PGCLS_ST, "store-only restriction");
    ppu_pgcls_in wt = { 0, 0, 1, 1, 0x20000000u, 0, NULL };
    CHECK(ppu_pgcls_value(&wt, 0x40) == PPU_PGCLS_ST, "barrier watch: stores out of line only");
    ppu_pgcls_in sw = { 0, 0, 1, 1, 0, 1, NULL };
    CHECK(ppu_pgcls_value(&sw, 0x40) == PPU_PGCLS_ST, "null sweep: stores out of line only");

    /* SPU reservation: one bit per 128-byte line, 32 lines to a page. First and last line of page 0x40. */
    static unsigned char coh[1u << 22];
    ppu_pgcls_in cr = { 0, 0, 1, 1, 0, 0, coh };
    CHECK(ppu_pgcls_value(&cr, 0x40) == 0, "no reservation");
    coh[(0x40u * 32u + 0u) >> 3] |= (unsigned char)(1u << ((0x40u * 32u + 0u) & 7));
    CHECK(ppu_pgcls_value(&cr, 0x40) == PPU_PGCLS_ST, "reservation on line 0 of the page");
    CHECK(ppu_pgcls_value(&cr, 0x41) == 0, "neighbouring page not affected");
    memset(coh, 0, sizeof coh);
    const uint32_t last = (0x40u * 32u + 31u);
    coh[last >> 3] |= (unsigned char)(1u << (last & 7));
    CHECK(ppu_pgcls_value(&cr, 0x40) == PPU_PGCLS_ST, "reservation on line 31 of the page");
    CHECK(ppu_pgcls_value(&cr, 0x3F) == 0 && ppu_pgcls_value(&cr, 0x41) == 0, "adjacent pages untouched");
    CHECK(ppu_pgcls_value(&cr, 0x40) == ppu_pgcls_value(&cr, 0x40), "classifier is pure");
}

/* ---------------- 2. memory model: fast path iff allowed and aligned, results match ---------------- */
static uint64_t ref_read(uint32_t a, int n) { return be_read(a, n); }

static void test_memory_model(void)
{
    /* every page of the test window classified from a few input sets, mixing in unaligned and page-crossing
     * accesses. The table is the production classifier's output, so a page either takes the fast path or
     * the counters say why not. */
    static const uint32_t W0 = 0x10000u, W1 = 0x40000u;   /* 192 pages of guest memory */
    for (int cfg = 0; cfg < 6; cfg++) {
        static unsigned char coh[1u << 22];
        memset(coh, 0, sizeof coh);
        ppu_pgcls_in in = { 0x100000u, 0x20000000u, cfg != 1, cfg != 2, cfg == 3 ? 0x12340000u : 0,
                            cfg == 4, cfg == 5 ? coh : NULL };
        if (cfg == 5) { const uint32_t l = (0x12u * 32u + 7u); coh[l >> 3] |= (unsigned char)(1u << (l & 7)); }
        for (uint32_t p = 0; p < PPU_PGCLS_PAGES; p++) ppu_pgcls[p] = ppu_pgcls_value(&in, p);
        for (uint32_t i = 0; i < sizeof g_mem; i++) g_mem[i] = (uint8_t)rnd();

        for (int iter = 0; iter < 20000; iter++) {
            const int n = 1 << (rnd() % 4);                        /* 1, 2, 4, 8 */
            const uint32_t ea = W0 + (uint32_t)(rnd() % (W1 - W0 - 16));
            const uint32_t pg = ea >> 12;
            const ppu_mm m = ppu_mm_take();
            const int aligned = (ea & (n - 1)) == 0;
            const int ld_fast = aligned && !(ppu_pgcls[pg] & PPU_PGCLS_LD);
            const int st_fast = aligned && !(ppu_pgcls[pg] & PPU_PGCLS_ST);
            const int before_ld = g_slow_ld, before_st = g_slow_st;
            if (rnd() & 1) {
                uint64_t got;
                switch (n) {
                    case 1: got = vm_read8_mm(&m, ea); break;
                    case 2: got = vm_read16_mm(&m, ea); break;
                    case 4: got = vm_read32_mm(&m, ea); break;
                    default: got = vm_read64_mm(&m, ea); break;
                }
                CHECK(got == ref_read(ea, n), "cfg %d load n=%d ea=%08x", cfg, n, ea);
                CHECK((g_slow_ld == before_ld) == (ld_fast != 0), "cfg %d load path n=%d ea=%08x pgcls=%u",
                      cfg, n, ea, ppu_pgcls[pg]);
            } else {
                const uint64_t v = rnd();
                switch (n) {
                    case 1: vm_write8_mm(&m, ea, (uint8_t)v); break;
                    case 2: vm_write16_mm(&m, ea, (uint16_t)v); break;
                    case 4: vm_write32_mm(&m, ea, (uint32_t)v); break;
                    default: vm_write64_mm(&m, ea, v); break;
                }
                CHECK(be_read(ea, n) == (n == 8 ? v : (v & ((1ull << (8 * n)) - 1))), "cfg %d store n=%d ea=%08x", cfg, n, ea);
                CHECK((g_slow_st == before_st) == (st_fast != 0), "cfg %d store path n=%d ea=%08x pgcls=%u",
                      cfg, n, ea, ppu_pgcls[pg]);
            }
        }
    }
    /* the 16-byte raw accessors: quadword stores go out of line when the page's store bit is set */
    for (uint32_t p = 0; p < PPU_PGCLS_PAGES; p++) ppu_pgcls[p] = 0;
    ppu_pgcls[0x20] = PPU_PGCLS_ST;                          /* page 0x20 guarded, page 0x21 clear */
    uint8_t src[16], dst[16];
    for (int i = 0; i < 16; i++) src[i] = (uint8_t)(0xA0 + i);
    const ppu_mm m = ppu_mm_take();
    int before = g_slow_st;
    vm_raw_st16_mm(&m, 0x21000u, src);                       /* clear page: direct */
    CHECK(g_slow_st == before, "raw store on a clear page takes the fast path");
    CHECK(memcmp(g_mem + 0x21000u, src, 16) == 0, "raw store bytes in memory order (fast)");
    before = g_slow_st;
    uint8_t src2[16];
    for (int i = 0; i < 16; i++) src2[i] = (uint8_t)(0x50 + i);
    vm_raw_st16_mm(&m, 0x20FF0u, src2);                      /* page 0x20 has bit 2 set */
    CHECK(g_slow_st == before + 2, "raw store on a store-guarded page uses two vm_write64");
    CHECK(memcmp(g_mem + 0x20FF0u, src2, 16) == 0, "raw store bytes in memory order (guarded)");
    vm_raw_ld16_mm(&m, dst, 0x20FF0u);
    CHECK(memcmp(dst, src2, 16) == 0, "raw load returns the bytes in memory order");
}

/* ---------------- 3. VBYTE helpers against the scalar loops the lifter emitted ---------------- */
static void ref_perm(uint8_t* d, const uint8_t* a, const uint8_t* b, const uint8_t* c)
{
    uint8_t tmp[16];
    for (int i = 0; i < 16; i++) { uint8_t sel = c[i] & 0x1F; tmp[i] = (sel < 16) ? a[sel] : b[sel - 16]; }
    memcpy(d, tmp, 16);
}
static void ref_lvlx(uint8_t* d, uint64_t ea)
{
    uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = g_mem + (uint32_t)(ea & ~0xFULL);
    for (int i = 0; i < 16; i++) d[i] = (sh + (uint32_t)i < 16) ? m[sh + i] : 0;
}
static void ref_lvrx(uint8_t* d, uint64_t ea)
{
    uint32_t sh = (uint32_t)(ea & 0xF); uint8_t* m = g_mem + (uint32_t)(ea & ~0xFULL);
    for (int i = 0; i < 16; i++) d[i] = ((uint32_t)i >= 16u - sh) ? m[i - (int)(16u - sh)] : 0;
}
static void ref_lvsl(uint8_t* d, uint8_t b) { for (int i = 0; i < 16; i++) d[i] = (uint8_t)(b + i); }
static void ref_addw(uint8_t* d, const uint8_t* a, const uint8_t* b, int w)
{
    uint8_t out[16];
    for (int i = 0; i < 16; i += w) {
        uint32_t x = 0, y = 0;
        for (int k = 0; k < w; k++) { x = (x << 8) | a[i + k]; y = (y << 8) | b[i + k]; }
        uint32_t r = x + y;
        for (int k = 0; k < w; k++) out[i + k] = (uint8_t)(r >> (8 * (w - 1 - k)));
    }
    memcpy(d, out, 16);
}

static void test_vbyte(void)
{
    for (int i = 0; i < (int)sizeof g_mem; i++) g_mem[i] = (uint8_t)rnd();
    uint8_t a[16], b[16], c[16], d1[16], d2[16];
    /* every selector byte value, in every lane, against random data */
    for (int iter = 0; iter < 20000; iter++) {
        for (int i = 0; i < 16; i++) { a[i] = (uint8_t)rnd(); b[i] = (uint8_t)rnd(); c[i] = (uint8_t)rnd(); }
        if (iter < 1024) for (int i = 0; i < 16; i++) c[i] = (uint8_t)(iter >> ((i & 3) * 2)) ^ (uint8_t)(i * 37);
        ref_perm(d1, a, b, c); ppu_vperm_x(d2, a, b, c);
        CHECK(memcmp(d1, d2, 16) == 0, "vperm iter %d", iter);
        /* in place: the destination is one of the sources */
        uint8_t t[16]; memcpy(t, a, 16); ppu_vperm_x(t, t, b, c);
        CHECK(memcmp(d1, t, 16) == 0, "vperm in place iter %d", iter);
    }
    /* every EA alignment and shift for lvlx / lvrx, every lvsl byte, plus random EAs */
    for (uint32_t base = 0x100; base < 0x100 + 64; base += 16) {
        for (uint32_t off = 0; off < 16; off++) {
            const uint64_t ea = base + off;
            ref_lvlx(d1, ea); ppu_lvlx_x(d2, ea);
            CHECK(memcmp(d1, d2, 16) == 0, "lvlx ea=%llx", (unsigned long long)ea);
            ref_lvrx(d1, ea); ppu_lvrx_x(d2, ea);
            CHECK(memcmp(d1, d2, 16) == 0, "lvrx ea=%llx", (unsigned long long)ea);
        }
    }
    for (int iter = 0; iter < 20000; iter++) {
        const uint64_t ea = 0x1000u + (rnd() % 0x80000u);
        ref_lvlx(d1, ea); ppu_lvlx_x(d2, ea);
        CHECK(memcmp(d1, d2, 16) == 0, "lvlx random ea=%llx", (unsigned long long)ea);
        ref_lvrx(d1, ea); ppu_lvrx_x(d2, ea);
        CHECK(memcmp(d1, d2, 16) == 0, "lvrx random ea=%llx", (unsigned long long)ea);
    }
    for (int bv = 0; bv < 256; bv++) {
        ref_lvsl(d1, (uint8_t)bv); ppu_lvsl_x(d2, (uint8_t)bv);
        CHECK(memcmp(d1, d2, 16) == 0, "lvsl b=%d", bv);
    }
    /* vadduwm / vadduhm: random and carry-heavy data, in place too */
    for (int iter = 0; iter < 20000; iter++) {
        for (int i = 0; i < 16; i++) { a[i] = (uint8_t)rnd(); b[i] = (iter & 1) ? (uint8_t)(0xFF - a[i]) : (uint8_t)rnd(); }
        ref_addw(d1, a, b, 4); ppu_vadduwm_x(d2, a, b);
        CHECK(memcmp(d1, d2, 16) == 0, "vadduwm iter %d", iter);
        ref_addw(d1, a, b, 2); ppu_vadduhm_x(d2, a, b);
        CHECK(memcmp(d1, d2, 16) == 0, "vadduhm iter %d", iter);
        uint8_t t[16]; memcpy(t, a, 16); ppu_vadduhm_x(t, t, b);
        ref_addw(d1, a, b, 2);
        CHECK(memcmp(d1, t, 16) == 0, "vadduhm in place iter %d", iter);
    }
}

int main(void)
{
    test_classification();
    test_memory_model();
    test_vbyte();
    if (g_fail) { fprintf(stderr, "ppu_pgcls: %d check(s) failed\n", g_fail); return 1; }
    printf("ppu_pgcls + vbyte: all checks pass\n");
    return 0;
}
