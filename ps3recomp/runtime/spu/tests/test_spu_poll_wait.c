/*
 * test_spu_poll_wait.c - spu_getllar_poll_wait (Fix 245): Havok's SPU ticket lock. Host test, no game.
 *
 * spu_channels.c is compiled in (as test_spu_lockline_peer.c does): the wait's state is file-static.
 *
 * Build (ASan + UBSan, -Werror; from the repository root):
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -Wno-unused-parameter -Wno-misleading-indentation -Wno-unused-variable -Wno-unused-function -Wno-error=return-type \
 *      -I ps3recomp/include -I ps3recomp/runtime/spu -I ps3recomp/runtime/platform \
 *      ps3recomp/runtime/spu/tests/test_spu_poll_wait.c \
 *      ps3recomp/runtime/spu/spu_drain.c ps3recomp/runtime/spu/spu_lockstep.c \
 *      ps3recomp/runtime/spu/spu_coherency.c ps3recomp/runtime/spu/spu_workload.c \
 *      ps3recomp/runtime/spu/spurs_policy.c ps3recomp/runtime/spu/spurs_job.c \
 *      ps3recomp/runtime/spu/spu_tsp_weak.c ps3recomp/runtime/spu/spu_vm_pagemap.c \
 *      ps3recomp/runtime/spu/spurs_policy_blob_weak.c ps3recomp/runtime/spu/spu_interp.c \
 *      ps3recomp/runtime/platform/win32_compat.c -lpthread -lm -o /tmp/test_spu_poll_wait
 *   /tmp/test_spu_poll_wait                  the default-on cases
 *   SPU_POLL_WAIT=0 /tmp/test_spu_poll_wait  the kill-switch case only
 *
 * Cases: dist 0 and dist >= 64 return at once; a release wakes a parked waiter; dist 2 -> 1 (next in line) wakes it;
 * a release that is not a wake reason (dist 5 -> 4) bumps nothing; the token is given up while parked and taken back
 * after; SPU_POLL_WAIT=0 never parks and never touches the token. The wake is observed through ctx->lr_seq, which only
 * the watch callback bumps: a timeout returns without a bump, so "bumped" means a real wake.
 */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint8_t g_guest_mem[1u << 20];
uint8_t* vm_base = g_guest_mem;
uint32_t ppu_vm_size = 0;

#include "../spu_channels.c"

/* ---- stubs for what spu_channels.c reaches outside the channel layer (as in test_spu_lockline_peer.c) ---- */
void ppu_resv_break_store(uint64_t ea)                   { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
unsigned long long ps3_ms_now(void)                      { return 0; }
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;
void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0, g_ydkj_real_spurs_ea = 0, g_ydkj_real_taskset_ea = 0, g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void)                     { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d) { (void)c; (void)a; (void)b; (void)d; }
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }
int  ps3_hot_cores_reserved(void)                        { return 0; }
int  lv2_spu_receive_event(spu_context* c, int try_only) { (void)c; (void)try_only; return 0; }
#ifdef PS3RECOMP_UWP
#include <stdarg.h>
void ds_boot_log_c(const char* fmt, ...) { (void)fmt; }   /* UWP: the app provides this; the test does not log */
#endif

/* ---- harness ---- */
static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define LOCK 0x00030000u   /* the ticket lock's line: now_serving is the big-endian halfword at LOCK */
static spu_context g_ctx;  /* one SPU context (256 KB of LS): static, not on the stack */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static uint32_t lr_seq_now(void) { return (uint32_t)__atomic_load_n(&g_ctx.lr_seq, __ATOMIC_SEQ_CST); }

/* A release: write now_serving, then the coherent notify a PPU store makes on that line. Round 56: under the lock-line
 * lock, as every writer of a guest line must be (spu_coherency.h: notify and the watch list run under it). */
static void set_serving(uint16_t v)
{
    spu_lockline_lock();
    vm_base[LOCK] = (uint8_t)(v >> 8);
    vm_base[LOCK + 1] = (uint8_t)v;
    spu_coh_notify_write_ppu(LOCK);
    spu_lockline_unlock();
}

static void reset(uint16_t serving)
{
    spu_context_init(&g_ctx, 0);
    g_ctx.spu_id = 1;
    set_serving(serving);
    s_pw_ep.ctx = NULL;
}

/* A guest spin on its own thread: GETLLAR + compare (here: read now_serving), and while the ticket is not served the
 * back-edge calls the wait, then the guest goes round again. Returns once served. */
typedef struct {
    uint32_t ticket;
    int hold_token;
    atomic_int entered, done;
} waiter_arg;

static void* waiter(void* p)
{
    waiter_arg* a = (waiter_arg*)p;
    if (a->hold_token) spu_active_enter();
    atomic_store(&a->entered, 1);
    for (;;) {
        const uint32_t now = ((uint32_t)vm_base[LOCK] << 8) | (uint32_t)vm_base[LOCK + 1];
        if ((uint16_t)(a->ticket - now) == 0) break;     /* served: the guest's compare succeeds */
        spu_getllar_poll_wait(&g_ctx, 6, a->ticket, LOCK);
    }
    atomic_store(&a->done, 1);
    if (a->hold_token) spu_active_leave();
    return NULL;
}

static int wait_flag(atomic_int* f, double secs)
{
    const double end = now_s() + secs;
    while (!atomic_load(f) && now_s() < end) usleep(500);
    return atomic_load(f);
}

static void start_waiter(pthread_t* t, waiter_arg* a, uint32_t ticket, int hold)
{
    a->ticket = ticket;
    a->hold_token = hold;
    atomic_store(&a->entered, 0);
    atomic_store(&a->done, 0);
    pthread_create(t, NULL, waiter, a);
}

/* ---- 1. dist 0 and dist >= 64 return at once, never park ---- */
static void test_immediate(void)
{
    reset(100);
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    spu_getllar_poll_wait(&g_ctx, 6, 100, LOCK);          /* dist 0: served */
    spu_getllar_poll_wait(&g_ctx, 6, 100 + 64, LOCK);     /* dist 64: not a waiting ticket */
    spu_getllar_poll_wait(&g_ctx, 6, 100 + 200, LOCK);    /* dist 200 */
    CHECK(now_s() - t0 < 0.005);
    CHECK(lr_seq_now() == seq0);                           /* nothing slept or was woken */
    CHECK(s_pw_ep.ctx == NULL);                            /* no episode for a served or non-waiting ticket */
}

/* ---- 2. a release wakes a parked waiter (dist 3 -> served) ---- */
static void test_wake_on_release(void)
{
    reset(10);
    pthread_t t;
    waiter_arg a;
    start_waiter(&t, &a, 13, 0);                          /* dist 3 */
    usleep(60000);                                        /* spun 20 us, now parked in a 16 ms sleep loop */
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    set_serving(13);
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
    CHECK(lr_seq_now() != seq0);                          /* the callback bumped lr_seq: a real wake */
    CHECK(now_s() - t0 < 0.5);
}

/* ---- 3. dist 2 -> 1 (next in line) wakes a waiter that is parked at dist 2 ---- */
static void test_wake_on_becoming_next(void)
{
    reset(20);
    pthread_t t;
    waiter_arg a;
    start_waiter(&t, &a, 22, 0);                          /* dist 2 */
    usleep(60000);
    const uint32_t seq0 = lr_seq_now();
    set_serving(21);                                      /* dist 1: next in line; a wake reason from was 2 */
    CHECK(lr_seq_now() != seq0);                          /* bumped: the parked waiter wakes and spins as next */
    usleep(20000);
    set_serving(22);                                      /* served */
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
}

/* ---- 4. a change that is not a wake reason (dist 5 -> 4) bumps nothing ---- */
static void test_no_wake_on_far_move(void)
{
    reset(30);
    pthread_t t;
    waiter_arg a;
    start_waiter(&t, &a, 35, 0);                          /* dist 5 */
    usleep(60000);
    const uint32_t seq0 = lr_seq_now();
    set_serving(31);                                      /* dist 4: moved closer, but not next and not served */
    CHECK(lr_seq_now() == seq0);                          /* no callback bump */
    set_serving(35);                                      /* end it: served */
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
}

/* ---- 5. the token is given up while parked and taken back after ---- */
static void test_token_while_parked(void)
{
    reset(40);
    spu_active_configure(1);
    pthread_t t;
    waiter_arg a;
    start_waiter(&t, &a, 43, 1);                          /* dist 3, takes the only token first */
    CHECK(wait_flag(&a.entered, 5.0));
    usleep(60000);                                        /* spun 20 us, now parked: it must have given the token up */
    CHECK(atomic_load(&g_spu_active.active) == 0);        /* a parked waiter holds nothing */
    if (atomic_load(&g_spu_active.active) == 0) {          /* only when given up: otherwise enter would block forever */
        spu_active_enter();                                /* this thread can take it without blocking */
        CHECK(atomic_load(&g_spu_active.active) == 1);
        spu_active_leave();
    }
    usleep(30000);
    set_serving(43);                                      /* release: the waiter wakes, takes its token, leaves */
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
    CHECK(atomic_load(&g_spu_active.active) == 0);
    spu_active_configure(2);
}

/* ---- 6. kill switch: SPU_POLL_WAIT=0 never parks and never touches the token ---- */
static void test_kill_switch(void)
{
    reset(50);
    spu_active_configure(1);
    spu_active_enter();                                    /* this thread holds the token */
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    spu_getllar_poll_wait(&g_ctx, 6, 53, LOCK);            /* dist 3 */
    CHECK(now_s() - t0 < 0.005);
    CHECK(atomic_load(&g_spu_active.active) == 1);         /* token still held: no suspend */
    CHECK(lr_seq_now() == seq0);
    spu_active_leave();
    spu_active_configure(2);
}

/* ---- 7. spin defaults: 5/15 us on PS3RECOMP_UWP, 20/100 us elsewhere; both env overrides, 0 included ---- */
static void test_spin_defaults(void)
{
#ifdef PS3RECOMP_UWP
    const uint64_t want_spin = 5000ull, want_next = 15000ull;
#else
    const uint64_t want_spin = 20000ull, want_next = 100000ull;
#endif
    unsetenv("SPU_POLL_SPIN_US");
    unsetenv("SPU_POLL_SPIN_NEXT_US");
    spu_pw_cfg();
    CHECK(s_pw_spin_ns == want_spin);
    CHECK(s_pw_spin_next_ns == want_next);
    setenv("SPU_POLL_SPIN_US", "0", 1);
    setenv("SPU_POLL_SPIN_NEXT_US", "0", 1);
    spu_pw_cfg();
    CHECK(s_pw_spin_ns == 0);                           /* 0 disables the spin */
    CHECK(s_pw_spin_next_ns == 0);
    setenv("SPU_POLL_SPIN_US", "42", 1);
    setenv("SPU_POLL_SPIN_NEXT_US", "7", 1);
    spu_pw_cfg();
    CHECK(s_pw_spin_ns == 42000ull);
    CHECK(s_pw_spin_next_ns == 7000ull);
    unsetenv("SPU_POLL_SPIN_US");
    unsetenv("SPU_POLL_SPIN_NEXT_US");
    spu_pw_cfg();                                       /* leave the defaults in place */
    printf("  spin defaults (%s): spin=%llu ns next=%llu ns\n",
#ifdef PS3RECOMP_UWP
           "UWP",
#else
           "desktop",
#endif
           (unsigned long long)s_pw_spin_ns, (unsigned long long)s_pw_spin_next_ns);
}

/* ---- 8. multi-threaded stress (Round 56): the watch list under contention ----
 * Two ticket locks share one 128-byte line (LOCK and LOCK+4, the adjacent ticket). Two writer threads each serve one
 * of them: under the lock-line lock they write now_serving and call spu_coh_notify_write, as the PPU does on a release.
 * Four waiter threads, each with its own spu_context, take tickets and call spu_getllar_poll_wait with the spin off,
 * so every waiter parks. The waiter's watch is a stack local, added and removed on its own thread: before the fix
 * the add and remove ran without the lock, which let a concurrent notify walk a stale watch (Xbox 0xC0000005).
 * A watchdog fails the test instead of hanging. 2 x STRESS_RELEASES releases in total. */
#define STRESS_RELEASES 2500u
#define STRESS_LA 0x00030000u
#define STRESS_LB 0x00030004u
static spu_context g_sctx[4];
static uint32_t s_issued[2], s_released[2];          /* guarded by spu_lockline_lock */
/* s_holds[k]: tickets whose holder has observed now_serving == its ticket. The writer releases only up to this, as a
 * real holder releases only after it runs. Without it the writer can move now_serving past a ticket whose waiter has
 * not yet seen it, and that waiter spins forever on a value that has passed. */
static uint32_t s_holds[2];
static const uint32_t s_stress_ea[2] = { STRESS_LA, STRESS_LB };
static atomic_int s_stress_done_threads;

static uint16_t serving_load(uint32_t ea)
{
    return (uint16_t)(((uint32_t)__atomic_load_n(&vm_base[ea], __ATOMIC_ACQUIRE) << 8)
                      | (uint32_t)__atomic_load_n(&vm_base[ea + 1], __ATOMIC_ACQUIRE));
}

static void* stress_writer(void* p)
{
    const int k = (int)(intptr_t)p;
    const uint32_t ea = s_stress_ea[k];
    for (;;) {
        int did = 0;
        spu_lockline_lock();
        if (s_released[k] == STRESS_RELEASES) { spu_lockline_unlock(); break; }
        if (s_released[k] < s_holds[k]) {                /* release only a ticket whose holder has been served */
            const uint16_t nxt = (uint16_t)(serving_load(ea) + 1u);
            __atomic_store_n(&vm_base[ea], (uint8_t)(nxt >> 8), __ATOMIC_RELEASE);
            __atomic_store_n(&vm_base[ea + 1], (uint8_t)nxt, __ATOMIC_RELEASE);
            s_released[k]++;
            spu_coh_notify_write(ea);
            did = 1;
        }
        spu_lockline_unlock();
        /* Nothing to release: sleep, do not spin. The host has 2 cores and the stress runs 6 threads, so a spinning
         * writer starves the waiters it is meant to release (measured: near-zero progress). */
        if (!did) usleep(20);
    }
    atomic_fetch_add(&s_stress_done_threads, 1);
    return NULL;
}

typedef struct { int k; spu_context* ctx; } stress_waiter_arg;

static void* stress_waiter(void* p)
{
    stress_waiter_arg* a = (stress_waiter_arg*)p;
    const uint32_t ea = s_stress_ea[a->k];
    for (;;) {
        spu_lockline_lock();
        if (s_issued[a->k] == STRESS_RELEASES) { spu_lockline_unlock(); break; }
        const uint32_t t = s_issued[a->k]++ & 0xFFFFu;   /* take a ticket */
        spu_lockline_unlock();
        while ((uint16_t)((uint16_t)t - serving_load(ea)) != 0)
            spu_getllar_poll_wait(a->ctx, 6, t, ea);     /* parks: the spin is 0 */
        spu_lockline_lock();
        s_holds[a->k]++;                                 /* served: the holder may now be released */
        spu_lockline_unlock();
    }
    atomic_fetch_add(&s_stress_done_threads, 1);
    return NULL;
}

static void test_stress(void)
{
    setenv("SPU_POLL_SPIN_US", "0", 1);
    setenv("SPU_POLL_SPIN_NEXT_US", "0", 1);
    spu_pw_cfg();
    CHECK(s_pw_spin_ns == 0 && s_pw_spin_next_ns == 0);
    memset(vm_base + STRESS_LA, 0, 8);
    s_issued[0] = s_issued[1] = s_released[0] = s_released[1] = 0;
    s_holds[0] = s_holds[1] = 0;
    for (int i = 0; i < 4; i++) { spu_context_init(&g_sctx[i], 0); g_sctx[i].spu_id = (uint32_t)(i + 2); }
    atomic_store(&s_stress_done_threads, 0);

    pthread_t wr[2], wt[4];
    stress_waiter_arg wa[4];
    const double t0 = now_s();
    for (int i = 0; i < 2; i++) pthread_create(&wr[i], NULL, stress_writer, (void*)(intptr_t)i);
    for (int i = 0; i < 4; i++) {
        wa[i].k = i & 1;                                  /* two waiters per lock */
        wa[i].ctx = &g_sctx[i];
        pthread_create(&wt[i], NULL, stress_waiter, &wa[i]);
    }
    /* Watchdog: a stuck run fails here rather than hanging the test. */
    while (atomic_load(&s_stress_done_threads) < 6 && now_s() - t0 < 120.0) usleep(2000);
    const int finished = atomic_load(&s_stress_done_threads) == 6;
    if (!finished) {
        printf("FAIL stress: %d of 6 threads done after 120 s (issued %u/%u released %u/%u)\n",
               atomic_load(&s_stress_done_threads), s_issued[0], s_issued[1], s_released[0], s_released[1]);
        fflush(stdout);
        _exit(1);
    }
    for (int i = 0; i < 2; i++) pthread_join(wr[i], NULL);
    for (int i = 0; i < 4; i++) pthread_join(wt[i], NULL);
    CHECK(s_released[0] == STRESS_RELEASES && s_released[1] == STRESS_RELEASES);
    CHECK(s_issued[0] == STRESS_RELEASES && s_issued[1] == STRESS_RELEASES);
    CHECK(serving_load(STRESS_LA) == STRESS_RELEASES && serving_load(STRESS_LB) == STRESS_RELEASES);
    printf("  stress: %u releases, 4 waiters, 2 writers, %.2f s\n",
           2u * STRESS_RELEASES, now_s() - t0);
    unsetenv("SPU_POLL_SPIN_US");
    unsetenv("SPU_POLL_SPIN_NEXT_US");
    spu_pw_cfg();
}

int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    const char* kill = getenv("SPU_POLL_WAIT");
    if (kill && *kill == '0') {
        test_kill_switch();
        printf("test_spu_poll_wait[SPU_POLL_WAIT=0]: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
        return fails ? 1 : 0;
    }
    test_immediate();         printf("  immediate: %d checks\n", checks); fflush(stdout);
    test_wake_on_release();   printf("  wake on release: %d checks\n", checks); fflush(stdout);
    test_wake_on_becoming_next(); printf("  wake on next: %d checks\n", checks); fflush(stdout);
    test_no_wake_on_far_move();   printf("  far move: %d checks\n", checks); fflush(stdout);
    test_token_while_parked();    printf("  token while parked: %d checks\n", checks); fflush(stdout);
    test_spin_defaults();         printf("  spin defaults: %d checks\n", checks); fflush(stdout);
    test_stress();                printf("  stress: %d checks\n", checks); fflush(stdout);
    printf("test_spu_poll_wait: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
