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
    usleep(60000);                                        /* spun 20 us, now parked in a sleep loop */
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

/* ---- 7. spin defaults: 20/100 us on every platform (Round 57: UWP included); both env overrides, 0 included ---- */
static void test_spin_defaults(void)
{
    const uint64_t want_spin = 20000ull, want_next = 100000ull;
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

/* ---- 9. Round 58: the lr_wait sites (Fix 144) and the poll telemetry ----
 * spu_rdch_lr_wait accepts sites 0..15 (site 3, image 9, only with SPU_LR_WAIT_IMG9=1); 16 (the dispatcher's read)
 * and anything outside 0..15 fall through to the plain read. An accepted site sleeps until the reservation line
 * changes, and that is what the test does, from another thread, after 5 ms. */
#define LRW_EA 0x00040000u
static void* lrw_flip_later(void* p)
{
    (void)p;
    usleep(5000);
    vm_base[LRW_EA] ^= 0x5Au;   /* the reservation line changes: the wait ends (memcmp re-poll, how 2) */
    return NULL;
}

static void lrw_arm(void)
{
    reset(0);
    memcpy(g_ctx.resv_line, vm_base + LRW_EA, 128);
    g_ctx.resv_ea = LRW_EA;
    g_ctx.resv_valid = 1;
    g_ctx.event_mask = 0x400u;
    g_ctx.event_status = 0;
    g_ctx.stop_request = 0;
}

static void lrw_clear_counts(void)
{
    for (int i = 0; i < LRW_SITES; i++)
        for (int k = 0; k < 4; k++) s_lrw_n[i][k] = 0;
    __atomic_store_n(&s_lrw_t0, spu_host_ns(), __ATOMIC_RELAXED);   /* a fresh 5 s window: no line is printed mid-test */
}

static long long lrw_count(int site)
{
    long long n = 0;
    for (int k = 0; k < 4; k++) n += s_lrw_n[site][k];
    return n;
}

static void test_lr_wait_sites(void)
{
    /* the gate itself, every site, both settings of SPU_LR_WAIT_IMG9 */
    s_lrw_img9 = 0;
    for (int site = -2; site <= 18; site++) {
        const int want = site >= 0 && site <= 15 && site != 3;
        CHECK(spu_lrw_site_ok(site) == want);
    }
    s_lrw_img9 = 1;
    CHECK(spu_lrw_site_ok(3) == 1);
    CHECK(spu_lrw_site_ok(16) == 0);
    CHECK(spu_lrw_site_ok(-1) == 0);
    s_lrw_img9 = 0;

    /* end to end: stats on, no spin, so every accepted wait goes to sleep */
    setenv("SPU_LR_WAIT_STATS", "1", 1);
    setenv("SPU_LR_WAIT_SPIN_US", "0", 1);
    unsetenv("SPU_LR_WAIT");
    unsetenv("SPU_LR_WAIT_IMG9");
    spu_lrw_cfg();
    CHECK(s_lrw_stats == 1);

    const int accepted[] = { 0, 1, 2, 4, 15 };
    for (unsigned a = 0; a < sizeof accepted / sizeof accepted[0]; a++) {
        const int site = accepted[a];
        lrw_arm();
        lrw_clear_counts();
        pthread_t t;
        pthread_create(&t, NULL, lrw_flip_later, NULL);
        (void)spu_rdch_lr_wait(&g_ctx, site);
        pthread_join(t, NULL);
        CHECK(lrw_count(site) == 1);                 /* one wait recorded at this site */
        CHECK(s_lrw_n[site][2] == 1);                /* ended by the re-poll that saw the line change */
        vm_base[LRW_EA] ^= 0x5Au;                    /* put the line back for the next site */
    }

    /* site 3: skipped by default, no wait and no record, even with the line unchanged */
    lrw_arm();
    lrw_clear_counts();
    (void)spu_rdch_lr_wait(&g_ctx, 3);
    CHECK(lrw_count(3) == 0);

    /* 16 and out-of-range sites: fall through cleanly, nothing recorded */
    const int fall[] = { 16, -1, 17 };
    for (unsigned f = 0; f < sizeof fall / sizeof fall[0]; f++) {
        lrw_arm();
        lrw_clear_counts();
        (void)spu_rdch_lr_wait(&g_ctx, fall[f]);
        CHECK(lrw_count(fall[f] >= 0 && fall[f] < LRW_SITES ? fall[f] : 0) == 0);
    }

    /* SPU_LR_WAIT_IMG9=1 turns site 3 on */
    s_lrw_img9 = 1;
    lrw_arm();
    lrw_clear_counts();
    pthread_t t;
    pthread_create(&t, NULL, lrw_flip_later, NULL);
    (void)spu_rdch_lr_wait(&g_ctx, 3);
    pthread_join(t, NULL);
    CHECK(lrw_count(3) == 1);
    vm_base[LRW_EA] ^= 0x5Au;
    s_lrw_img9 = 0;

    /* the dispatcher's site is a separate function's site; its stats slot is the last one */
    CHECK(LRW_DISPQ_SITE == 16 && LRW_SITES == 17 && LRW_IMG_SITES == 16);

    unsetenv("SPU_LR_WAIT_STATS");
    unsetenv("SPU_LR_WAIT_SPIN_US");
    s_lrw_stats = 0;
    spu_lrw_cfg();   /* leave the defaults in place for later tests */
}

/* Round 58: the poll telemetry counts the decisions with SPU_LR_WAIT_STATS=1: one call, one park, and the 16 ms
 * sleep ends with the value unchanged (timed out). The flag is off by default, so the counters stay at 0. */
static void test_poll_telemetry(void)
{
    reset(100);
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    __atomic_store_n(&s_pw_t0, spu_host_ns(), __ATOMIC_RELAXED);
    s_pw_spin_ns = 0;
    s_pw_spin_next_ns = 0;
    s_pw_stats = 1;
    spu_getllar_poll_wait(&g_ctx, 6, 103, LOCK);      /* dist 3: parks, nothing serves it */
    CHECK(s_pw_cnt[PW_CALLS] == 1);
    CHECK(s_pw_cnt[PW_PARKED] == 1);
    CHECK(s_pw_cnt[PW_TIMED_OUT] == 1);
    CHECK(s_pw_cnt[PW_SPUN] == 0);
    CHECK(s_pw_cnt[PW_WAKE_NOW] == 0);
    s_pw_stats = 0;
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    spu_getllar_poll_wait(&g_ctx, 6, 103, LOCK);      /* off: no atomic writes at all */
    CHECK(s_pw_cnt[PW_CALLS] == 0 && s_pw_cnt[PW_PARKED] == 0);
    spu_pw_cfg();                                     /* leave the defaults in place */
}

/* ---- 10. Round 59: a 2-byte-aligned ticket lock (LOCK + 2). The halfword at LOCK is deliberately different, so a
 *          read at the wrong (4-aligned) address gives a different distance and the test fails. ---- */
static void set_serving_at(uint32_t ea, uint16_t v)
{
    spu_lockline_lock();
    vm_base[ea] = (uint8_t)(v >> 8);
    vm_base[ea + 1] = (uint8_t)v;
    spu_coh_notify_write_ppu(ea);
    spu_lockline_unlock();
}

typedef struct { uint32_t ticket, lock_ea; atomic_int done; } aligned_arg;

static void* aligned_waiter(void* p)
{
    aligned_arg* a = (aligned_arg*)p;
    for (;;) {
        const uint32_t now = ((uint32_t)vm_base[a->lock_ea] << 8) | (uint32_t)vm_base[a->lock_ea + 1];
        if ((uint16_t)(a->ticket - now) == 0) break;
        spu_getllar_poll_wait(&g_ctx, 6, a->ticket, a->lock_ea);
    }
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_two_byte_aligned(void)
{
    spu_pw_cfg();                                          /* defaults, stats per env */
    reset(0);
    set_serving_at(LOCK, 0x1234);                          /* the halfword a 4-aligned read would pick up */
    set_serving_at(LOCK + 2, 100);                         /* the real now_serving */
    CHECK(spu_pw_dist(LOCK + 2, 103) == 3);                /* reads LOCK+2; a read at LOCK gives (103 - 0x1234) & 0xFFFF */
    CHECK(spu_pw_dist(LOCK + 2, 100) == 0);
    CHECK(spu_pw_dist(LOCK, 0x1234 + 3) == 3);             /* and the aligned slot is LOCK itself when aligned */

    /* A parked waiter at LOCK+2 is woken by a release at LOCK+2 only (the cap is 2 s, so no timeout can end it). */
    const uint32_t saved_max = s_pw_max_ms;
    s_pw_max_ms = 2000;
    s_pw_stats = 1;
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    pthread_t t;
    aligned_arg a = { 103, LOCK + 2, 0 };
    atomic_store(&a.done, 0);
    pthread_create(&t, NULL, aligned_waiter, &a);
    usleep(60000);                                         /* spun 20 us, now parked */
    const double t0 = now_s();
    set_serving_at(LOCK + 2, 103);                         /* served: the callback must wake it */
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
    CHECK(now_s() - t0 < 0.5);
    CHECK(s_pw_cnt[PW_PARKED] == 1);
    CHECK(s_pw_cnt[PW_TIMED_OUT] == 0);                    /* ended by the release, not by a timeout */
    s_pw_max_ms = saved_max;
    s_pw_stats = 0;
}

/* ---- 11. Round 59: the default timeout cap is 2 ms; SPU_POLL_MAX_MS overrides (clamped 1..1000); a parked waiter with
 *          no release returns in well under 16 ms. ---- */
static void test_poll_cap(void)
{
    unsetenv("SPU_POLL_MAX_MS");
    spu_pw_cfg();
    CHECK(s_pw_max_ms == 2 && SPU_POLL_MAX_MS_DEFAULT == 2);
    setenv("SPU_POLL_MAX_MS", "5", 1);    spu_pw_cfg(); CHECK(s_pw_max_ms == 5);
    setenv("SPU_POLL_MAX_MS", "0", 1);    spu_pw_cfg(); CHECK(s_pw_max_ms == 2);     /* not > 0: default */
    setenv("SPU_POLL_MAX_MS", "-3", 1);   spu_pw_cfg(); CHECK(s_pw_max_ms == 2);
    setenv("SPU_POLL_MAX_MS", "5000", 1); spu_pw_cfg(); CHECK(s_pw_max_ms == 1000);  /* clamp */
    setenv("SPU_POLL_MAX_MS", "1", 1);    spu_pw_cfg(); CHECK(s_pw_max_ms == 1);
    unsetenv("SPU_POLL_MAX_MS");
    spu_pw_cfg();                                          /* defaults back */

    /* the timeout really bounds a parked sleep: no release, no callback. Spin 0 so every call parks at once. */
    reset(60);
    s_pw_spin_ns = 0;
    s_pw_spin_next_ns = 0;
    s_pw_stats = 1;
    double best = 1e9;
    for (int i = 0; i < 5; i++) {
        for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
        s_pw_ep.ctx = NULL;
        const double t0 = now_s();
        spu_getllar_poll_wait(&g_ctx, 6, 63, LOCK);       /* dist 3, never served */
        const double dt = now_s() - t0;
        if (dt < best) best = dt;
        CHECK(s_pw_cnt[PW_TIMED_OUT] == 1);                /* the one sleep ended by its 2 ms timeout */
    }
    CHECK(best < 0.010);                                   /* the minimum of 5: well under the old 16 ms */
    printf("  poll cap: default %lu ms, best parked-timeout %.2f ms\n", (unsigned long)s_pw_max_ms, best * 1000.0);
    s_pw_stats = 0;
    spu_pw_cfg();
}

/* ---- 12. Round 59: the lr_wait spin default is 10 us on UWP and 50 us elsewhere; the env override (0 included) wins. ---- */
static void test_lr_spin_default(void)
{
#ifdef PS3RECOMP_UWP
    CHECK(SPU_LR_WAIT_SPIN_DEFAULT_US == 10);
#else
    CHECK(SPU_LR_WAIT_SPIN_DEFAULT_US == 50);
#endif
    unsetenv("SPU_LR_WAIT_SPIN_US");
    spu_lrw_cfg();
    CHECK(s_lrw_spin_ns == (uint64_t)SPU_LR_WAIT_SPIN_DEFAULT_US * 1000u);
    setenv("SPU_LR_WAIT_SPIN_US", "0", 1);
    spu_lrw_cfg();
    CHECK(s_lrw_spin_ns == 0);
    setenv("SPU_LR_WAIT_SPIN_US", "25", 1);
    spu_lrw_cfg();
    CHECK(s_lrw_spin_ns == 25000ull);
    unsetenv("SPU_LR_WAIT_SPIN_US");
    spu_lrw_cfg();                                         /* defaults back */
    printf("  lr_wait spin default: %d us\n", SPU_LR_WAIT_SPIN_DEFAULT_US);
}

/* ---- 13. Round 59: cb_hits (the diagnostics counter) stays 0 with no notify, and counts a non-waking notify (dist 5 -> 4). ---- */
static void test_cb_hits(void)
{
    reset(30);
    spu_pw_watch w = { &g_ctx, LOCK, 35, 5, 0 };           /* dist 5 at now_serving 30 */
    spu_coh_watch watch;
    spu_lockline_lock();
    spu_coh_watch_add(&watch, LOCK, spu_pw_wake, &w);
    spu_lockline_unlock();
    usleep(3000);
    CHECK(__atomic_load_n(&w.cb_hits, __ATOMIC_RELAXED) == 0);   /* un-notified: no callback ran */
    const uint32_t seq0 = lr_seq_now();
    set_serving(31);                                       /* dist 4: the callback runs, but it is not a wake reason */
    CHECK(__atomic_load_n(&w.cb_hits, __ATOMIC_RELAXED) == 1);
    CHECK(lr_seq_now() == seq0);
    set_serving(32);                                       /* dist 3: another hit, still no wake */
    CHECK(__atomic_load_n(&w.cb_hits, __ATOMIC_RELAXED) == 2);
    CHECK(lr_seq_now() == seq0);
    spu_lockline_lock();
    spu_coh_watch_remove(&watch);
    spu_lockline_unlock();
}

/* ---- 14. Round 60: a lock given as an SPU local-store address (the scratch line 0x3F900 + 0x40) resolves to the
 *          main-memory line the reservation fetched, ctx->resv_ea = 0x50000, so its release wakes the waiter. ---- */
#define LS_RESV_EA 0x00050000u   /* the main-memory line the GETLLAR fetched */
#define LS_LINE_EA 0x00050040u   /* the lock: offset 0x40 of that line */
#define LS_LOCK_EA 0x0003F940u   /* the same halfword as an SPU LS address: scratch line 0x3F900 + 0x40 */

typedef struct { uint32_t ticket; atomic_int done; } ls_arg;

static void* ls_waiter(void* p)
{
    ls_arg* a = (ls_arg*)p;
    for (;;) {
        const uint32_t now = ((uint32_t)vm_base[LS_LINE_EA] << 8) | (uint32_t)vm_base[LS_LINE_EA + 1];
        if ((uint16_t)(a->ticket - now) == 0) break;
        spu_getllar_poll_wait(&g_ctx, 9, a->ticket, LS_LOCK_EA);
    }
    atomic_store(&a->done, 1);
    return NULL;
}

/* The state a GETLLAR leaves: the line in main memory with now_serving at offset 0x40, mirrored into resv_line and
 * the LS scratch line. A DIFFERENT halfword sits at the LS address in guest memory (0x3F940 = the ELF text a real VM
 * would read if the address were used as an EA). ls_xor corrupts the LS copy to force a false match. */
static void ls_setup(uint16_t serving, uint8_t ls_xor)
{
    reset(0);
    set_serving_at(LS_LINE_EA, serving);
    memcpy(g_ctx.resv_line, vm_base + LS_RESV_EA, 128);
    memcpy(g_ctx.ls + 0x3F900, g_ctx.resv_line, 128);
    g_ctx.ls[0x3F940] ^= ls_xor;
    g_ctx.resv_ea = LS_RESV_EA;
    vm_base[LS_LOCK_EA] = 0x12;                            /* a halfword that is not now_serving */
    vm_base[LS_LOCK_EA + 1] = 0x34;
}

static void test_ls_resolve_and_wake(void)
{
    ls_setup(100, 0);
    spu_pw_cfg();                                          /* defaults (stats per env) */
    CHECK(spu_pw_resolve_ea(&g_ctx, LS_LOCK_EA) == LS_LINE_EA);
    CHECK(spu_pw_dist(LS_LINE_EA, 103) == 3);
    const uint32_t saved_max = s_pw_max_ms;
    s_pw_max_ms = 2000;                                    /* only a callback can end the sleep */
    s_pw_stats = 1;
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    s_pw_ep.ctx = NULL;
    pthread_t t;
    ls_arg a = { 103, 0 };
    atomic_store(&a.done, 0);
    pthread_create(&t, NULL, ls_waiter, &a);
    usleep(60000);                                         /* spun 20 us, now parked on the resolved line */
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    set_serving_at(LS_LINE_EA, 103);                       /* release at the EA the LS address names */
    CHECK(wait_flag(&a.done, 5.0));
    pthread_join(t, NULL);
    CHECK(now_s() - t0 < 0.5);
    CHECK(lr_seq_now() != seq0);                           /* the callback bumped lr_seq: a real wake */
    CHECK(s_pw_cnt[PW_PARKED] == 1);
    CHECK(s_pw_cnt[PW_TIMED_OUT] == 0);                    /* zero timeouts: woken by the release */
    s_pw_max_ms = saved_max;
    s_pw_stats = 0;
}

/* ---- 15. Round 60: an LS address whose halfword is not the GETLLAR line's snapshot is a false match: the call returns
 *          at once, parks nothing and leaves the episode alone. ---- */
static void test_ls_false_match(void)
{
    ls_setup(100, 0x55);                                   /* the LS copy differs from resv_line[0x40] */
    spu_pw_cfg();
    s_pw_stats = 1;
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    s_pw_ep.ctx = NULL;
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    spu_getllar_poll_wait(&g_ctx, 9, 103, LS_LOCK_EA);
    CHECK(now_s() - t0 < 0.005);
    CHECK(lr_seq_now() == seq0);
    CHECK(s_pw_ep.ctx == NULL);                            /* the episode was not touched */
    CHECK(s_pw_cnt[PW_CALLS] == 0 && s_pw_cnt[PW_SPUN] == 0 && s_pw_cnt[PW_PARKED] == 0);
    s_pw_stats = 0;
}

/* ---- 16. Round 60: a real guest VM (ppu_vm_size set) with no reservation line: a low address is ELF text, never a lock.
 *          The guest bytes there say ticket 3 away, so a read would park; nothing is read or parked. ---- */
static void test_low_ea_real_vm_guard(void)
{
    reset(100);
    g_ctx.resv_ea = 0;
    vm_base[LS_LOCK_EA] = 0x00;
    vm_base[LS_LOCK_EA + 1] = 0x64;                        /* 100: dist 3 for ticket 103 if it were read */
    spu_pw_cfg();
    s_pw_stats = 1;
    for (int k = 0; k < PW_N; k++) s_pw_cnt[k] = 0;
    s_pw_ep.ctx = NULL;
    const uint32_t saved_vm = ppu_vm_size;
    ppu_vm_size = (uint32_t)sizeof g_guest_mem;
    const uint32_t seq0 = lr_seq_now();
    const double t0 = now_s();
    spu_getllar_poll_wait(&g_ctx, 9, 103, LS_LOCK_EA);
    CHECK(now_s() - t0 < 0.005);
    CHECK(lr_seq_now() == seq0);
    CHECK(s_pw_ep.ctx == NULL);
    CHECK(s_pw_cnt[PW_CALLS] == 0 && s_pw_cnt[PW_PARKED] == 0 && s_pw_cnt[PW_TIMED_OUT] == 0);
    ppu_vm_size = saved_vm;                                /* restored: the host tests below run with 0 */
    s_pw_stats = 0;
}

/* ---- 17. Round 61: the 128-byte line helpers (spu_line_eq128 / spu_line_copy128_dual). Under -mavx2 these are the
 *          vector paths; otherwise the memcmp / 16-byte fallbacks. Both are checked here (see the build line in main). ---- */
static void test_line_helpers(void)
{
    static uint8_t a[128 + 16], b[128 + 16], src[128 + 16], d1[128 + 16], d2[128 + 16];
    const unsigned offs[] = { 0, 1, 3 };
    /* equal lines at aligned and unaligned offsets */
    for (unsigned oi = 0; oi < 3; oi++) {
        for (int i = 0; i < 128; i++) { a[i + offs[oi]] = (uint8_t)(i * 7 + 3); }
        memcpy(b + offs[oi], a + offs[oi], 128);
        CHECK(spu_line_eq128(a + offs[oi], b + offs[oi]) == 1);
    }
    /* a single bit flipped at EVERY byte index 0..127 must make the lines unequal */
    unsigned missed = 0;
    for (int i = 0; i < 128; i++) {
        for (unsigned oi = 0; oi < 3; oi++) {
            memcpy(b + offs[oi], a + offs[oi], 128);
            b[offs[oi] + i] ^= 0x01;
            if (spu_line_eq128(a + offs[oi], b + offs[oi]) != 0) missed++;
            b[offs[oi] + i] ^= 0x01;
            CHECK(spu_line_eq128(a + offs[oi], b + offs[oi]) == 1);   /* restored: equal again */
        }
    }
    CHECK(missed == 0);
    /* the same flip with a high bit, in the last byte of each 32-byte chunk and the first byte */
    for (int i = 0; i < 128; i += 31) {
        memcpy(b, a, 128);
        b[i] ^= 0x80;
        CHECK(spu_line_eq128(a, b) == 0);
    }

    /* dual copy from an unaligned patterned source into two distinct destinations */
    const unsigned src_offs[] = { 1, 7 };
    for (unsigned si = 0; si < 2; si++) {
        for (int i = 0; i < 128; i++) src[src_offs[si] + i] = (uint8_t)(0xA0u ^ (unsigned)(i * 13));
        memset(d1, 0x55, sizeof d1);
        memset(d2, 0xAA, sizeof d2);
        spu_line_copy128_dual((const volatile void*)(src + src_offs[si]), d1 + 3, d2 + 1);
        CHECK(memcmp(d1 + 3, src + src_offs[si], 128) == 0);
        CHECK(memcmp(d2 + 1, src + src_offs[si], 128) == 0);
        CHECK(d1[2] == 0x55 && d1[3 + 128] == 0x55);          /* nothing outside the line was written */
        CHECK(d2[0] == 0xAA && d2[1 + 128] == 0xAA);
    }
#if defined(__AVX2__)
    printf("  line helpers: AVX2 path\n");
#else
    printf("  line helpers: fallback path\n");
#endif
}

/* ---- 18. Round 63: spu_coh_line_needs_notify and spu_coh_notify_write over slots 0..20, through the public API. Run first,
 *          in a fresh process: the slot allocator hands out the lowest free slot, so context k takes slot k (coh_slot = k + 1,
 *          checked below). Under -mavx2 the held-slot scans read 8 slots per compare, so the chunk edges 0, 7, 8, 15, 16, 17
 *          are all live here. Cases: held, unheld, released (slot still shows the line), moved (holds another line), and two
 *          holders in different 8-slot chunks. ---- */
#define COH_T_N 21
static spu_context g_coh_tc[COH_T_N];   /* 21 x 256 KB of LS: static */

static uint32_t coh_line_of(int k) { return 0x00100000u + (uint32_t)k * 128u; }   /* a distinct line per context */

static void coh_reserve(spu_context* c, uint32_t line, int valid)
{
    spu_lockline_lock();
    spu_coh_reserve(c, line & ~127u);
    c->resv_ea = line & ~127u;
    c->resv_valid = valid;
    spu_lockline_unlock();
}
static void coh_notify(uint32_t ea)
{
    spu_lockline_lock();
    spu_coh_notify_write(ea);
    spu_lockline_unlock();
}
static int coh_valid_count(void)
{
    int n = 0;
    for (int k = 0; k < COH_T_N; k++) n += g_coh_tc[k].resv_valid != 0;
    return n;
}

static void test_coh_slots(void)
{
    /* every context holds its own line: slots 0..20 */
    for (int k = 0; k < COH_T_N; k++) coh_reserve(&g_coh_tc[k], coh_line_of(k), 1);
    for (int k = 0; k < COH_T_N; k++) CHECK(g_coh_tc[k].coh_slot == k + 1);
    CHECK(coh_valid_count() == COH_T_N);

    for (int k = 0; k < COH_T_N; k++) {
        const uint32_t L = coh_line_of(k), U = L ^ 0x00400000u;   /* U: no context holds it */
        spu_context* c = &g_coh_tc[k];
        CHECK(spu_coh_line_needs_notify(L) == 1);                 /* held */
        CHECK(spu_coh_line_needs_notify(U) == 0);                 /* unheld */
        /* held: a store to the line releases this holder only, and raises one event */
        uint32_t r0 = g_spu_lr_raise;
        coh_notify(L + 8);
        CHECK(c->resv_valid == 0);
        CHECK(coh_valid_count() == COH_T_N - 1);
        CHECK(g_spu_lr_raise == r0 + 1);
        /* released: the slot still shows the line (a stale slot only costs a walk), but no holder: no wake */
        CHECK(spu_coh_line_needs_notify(L) == 1);
        r0 = g_spu_lr_raise;
        coh_notify(L);
        CHECK(g_spu_lr_raise == r0);
        CHECK(coh_valid_count() == COH_T_N - 1);
        /* moved: valid again, but on another line than the slot shows: not a holder of L */
        c->resv_valid = 1; c->resv_ea = L + 128;
        r0 = g_spu_lr_raise;
        coh_notify(L);
        CHECK(g_spu_lr_raise == r0 && c->resv_valid == 1);
        /* unheld line: no wake */
        r0 = g_spu_lr_raise;
        coh_notify(U);
        CHECK(g_spu_lr_raise == r0);
        /* restore this context's own line */
        coh_reserve(c, L, 1);
        CHECK(coh_valid_count() == COH_T_N);
    }

    /* two holders on one line, in the chunks named above (same chunk, adjacent chunks, the far pair) */
    static const int pairs[][2] = { {0,7}, {0,8}, {7,8}, {3,12}, {0,20}, {8,16}, {15,17}, {16,20}, {7,15} };
    const uint32_t M = 0x00200000u;
    for (unsigned pi = 0; pi < sizeof(pairs) / sizeof(pairs[0]); pi++) {
        const int a = pairs[pi][0], b = pairs[pi][1];
        coh_reserve(&g_coh_tc[a], M, 1);
        coh_reserve(&g_coh_tc[b], M, 1);
        CHECK(spu_coh_line_needs_notify(M) == 1);
        const uint32_t r0 = g_spu_lr_raise;
        coh_notify(M);
        CHECK(g_coh_tc[a].resv_valid == 0 && g_coh_tc[b].resv_valid == 0);
        CHECK(coh_valid_count() == COH_T_N - 2);                  /* the other 19 are untouched */
        CHECK(g_spu_lr_raise == r0 + 2);
        coh_reserve(&g_coh_tc[a], coh_line_of(a), 1);
        coh_reserve(&g_coh_tc[b], coh_line_of(b), 1);
        CHECK(coh_valid_count() == COH_T_N);
    }

    for (int k = 0; k < COH_T_N; k++) g_coh_tc[k].resv_valid = 0;   /* leave the process as it was found */
#if defined(__AVX2__)
    printf("  coh slots: AVX2 path\n");
#else
    printf("  coh slots: scalar path\n");
#endif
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
    test_coh_slots();         printf("  coh slots: %d checks\n", checks); fflush(stdout);   /* first: fresh slot table (section 18) */
    test_immediate();         printf("  immediate: %d checks\n", checks); fflush(stdout);
    test_wake_on_release();   printf("  wake on release: %d checks\n", checks); fflush(stdout);
    test_wake_on_becoming_next(); printf("  wake on next: %d checks\n", checks); fflush(stdout);
    test_no_wake_on_far_move();   printf("  far move: %d checks\n", checks); fflush(stdout);
    test_token_while_parked();    printf("  token while parked: %d checks\n", checks); fflush(stdout);
    test_spin_defaults();         printf("  spin defaults: %d checks\n", checks); fflush(stdout);
    test_stress();                printf("  stress: %d checks\n", checks); fflush(stdout);
    test_lr_wait_sites();         printf("  lr_wait sites: %d checks\n", checks); fflush(stdout);
    test_poll_telemetry();        printf("  poll telemetry: %d checks\n", checks); fflush(stdout);
    test_two_byte_aligned();      printf("  two-byte aligned lock: %d checks\n", checks); fflush(stdout);
    test_poll_cap();              printf("  poll cap: %d checks\n", checks); fflush(stdout);
    test_lr_spin_default();       printf("  lr spin default: %d checks\n", checks); fflush(stdout);
    test_cb_hits();               printf("  cb hits: %d checks\n", checks); fflush(stdout);
    test_ls_resolve_and_wake();   printf("  ls resolve and wake: %d checks\n", checks); fflush(stdout);
    test_ls_false_match();        printf("  ls false match: %d checks\n", checks); fflush(stdout);
    test_low_ea_real_vm_guard();  printf("  low ea real vm guard: %d checks\n", checks); fflush(stdout);
    test_line_helpers();          printf("  line helpers: %d checks\n", checks); fflush(stdout);
    printf("test_spu_poll_wait: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
