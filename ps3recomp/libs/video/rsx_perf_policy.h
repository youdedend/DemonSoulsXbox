/* rsx_perf_policy.h -- Round 76: which per-draw profiling timers run. Pure: no Windows or GL calls, so the
 * host test (xbox/tests/test_perf_detail_policy.c) can include it directly.
 *
 * Every perf_now() is a QueryPerformanceCounter read. The draw path ran tens of thousands of them per frame
 * (about 3,155 draws, several timers per draw), so the per-draw timers are gated on this policy. The per-frame
 * timers ([PERF], [RF-SPLIT], [GUEST-PROF] FPS, the HUD) are never gated.
 *
 *   DES_PERF_DETAIL set and non-empty: on when atoi() != 0 (so "1" on, "0" and "00" off), on every platform.
 *   otherwise: UWP (Xbox) off, desktop on. This keeps the desktop profiling output it always had.
 *
 * The caller still needs perf_on() (PERF=0 turns everything off). */
#ifndef RSX_PERF_POLICY_H
#define RSX_PERF_POLICY_H

#include <stdlib.h>

static inline int rsx_perf_detail_wanted(const char* env, int is_uwp)
{
    if (env && *env) return atoi(env) != 0;
    return is_uwp ? 0 : 1;
}

#endif /* RSX_PERF_POLICY_H */
