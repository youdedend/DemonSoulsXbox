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

/* A release: write now_serving, then the coherent notify a PPU store makes on that line. */
static void set_serving(uint16_t v)
{
    vm_base[LOCK] = (uint8_t)(v >> 8);
    vm_base[LOCK + 1] = (uint8_t)v;
    spu_coh_notify_write_ppu(LOCK);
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
    printf("test_spu_poll_wait: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
