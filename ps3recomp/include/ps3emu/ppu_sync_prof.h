/* [PPU-SYNC] per-window accumulator for the guest PPU sync waits (ps3emu/ppu_wait_prof.h).
 *
 * Diagnostic only. For one role (main or HighGraphics) it keeps, for the current 5 s window:
 *   - the total time and call count per sync kind (mutex, condvar, semaphore, other);
 *   - a fixed table of PSP_SLOTS (sync kind, object id) entries with their time and count.
 * The table is full-size and allocation-free. A wait on an object that is not yet in the table takes a free
 * slot; when none is free the time still counts toward the kind total, and overflow_n is incremented. The
 * top list is then missing that object, which is the only loss.
 *
 * Writers: the one thread that owns the role (psp_add). Reader: the 5 s reporter (psp_take), which copies the
 * window out and clears it. The totals use relaxed atomics, so the reporter never blocks a waiter. A slot
 * freed by psp_take can be claimed again while a late add is still in flight. That costs at most one sample in
 * the wrong window, which is acceptable for a window of a few hundred waits.
 *
 * Pure C with no host calls, so ps3recomp/runtime/syscalls/tests/test_ppu_sync_prof.c can drive it on Linux. */
#ifndef PS3EMU_PPU_SYNC_PROF_H
#define PS3EMU_PPU_SYNC_PROF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PSP_NONE = 0, PSP_MTX = 1, PSP_CND = 2, PSP_SEM = 3, PSP_OTHER = 4, PSP_SUBS = 5 };
#define PSP_SLOTS 16
#define PSP_TOP   3

typedef struct {
    uint32_t sub;      /* PSP_* kind; PSP_NONE = free slot */
    uint32_t obj;      /* guest object id (mutex / cond / semaphore id, or the low 32 bits of an lwmutex EA) */
    uint64_t us;       /* total wait time in this window */
    uint64_t n;        /* calls in this window */
} psp_slot;

typedef struct {
    psp_slot s[PSP_SLOTS];
    uint64_t sub_us[PSP_SUBS];   /* per-kind totals, every wait counted (also those that overflow the table) */
    uint64_t sub_n[PSP_SUBS];
    uint64_t overflow_n;         /* waits whose object did not fit in the table */
} psp_table;

typedef struct {
    uint32_t sub, obj;
    uint64_t us, n;
} psp_entry;

static inline void psp_clear(psp_table* t)
{
    for (int i = 0; i < PSP_SLOTS; i++) { t->s[i].sub = PSP_NONE; t->s[i].obj = 0; t->s[i].us = 0; t->s[i].n = 0; }
    for (int k = 0; k < PSP_SUBS; k++) { t->sub_us[k] = 0; t->sub_n[k] = 0; }
    t->overflow_n = 0;
}

/* Records one outermost sync wait of <us> microseconds on object <obj> of kind <sub> (1..PSP_OTHER).
 * Any other sub is ignored. */
static inline void psp_add(psp_table* t, uint32_t sub, uint32_t obj, uint64_t us)
{
    if (sub == PSP_NONE || sub >= PSP_SUBS) return;
    __atomic_fetch_add(&t->sub_us[sub], us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->sub_n[sub], 1, __ATOMIC_RELAXED);

    int free_i = -1;
    for (int i = 0; i < PSP_SLOTS; i++) {
        const uint32_t k = __atomic_load_n(&t->s[i].sub, __ATOMIC_ACQUIRE);
        if (k == sub && t->s[i].obj == obj) {
            __atomic_fetch_add(&t->s[i].us, us, __ATOMIC_RELAXED);
            __atomic_fetch_add(&t->s[i].n, 1, __ATOMIC_RELAXED);
            return;
        }
        if (k == PSP_NONE && free_i < 0) free_i = i;
    }
    if (free_i < 0) { __atomic_fetch_add(&t->overflow_n, 1, __ATOMIC_RELAXED); return; }
    t->s[free_i].obj = obj;
    __atomic_store_n(&t->s[free_i].sub, sub, __ATOMIC_RELEASE);
    __atomic_fetch_add(&t->s[free_i].us, us, __ATOMIC_RELAXED);
    __atomic_fetch_add(&t->s[free_i].n, 1, __ATOMIC_RELAXED);
}

/* Copies the window into <out> and clears <t> for the next window. */
static inline void psp_take(psp_table* t, psp_table* out)
{
    for (int i = 0; i < PSP_SLOTS; i++) {
        out->s[i].sub = __atomic_exchange_n(&t->s[i].sub, PSP_NONE, __ATOMIC_ACQ_REL);
        out->s[i].obj = t->s[i].obj;
        out->s[i].us  = __atomic_exchange_n(&t->s[i].us, 0, __ATOMIC_RELAXED);
        out->s[i].n   = __atomic_exchange_n(&t->s[i].n, 0, __ATOMIC_RELAXED);
        t->s[i].obj = 0;
    }
    for (int k = 0; k < PSP_SUBS; k++) {
        out->sub_us[k] = __atomic_exchange_n(&t->sub_us[k], 0, __ATOMIC_RELAXED);
        out->sub_n[k]  = __atomic_exchange_n(&t->sub_n[k], 0, __ATOMIC_RELAXED);
    }
    out->overflow_n = __atomic_exchange_n(&t->overflow_n, 0, __ATOMIC_RELAXED);
}

/* The PSP_TOP slots with the most time, sorted by us (descending). Slots with no time are skipped. Returns the
 * count written to <out>. Ties keep table order. */
static inline int psp_top(const psp_table* t, psp_entry out[PSP_TOP])
{
    int n = 0;
    for (int i = 0; i < PSP_SLOTS; i++) {
        const psp_slot* s = &t->s[i];
        if (s->sub == PSP_NONE || s->us == 0) continue;
        psp_entry e = { s->sub, s->obj, s->us, s->n };
        int j = n < PSP_TOP ? n : PSP_TOP - 1;
        if (n == PSP_TOP && e.us <= out[PSP_TOP - 1].us) continue;   /* does not make the top */
        if (n < PSP_TOP) n++;
        /* insertion: shift smaller entries down */
        while (j > 0 && out[j - 1].us < e.us) { out[j] = out[j - 1]; j--; }
        out[j] = e;
    }
    return n;
}

#ifdef __cplusplus
}
#endif
#endif
