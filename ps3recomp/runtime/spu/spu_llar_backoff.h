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
    SPU_LLAR_YI_SWITCH = 2    /* a pause hint plus a yield to a ready thread */
};

/* One GETLLAR for the yield-only relief. Pure: no host calls, the caller acts on the return value. */
static inline int spu_llar_yield_step(spu_llar_bo_state* s, uint32_t ea, int line_changed)
{
    if (ea != s->last_ea || line_changed) {
        s->last_ea = ea;
        s->unchanged = 0;
        return SPU_LLAR_YI_NONE;
    }
    if (s->unchanged < UINT32_MAX) s->unchanged++;
    if (s->unchanged < SPU_LLAR_YI_START) return SPU_LLAR_YI_NONE;
    if ((s->unchanged & (SPU_LLAR_YI_SWITCH_EVERY - 1u)) == 0u) return SPU_LLAR_YI_SWITCH;
    return SPU_LLAR_YI_PAUSE;
}

#endif /* PS3RECOMP_SPU_LLAR_BACKOFF_H */
