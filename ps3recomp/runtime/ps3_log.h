/* ps3_log.h -- gate for high-volume diagnostic logging.
 *
 * Chatty per-wait / per-round logs stay FULL when stderr is redirected
 * (debug runs capture to a file) or PS3_VERBOSE is set, and go quiet on a
 * live console: conhost flushes stall the emitting threads, and the ~20k
 * [WAIT] lines/minute of an LBP intro run showed up as harsh ~1 Hz hitches
 * in user-visible runs while file-redirected runs played smoothly.
 */
#ifndef PS3_LOG_H
#define PS3_LOG_H

#include <stdio.h>
#include <stdlib.h>
#ifdef __cplusplus
#include <atomic>
#else
#include <stdatomic.h>
#endif
#ifdef _WIN32
#include <io.h>
#define PS3_ISATTY_STDERR() _isatty(_fileno(stderr))
#else
#include <unistd.h>
#define PS3_ISATTY_STDERR() isatty(fileno(stderr))
#endif

#ifdef __cplusplus
static inline int ps3_log_verbose(void)
#else
static __inline int ps3_log_verbose(void)
#endif
{
    /* PS3_VERBOSE, when set, decides -- INCLUDING "0" to force quiet. Without it
     * the old default stands: a redirected stderr means someone is capturing a
     * log, so be verbose.
     *
     * That default has a sharp edge worth knowing about. The per-event lines are
     * emitted from every guest thread through one FILE lock, and Windows locks
     * are not fair, so at the ~6k lines/s a SPURS audio loop produces a thread
     * can starve on the lock for seconds. Tokyo Jungle presents four frames in
     * 40 s with the log discarded and one with it redirected to a file -- the
     * logging changes what the title does. Measure timing-sensitive behaviour
     * with PS3_VERBOSE=0. */
#ifdef __cplusplus
    static std::atomic<int> v{-1};
    int value = v.load(std::memory_order_relaxed);
#else
    static atomic_int v = -1;
    int value = atomic_load_explicit(&v, memory_order_relaxed);
#endif
    if (value < 0) {
        const char* e = getenv("PS3_VERBOSE");
        value = e ? ((e[0] && e[0] != '0') ? 1 : 0) : !PS3_ISATTY_STDERR();
#ifdef __cplusplus
        v.store(value, std::memory_order_relaxed);
#else
        atomic_store_explicit(&v, value, memory_order_relaxed);
#endif
    }
    return value;
}

/* Per-event lines (one per task run, wait, signal, chain run...): Demon's Souls NOTES fix 130.
 * A redirected stderr made every one of them print -- ~160 MB of log per 5 minutes of play, which
 * PLAY.bat writes to logs\last_run_*.txt on every run. Now each call site prints its first
 * PS3_LOG_HOT_FIRST lines and then stops; PS3_VERBOSE=2 prints every one, as before.
 * Each site passes its own counter (racy increments are fine: it is only a cap). */
#define PS3_LOG_HOT_FIRST 200
#ifdef __cplusplus
static inline int ps3_log_full(void)
#else
static __inline int ps3_log_full(void)
#endif
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("PS3_VERBOSE"); v = (e && e[0] == '2') ? 1 : 0; }
    return v;
}
/* A per-event line that was printed only when verbose. */
#ifdef __cplusplus
static inline int ps3_log_hot(int* n)
#else
static __inline int ps3_log_hot(int* n)
#endif
{
    if (!ps3_log_verbose()) return 0;
    if (ps3_log_full()) return 1;
    if (*n >= PS3_LOG_HOT_FIRST) return 0;
    ++*n;
    return 1;
}
/* A per-event line that used to print always: its first lines still do, verbose or not. */
#ifdef __cplusplus
static inline int ps3_log_capped(int* n)
#else
static __inline int ps3_log_capped(int* n)
#endif
{
    if (ps3_log_full()) return 1;
    if (*n >= PS3_LOG_HOT_FIRST) return 0;
    ++*n;
    return 1;
}

#endif /* PS3_LOG_H */
