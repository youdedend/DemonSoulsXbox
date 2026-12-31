/*
 * ps3_hires_pause -- a sub-millisecond wait for SPU/SPURS poll loops.
 *
 * Sleep(1) on Windows costs a full scheduler tick (~15.6 ms) unless the
 * process raised the timer resolution with timeBeginPeriod(1). The UWP build
 * skips that call, so a 1 ms poll on the frame's critical path lands up to a
 * tick late. Instead each polling thread owns a high-resolution waitable timer
 * (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10 1803+) and waits on it for
 * `us` microseconds. Where the flag is unavailable it falls back to a
 * spin-then-yield, which never sleeps a whole tick.
 *
 * Off the hot path only: callers still decide when to wait at all.
 */
#ifndef PS3EMU_PS3_HIRES_PAUSE_H
#define PS3EMU_PS3_HIRES_PAUSE_H

#ifdef _WIN32
#include <windows.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* Per-thread: each polling thread owns its own timer. _Thread_local (C11) on both clang-cl
 * and MSVC, so the GNU-target syntax check stays warning-free. */
static _Thread_local HANDLE s_ps3_hires_timer = NULL;
static _Thread_local int    s_ps3_hires_state = 0;   /* 0 unknown, 1 timer, -1 fallback */

static inline void ps3_hires_pause_us(LONGLONG us)
{
    if (s_ps3_hires_state == 0) {
        s_ps3_hires_timer = CreateWaitableTimerExW(NULL, NULL,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        s_ps3_hires_state = s_ps3_hires_timer ? 1 : -1;
    }
    if (s_ps3_hires_state == 1) {
        LARGE_INTEGER due;
        due.QuadPart = -(us * 10);            /* negative = relative, 100 ns units */
        if (SetWaitableTimer(s_ps3_hires_timer, &due, 0, NULL, NULL, FALSE) &&
            WaitForSingleObject(s_ps3_hires_timer, INFINITE) == WAIT_OBJECT_0)
            return;
        s_ps3_hires_state = -1;               /* fall through to the yield path */
    }
    /* Fallback: yield for short waits; never a full scheduler tick. */
    if (us < 1000) SwitchToThread();
    else           Sleep(1);
}

#define PS3_HIRES_PAUSE_US(us) ps3_hires_pause_us((LONGLONG)(us))

#else
#include <time.h>
#define PS3_HIRES_PAUSE_US(us) \
    do { struct timespec ts_ = { 0, (long)((us) * 1000) }; nanosleep(&ts_, 0); } while (0)
#endif

#endif
