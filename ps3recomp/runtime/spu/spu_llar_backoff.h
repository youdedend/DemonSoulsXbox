/* Progressive backoff for an unchanged GETLLAR spin (spu_channels.c, spu_mfc_atomic_line).
 *
 * A guest SPU polling one 128-byte line with GETLLAR, over and over, with the line unchanged, is a spin-wait
 * nobody is releasing. Without a backoff it burns a whole host core. This header is the pure state machine: it
 * holds no host calls, so it is unit-tested on Linux (ps3recomp/runtime/spu/tests/test_llar_backoff.c).
 *
 * Per SPU thread it tracks (last_ea, unchanged). For each GETLLAR:
 *   - a different ea, or any changed byte of the line, resets unchanged to 0 and returns NONE;
 *   - the same ea with an unchanged line counts one more unchanged read:
 *       fewer than 256   -> NONE   (zero overhead for real lock contention and short polls)
 *       256 .. 1023      -> YIELD  (SwitchToThread on Windows, sched_yield elsewhere)
 *       1024 and above   -> PAUSE  (PS3_HIRES_PAUSE_US(200): the core is released, and the wake-up is ~0.2 ms
 *                                   after the line is written)
 * The caller runs the action only after the line lock is released, so a thread never yields or pauses while it
 * holds spu_lockline_lock(). When the feature is disabled the step returns NONE and does not touch the state. */
#ifndef PS3RECOMP_SPU_LLAR_BACKOFF_H
#define PS3RECOMP_SPU_LLAR_BACKOFF_H

#include <stdint.h>

#define SPU_LLAR_BO_NO_EA       0xFFFFFFFFu   /* never a 128-byte aligned guest EA: the "no previous read" state */
#define SPU_LLAR_BO_YIELD_AT    256u
#define SPU_LLAR_BO_PAUSE_AT    1024u

enum {
    SPU_LLAR_BO_NONE  = 0,
    SPU_LLAR_BO_YIELD = 1,
    SPU_LLAR_BO_PAUSE = 2
};

typedef struct spu_llar_bo_state {
    uint32_t last_ea;     /* ea of the previous GETLLAR on this thread */
    uint32_t unchanged;   /* consecutive GETLLARs on last_ea that found the line unchanged */
} spu_llar_bo_state;

#define SPU_LLAR_BO_STATE_INIT { SPU_LLAR_BO_NO_EA, 0u }

/* One GETLLAR. line_changed is nonzero when any of the 128 bytes differs from the previous snapshot of this
 * thread's reservation. Returns the action the caller must take after releasing the lock. */
static inline int spu_llar_backoff_step(spu_llar_bo_state* s, uint32_t ea, int line_changed, int enabled)
{
    if (!enabled) return SPU_LLAR_BO_NONE;
    if (ea != s->last_ea || line_changed) {
        s->last_ea = ea;
        s->unchanged = 0;
        return SPU_LLAR_BO_NONE;
    }
    if (s->unchanged < UINT32_MAX) s->unchanged++;
    if (s->unchanged >= SPU_LLAR_BO_PAUSE_AT) return SPU_LLAR_BO_PAUSE;
    if (s->unchanged >= SPU_LLAR_BO_YIELD_AT) return SPU_LLAR_BO_YIELD;
    return SPU_LLAR_BO_NONE;
}

/* ---- Yield-only relief (DES_SPU_LLAR_YIELD, default on) -------------------------------------------------------
 *
 * The backoff above is opt-in, because its PAUSE sleeps 1-15 ms on UWP timers. The yield-only step below never
 * sleeps. It exists for one failure: five SPURS threads spinning in GETLLAR on an unchanged line while the sixth
 * barrier peer is ready-queued behind them on a loaded host. Windows' starvation boost then takes ~5 s to run the
 * peer. A SwitchToThread() costs ~150 ns when no thread is waiting for the core, so it cannot slow a healthy
 * program, and when one is waiting, it runs within tens of microseconds.
 *
 * Its own state, so it never mixes with the opt-in counter above:
 *   - any different ea, or any changed byte: reset unchanged to 0 and do NOTHING;
 *   - fewer than SPU_LLAR_YI_START unchanged reads: do NOTHING (fast locks and short polls are untouched);
 *   - from SPU_LLAR_YI_START on, every unchanged read returns PAUSE (a CPU pause hint, after the unlock);
 *   - and every SPU_LLAR_YI_SWITCH_EVERY-th unchanged read also returns SWITCH (SwitchToThread / sched_yield).
 *   Never a sleep. The caller runs the action after the line lock is released. */
#define SPU_LLAR_YI_START          4096u
#define SPU_LLAR_YI_SWITCH_EVERY   1024u     /* a power of two: the test is (unchanged & (N-1)) == 0 */

enum {
    SPU_LLAR_YI_NONE   = 0,
    SPU_LLAR_YI_PAUSE  = 1,   /* a CPU pause hint only */
    SPU_LLAR_YI_SWITCH = 2,   /* a pause hint plus a yield to a ready thread */
    SPU_LLAR_YI_WAIT   = 3    /* Round 33: park on the line's generation slot (DES_SPU_LLAR_WAIT) */
};

/* ---- WAIT relief (DES_SPU_LLAR_WAIT, Round 33) ----------------------------------------------------------------
 *
 * Past SPU_LLAR_YI_WAIT_AT unchanged reads (the yield-only relief has been running since SPU_LLAR_YI_START), a spin
 * on an unchanged line stops yielding and parks on the line's generation slot until a lockline write bumps it, or
 * for at most one millisecond. The generation table and the wait itself live in spu_channels.c; this header holds
 * the pure decisions so they are unit-tested on Linux (tests/test_llar_backoff.c).
 *
 *   - the slot is (ea >> 7) & 63: 64 lines share each slot, so a bump can wake a waiter for another line. That is
 *     harmless: the waiter re-checks its own line and waits again;
 *   - the waiter snapshots the slot, then checks its line, then re-reads the slot. It waits only when the line is
 *     unchanged AND the slot did not move. A writer bumps the slot after its store, so a write that lands after the
 *     snapshot either moves the slot (no wait) or is seen by the line check (no wait) -- no lost wake-up. */
#define SPU_LLAR_YI_WAIT_AT     8192u
#define SPU_LLAR_GEN_SLOTS      64u
#define SPU_LLAR_WAIT_MAX_MS    1u      /* the fallback timeout: a PPU plain store (no bump) is seen within 1 ms */

/* One GETLLAR for the yield-only relief, with the WAIT step. wait_on = DES_SPU_LLAR_WAIT. With wait_on 0 this is the
 * yield-only step exactly. Pure: no host calls, the caller acts on the return value. */
static inline int spu_llar_yield_step_w(spu_llar_bo_state* s, uint32_t ea, int line_changed, int wait_on)
{
    if (ea != s->last_ea || line_changed) {
        s->last_ea = ea;
        s->unchanged = 0;
        return SPU_LLAR_YI_NONE;
    }
    if (s->unchanged < UINT32_MAX) s->unchanged++;
    if (s->unchanged < SPU_LLAR_YI_START) return SPU_LLAR_YI_NONE;
    if (wait_on && s->unchanged >= SPU_LLAR_YI_WAIT_AT) return SPU_LLAR_YI_WAIT;
    if ((s->unchanged & (SPU_LLAR_YI_SWITCH_EVERY - 1u)) == 0u) return SPU_LLAR_YI_SWITCH;
    return SPU_LLAR_YI_PAUSE;
}

/* The yield-only step as before the WAIT relief existed. */
static inline int spu_llar_yield_step(spu_llar_bo_state* s, uint32_t ea, int line_changed)
{
    return spu_llar_yield_step_w(s, ea, line_changed, 0);
}

/* ---- Yield-only fast path (Round 54, TASK 2A) -----------------------------------------------------------------
 *
 * The yield relief can only act from SPU_LLAR_YI_START reads on, so the first reads of a run need no line compare.
 * spu_channels.c takes the compare only when spu_llar_yield_need_cmp() is true: the same ea with at least
 * SPU_LLAR_YI_CMP_AT unchanged reads already counted. Every other read takes spu_llar_yield_count_nocmp(), which
 * updates the state exactly as the full step does for an unchanged line, without the compare.
 *
 * The one difference: a changed line inside an uncompared window is not seen, so the count keeps running. Within one
 * ea-run the count can therefore lead the full machine by at most SPU_LLAR_YI_CMP_AT reads, and the first compared
 * read ends that lead when the line really changed. The relief still never sleeps, so this only lets the yield start
 * earlier. Changes that happen while the compare runs are seen exactly as before. */
#define SPU_LLAR_YI_CMP_AT 64u

static inline int spu_llar_yield_need_cmp(const spu_llar_bo_state* s, uint32_t ea)
{
    return s->last_ea == ea && s->unchanged >= SPU_LLAR_YI_CMP_AT;
}

/* One read of the fast path: no compare, line taken as unchanged. The same state update as the full step with
 * line_changed == 0 (which is the only case that reaches here). A new ea starts a new run at 0, as the full step does. */
static inline void spu_llar_yield_count_nocmp(spu_llar_bo_state* s, uint32_t ea)
{
    if (s->last_ea != ea) { s->last_ea = ea; s->unchanged = 0u; return; }
    if (s->unchanged < UINT32_MAX) s->unchanged++;
}

/* Generation slot of a guest line. */
static inline uint32_t spu_llar_gen_slot(uint32_t ea)
{
    return (ea >> 7) & (SPU_LLAR_GEN_SLOTS - 1u);
}

/* Wait decision, taken after the snapshot: only when the line is unchanged and the slot has not moved. */
static inline int spu_llar_gen_wait_needed(int line_changed, uint32_t gen_snap, uint32_t gen_now)
{
    return !line_changed && gen_snap == gen_now;
}

#endif /* PS3RECOMP_SPU_LLAR_BACKOFF_H */
