/*
 * ps3recomp - Timer and time syscalls (implementation)
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE /* tm_gmtoff on glibc */
#endif
#include "sys_timer.h"
#include "ps3emu/ppu_wait_prof.h"
#include "sys_ppu_thread.h"   /* ppu_thread_note_block */
#include <time.h>
#include "sys_event.h"
#include "../memory/vm.h"
#include <stdlib.h>   /* getenv -- an implicit decl returns int, truncating the pointer */
#include <string.h>
#include <stdlib.h>
#include "ps3emu/log_first.h"
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#include "ps3emu/thread_name.h"

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
sys_timer_info g_sys_timers[SYS_TIMER_MAX];

#ifdef _WIN32
static LARGE_INTEGER s_qpc_freq;
static int           s_qpc_init = 0;

static void ensure_qpc_init(void)
{
    if (!s_qpc_init) {
        QueryPerformanceFrequency(&s_qpc_freq);
        s_qpc_init = 1;
    }
}

int64_t lv2_usec_deadline(uint64_t usec)
{
    LARGE_INTEGER now;
    ensure_qpc_init();
    QueryPerformanceCounter(&now);
    return now.QuadPart +
        (int64_t)((usec * (uint64_t)s_qpc_freq.QuadPart) / 1000000ULL);
}

int lv2_deadline_passed(int64_t deadline)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart >= deadline;
}
#endif

/* ---------------------------------------------------------------------------
 * PPU timebase (mftb/mftbu) -- THE guest clock.
 *
 * One global monotonic counter scaled to the PS3 timebase (79.8 MHz),
 * anchored at first use. The old lifter emission was a per-call-site
 * static that advanced 16667 ticks PER READ -- not a clock at all: every
 * guest timing loop (media pacers, throttles, profilers) computed garbage
 * from it, and each call site had a PRIVATE counter that only moved when
 * polled. Overflow-safe split multiply (rem < qpf, so
 * rem * 79.8e6 < ~8e14 << 2^63).
 * -----------------------------------------------------------------------*/
/* PS3_CLOCK_SCALE=<percent> (default 100): how fast guest time runs against
 * real time -- the timebase, sys_time_get_system_time and get_current_time all
 * advance at this rate; sleeps and timeouts stay real. RPCS3's "clocks scale".
 * A fixed-step title made to run at twice its frame rate (Demon's Souls at 60)
 * needs 200 so its own frame-skip arithmetic, which measures a frame in guest
 * time, still sees its native frame length. */
uint32_t ps3_clock_scale(void)
{
    static int scale = -1;
    if (scale < 0) {
        const char* e = getenv("PS3_CLOCK_SCALE");
        int v = e ? atoi(e) : 100;
        if (v < 10 || v > 1000) v = 100;
        if (v != 100) fprintf(stderr, "[time] guest clock scale %d%%\n", v);
        scale = v;
    }
    return (uint32_t)scale;
}

uint64_t ppu_timebase_now(void)
{
#ifdef _WIN32
    static LONGLONG t0 = 0;
    ensure_qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!t0) t0 = now.QuadPart;   /* benign race: same anchor either way */
    uint64_t d = (uint64_t)(now.QuadPart - t0);
    if (ps3_clock_scale() != 100) d = d / 100 * ps3_clock_scale() + d % 100 * ps3_clock_scale() / 100;
    uint64_t q = (uint64_t)s_qpc_freq.QuadPart;
    return (d / q) * PS3_TIMEBASE_FREQ + (d % q) * PS3_TIMEBASE_FREQ / q;
#else
    const uint64_t ns = host_monotonic_ns();
    return (ns / 1000000000ull) * PS3_TIMEBASE_FREQ +
           (ns % 1000000000ull) * PS3_TIMEBASE_FREQ / 1000000000ull;
#endif
}

#ifndef _WIN32
uint64_t host_monotonic_ns(void)
{
#ifdef __APPLE__
    static uint32_t numer, denom;
    if (!denom) {                       /* benign race: same values either way */
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        numer = tb.numer; denom = tb.denom;
    }
    const uint64_t t = mach_absolute_time();
    /* Split so t * numer cannot overflow (numer is 125 on Apple silicon). */
    return (t / denom) * numer + (t % denom) * numer / denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
#endif

static void write_be32(uint32_t addr, uint32_t val)
{
    uint32_t* p = (uint32_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 24) & 0xFF) | ((val >> 8) & 0xFF00) |
          ((val <<  8) & 0xFF0000) | ((val << 24) & 0xFF000000u);
#endif
    *p = val;
}

static void write_be64(uint32_t addr, uint64_t val)
{
    uint64_t* p = (uint64_t*)vm_to_host(addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
    val = ((val >> 56) & 0xFFULL) |
          ((val >> 40) & 0xFF00ULL) |
          ((val >> 24) & 0xFF0000ULL) |
          ((val >>  8) & 0xFF000000ULL) |
          ((val <<  8) & 0xFF00000000ULL) |
          ((val << 24) & 0xFF0000000000ULL) |
          ((val << 40) & 0xFF000000000000ULL) |
          ((val << 56) & 0xFF00000000000000ULL);
#endif
    *p = val;
}

/* ---------------------------------------------------------------------------
 * sys_timer_usleep
 *
 * r3 = microseconds
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* Demon's Souls NOTES fix 75: sub-millisecond usleeps were busy-waited (below), and the streaming
 * thread polls with ~0.8 ms sleeps 640 times a second -- half a core spent spinning, taken from the
 * game's real threads on a 4-6 core CPU (and from a hyperthread sibling on any). A high-resolution
 * waitable timer (Windows 10 1803+) sleeps that precisely, so waits of PS3_USLEEP_SPIN_US (default
 * 200) and longer now sleep on one; shorter ones still spin. One timer per thread, created on first
 * use (the >= 1 ms path created and closed one per call). PS3_USLEEP_SPIN_US=1000 = old behaviour. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#if defined(_MSC_VER)
#define USLEEP_TLS __declspec(thread)
#else
#define USLEEP_TLS __thread   /* MinGW GCC ignores __declspec(thread) */
#endif
static USLEEP_TLS HANDLE s_usleep_timer;
static USLEEP_TLS int s_usleep_made, s_usleep_hr;
static uint64_t usleep_spin_max(void)
{
    static long v = -1;
    if (v < 0) { const char* e = getenv("PS3_USLEEP_SPIN_US"); v = e ? atol(e) : 200; if (v < 0) v = 0; }
    return (uint64_t)v;
}

/* Round 52 (Task 3): DES_USLEEP_YIELD_US, the shortest sub-millisecond usleep that yields inside its spin. Waits
 * shorter than this (Havok's usleep(1) included) keep the Round 43 path exactly. Round 54: off by default on every
 * platform, UWP included (Round 52's default 20 made HighGraphics usleep slightly slower on Series S, 7.37 -> 7.74
 * ms/frame). Set DES_USLEEP_YIELD_US to opt in; values below 20 are raised to 20, so usec < 20 is never changed. */
static uint64_t usleep_yield_us(void)
{
    static long v = -1;
    if (v < 0) {
        const char* e = getenv("DES_USLEEP_YIELD_US");
        v = e ? atol(e) : 0;
        if (v < 0) v = 0;
        if (v > 0 && v < 20) v = 20;
    }
    return (uint64_t)v;
}

/* Round 54 (TASK 4): DES_USLEEP_POLL_CAP_US, the spin length for a sub-millisecond wait of 15..60 us (the range of
 * HighGraphics' usleep(30) poll). Default 6 under PS3RECOMP_UWP, 0 (off) elsewhere. 0 disables it. A cap below the
 * wait's own length is what makes it apply: waits of usec < 15 or usec > 60, and any wait not longer than the cap,
 * keep the Round 43 path exactly. Note the deadline itself: a wait in the range returns after the cap, not after
 * its full length, so this is a deliberate shortening of 15..60 us waits (see the report for Round 54). */
static uint64_t usleep_poll_cap_us(void)
{
    static long v = -1;
    if (v < 0) {
        const char* e = getenv("DES_USLEEP_POLL_CAP_US");
#ifdef PS3RECOMP_UWP
        v = e ? atol(e) : 6;
#else
        v = e ? atol(e) : 0;
#endif
        if (v < 0) v = 0;
    }
    return (uint64_t)v;
}
/* Round 60: DES_USLEEP_POLL_SLEEP_US, the sleep that replaces the spin once a poll streak is long. HighGraphics
 * polls sys_timer_usleep(30) 275,801 times in 10 s (4.9-6.7 ms a frame) and burned ~30-35% of a Zen 2 core while the
 * dispatcher, Havok and ChrInsManThread ran on the same 3 cores. Default 100 us under PS3RECOMP_UWP, 0 (spin only)
 * elsewhere, clamped to 1000 us. 0 keeps the spin. */
static uint64_t usleep_poll_sleep_us(void)
{
    static long v = -1;
    if (v < 0) {
        const char* e = getenv("DES_USLEEP_POLL_SLEEP_US");
#ifdef PS3RECOMP_UWP
        v = e ? atol(e) : 100;
#else
        v = e ? atol(e) : 0;
#endif
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
    }
    return (uint64_t)v;
}
/* Round 60: one high-resolution waitable timer per thread for the poll sleep. The shared timer from usleep_timer()
 * cannot be used here: every poll would re-arm it, and a later SetWaitableTimer moves the due time of the sleeper that
 * armed it first, so under several polling threads a sleep could be pushed back indefinitely. The handle is created
 * lazily and not closed at thread exit (a few handles per process, one per thread that polls). NULL = no high-res
 * timer on this system: the caller yields instead. */
static HANDLE usleep_poll_timer(void)
{
    static _Thread_local HANDLE tls_timer;
    static _Thread_local int tls_tried;
    if (!tls_tried) {
        tls_tried = 1;
        tls_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    return tls_timer;
}
static HANDLE usleep_timer(int* high_res)
{
    if (!s_usleep_made) {
        s_usleep_made = 1;
        /* PS3_USLEEP_SPIN_US >= 1000: the old timing everywhere, a plain timer for >= 1 ms too. */
        s_usleep_timer = usleep_spin_max() < 1000
            ? CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS) : NULL;
        s_usleep_hr = s_usleep_timer != NULL;
        if (!s_usleep_timer) s_usleep_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    *high_res = s_usleep_hr;
    return s_usleep_timer;
}
/* Under Wine/Proton a waitable timer is a wineserver object and the wineserver checks its
 * timers about once a millisecond, so every timed sleep woke up to 1 ms late (Steam Deck,
 * Proton 10: 790 sleeps a second, 559 us late on average, 12% of them by 1 ms or more).
 * Wine's NtDelayExecution, when not alertable, sleeps in the Unix side (select) to the
 * microsecond without the wineserver, so use it there. Real Windows keeps the timer.
 * PS3_USLEEP_WINE=0: the timer under Wine too. */
typedef LONG (NTAPI* usleep_nt_delay_fn)(BOOLEAN alertable, const LARGE_INTEGER* timeout);
static usleep_nt_delay_fn usleep_wine_delay(void)
{
    static volatile LONG s_init;
    static usleep_nt_delay_fn s_fn;
    if (!s_init) {   /* benign race: every thread resolves the same pointer */
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        const char* e = getenv("PS3_USLEEP_WINE");
        if (nt && GetProcAddress(nt, "wine_get_version") && !(e && e[0] == '0'))
            s_fn = (usleep_nt_delay_fn)(void*)GetProcAddress(nt, "NtDelayExecution");
        InterlockedExchange(&s_init, 1);
    }
    return s_fn;
}
/* Sleep precision for the perf log (Demon's Souls NOTES fix 79): sleeps taken (timer or Sleep path),
 * microseconds asked for, microseconds past the deadline, and how many woke 1 ms or more late. Read and
 * cleared once a second by the perf log's thread-CPU line (rsx_live_draw.c). */
static volatile LONG64 s_slp_n, s_slp_req, s_slp_over, s_slp_late;
void sys_timer_usleep_stats(unsigned long long* n, unsigned long long* req, unsigned long long* over,
                            unsigned long long* late)
{
    *n = (unsigned long long)InterlockedExchange64(&s_slp_n, 0);
    *req = (unsigned long long)InterlockedExchange64(&s_slp_req, 0);
    *over = (unsigned long long)InterlockedExchange64(&s_slp_over, 0);
    *late = (unsigned long long)InterlockedExchange64(&s_slp_late, 0);
}
/* A guest thread ending (sys_ppu_thread.c): close its timer. */
void sys_timer_usleep_thread_exit(void)
{
    if (s_usleep_timer) { CloseHandle(s_usleep_timer); s_usleep_timer = NULL; }
    s_usleep_made = 0;
}
#endif

static int64_t sys_timer_usleep_body(ppu_context* ctx);
int64_t sys_timer_usleep(ppu_context* ctx)
{
    PpuWaitTok _k = ppu_wait_begin();
    int64_t _r = sys_timer_usleep_body(ctx);
    ppu_wait_end(_k, PPUW_USLEEP);
    return _r;
}
static int64_t sys_timer_usleep_body(ppu_context* ctx)
{
    uint64_t usec = LV2_ARG_U64(ctx, 0);
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */
    { extern unsigned long long ps3_qpc_us(void);
      static int n=0; if (PS3_LOG_FIRST(n, 60))
        fprintf(stderr, "[WAIT] t=%lluus timer_usleep(%llu us) lr=0x%08llX cia=0x%08llX\n", ps3_qpc_us(),
        (unsigned long long)usec, (unsigned long long)ctx->lr, (unsigned long long)ctx->cia); }
    /* PS3_POLLTOP=<seconds>: name the usleep poll sites.
     *
     * A title that is "hung" is usually not blocked on anything -- every thread
     * is spinning on sys_timer_usleep waiting for a flag, and [BLOCKSUM] only
     * says "syscall 141, 12s". This histograms the callers over a window and
     * prints the top ones, so the answer is a guest address rather than a
     * count. Keyed on ctx->lr: a host-stack backtrace through lifted code has
     * no unwind tables and invents chains (see the Guitar Hero III writeup),
     * and lr is the only guest chain that survives.
     *
     * Deliberately unlocked: the counts are a diagnostic, and a lost increment
     * under a race cannot change which site is at the top of a 30k-per-second
     * poll. */
    { static long s_pt = -1;
      /* Round 33: default 10 s while PERF is on (PERF unset or nonzero), so the Xbox log names the poll sites
       * without a setting. PS3_POLLTOP=0 still disables it, and PERF=0 turns the default off. */
      if (s_pt < 0) { const char* e = getenv("PS3_POLLTOP");
                      const char* pf = getenv("PERF");
                      s_pt = e ? (long)strtoul(e, 0, 10) : ((pf && atoi(pf) == 0) ? 0 : 10);
                      if (s_pt < 0) s_pt = 0; }
      if (s_pt > 0) {
        enum { PT_MAX = 128 };
        static uint32_t pt_lr[PT_MAX]; static uint32_t pt_n[PT_MAX];
        static uint64_t pt_us[PT_MAX]; static int pt_used = 0;
        static uint32_t pt_tid[PT_MAX];
        static unsigned long long pt_win = 0;
        uint32_t lr = (uint32_t)ctx->lr;
        int i = 0;
        for (; i < pt_used; i++) if (pt_lr[i] == lr) break;
        if (i == pt_used && pt_used < PT_MAX) {
            pt_lr[pt_used] = lr;
            /* The thread matters as much as the site: "who is waiting" is the
             * half that says whether a poll is the engine idling or the main
             * thread stuck. */
            pt_tid[pt_used] = (uint32_t)ctx->thread_id;
            pt_used++;
        }
        if (i < PT_MAX) { pt_n[i]++; pt_us[i] += usec; }
        /* Round 54 (TASK 4): the window clock is read every 256th call, not on each poll (a QPC read per HighGraphics
         * poll cost more than the histogram it feeds). The window is still checked against the same clock. */
        { static uint32_t pt_ticks;
          extern unsigned long long ps3_qpc_us(void);
          if ((++pt_ticks & 255u) == 0u || !pt_win) {
          unsigned long long now = ps3_qpc_us();
          if (!pt_win) pt_win = now;
          else if (now - pt_win >= (unsigned long long)s_pt * 1000000ull) {
            fprintf(stderr, "--- usleep poll sites (last %lds) ---\n", s_pt);
            for (int k = 0; k < 8; k++) {
              int best = -1;
              for (int j = 0; j < pt_used; j++)
                if (pt_n[j] && (best < 0 || pt_n[j] > pt_n[best])) best = j;
              if (best < 0) break;
              fprintf(stderr, "  %8u calls  %6llums slept  tid=%-3u lr=0x%08X\n",
                      pt_n[best], (unsigned long long)(pt_us[best] / 1000),
                      pt_tid[best], pt_lr[best]);
              pt_n[best] = 0;
            }
            fflush(stderr);
            for (int j = 0; j < pt_used; j++) { pt_n[j] = 0; pt_us[j] = 0; }
            pt_win = now;
          } } } } }

    /* PS3_WAIT_OBJ=<lr-hex>: when a usleep spin is reached from this return
     * address, dump the registers and the object they point at. A poll loop
     * tells you WHERE it is spinning; this tells you WHAT it is spinning on,
     * which is the part you actually need to find who never releases it. */
    { static long s_wo = -1;
      if (s_wo < 0) { const char* e = getenv("PS3_WAIT_OBJ");
                      s_wo = e ? (long)strtoul(e, 0, 16) : 0; }
      if (s_wo && (uint32_t)ctx->lr == (uint32_t)s_wo) {
        static int _n = 0;
        if (PS3_LOG_FIRST(_n, 8)) {
          /* Dump the words at EVERY plausible object register, not just r29.
           * Which register holds the object is per-title -- r29 was right for
           * the title this was written for and is a spin COUNTER in Guitar
           * Hero III, where the object is in r30/r31. Printing one guess makes
           * the tool silently report the wrong memory as "the thing it waits
           * on", which is worse than printing nothing. */
          fprintf(stderr, "[wait-obj] lr=0x%08X sleep=%lluus", (uint32_t)ctx->lr,
                  (unsigned long long)usec);
          static const int regs[] = { 28, 29, 30, 31, 3 };
          for (unsigned ri = 0; ri < sizeof regs / sizeof regs[0]; ri++) {
            const int r = regs[ri];
            const uint32_t o = (uint32_t)ctx->gpr[r];
            fprintf(stderr, "  r%d=0x%08X", r, o);
            /* Only deref something that looks like a guest pointer: a small
             * integer is a count, and dumping "memory at 4" is noise. */
            if (vm_base && o >= 0x10000u) {
              fprintf(stderr, "[");
              for (int w = 0; w < 4; w++) {
                const uint8_t* q = vm_base + o + (unsigned)w * 4u;
                uint32_t v = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                             ((uint32_t)q[2] << 8)  | (uint32_t)q[3];
                fprintf(stderr, "%s%08X", w ? " " : "", v);
              }
              fprintf(stderr, "]");
            }
          }
          fprintf(stderr, "\n"); fflush(stderr);
        } } }

    /* POLLSITE: resolve the host chain of the 1ms poller (LBP bringup) to
     * guest functions -- names the stage that is starving. */
    { static int _ps = -1; if (_ps < 0) _ps = getenv("POLLSITE") ? 12 : 0;
      if (_ps > 0 && usec == 1000) { _ps--;
        extern void ppu_log_host_chain(const char*);
        ppu_log_host_chain("usleep1ms"); } }

#ifdef _WIN32
    int high_res = 0;
    HANDLE timer = usec ? usleep_timer(&high_res) : NULL;
    /* A plain (not high-resolution) timer is only good from 1 ms: shorter waits keep spinning. */
    const usleep_nt_delay_fn wine_delay = usec ? usleep_wine_delay() : NULL;
    if (usec >= 1000 || ((high_res || wine_delay) && usec >= usleep_spin_max() && usleep_spin_max() < 1000)) {
        extern unsigned long long ps3_qpc_us(void);
        const unsigned long long slp0 = ps3_qpc_us();
        if (wine_delay) {
            LARGE_INTEGER due;
            due.QuadPart = -((LONGLONG)usec * 10); /* 100ns units, negative = relative */
            wine_delay(FALSE, &due);
        } else if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -((LONGLONG)usec * 10); /* 100ns units, negative = relative */
            SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, INFINITE);
        } else {
            Sleep((DWORD)(usec / 1000));
        }
        const unsigned long long slp1 = ps3_qpc_us(), took = slp1 > slp0 ? slp1 - slp0 : 0;
        InterlockedIncrement64(&s_slp_n);
        InterlockedAdd64(&s_slp_req, (LONG64)usec);
        if (took > usec) {
            InterlockedAdd64(&s_slp_over, (LONG64)(took - usec));
            if (took - usec >= 1000) InterlockedIncrement64(&s_slp_late);
        }
    } else if (usec > 0) {
        /* Sub-millisecond sleep. Sleep()/waitable timers round up to the
         * ~0.5-1 ms scheduler quantum, far too coarse for a guest that relies
         * on accurate microsecond pacing -- a short usleep() spin waiting on
         * another thread to make progress otherwise collapses to a single yield
         * and busy-spins at full speed (so the wait is effectively a no-op).
         * Busy-wait to a precise QPC deadline, yielding inside the spin
         * (SwitchToThread) so a sibling host thread the guest may be waiting on
         * still gets the core. Mirrors RPCS3's "Usleep Only" TSC busy-tail. */
        ensure_qpc_init();
        /* Round 43: Havok's usleep(1) spin on 3 physical cores. A SwitchToThread() per iteration evicted the thread
         * from its quantum (9,277 calls per 10 s). Now: YieldProcessor() only for the first 15 us of a wait. A
         * thread-local streak of short back-to-back waits lets one SwitchToThread() through every 16th wait, and a
         * wait that runs past 15 us calls SwitchToThread() every 32 iterations. */
        static _Thread_local int64_t tls_last_end;
        static _Thread_local uint32_t tls_streak;
        static _Thread_local uint32_t tls_poll_streak;   /* Round 54 (TASK 4): consecutive short polls */
        LARGE_INTEGER qpc_start, qpc_now;
        QueryPerformanceCounter(&qpc_start);
        const int64_t qpc_freq = s_qpc_freq.QuadPart;
        const uint64_t poll_cap = usleep_poll_cap_us();
        /* Round 54 (TASK 4): a 15..60 us wait longer than the cap spins for the cap only, with YieldProcessor() and
         * no SwitchToThread() on the way (a quick handshake is not preempted); every 4th back-to-back poll yields
         * once at its end. Everything else takes the path below. */
        const int poll_mode = poll_cap > 0 && usec >= 15 && usec <= 60 && poll_cap < usec;
        if (poll_mode) {
            if (qpc_start.QuadPart - tls_last_end <= qpc_freq / 20000) tls_poll_streak++;   /* <= 50 us apart */
            else tls_poll_streak = 0;
            /* Round 60: a long streak sleeps instead of spinning. The streak survives the sleep (tls_last_end is set after
             * it), so the guest's next usleep(30), 1-2 us later, is still a poll. Shorter streaks keep the spin below. */
            const uint64_t psleep = usleep_poll_sleep_us();
            if (psleep > 0 && tls_poll_streak >= 8) {
                HANDLE pt = usleep_poll_timer();
                if (pt) {
                    LARGE_INTEGER due;
                    due.QuadPart = -((LONGLONG)psleep * 10);   /* 100 ns units, relative */
                    SetWaitableTimer(pt, &due, 0, NULL, NULL, FALSE);
                    WaitForSingleObject(pt, INFINITE);
                } else {
                    SwitchToThread();
                }
                QueryPerformanceCounter(&qpc_now);
                tls_last_end = qpc_now.QuadPart;
                return CELL_OK;
            }
            const int64_t qpc_poll_deadline = qpc_start.QuadPart +
                (int64_t)((poll_cap * (uint64_t)qpc_freq) / 1000000ULL);
            for (;;) {
                QueryPerformanceCounter(&qpc_now);
                if (qpc_now.QuadPart >= qpc_poll_deadline) break;
                YieldProcessor();
            }
            if ((tls_poll_streak & 3u) == 3u) SwitchToThread();
            tls_last_end = qpc_now.QuadPart;
            return CELL_OK;
        }
        if (qpc_start.QuadPart - tls_last_end < qpc_freq / 20000) tls_streak++;
        else tls_streak = 0;
        const int64_t qpc_deadline = qpc_start.QuadPart +
            (int64_t)((usec * (uint64_t)qpc_freq) / 1000000ULL);
        /* Round 52 (Task 3): DES_USLEEP_YIELD_US. A wait of at least that many us, inside the spin range, gives the
         * core up at once and then every 4th iteration after 5 us, instead of the 15 us pure spin and every 32nd
         * iteration. The QPC deadline is the same in both forms. */
        const uint64_t yield_us = usleep_yield_us();
        const int yield_mode = yield_us && usec >= yield_us && usec < usleep_spin_max();
        if (yield_mode) SwitchToThread();
        else if (tls_streak > 0 && (tls_streak % 16u) == 0u) SwitchToThread();
        const int64_t qpc_pure_spin = yield_mode ? qpc_freq / 200000 : qpc_freq / 66667;   /* 5 us or 15 us */
        uint32_t late_iters = 0;
        for (;;) {
            QueryPerformanceCounter(&qpc_now);
            if (qpc_now.QuadPart >= qpc_deadline) break;
            YieldProcessor();
            if (qpc_now.QuadPart - qpc_start.QuadPart >= qpc_pure_spin) {
                if (yield_mode) {
                    if ((++late_iters & 3u) == 0u) SwitchToThread();
                } else if ((++late_iters & 31u) == 0u) {
                    SwitchToThread();
                }
            }
        }
        tls_last_end = qpc_now.QuadPart;
    }
#else
    if (usec > 0) {
        struct timespec ts;
        ts.tv_sec  = (time_t)(usec / 1000000);
        ts.tv_nsec = (long)((usec % 1000000) * 1000);
        nanosleep(&ts, NULL);
    }
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_sleep
 *
 * r3 = seconds
 * -----------------------------------------------------------------------*/
int64_t sys_timer_sleep(ppu_context* ctx)
{
    uint32_t sec = LV2_ARG_U32(ctx, 0);
    ppu_thread_note_block(ctx->thread_id);   /* PS3_PRIO_START */

#ifdef _WIN32
    Sleep(sec * 1000);
#else
    sleep(sec);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_current_time
 *
 * r3 = pointer to receive seconds (u64*)
 * r4 = pointer to receive nanoseconds (u64*)
 * -----------------------------------------------------------------------*/
/* LV2 144: r3/r4 point to signed BE32 minute offsets. The first is the
 * standard UTC offset; the second is the current seasonal adjustment.
 * Derive the adjustment instead of assuming every DST shift is 60 minutes. */
int64_t sys_time_get_timezone(ppu_context* ctx)
{
    uint32_t zone_addr = LV2_ARG_PTR(ctx, 0);
    uint32_t dst_addr = LV2_ARG_PTR(ctx, 1);
    if (!zone_addr || !dst_addr || zone_addr > UINT32_MAX - 3 || dst_addr > UINT32_MAX - 3)
        return (int32_t)CELL_EFAULT;

    int32_t standard_minutes, daylight_minutes;
#ifdef _WIN32
    /* Ask the system, not the C runtime: _get_timezone and _get_dstbias do not exist in the msvcrt.dll that a
     * MinGW-w64 toolchain with the msvcrt runtime links against. Bias is minutes west of UTC. */
    TIME_ZONE_INFORMATION tz;
    DWORD zone_id = GetTimeZoneInformation(&tz);
    if (zone_id == TIME_ZONE_ID_INVALID)
        return (int32_t)CELL_EAGAIN;
    standard_minutes = -(int32_t)(tz.Bias + tz.StandardBias);
    daylight_minutes = zone_id == TIME_ZONE_ID_DAYLIGHT ? -(int32_t)(tz.DaylightBias - tz.StandardBias) : 0;
#else
    time_t now = time(NULL);
    struct tm local;
    if (!localtime_r(&now, &local)) return (int32_t)CELL_EAGAIN;
    daylight_minutes = 0;
    if (local.tm_isdst > 0) {
        struct tm standard = local;
        standard.tm_isdst = 0;
        time_t standard_epoch = mktime(&standard);
        if (standard_epoch == (time_t)-1) return (int32_t)CELL_EAGAIN;
        daylight_minutes = (int32_t)(difftime(standard_epoch, now) / 60);
    }
    standard_minutes = (int32_t)(local.tm_gmtoff / 60) - daylight_minutes;
#endif
    write_be32(zone_addr, (uint32_t)standard_minutes);
    write_be32(dst_addr, (uint32_t)daylight_minutes);
    return CELL_OK;
}

int64_t sys_time_get_current_time(ppu_context* ctx)
{
    uint32_t sec_addr  = LV2_ARG_PTR(ctx, 0);
    uint32_t nsec_addr = LV2_ARG_PTR(ctx, 1);

    uint64_t sec, nsec;

#ifdef _WIN32
    ensure_qpc_init();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (ps3_clock_scale() != 100)
        now.QuadPart = now.QuadPart / 100 * ps3_clock_scale() + now.QuadPart % 100 * ps3_clock_scale() / 100;
    /* Convert QPC to seconds + nanoseconds */
    sec  = (uint64_t)(now.QuadPart / s_qpc_freq.QuadPart);
    uint64_t remainder = (uint64_t)(now.QuadPart % s_qpc_freq.QuadPart);
    nsec = (remainder * 1000000000ULL) / (uint64_t)s_qpc_freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    sec  = (uint64_t)ts.tv_sec;
    nsec = (uint64_t)ts.tv_nsec;
#endif

    if (sec_addr != 0) {
        write_be64(sec_addr, sec);
    }
    if (nsec_addr != 0) {
        write_be64(nsec_addr, nsec);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_time_get_timebase_frequency
 *
 * Returns the PS3 timebase frequency in r3.
 * -----------------------------------------------------------------------*/
int64_t sys_time_get_timebase_frequency(ppu_context* ctx)
{
    (void)ctx;
    return (int64_t)PS3_TIMEBASE_FREQ;
}

/* ---------------------------------------------------------------------------
 * Periodic timer thread
 * -----------------------------------------------------------------------*/

/* Forward declaration */
static void timer_send_event(sys_timer_info* t);

/* Microseconds on a monotonic host clock: the timer's expiration times. */
static uint64_t timer_now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return (uint64_t)(n.QuadPart / f.QuadPart) * 1000000ull +
           (uint64_t)(n.QuadPart % f.QuadPart) * 1000000ull / (uint64_t)f.QuadPart;
#else
    return host_monotonic_ns() / 1000ull;
#endif
}

#ifdef _WIN32
static DWORD WINAPI timer_thread_proc(LPVOID param)
{
    sys_timer_info* t = (sys_timer_info*)param;
    ps3_thread_name("lv2 timer");

    while (t->running) {
        DWORD ms = (DWORD)(t->period_usec / 1000);
        if (ms == 0) ms = 1;

        DWORD result = WaitForSingleObject(t->stop_event, ms);
        if (result == WAIT_OBJECT_0) {
            break; /* stop signaled */
        }

        if (t->running) {
            timer_send_event(t);
        }
    }

    return 0;
}
#else
static void* timer_thread_proc(void* param)
{
    sys_timer_info* t = (sys_timer_info*)param;

    pthread_mutex_lock(&t->mtx);
    while (!t->stop_flag) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(t->period_usec / 1000000);
        ts.tv_nsec += (long)((t->period_usec % 1000000) * 1000);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&t->cv, &t->mtx, &ts);
        if (t->stop_flag) break;

        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&t->mtx);
            timer_send_event(t);
            pthread_mutex_lock(&t->mtx);
        }
    }
    pthread_mutex_unlock(&t->mtx);

    return NULL;
}
#endif

static void timer_send_event(sys_timer_info* t)
{
    if (t->event_queue_id <= 0 || t->event_queue_id > SYS_EVENT_QUEUE_MAX)
        return;

    sys_event_queue_info* q = &g_sys_event_queues[t->event_queue_id - 1];
    if (!q->active)
        return;

    sys_event_t evt;
    evt.source = t->source;
    /* lv2 (and RPCS3) deliver the connect's data1/data2 and, in data3, the
     * EXPIRATION TIME -- which advances every period. It was 0 here, so a
     * consumer that paces itself by the delta between ticks saw no time pass:
     * Twisted Metal's BoomRangBuss audio driver wakes on this timer, derives
     * how many blocks to service from data3, and serviced none, ever -- so
     * brb_StartSession timed out and every later BRB request hung. */
    evt.data1  = t->data1;
    evt.data2  = t->data2;
    evt.data3  = t->next_expire;
    t->next_expire += t->period_usec;

    /* Push event (ignore if queue full) */
#ifdef _WIN32
    EnterCriticalSection(&q->lock);
#else
    pthread_mutex_lock(&q->lock);
#endif

    if (q->count < q->capacity) {
        q->buffer[q->tail] = evt;
        q->tail = (q->tail + 1) % q->capacity;
        q->count++;
#ifdef _WIN32
        WakeConditionVariable(&q->not_empty);
#else
        pthread_cond_signal(&q->not_empty);
#endif
    }

#ifdef _WIN32
    LeaveCriticalSection(&q->lock);
#else
    pthread_mutex_unlock(&q->lock);
#endif
}

/* ---------------------------------------------------------------------------
 * sys_timer_create
 *
 * r3 = pointer to receive timer ID (u32*)
 * -----------------------------------------------------------------------*/
int64_t sys_timer_create(ppu_context* ctx)
{
    uint32_t id_out_addr = LV2_ARG_PTR(ctx, 0);

    int slot = -1;
    for (int i = 0; i < SYS_TIMER_MAX; i++) {
        if (!g_sys_timers[i].active) { slot = i; break; }
    }
    if (slot < 0)
        return (int64_t)(int32_t)CELL_EAGAIN;

    sys_timer_info* t = &g_sys_timers[slot];
    memset(t, 0, sizeof(*t));
    t->active  = 1;
    t->running = 0;
    t->event_queue_id = 0;

#ifdef _WIN32
    t->stop_event    = NULL;
    t->thread_handle = NULL;
    t->timer_handle  = NULL;
#else
    pthread_mutex_init(&t->mtx, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->stop_flag = 0;
#endif

    uint32_t timer_id = (uint32_t)(slot + 1);
    if (id_out_addr != 0) {
        write_be32(id_out_addr, timer_id);
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_destroy
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_destroy(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    /* Stop if running */
    if (t->running) {
        t->running = 0;
#ifdef _WIN32
        if (t->stop_event) SetEvent(t->stop_event);
        if (t->thread_handle) {
            WaitForSingleObject(t->thread_handle, 3000);
            CloseHandle(t->thread_handle);
        }
        if (t->stop_event) CloseHandle(t->stop_event);
#else
        pthread_mutex_lock(&t->mtx);
        t->stop_flag = 1;
        pthread_cond_signal(&t->cv);
        pthread_mutex_unlock(&t->mtx);
        pthread_join(t->thread, NULL);
        pthread_mutex_destroy(&t->mtx);
        pthread_cond_destroy(&t->cv);
#endif
    }

    t->active = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_connect_event_queue
 *
 * r3 = timer_id
 * r4 = queue_id
 * r5 = source
 * r6 = data1
 * -----------------------------------------------------------------------*/
int64_t sys_timer_connect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);
    uint32_t queue_id = LV2_ARG_U32(ctx, 1);
    uint64_t source   = LV2_ARG_U64(ctx, 2);
    uint64_t data1    = LV2_ARG_U64(ctx, 3);
    uint64_t data2    = LV2_ARG_U64(ctx, 4);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (queue_id == 0 || queue_id > SYS_EVENT_QUEUE_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = (int32_t)queue_id;
    t->source         = source;
    t->data1          = data1;
    t->data2          = data2;

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_disconnect_event_queue
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_disconnect_event_queue(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    t->event_queue_id = 0;
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_start
 *
 * r3 = timer_id
 * r4 = base_time (absolute start time, 0 = now)
 * r5 = period_usec
 * -----------------------------------------------------------------------*/
int64_t sys_timer_start(ppu_context* ctx)
{
    uint32_t timer_id    = LV2_ARG_U32(ctx, 0);
    /* uint64_t base_time = LV2_ARG_U64(ctx, 1); -- ignored for now */
    uint64_t period      = LV2_ARG_U64(ctx, 2);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (t->running)
        return (int64_t)(int32_t)CELL_EBUSY;

    if (period == 0)
        return (int64_t)(int32_t)CELL_EINVAL;

    t->period_usec = period;
    t->running     = 1;
    t->next_expire = timer_now_us() + period;

#ifdef _WIN32
    t->stop_event    = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->thread_handle = CreateThread(NULL, 0, timer_thread_proc, t, 0, NULL);
#else
    t->stop_flag = 0;
    pthread_create(&t->thread, NULL, timer_thread_proc, t);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_timer_stop
 *
 * r3 = timer_id
 * -----------------------------------------------------------------------*/
int64_t sys_timer_stop(ppu_context* ctx)
{
    uint32_t timer_id = LV2_ARG_U32(ctx, 0);

    if (timer_id == 0 || timer_id > SYS_TIMER_MAX)
        return (int64_t)(int32_t)CELL_ESRCH;

    sys_timer_info* t = &g_sys_timers[timer_id - 1];
    if (!t->active)
        return (int64_t)(int32_t)CELL_ESRCH;

    if (!t->running)
        return CELL_OK;

    t->running = 0;

#ifdef _WIN32
    if (t->stop_event) SetEvent(t->stop_event);
    if (t->thread_handle) {
        WaitForSingleObject(t->thread_handle, 3000);
        CloseHandle(t->thread_handle);
        t->thread_handle = NULL;
    }
    if (t->stop_event) {
        CloseHandle(t->stop_event);
        t->stop_event = NULL;
    }
#else
    pthread_mutex_lock(&t->mtx);
    t->stop_flag = 1;
    pthread_cond_signal(&t->cv);
    pthread_mutex_unlock(&t->mtx);
    pthread_join(t->thread, NULL);
#endif

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 *
 * NOTE: There are syscall number collisions in the existing table:
 *   SYS_TIMER_USLEEP (141) == SYS_EVENT_FLAG_WAIT (141)
 *   SYS_TIMER_SLEEP  (142) == SYS_EVENT_FLAG_TRYWAIT (142)
 *   SYS_TIME_GET_CURRENT_TIME (145) == SYS_EVENT_FLAG_CANCEL (145)
 * The event flag handlers are registered separately and will win.
 * Timer sleep/time functions should be called via wrapper functions
 * or fixed syscall numbers should be assigned.
 * For now, we register the timer-specific syscalls that don't collide.
 * -----------------------------------------------------------------------*/
void sys_timer_init(lv2_syscall_table* tbl)
{
    memset(g_sys_timers, 0, sizeof(g_sys_timers));

#ifdef _WIN32
    ensure_qpc_init();
#endif

    lv2_syscall_register(tbl, SYS_TIMER_CREATE,                   sys_timer_create);
    lv2_syscall_register(tbl, SYS_TIMER_DESTROY,                  sys_timer_destroy);
    lv2_syscall_register(tbl, SYS_TIMER_START,                    sys_timer_start);
    lv2_syscall_register(tbl, SYS_TIMER_STOP,                     sys_timer_stop);
    lv2_syscall_register(tbl, SYS_TIMER_CONNECT_EVENT_QUEUE,      sys_timer_connect_event_queue);
    lv2_syscall_register(tbl, SYS_TIMER_DISCONNECT_EVENT_QUEUE,   sys_timer_disconnect_event_queue);

    /* These have conflicting numbers with event flag syscalls.
     * Register them here -- last registration wins. If events are
     * registered after timers, the event handlers will override.
     * The runtime should dispatch timer_usleep/sleep/get_current_time
     * via direct function calls instead. */
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEBASE_FREQUENCY, sys_time_get_timebase_frequency);
    lv2_syscall_register(tbl, SYS_TIME_GET_TIMEZONE, sys_time_get_timezone);

    /* Register these but be aware of collisions */
    lv2_syscall_register(tbl, SYS_TIMER_USLEEP,            sys_timer_usleep);
    lv2_syscall_register(tbl, SYS_TIMER_SLEEP,             sys_timer_sleep);
    lv2_syscall_register(tbl, SYS_TIME_GET_CURRENT_TIME,   sys_time_get_current_time);
}
