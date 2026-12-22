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
#include "rsx_render_pipe.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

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
    printf("render thread harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
