/* spu_active_cap.h - DES_SPU_MAX_ACTIVE: a counting limit on how many SPU tasks run at once.
 *
 * The default is 0 (off) on every platform. Round 57: UWP was 3 (Round 45). Round 56 Series S hardware showed that a
 * cap of 3 deadlocks Havok: four cooperating SPU workers (spu-job[12,14,18,19]) needed four tokens. Three of them held
 * all three tokens spinning on the fourth, which sat in spu_active_acquire(INFINITE) at 0% CPU (ds_runtime-pkntg8.log).
 * With the cap off (DES_SPU_MAX_ACTIVE=0) and SPU_POLL_SPIN_US=20 / SPU_POLL_SPIN_NEXT_US=100, the same Series S build ran
 * 4.5 min at 1440p with 0 crashes, 0 freezes (0 stalls >= 1000 ms), 0 audio underruns, peak commit 2806/5120 MiB, locked
 * 60.0 FPS up to 1,988 draws and 56.0 FPS at 3,729 draws (ds_boot-sn3bv7.log, ds_runtime-agv98o.log). DES_SPU_MAX_ACTIVE=<N>
 * still sets an explicit cap (opt-in testing). The value is clamped to 0..32.
 *
 * A token is held by a thread from spu_active_enter() to the matching spu_active_leave() (outermost pair only; nested
 * enters count depth). A thread that is parked in a wait gives its token back with spu_active_suspend_for_wait() and
 * takes one again with spu_active_resume_after_wait(), so a parked task never holds a token. That keeps the limit
 * deadlock-free: the thread that would wake the waiter can always get a token. Suspend and resume act only on what this
 * thread actually holds (or gave up), so a call from a thread that holds nothing (raw SPU, nested calls) does nothing.
 *
 * The state is shared by every TU that includes this header and is defined ONCE: spu_channels.c defines it, and each
 * test that uses the header defines it too (see the definitions at the bottom of spu_channels.c). */
#ifndef SPU_ACTIVE_CAP_H
#define SPU_ACTIVE_CAP_H

#include <stdint.h>
#include <stdlib.h>
#include "../platform/win32_compat.h"   /* WaitOnAddress / WakeByAddressSingle (host: the POSIX parking lot) */

#define SPU_ACTIVE_CAP_MAX 32

typedef struct spu_active_state {
    volatile LONG active;     /* tokens held across all threads */
    volatile LONG cap;        /* 0 = disabled */
    volatile LONG inited;     /* 0 = env not read yet, 1 = cap set */
} spu_active_state;

extern spu_active_state g_spu_active;
extern _Thread_local int g_spu_active_depth;       /* enter depth of this thread */
extern _Thread_local int g_spu_active_held;        /* this thread holds one token */
extern _Thread_local int g_spu_active_suspended;   /* this thread gave its token up for a wait */
extern _Thread_local int g_spu_active_exempt;      /* this thread is exempt from the cap (Command Dispatcher) */

static inline int spu_active_clamp(int v)
{
    if (v < 0) return 0;
    if (v > SPU_ACTIVE_CAP_MAX) return SPU_ACTIVE_CAP_MAX;
    return v;
}

/* Sets the cap (clamped). Tests call this directly; the runtime reads DES_SPU_MAX_ACTIVE on first use. */
static inline void spu_active_configure(int cap)
{
    InterlockedExchange(&g_spu_active.cap, (LONG)spu_active_clamp(cap));
    InterlockedExchange(&g_spu_active.inited, 1);
}

static inline int spu_active_env_default(void)
{
    /* Round 57: 0 on every platform, UWP included. The Round 45 cap of 3 deadlocked on Series S hardware (Round 56,
     * ds_runtime-pkntg8.log): four cooperating Havok SPU workers (spu-job[12,14,18,19]) needed four tokens. Three of
     * them held all three tokens spinning on the fourth, which sat in spu_active_acquire(INFINITE) at 0% CPU.
     * DES_SPU_MAX_ACTIVE=<N> still overrides, for opt-in testing. */
    return 0;
}

static inline void spu_active_ready(void)
{
    if (!g_spu_active.inited) {
        const char* e = getenv("DES_SPU_MAX_ACTIVE");
        /* LBP_SPU_SERIAL holds a global lock across a job's channel waits. A token held by a thread waiting for that
         * lock could then starve the thread that has to release it, so the limiter stays off with the serial lock. */
        if (getenv("LBP_SPU_SERIAL")) spu_active_configure(0);
        else spu_active_configure(e ? atoi(e) : spu_active_env_default());
    }
}

static inline void spu_active_acquire(void)
{
    for (;;) {
        const LONG v = g_spu_active.active;
        if (v < g_spu_active.cap) {
            if (InterlockedCompareExchange(&g_spu_active.active, v + 1, v) == v) return;
            continue;
        }
        /* Sleeps only while active still equals v; a release changes it before it wakes us. */
        WaitOnAddress((volatile VOID*)&g_spu_active.active, (PVOID)&v, sizeof v, INFINITE);
    }
}

static inline void spu_active_release(void)
{
    InterlockedDecrement(&g_spu_active.active);
    WakeByAddressSingle((PVOID)&g_spu_active.active);
}

/* Marks the calling thread exempt from the cap for good. An exempt thread never takes a token and never blocks on
 * one. If it holds a token now, it gives that token back at once (so the cap sees it leave). Only the persistent
 * Command Dispatcher (spu_rdch_dispq_wait) calls this: its work is the critical render path, and it must not queue
 * behind background Havok tasks while those stay capped. */
static inline void spu_active_exempt_thread(void)
{
    g_spu_active_exempt = 1;
    if (g_spu_active_held > 0 && !g_spu_active_suspended) {
        g_spu_active_held = 0;
        spu_active_release();
    }
}

/* Outermost enter takes a token (blocking while the cap is full); nested enters only count. */
static inline void spu_active_enter(void)
{
    spu_active_ready();
    if (!g_spu_active.cap || g_spu_active_exempt) return;
    if (g_spu_active_depth++ == 0) {
        spu_active_acquire();
        g_spu_active_held = 1;
    }
}

/* Outermost leave returns the token, unless it was given up for a wait and not yet resumed. */
static inline void spu_active_leave(void)
{
    if (!g_spu_active.cap || g_spu_active_exempt) return;
    if (g_spu_active_depth <= 0) return;   /* unbalanced leave: nothing to undo */
    if (--g_spu_active_depth == 0) {
        if (g_spu_active_held) {
            g_spu_active_held = 0;
            spu_active_release();
        }
        g_spu_active_suspended = 0;
    }
}

/* Before a wait: give the token back, but only if this thread holds one. */
static inline void spu_active_suspend_for_wait(void)
{
    if (!g_spu_active.cap || g_spu_active_exempt) return;
    if (g_spu_active_held) {
        g_spu_active_held = 0;
        g_spu_active_suspended = 1;
        spu_active_release();
    }
}

/* After a wait: take the token back, but only if this thread gave one up. */
static inline void spu_active_resume_after_wait(void)
{
    if (!g_spu_active.cap || g_spu_active_exempt) return;
    if (g_spu_active_suspended) {
        spu_active_acquire();
        g_spu_active_held = 1;
        g_spu_active_suspended = 0;
    }
}

#endif /* SPU_ACTIVE_CAP_H */
