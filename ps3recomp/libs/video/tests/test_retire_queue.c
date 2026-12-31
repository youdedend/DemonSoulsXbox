/* test_retire_queue.c - rsx_retire_queue.h (Round 44). Host test, no GPU.
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -I libs/video libs/video/tests/test_retire_queue.c -o test_retire_queue
 * Checks: FIFO release order, partial completion keeps the rest in order, a full ring rejects a push, drain_all,
 * wrap-around over many cycles, NULL obj is a no-op, out-of-order fences are all released, NULL callback drops. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "rsx_retire_queue.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* Log of released objects, in release order. */
static void* s_log[RSX_RETIRE_CAP];
static unsigned s_nlog;
static void rec_release(void* obj) { if (s_nlog < RSX_RETIRE_CAP) s_log[s_nlog++] = obj; }
static void reset_log(void) { s_nlog = 0; }

#define OBJ(i) ((void*)(uintptr_t)((i) + 1))   /* distinct non-NULL pointers */

static void test_order_and_partial(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    reset_log();
    CHECK(rsx_retire_push(&q, OBJ(1), 10) == 1);
    CHECK(rsx_retire_push(&q, OBJ(2), 11) == 1);
    CHECK(rsx_retire_push(&q, OBJ(3), 12) == 1);
    CHECK(rsx_retire_drain(&q, 9, rec_release) == 0);          /* nothing complete yet */
    CHECK(s_nlog == 0 && q.count == 3);
    CHECK(rsx_retire_drain(&q, 11, rec_release) == 2);         /* partial: fences 10 and 11 */
    CHECK(s_nlog == 2 && s_log[0] == OBJ(1) && s_log[1] == OBJ(2));
    CHECK(q.count == 1);
    CHECK(rsx_retire_drain(&q, 12, rec_release) == 1);
    CHECK(s_nlog == 3 && s_log[2] == OBJ(3) && q.count == 0);
}

static void test_full_ring(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    for (unsigned i = 0; i < RSX_RETIRE_CAP; i++)
        CHECK(rsx_retire_push(&q, OBJ(i), i) == 1);
    CHECK(q.count == RSX_RETIRE_CAP);
    CHECK(rsx_retire_push(&q, OBJ(9999), 1) == 0);             /* full: rejected */
    CHECK(q.count == RSX_RETIRE_CAP);
    reset_log();
    CHECK(rsx_retire_drain_all(&q, rec_release) == RSX_RETIRE_CAP);
    CHECK(s_nlog == RSX_RETIRE_CAP && s_log[0] == OBJ(0) && s_log[RSX_RETIRE_CAP - 1] == OBJ(RSX_RETIRE_CAP - 1));
    CHECK(q.count == 0);
    CHECK(rsx_retire_push(&q, OBJ(5), 5) == 1);                /* usable again after drain_all */
}

static void test_drain_all(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    reset_log();
    CHECK(rsx_retire_drain_all(&q, rec_release) == 0);         /* empty: no-op */
    CHECK(s_nlog == 0);
    rsx_retire_push(&q, OBJ(7), 100);                          /* fence far in the future */
    rsx_retire_push(&q, OBJ(8), 200);
    CHECK(rsx_retire_drain_all(&q, rec_release) == 2);         /* ignores fences */
    CHECK(s_nlog == 2 && s_log[0] == OBJ(7) && s_log[1] == OBJ(8));
    CHECK(q.count == 0);
}

/* Running check: each release must be the next expected object (FIFO across every wrap). */
static uintptr_t s_next_expect;
static int s_order_ok;
static void check_order_release(void* obj)
{
    if (obj != OBJ(s_next_expect)) s_order_ok = 0;
    s_next_expect++;
}

static void test_wrap_around(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    uint64_t fence = 0;
    unsigned total_pushed = 0, total_released = 0;
    s_next_expect = 0; s_order_ok = 1;
    /* Many cycles of partial fill and drain so head walks around the ring several times. */
    for (unsigned cycle = 0; cycle < 3000; cycle++) {
        for (unsigned k = 0; k < 7; k++) {
            CHECK(rsx_retire_push(&q, OBJ(total_pushed), fence) == 1);
            total_pushed++;
            fence++;
        }
        /* release everything pushed up to now minus the last 2 (still in flight) */
        const uint64_t done = fence - 3;
        total_released += rsx_retire_drain(&q, done, check_order_release);
        CHECK(q.count == 2);
    }
    total_released += rsx_retire_drain_all(&q, check_order_release);
    CHECK(total_released == total_pushed);
    CHECK(s_next_expect == total_pushed);
    CHECK(s_order_ok);
}

static void test_null_and_out_of_order(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    reset_log();
    CHECK(rsx_retire_push(&q, NULL, 1) == 1);                  /* no-op, not counted */
    CHECK(q.count == 0);
    rsx_retire_push(&q, OBJ(1), 50);
    rsx_retire_push(&q, NULL, 0);                              /* still a no-op in the middle */
    rsx_retire_push(&q, OBJ(2), 10);                           /* smaller fence after a bigger one */
    rsx_retire_push(&q, OBJ(3), 60);
    CHECK(q.count == 3);
    CHECK(rsx_retire_drain(&q, 20, rec_release) == 1);         /* only OBJ(2) is complete */
    CHECK(s_nlog == 1 && s_log[0] == OBJ(2));
    CHECK(q.count == 2);
    /* the kept entries stay in order */
    CHECK(rsx_retire_drain(&q, 55, rec_release) == 1 && s_log[1] == OBJ(1));
    CHECK(rsx_retire_drain(&q, 100, rec_release) == 1 && s_log[2] == OBJ(3));
    CHECK(q.count == 0);
    /* NULL callback drops entries without calling anything */
    rsx_retire_push(&q, OBJ(4), 1);
    CHECK(rsx_retire_drain(&q, 1, NULL) == 1 && q.count == 0);
}

static void test_pending(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    reset_log();
    rsx_retire_push(&q, OBJ(1), RSX_RETIRE_PENDING);            /* open command list */
    rsx_retire_push(&q, OBJ(2), 5);
    rsx_retire_push(&q, OBJ(3), RSX_RETIRE_PENDING);
    CHECK(rsx_retire_pending_count(&q) == 2);
    /* a completion value must never release a pending entry, however large */
    CHECK(rsx_retire_drain(&q, UINT64_MAX - 1, rec_release) == 1 && s_log[0] == OBJ(2));
    CHECK(q.count == 2 && rsx_retire_pending_count(&q) == 2);
    CHECK(rsx_retire_stamp_pending(&q, 9) == 2);                 /* the frame's execute signal */
    CHECK(rsx_retire_pending_count(&q) == 0);
    CHECK(rsx_retire_drain(&q, 8, rec_release) == 0);            /* not complete yet */
    CHECK(rsx_retire_drain(&q, 9, rec_release) == 2);
    CHECK(s_log[1] == OBJ(1) && s_log[2] == OBJ(3) && q.count == 0);
}

/* Round 45: the cap covers a 7,000-draw frame. Fill it with pending entries (one open frame), check the full
 * rejection, stamp, and drain in order. */
static void test_capacity(void)
{
    RsxRetireQueue q; rsx_retire_init(&q);
    CHECK(RSX_RETIRE_CAP >= 4096u);
    reset_log();
    for (unsigned i = 0; i < RSX_RETIRE_CAP; i++)
        CHECK(rsx_retire_push(&q, OBJ(i), RSX_RETIRE_PENDING) == 1);
    CHECK(q.count == RSX_RETIRE_CAP);
    CHECK(rsx_retire_pending_count(&q) == RSX_RETIRE_CAP);
    CHECK(rsx_retire_push(&q, OBJ(RSX_RETIRE_CAP), 1) == 0);
    CHECK(rsx_retire_drain(&q, 1000, rec_release) == 0);       /* pending: never released early */
    CHECK(rsx_retire_stamp_pending(&q, 7) == RSX_RETIRE_CAP);
    CHECK(rsx_retire_drain(&q, 6, rec_release) == 0);          /* stamped 7: not complete yet */
    CHECK(rsx_retire_drain(&q, 7, rec_release) == RSX_RETIRE_CAP);
    CHECK(s_nlog == RSX_RETIRE_CAP && s_log[0] == OBJ(0) && s_log[RSX_RETIRE_CAP - 1] == OBJ(RSX_RETIRE_CAP - 1));
    CHECK(q.count == 0);
}

int main(void)
{
    test_capacity();
    test_pending();
    test_order_and_partial();
    test_full_ring();
    test_drain_all();
    test_wrap_around();
    test_null_and_out_of_order();
    printf("test_retire_queue: %s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
