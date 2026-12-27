/* test_spu_active_cap.c - spu_active_cap.h, the DES_SPU_MAX_ACTIVE token limiter. Host test, no game.
 *
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -I runtime/platform -I runtime/spu runtime/spu/tests/test_spu_active_cap.c \
 *      runtime/platform/win32_compat.c -lpthread -lm
 *
 * Checks: the peak number of holders never exceeds the cap across 16 threads; a blocked enter waits for a release;
 * the 16-thread signal chain at cap 2 finishes because waiters give their token up (without suspend it deadlocks,
 * which the watchdog reports); nested and repeated suspend/resume/leave are idempotent; cap 0 and clamping. */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "spu_active_cap.h"

/* The state the header declares extern: this test is its only definer besides spu_channels.c. */
spu_active_state g_spu_active;
_Thread_local int g_spu_active_depth;
_Thread_local int g_spu_active_held;
_Thread_local int g_spu_active_suspended;

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- 1. peak holders <= cap, 16 threads ------------------------------------------------------------------ */
static atomic_int s_cur, s_peak;
static void* peak_worker(void* arg)
{
    (void)arg;
    for (int i = 0; i < 200; i++) {
        spu_active_enter();
        const int c = atomic_fetch_add(&s_cur, 1) + 1;
        int p = atomic_load(&s_peak);
        while (c > p && !atomic_compare_exchange_weak(&s_peak, &p, c)) { }
        sched_yield();
        atomic_fetch_sub(&s_cur, 1);
        spu_active_leave();
    }
    return NULL;
}

static void test_peak(void)
{
    spu_active_configure(3);
    pthread_t th[16];
    for (int i = 0; i < 16; i++) pthread_create(&th[i], NULL, peak_worker, NULL);
    for (int i = 0; i < 16; i++) pthread_join(th[i], NULL);
    const int peak = atomic_load(&s_peak);
    printf("  peak holders %d at cap 3\n", peak);
    CHECK(peak >= 1 && peak <= 3);
    CHECK(atomic_load(&g_spu_active.active) == 0);
}

/* ---- 2. a full cap blocks enter until a release ----------------------------------------------------------- */
static atomic_int s_entered;
static void* blocked_enter(void* arg)
{
    (void)arg;
    spu_active_enter();
    atomic_store(&s_entered, 1);
    spu_active_leave();
    return NULL;
}

static void test_blocks_when_full(void)
{
    spu_active_configure(1);
    atomic_store(&s_entered, 0);
    /* The main thread holds the only token, so a second thread's enter must wait. */
    spu_active_enter();
    pthread_t t1;
    pthread_create(&t1, NULL, blocked_enter, NULL);
    usleep(30000);
    CHECK(atomic_load(&s_entered) == 0);          /* still blocked while the token is held */
    spu_active_leave();                            /* release: the waiter gets in */
    pthread_join(t1, NULL);
    CHECK(atomic_load(&s_entered) == 1);
    CHECK(atomic_load(&g_spu_active.active) == 0);
    spu_active_configure(2);
}

/* ---- 3. 16-thread signal chain at cap 2 ------------------------------------------------------------------- */
static pthread_mutex_t s_gm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_gcv = PTHREAD_COND_INITIALIZER;
static int s_go;
static atomic_int s_done;

static void* chain_waiter(void* arg)
{
    (void)arg;
    spu_active_enter();
#ifndef MUTANT_NO_SUSPEND
    spu_active_suspend_for_wait();      /* parked: must not hold a token while it waits */
#endif
    pthread_mutex_lock(&s_gm);
    while (!s_go) pthread_cond_wait(&s_gcv, &s_gm);
    pthread_mutex_unlock(&s_gm);
    spu_active_resume_after_wait();
    atomic_fetch_add(&s_done, 1);
    spu_active_leave();
    return NULL;
}

static void* chain_signaller(void* arg)
{
    (void)arg;
    spu_active_enter();                 /* needs a free token: only possible because the waiters gave theirs up */
    pthread_mutex_lock(&s_gm);
    s_go = 1;
    pthread_cond_broadcast(&s_gcv);
    pthread_mutex_unlock(&s_gm);
    spu_active_leave();
    return NULL;
}

static void test_signal_chain(void)
{
    spu_active_configure(2);
    s_go = 0;
    atomic_store(&s_done, 0);
    pthread_t w[15], sg;
    for (int i = 0; i < 15; i++) pthread_create(&w[i], NULL, chain_waiter, NULL);
    pthread_create(&sg, NULL, chain_signaller, NULL);
    /* Watchdog: a deadlock would leave s_done short, so give up after 15 s rather than hang the run. */
    const double end = now_s() + 15.0;
    while (atomic_load(&s_done) < 15 && now_s() < end) usleep(2000);
    const int finished = atomic_load(&s_done) == 15;
    CHECK(finished);
    if (!finished) { printf("  watchdog: only %d of 15 resumed\n", atomic_load(&s_done)); fflush(stdout); _exit(1); }
    for (int i = 0; i < 15; i++) pthread_join(w[i], NULL);
    pthread_join(sg, NULL);
    CHECK(atomic_load(&g_spu_active.active) == 0);
}

/* ---- 4. nested and repeated calls are idempotent ---------------------------------------------------------- */
static void test_idempotent(void)
{
    spu_active_configure(2);

    /* suspend/resume with nothing held: no-ops */
    spu_active_suspend_for_wait();
    spu_active_resume_after_wait();
    CHECK(atomic_load(&g_spu_active.active) == 0);
    CHECK(g_spu_active_held == 0 && g_spu_active_suspended == 0);

    /* leave with nothing entered: no-op, depth never goes negative */
    spu_active_leave();
    CHECK(g_spu_active_depth == 0);
    CHECK(atomic_load(&g_spu_active.active) == 0);

    /* nested enter counts depth, one token */
    spu_active_enter();
    spu_active_enter();
    CHECK(atomic_load(&g_spu_active.active) == 1 && g_spu_active_depth == 2);

    /* suspend twice releases exactly one token */
    spu_active_suspend_for_wait();
    spu_active_suspend_for_wait();
    CHECK(atomic_load(&g_spu_active.active) == 0 && g_spu_active_suspended == 1);

    /* leave the inner pair while suspended: no token is returned twice */
    spu_active_leave();
    CHECK(g_spu_active_depth == 1 && atomic_load(&g_spu_active.active) == 0);

    /* resume twice takes exactly one back */
    spu_active_resume_after_wait();
    spu_active_resume_after_wait();
    CHECK(atomic_load(&g_spu_active.active) == 1 && g_spu_active_held == 1 && g_spu_active_suspended == 0);

    spu_active_leave();
    CHECK(atomic_load(&g_spu_active.active) == 0 && g_spu_active_depth == 0 && g_spu_active_held == 0);

    /* leave while suspended (never resumed): the flag clears, no token is released a second time */
    spu_active_enter();
    spu_active_suspend_for_wait();
    spu_active_leave();
    CHECK(g_spu_active_suspended == 0 && atomic_load(&g_spu_active.active) == 0);
    spu_active_resume_after_wait();     /* nothing suspended now: no-op */
    CHECK(atomic_load(&g_spu_active.active) == 0 && g_spu_active_held == 0);
}

/* ---- 5. cap 0 is a no-op; the value is clamped ----------------------------------------------------------- */
static void test_disabled_and_clamp(void)
{
    spu_active_configure(0);
    spu_active_enter();
    spu_active_suspend_for_wait();
    spu_active_resume_after_wait();
    spu_active_leave();
    CHECK(atomic_load(&g_spu_active.active) == 0 && g_spu_active_depth == 0);

    spu_active_configure(99);
    CHECK(atomic_load(&g_spu_active.cap) == SPU_ACTIVE_CAP_MAX);
    spu_active_configure(-3);
    CHECK(atomic_load(&g_spu_active.cap) == 0);
    spu_active_configure(2);
}

/* Round 45: the built-in default. UWP (Series S, 3 cores / 6 SMT) is 3; everything else is 0 (off). */
static void test_env_default(void)
{
#ifdef PS3RECOMP_UWP
    CHECK(spu_active_env_default() == 3);
#else
    CHECK(spu_active_env_default() == 0);
#endif
}

int main(void)
{
    test_env_default();
    test_idempotent();
    test_disabled_and_clamp();
    test_peak();
    test_blocks_when_full();
    test_signal_chain();
    printf("test_spu_active_cap: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
