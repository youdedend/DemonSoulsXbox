/*
 * ps3recomp - the PPU page-class table's classifier (ppu_pgcls)
 *
 * One byte per 4 KB guest page. Lifted code (lift_opt.py's `mem` pass) tests the byte
 * before an inline guest load or store and takes the out-of-line vm_read / vm_write functions when the
 * bit for that access is set:
 *   bit 0 (1u): loads go out of line
 *   bit 1 (2u): stores go out of line
 *   3u: both. The null page, the SPU windows below 0x10000, everything at or past the end of
 *       the mapping, and the GCM ref-poll word's page all carry 3u.
 *
 * ppu_pgcls_value() is a pure function so the loader (ppu_loader.cpp, which rebuilds the table)
 * and the host test (ps3recomp/tests/ppu_pgcls) classify with the same code.
 */
#ifndef PPU_PGCLS_H
#define PPU_PGCLS_H

#include <stdint.h>

#define PPU_PGCLS_LD    1u
#define PPU_PGCLS_ST    2u
#define PPU_PGCLS_ALL   3u
#define PPU_PGCLS_LOW   0x10000u        /* below this: the null page and the SPU windows */
#define PPU_PGCLS_TOP   0xE0000000u     /* default end of the guest space when ppu_vm_size is 0 */
#define PPU_PGCLS_PAGES (1u << 20)      /* 2^32 / 4 KB */

typedef struct ppu_pgcls_in {
    uint32_t vm_size;                   /* ppu_vm_size: 0 = whole space backed */
    uint32_t hle_base;                  /* ppu_hle_inject_base */
    int      ld_inline_ok;              /* vm_inline_ok */
    int      st_inline_ok;              /* vm_inline_st_ok */
    uint32_t barrier_watch;             /* g_barrier_sync_watch */
    uint32_t null_sweep;                /* g_null_sweep_hi */
    const unsigned char* coh_bits;      /* g_spu_coh_bits: one bit per 128-byte line, NULL = none */
} ppu_pgcls_in;

static inline uint32_t ppu_pgcls_hi(uint32_t vm_size)
{
    return (vm_size != 0 && vm_size < PPU_PGCLS_TOP) ? vm_size : PPU_PGCLS_TOP;
}

/* Does any of the 32 lines of this 4 KB page have an SPU reservation? The bitmap holds 4 bytes per page. */
static inline int ppu_pgcls_page_reserved(const unsigned char* coh_bits, uint32_t page)
{
    if (!coh_bits) return 0;
    const unsigned char* c = coh_bits + (size_t)page * 4u;
    return (c[0] | c[1] | c[2] | c[3]) != 0;
}

static inline uint8_t ppu_pgcls_value(const ppu_pgcls_in* in, uint32_t page)
{
    const uint32_t hi = ppu_pgcls_hi(in->vm_size);
    if (page < (PPU_PGCLS_LOW >> 12) || page >= (hi >> 12)) return PPU_PGCLS_ALL;
    if (in->hle_base && page == ((in->hle_base + 0x2008u) >> 12)) return PPU_PGCLS_ALL;   /* gcm ref-poll word */
    uint8_t v = 0;
    if (!in->ld_inline_ok) v |= PPU_PGCLS_LD;
    if (!in->ld_inline_ok || !in->st_inline_ok || in->barrier_watch || in->null_sweep ||
        ppu_pgcls_page_reserved(in->coh_bits, page))
        v |= PPU_PGCLS_ST;
    return v;
}

#endif /* PPU_PGCLS_H */
