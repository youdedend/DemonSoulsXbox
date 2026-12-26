/* Stress harness for rsx_render_pipe.h (the render-thread producer/consumer).
 *
 * Build (TSan):   gcc -std=c11 -O1 -g -pthread -fsanitize=thread -I ps3recomp/libs/video \
 *                     ps3recomp/tests/vp_index/render_thread_harness.c -o rt_h
 * Build (ASan):   same with -fsanitize=address,undefined
 * Run:            ./rt_h            (normal: must report 0 failures)
 *                 ./rt_h --mutant   (negative control: I1 wait skipped, must DETECT violations)
 *
 * Checks, over >= 10,000 frames per configuration with random producer/consumer
 * jitter, flip-hold (frames recorded but not submitted), arena-wrap drains and
 * restart cycles:
 *   - no bank is written while its previous job is still running (bank_data
 *     carries the sequence number; the consumer verifies it, and TSan watches
 *     the bank bytes for races);
 *   - jobs run once each, in order, with no gaps (no lost frames);
 *   - published == executed after every drain and at shutdown;
 *   - rp_acquire never reports I2 violations.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sched.h>
#include "rsx_render_pipe.h"

static int fails = 0, checks = 0;
static int quiet = 0;   /* set while a negative control is expected to fail */
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; if (!quiet) { fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)

static uint32_t rng = 2654435761u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* Shared between producer and consumer. bank_data is deliberately NOT atomic: a
 * write while the consumer reads the same bank is a data race that TSan reports. */
typedef struct {
    volatile uint64_t bank_data[2];   /* sequence written by the producer into each bank */
    uint64_t last_run;                /* consumer: last executed seq */
    uint64_t runs;                    /* consumer: jobs executed */
    uint64_t order_errors;            /* consumer: gaps or repeats */
    uint64_t data_errors;             /* consumer: bank did not hold its job's seq */
    int      jitter;                  /* consumer-side jitter on/off */
    uint32_t crng;                    /* consumer-private RNG: the producer owns the global one */
} World;

static uint32_t crnd(World* w) { w->crng ^= w->crng << 13; w->crng ^= w->crng >> 17; w->crng ^= w->crng << 5; return w->crng; }

static void spin(uint32_t n) { volatile uint32_t x = 0; while (n--) x++; }

static void consumer_run(void* ctx, unsigned bank, uint64_t seq)
{
    World* w = (World*)ctx;
    if (w->jitter) spin(crnd(w) % 3000u);
    if (w->bank_data[bank] != seq) w->data_errors++;   /* producer overwrote the bank */
    if (seq != w->last_run + 1) w->order_errors++;     /* gap or repeat */
    w->last_run = seq;
    w->runs++;
    if (w->jitter) spin(crnd(w) % 3000u);
    if (w->bank_data[bank] != seq) w->data_errors++;   /* and still holds it at the end */
}

/* One configuration: `frames` recorded frames, `threaded` on/off, `mutant` = skip I1. */
static void run_config(const char* name, int threaded, uint64_t frames, int mutant, int restarts)
{
    uint64_t total_submitted = 0, total_runs = 0, total_acq_bad = 0, total_order = 0, total_data = 0;
    uint64_t total_holds = 0, total_drains = 0;
    for (int r = 0; r < restarts; r++) {
        World w; memset(&w, 0, sizeof w);
        w.jitter = (int)(rnd() & 1u); w.crng = 0x9E3779B9u ^ (uint32_t)r;
        RenderPipe p;
        int ok = rp_init(&p, threaded, consumer_run, &w);
        CHECK(ok, "%s: rp_init failed", name);
        p.test_skip_wait = mutant;
        uint64_t seq = 0;                  /* last published */
        uint64_t frames_left = frames / (uint64_t)restarts;
        while (frames_left > 0) {
            /* record frame (seq+1) into its bank: I2 before writing the bank */
            uint64_t next = seq + 1;
            if (!rp_acquire(&p, next)) total_acq_bad++;
            unsigned bank = (unsigned)(next & 1u);
            w.bank_data[bank] = next;      /* the "recording": writes the bank bytes */
            if (rnd() % 100u < 6u) { total_holds++; spin(rnd() % 2000u); continue; }   /* flip-hold: not submitted */
            if (rnd() % 97u == 0u) { total_drains++; rp_drain(&p); }   /* arena wrap style drain */
            spin(rnd() % 1500u);           /* producer-side jitter */
            if (!rp_submit(&p, next)) { CHECK(mutant, "%s: rp_submit rejected seq %llu", name, (unsigned long long)next); }
            seq = next; total_submitted++;
            frames_left--;
        }
        rp_drain(&p);
        CHECK(p.done == p.published, "%s: after drain done=%llu published=%llu", name,
              (unsigned long long)p.done, (unsigned long long)p.published);
        CHECK(w.runs == seq, "%s: executed %llu jobs for %llu submits", name,
              (unsigned long long)w.runs, (unsigned long long)seq);
        total_runs += w.runs; total_order += w.order_errors; total_data += w.data_errors;
        rp_shutdown(&p);
    }
    printf("%-28s submitted %llu, executed %llu, holds %llu, drains %llu, I2 violations %llu, order errors %llu, data errors %llu\n",
           name, (unsigned long long)total_submitted, (unsigned long long)total_runs,
           (unsigned long long)total_holds, (unsigned long long)total_drains,
           (unsigned long long)total_acq_bad, (unsigned long long)total_order, (unsigned long long)total_data);
    if (mutant) {
        CHECK(total_acq_bad + total_order + total_data > 0,
              "negative control: skipping I1 was NOT detected (harness is blind)");
    } else {
        CHECK(total_submitted == total_runs, "%s: lost frames (%llu submitted, %llu executed)", name,
              (unsigned long long)total_submitted, (unsigned long long)total_runs);
        CHECK(total_acq_bad == 0, "%s: I2 violated %llu times", name, (unsigned long long)total_acq_bad);
        CHECK(total_order == 0, "%s: %llu out-of-order jobs", name, (unsigned long long)total_order);
        CHECK(total_data == 0, "%s: %llu bank overwrites while in flight", name, (unsigned long long)total_data);
    }
}

/* Telemetry: rp_take_stats returns and resets. */
static void test_stats(void)
{
    World w; memset(&w, 0, sizeof w); w.crng = 1u;
    RenderPipe p; rp_init(&p, 1, consumer_run, &w);
    for (uint64_t s = 1; s <= 200; s++) {
        rp_acquire(&p, s); w.bank_data[s & 1u] = s; rp_submit(&p, s);
    }
    rp_drain(&p);
    uint64_t sw, busy, jobs;
    rp_take_stats(&p, &sw, &busy, &jobs);
    CHECK(jobs == 200, "stats: %llu jobs in window, expected 200", (unsigned long long)jobs);
    rp_take_stats(&p, &sw, &busy, &jobs);
    CHECK(jobs == 0 && busy == 0 && sw == 0, "stats: window did not reset");
    rp_shutdown(&p);
}


/* ---- Flip attribution (Round 6 regression) ----------------------------------
 * The backend's flow-back must mark the flip a job was SUBMITTED for, not the live
 * guest counter. A guest that flips while job N is in flight has live == N+1
 * when job N completes; marking live would hide flip N+1 (one flip presented,
 * the next held: 60 -> 30 fps). This models the backend bookkeeping on the real
 * rsx_render_pipe.h:
 *   - the producer snapshots the live counter into job.fc at submit;
 *   - it refuses to submit a flip already in flight (last_submitted == fc);
 *   - completion marks job.fc.
 * The consumer is held open so the guest really advances while job N runs. The
 * backend itself is Win32-only and is covered by the Windows cross-compile.
 * live_mutant=1 marks the live counter instead (must be detected). */
typedef struct {
    volatile unsigned live_fc;     /* guest flip counter (producer thread advances it) */
    atomic_int        hold;        /* consumer spins while set (atomic: the main thread clears it) */
    unsigned          job_fc[2];   /* fc snapshot per bank (written before publish) */
} FlipW;

static void flip_consumer(void* ctx, unsigned bank, uint64_t seq)
{
    FlipW* f = (FlipW*)ctx;
    (void)seq;
    while (atomic_load(&f->hold)) spin(100);
    (void)bank;
}

static int ready_for(unsigned fc, unsigned last_submitted, unsigned last_presented, int any)
{
    if (fc != 0 && last_submitted == fc) return 0;             /* in flight */
    if (fc != 0 && any && last_presented == fc) return 0;      /* on screen */
    return 1;
}

static int test_flip_attribution(int live_mutant)
{
    const int fails0 = fails;
    FlipW f; memset(&f, 0, sizeof f);
    RenderPipe p; rp_init(&p, 1, flip_consumer, &f);
    unsigned last_submitted = 0, last_presented = 0; int any = 0;
    unsigned presented[8]; int np = 0;
    uint64_t applied = 0;

    /* Producer-side flow-back: mark each completed job's own flip (or live, in the mutant). */
    #define FLIP_APPLY() do {                                              \
        rp_drain(&p);                                                      \
        while (applied < p.done) {                                         \
            applied++;                                                     \
            unsigned mfc = live_mutant ? f.live_fc : f.job_fc[applied & 1u]; \
            last_presented = mfc; any = 1;                                 \
            if (np < 8) presented[np++] = mfc;                             \
        }                                                                  \
    } while (0)

    /* Flip 1: submit, then the guest advances to 2 while job 1 is held in flight. */
    f.live_fc = 1; atomic_store(&f.hold, 1);
    CHECK(ready_for(f.live_fc, last_submitted, last_presented, any), "flip attr: flip 1 rejected at first submit");
    f.job_fc[1] = f.live_fc; last_submitted = f.live_fc;
    CHECK(rp_submit(&p, 1), "flip attr: submit 1 failed");
    f.live_fc = 2;                                                       /* guest moves on */

    CHECK(!ready_for(1, last_submitted, last_presented, any),
          "flip attr: flip 1 submitted twice while in flight");
    CHECK(ready_for(f.live_fc, last_submitted, last_presented, any),
          "flip attr: flip 2 falsely rejected while flip 1 is in flight");

    atomic_store(&f.hold, 0);
    FLIP_APPLY();
    CHECK(np == 1 && presented[0] == 1,
          "flip attr: job 1 marked flip %u (expected 1, live would be %u)",
          np ? presented[0] : 0u, (unsigned)f.live_fc);

    /* Flip 2: must now be accepted, submitted and marked as 2. */
    CHECK(ready_for(f.live_fc, last_submitted, last_presented, any), "flip attr: flip 2 rejected after flip 1 completed");
    f.job_fc[0] = f.live_fc; last_submitted = f.live_fc;                /* seq 2 -> bank 0 */
    CHECK(rp_submit(&p, 2), "flip attr: submit 2 failed");
    atomic_store(&f.hold, 0);
    FLIP_APPLY();
    CHECK(np == 2 && presented[1] == 2, "flip attr: job 2 marked flip %u (expected 2)", np > 1 ? presented[1] : 0u);
    CHECK(np == 2, "flip attr: %d flips presented of 2 submitted (100%% required)", np);

    rp_shutdown(&p);
    #undef FLIP_APPLY
    return fails - fails0;
}


/* ---- 2-bank GPU fence invariant (rsx_d3d12_backend.c: s_parity_fence, gpu_wait_parity) ----
 * The CPU pipe (I1/I2) only proves the CPU has finished a bank's job. The GPU may still read
 * that bank after its job is done on the CPU. A simulated GPU queue here executes each job's
 * reads of its bank in order, with random lag. Like rt_run_job, the consumer publishes
 * fence[b] (the job's GPU value) after its work and before the pipe marks the job done.
 * Like rt_submit, the producer waits until gpu_completed >= fence[b] before rewriting bank b.
 *
 * Checked, per frame:
 *   - at every bank write, the job that used the bank is complete on the CPU (done >= K-1)
 *     and on the GPU (gpu_completed >= fence[b]);
 *   - the GPU, when it finishes a job, still finds that job's seq in the bank it read;
 *   - the CPU job finds its own seq in its bank; all jobs run once, in order.
 * Negative control: skipping the GPU wait must make the GPU or the invariant see stale data. */
typedef struct {
    atomic_uint_least64_t bank[2];       /* seq the producer recorded into each bank */
    uint64_t fence[2];                   /* consumer: GPU value of the last job on bank b (set before done) */
    atomic_uint_least64_t gpu_completed; /* GPU: every item <= this value has finished */
    atomic_uint_least64_t pushed;        /* consumer: items queued so far */
    atomic_int quit;
    uint64_t *q_job;                     /* queue, indexed by seq-1 (no wrap) */
    atomic_uint_least64_t gpu_read_errors, cpu_data_errors, inv_cpu, inv_gpu, gate_waits;
} GpuW;

static void gpu_consumer(void* ctx, unsigned bank, uint64_t seq)
{
    GpuW* g = (GpuW*)ctx;
    (void)bank;
    const unsigned b = (unsigned)((seq - 1) & 1u);
    if (atomic_load_explicit(&g->bank[b], memory_order_relaxed) != seq)
        atomic_fetch_add(&g->cpu_data_errors, 1);
    g->q_job[seq - 1] = seq;
    g->fence[b] = seq;                   /* GPU value of this job: one item per job, value = seq */
    atomic_store_explicit(&g->pushed, seq, memory_order_release);
}

static void* gpu_thread(void* arg)
{
    GpuW* g = (GpuW*)arg;
    uint64_t popped = 0;
    for (;;) {
        const uint64_t pushed = atomic_load_explicit(&g->pushed, memory_order_acquire);
        if (popped < pushed) {
            const uint64_t k = g->q_job[popped];
            /* random GPU lag, sometimes long enough to overlap the producer's next write */
            if (rnd() % 6 == 0) spin(40000); else spin(rnd() % 400);
            const unsigned b = (unsigned)((k - 1) & 1u);
            if (atomic_load_explicit(&g->bank[b], memory_order_relaxed) != k)
                atomic_fetch_add(&g->gpu_read_errors, 1);
            popped++;
            atomic_store_explicit(&g->gpu_completed, k, memory_order_release);
        } else if (atomic_load(&g->quit)) {
            break;
        } else {
            sched_yield();
        }
    }
    return NULL;
}

static int test_gpu_fence(uint64_t frames, int skip_gpu_wait, int threaded)
{
    const int fails0 = fails;
    GpuW g; memset(&g, 0, sizeof g);
    g.q_job = (uint64_t*)calloc(frames + 2, sizeof(uint64_t));
    CHECK(g.q_job != NULL, "gpu fence: alloc failed");
    if (!g.q_job) return fails - fails0;
    atomic_store(&g.bank[0], 1);          /* record job 1 into bank 0 before the first submit */
    RenderPipe p; rp_init(&p, threaded, gpu_consumer, &g);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, gpu_thread, &g) == 0, "gpu fence: thread start failed");

    for (uint64_t K = 1; K <= frames; K++) {
        CHECK(rp_submit(&p, K), "gpu fence: submit %llu rejected", (unsigned long long)K);
        if (K == frames) break;
        /* record job K+1 into bank K&1; that bank was last used by job K-1 */
        const unsigned nb = (unsigned)(K & 1u);
        if (!skip_gpu_wait) {
            const uint64_t want = g.fence[nb];
            while (atomic_load_explicit(&g.gpu_completed, memory_order_acquire) < want) {
                atomic_fetch_add(&g.gate_waits, 1);
                sched_yield();
            }
        }
        /* invariant at the write: job K-1 complete on CPU and on GPU */
        rp_lock(&p);
        const uint64_t done = p.done;
        rp_unlock(&p);
        if (done + 1 < K) atomic_fetch_add(&g.inv_cpu, 1);
        if (atomic_load(&g.gpu_completed) < g.fence[nb]) atomic_fetch_add(&g.inv_gpu, 1);
        atomic_store_explicit(&g.bank[nb], K + 1, memory_order_relaxed);
    }

    rp_drain(&p);
    while (atomic_load(&g.gpu_completed) < frames) sched_yield();
    atomic_store(&g.quit, 1);
    pthread_join(th, NULL);
    const uint64_t gre = atomic_load(&g.gpu_read_errors), cde = atomic_load(&g.cpu_data_errors);
    const uint64_t ic = atomic_load(&g.inv_cpu), ig = atomic_load(&g.inv_gpu);
    const uint64_t gw = atomic_load(&g.gate_waits);
    printf("%-30s frames %llu, gate spins %llu, gpu stale reads %llu, cpu data errors %llu, "
           "invariant CPU %llu GPU %llu\n",
           skip_gpu_wait ? "gpu fence (mutant: skipped)" : "gpu fence (2 banks)",
           (unsigned long long)frames, (unsigned long long)gw, (unsigned long long)gre,
           (unsigned long long)cde, (unsigned long long)ic, (unsigned long long)ig);
    CHECK(gre == 0, "gpu fence: %llu GPU reads found a bank already rewritten", (unsigned long long)gre);
    CHECK(cde == 0, "gpu fence: %llu CPU jobs found a foreign seq", (unsigned long long)cde);
    CHECK(ic == 0 && ig == 0, "gpu fence: bank written before CPU (%llu) or GPU (%llu) completion",
          (unsigned long long)ic, (unsigned long long)ig);
    CHECK(p.done == frames, "gpu fence: executed %llu of %llu", (unsigned long long)p.done, (unsigned long long)frames);
    rp_shutdown(&p);
    free(g.q_job);
    return fails - fails0;
}

/* Sequencing guard: out-of-order submit is rejected and does not publish. */
static void test_sequencing(void)
{
    World w; memset(&w, 0, sizeof w);
    RenderPipe p; rp_init(&p, 0, consumer_run, &w);
    CHECK(!rp_submit(&p, 2), "sequencing: seq 2 accepted before seq 1");
    CHECK(p.published == 0, "sequencing: rejected submit still published");
    CHECK(rp_submit(&p, 1), "sequencing: seq 1 rejected");
    rp_shutdown(&p);
}

int main(int argc, char** argv)
{
    int mutant = (argc > 1 && strcmp(argv[1], "--mutant") == 0);
    if (mutant) {
        /* Negative control: with I1 skipped the producer runs ahead and writes a
         * bank the consumer still reads. The harness must see it. */
        run_config("mutant (I1 skipped)", 1, 12000, 1, 1);
        printf("negative control: %s\n", fails ? "NOT detected" : "detected");
        return fails ? 1 : 0;
    }
    run_config("threaded, 12000 frames", 1, 12000, 0, 1);
    run_config("threaded, restart cycles", 1, 12000, 0, 60);
    run_config("synchronous (DES=0)", 0, 12000, 0, 1);
    test_stats();
    test_sequencing();
    test_flip_attribution(0);
    test_gpu_fence(12000, 0, 1);
    test_gpu_fence(12000, 0, 0);
    {   /* negative control: skipping the GPU wait must be caught (stale GPU reads or invariant) */
        const int before = fails;
        quiet = 1;
        const int n = test_gpu_fence(12000, 1, 1);
        quiet = 0;
        fails = before;   /* the mutant's failures are expected; do not count them */
        CHECK(n > 0, "gpu fence negative control: skipped GPU wait NOT detected");
    }
    {   /* negative control: marking the live counter must be caught by the same test */
        const int before = fails;
        quiet = 1;
        const int missed = (test_flip_attribution(1) == 0);
        quiet = 0;
        fails = before;   /* the mutant's failures are expected; do not count them */
        CHECK(!missed, "flip attr negative control: live-counter mutant NOT detected");
    }
    printf("render thread harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
