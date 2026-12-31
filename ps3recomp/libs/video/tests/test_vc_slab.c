/* Host test: VCACHE slab decisions (rsx_vc_slab.h), Round 26.
 * Build: cc -std=gnu17 -Wall -Wextra -Werror -I../../include -I.. test_vc_slab.c -o t */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rsx_vc_slab.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define N 16u
#define SLAB_VB 65536u     /* 16 MB of 256 B verts */
#define SLAB_IB 262144u    /* 1 MB of u32 indices */

static void test_next_slab(void)
{
    uint64_t seq[N];
    uint64_t wait = 99;
    memset(seq, 0, sizeof seq);

    /* A never-used slab: no wait. */
    CHECK(vc_slab_next(seq, N, 0, 5, &wait) == 1);
    CHECK(wait == 0);

    /* Wraps 15 -> 0. */
    CHECK(vc_slab_next(seq, N, 15, 5, &wait) == 0);

    /* LRU: a never-used slab (seq 0) beats slab 1, which an older job used. No wait. */
    seq[1] = 3;
    CHECK(vc_slab_next(seq, N, 0, 5, &wait) == 2);
    CHECK(wait == 0);

    /* Every other slab is stamped with the frame being recorded: refused. */
    for (uint32_t s = 1; s < N; s++) seq[s] = 5;
    CHECK(vc_slab_next(seq, N, 0, 5, &wait) == -1);
    /* Only one older slab left: it is taken and the caller waits for that job. */
    seq[6] = 3;
    CHECK(vc_slab_next(seq, N, 0, 5, &wait) == 6);
    CHECK(wait == 3);
}

/* Round 27 regression: the device wedge (wraps=15, stored=0, rej_mem=3038). The slab after
 * cur was stamped with the frame being recorded, and the old code returned -1 at once. Every
 * other slab was free, so the arena must still recycle. */
static void test_wedge_regression(void)
{
    uint64_t seq[N];
    uint64_t wait = 99;
    uint32_t s;
    memset(seq, 0, sizeof seq);
    seq[1] = 9;                              /* (cur+1) stamped with the current job */
    for (s = 2; s < N; s++) seq[s] = 2 + s; /* the rest: older jobs */
    seq[0] = 9;                              /* cur itself */
    {
        const int nxt = vc_slab_next(seq, N, 0, 9, &wait);
        CHECK(nxt != -1);                    /* old code: -1 here */
        CHECK(nxt != 0 && nxt != 1);         /* never cur, never the current-job slab */
        CHECK(nxt == 2);                     /* smallest seq among the eligible slabs */
        CHECK(wait == 4);
    }
    /* Every slab but cur is current-job: refusal is correct, the frame must wait for a
     * frame boundary. */
    for (s = 1; s < N; s++) seq[s] = 9;
    CHECK(vc_slab_next(seq, N, 0, 9, &wait) == -1);
}

/* LRU, not ring order: the least recently used slab wins even when a nearer slab is newer. */
static void test_lru_pick(void)
{
    uint64_t seq[N];
    uint64_t wait = 0;
    uint32_t s;
    for (s = 0; s < N; s++) seq[s] = 100 + s;
    seq[1] = 150;                            /* near but recent */
    seq[7] = 101;                            /* far but oldest */
    seq[12] = 103;
    CHECK(vc_slab_next(seq, N, 0, 999, &wait) == 7);
    CHECK(wait == 101);
    /* Skipping current-job slabs does not hide an older eligible one. */
    seq[7] = 999;
    CHECK(vc_slab_next(seq, N, 0, 999, &wait) == 2);   /* oldest eligible: 100+2 = 102 */
    CHECK(wait == 102);
}

/* 32-slab arena (Round 27 VC_SLABS): the same one-slab-per-frame steady state. */
static void test_rotation32(void)
{
    enum { N32 = 32 };
    uint64_t seq[N32];
    uint32_t cur = 0;
    int worst_gap = 1 << 30;
    int nonneg = 1;
    uint64_t job;
    memset(seq, 0, sizeof seq);
    for (job = 1; job <= 300; job++) {
        uint64_t wait = 0;
        const int nxt = vc_slab_next(seq, N32, cur, job, &wait);
        if (nxt < 0) { nonneg = 0; break; }
        if (wait) {
            int gap = (int)(job - wait);
            if (gap < worst_gap) worst_gap = gap;
        }
        cur = (uint32_t)nxt;
        seq[cur] = job;
    }
    CHECK(nonneg);
    CHECK(worst_gap == (int)N32);
}

static void test_fits(void)
{
    /* Room left in the current slab. */
    CHECK(vc_slab_fits(100, 300, SLAB_VB, SLAB_IB, 0, 0) == 1);
    CHECK(vc_slab_fits(SLAB_VB, SLAB_IB, SLAB_VB, SLAB_IB, 0, 0) == 1);     /* exactly one slab */
    /* Full: the next entry needs the next slab. */
    CHECK(vc_slab_fits(1, 1, SLAB_VB, SLAB_IB, SLAB_VB, 0) == 0);
    CHECK(vc_slab_fits(1, 1, SLAB_VB, SLAB_IB, 0, SLAB_IB) == 0);
    /* Bigger than any slab: refused even in an empty one (never split). */
    CHECK(vc_slab_fits(SLAB_VB + 1u, 1, SLAB_VB, SLAB_IB, 0, 0) == 0);
    CHECK(vc_slab_fits(1, SLAB_IB + 1u, SLAB_VB, SLAB_IB, 0, 0) == 0);
}

static void test_owns(void)
{
    /* Eviction touches only the recycled slab: its entries go, the others stay. */
    CHECK(vc_slab_owns(0, SLAB_VB, 0) == 1);
    CHECK(vc_slab_owns(SLAB_VB - 1u, SLAB_VB, 0) == 1);
    CHECK(vc_slab_owns(SLAB_VB, SLAB_VB, 0) == 0);
    CHECK(vc_slab_owns(7u * SLAB_VB + 40u, SLAB_VB, 7) == 1);
    CHECK(vc_slab_owns(7u * SLAB_VB + 40u, SLAB_VB, 8) == 0);
    CHECK(vc_slab_owns(5, 0, 0) == 0);                    /* no arena: nothing owned */
}

static void test_rotation(void)
{
    /* One slab per frame in steady state: each recycle waits on a job 16 frames old, so no
     * recycle ever needs to wait on the job just submitted. */
    uint64_t seq[N];
    uint32_t cur = 0;
    int worst_gap = 1 << 30;
    memset(seq, 0, sizeof seq);
    for (uint64_t job = 1; job <= 200; job++) {
        uint64_t wait = 0;
        const int nxt = vc_slab_next(seq, N, cur, job, &wait);
        CHECK(nxt >= 0);
        if (wait) {
            int gap = (int)(job - wait);
            if (gap < worst_gap) worst_gap = gap;
        }
        cur = (uint32_t)nxt;
        seq[cur] = job;   /* the frame stamps the slab it uses */
    }
    CHECK(worst_gap == (int)N);
}

int main(void)
{
    test_next_slab();
    test_fits();
    test_owns();
    test_rotation();
    test_wedge_regression();
    test_lru_pick();
    test_rotation32();
    if (failures) { printf("test_vc_slab: %d of %d checks FAILED\n", failures, checks); return 1; }
    printf("test_vc_slab: %d checks OK\n", checks);
    return 0;
}
