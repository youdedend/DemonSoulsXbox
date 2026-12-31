/* Host test: ZPASS occlusion bookkeeping (rsx_zpass_ring.h, used by the D3D12 backend).
 *
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I../../libs/video \
 *      test_zpass_ring.c -o /tmp/test_zpass_ring && /tmp/test_zpass_ring
 *
 * Covers: query slot allocation per bank, bank wrap and reset, scale*scale normalisation, the
 * 32-bit overflow clamp, and the report queue (lost draws keep the old value, a waiting head blocks
 * later reports, a stuck head is dropped once the ring has moved a full turn past it). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_zpass_ring.h"

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* Store sink: records (main_mem, off, value) in order. */
typedef struct { int n; int main_mem[64]; uint32_t off[64], value[64]; } sink_t;
static void sink_store(int main_mem, uint32_t off, uint32_t value, void* ctx)
{
    sink_t* s = (sink_t*)ctx;
    if (s->n < 64) {
        s->main_mem[s->n] = main_mem;
        s->off[s->n] = off;
        s->value[s->n] = value;
        s->n++;
    }
}

static zp_ring* new_ring(void) { return calloc(1, sizeof(zp_ring)); }
static zp_queue* new_queue(void) { zp_queue* q = calloc(1, sizeof(zp_queue)); zp_queue_reset(q); return q; }

static void test_slot_allocation(void)
{
    /* Bank = seq % ZP_BANKS (three frame banks, Round 26); query = bank * ZP_QPER + draw. */
    CHECK(ZP_BANKS == 3u);
    CHECK(zp_query_index(0, 0) == 0u);
    CHECK(zp_query_index(0, 5) == 5u);
    CHECK(zp_query_index(1, 0) == ZP_QPER);
    CHECK(zp_query_index(2, 0) == 2u * ZP_QPER);
    CHECK(zp_query_index(2, ZP_QPER - 1u) == ZP_BANKS * ZP_QPER - 1u);
    /* Slices are disjoint: each bank's last draw is below the next bank's first. */
    CHECK(zp_query_index(0, ZP_QPER - 1u) < zp_query_index(1, 0));
    CHECK(zp_query_index(1, ZP_QPER - 1u) < zp_query_index(2, 0));
    /* Out of the slice: no slot, never a neighbour's query. */
    CHECK(zp_query_index(0, ZP_QPER) == ZP_NONE);
    CHECK(zp_query_index(2, 0xFFFFFFFFu) == ZP_NONE);
}

static void test_bank_wrap_and_reset(void)
{
    /* Sequence numbers wrap onto the banks: 3 is bank 0 again, 4 bank 1. */
    CHECK(zp_query_index(3, 7) == zp_query_index(0, 7));
    CHECK(zp_query_index(4, 7) == zp_query_index(1, 7));
    CHECK(zp_query_index(0xFFFFFFFEu, 1) == (0xFFFFFFFEu % ZP_BANKS) * ZP_QPER + 1u);
    CHECK(zp_query_index(0xFFFFFFFFu, 1) == (0xFFFFFFFFu % ZP_BANKS) * ZP_QPER + 1u);

    /* Reset: a fresh queue holds nothing, and a drained queue accepts new reports at the head. */
    zp_queue* q = new_queue();
    zp_ring* R = new_ring();
    zp_report r = { .off = 0x10, .from = 0, .to = 1, .main_mem = 1 };
    sink_t s = {0};
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 0 && s.n == 0);
    zp_ring_put(R, 0, 3);
    CHECK(zp_queue_push(q, &r) == 1);
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);
    CHECK(s.n == 1 && s.value[0] == 3u && s.off[0] == 0x10u);
    /* Reset the queue and the ring (what zp_release does): nothing stale is stored again. */
    zp_queue_reset(q);
    memset(R, 0, sizeof *R);
    s.n = 0;
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 0 && s.n == 0);
    CHECK(R->hi == 0u);
    free(q);
    free(R);
}

static void test_normalisation(void)
{
    /* Scale to a16 = round(s*s*16); 1.0x and below are no change. */
    CHECK(zp_a16_from_scale(1.0) == 16u);
    CHECK(zp_a16_from_scale(0.5) == 16u);
    CHECK(zp_a16_from_scale(1.5) == 36u);
    CHECK(zp_a16_from_scale(2.0) == 64u);
    CHECK(zp_a16_from_scale(3.0) == 144u);

    /* No scale: the count is untouched. */
    CHECK(zp_norm(1234, 16u) == 1234u);
    /* 1.5x: 36 samples per guest pixel -> ceil(n * 16 / 36). */
    CHECK(zp_norm(36, 36u) == 16u);
    CHECK(zp_norm(1, 36u) == 1u);          /* ceil(16/36) */
    CHECK(zp_norm(0, 36u) == 0u);
    /* 2x: 64 samples per guest pixel. */
    CHECK(zp_norm(64, 64u) == 16u);
    CHECK(zp_norm(65, 64u) == 17u);        /* ceil(1040/64) */
    /* 3x: 144 samples per guest pixel. */
    CHECK(zp_norm(144 * 10u, 144u) == 160u);
    /* Monotone: more samples never normalise to fewer. */
    uint64_t prev = 0;
    int mono = 1;
    for (uint64_t n = 0; n < 4096; n++) {
        const uint64_t v = zp_norm(n, 144u);
        if (v < prev) mono = 0;
        prev = v;
    }
    CHECK(mono);
}

static void test_overflow_clamp(void)
{
    CHECK(zp_clamp32(0) == 0u);
    CHECK(zp_clamp32(0xFFFFFFFFull) == 0xFFFFFFFFu);
    CHECK(zp_clamp32(0x100000000ull) == 0xFFFFFFFFu);
    CHECK(zp_clamp32(~(uint64_t)0) == 0xFFFFFFFFu);

    /* A report whose draws sum past 32 bits stores the clamp, not a wrapped value. */
    zp_queue* q = new_queue();
    zp_ring* R = new_ring();
    zp_ring_put(R, 0, 0xFFFFFFF0ull);
    zp_ring_put(R, 1, 0x100ull);
    zp_report r = { .off = 0x20, .from = 0, .to = 2, .main_mem = 0 };
    zp_queue_push(q, &r);
    sink_t s = {0};
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);
    CHECK(s.n == 1 && s.value[0] == 0xFFFFFFFFu);

    /* A huge single count saturates in the 64-bit sum and then clamps. */
    /* Large counts, one below the lost sentinel (~0 is ZP_LOST, never a real count). */
    zp_ring_put(R, 2, 0xFFFFFFFFFFFFFFFEull);
    zp_ring_put(R, 3, 0xFFFFFFFFFFFFFFFEull);
    zp_report r2 = { .off = 0x24, .from = 2, .to = 4, .main_mem = 0 };
    zp_queue_push(q, &r2);
    s.n = 0;
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);
    CHECK(s.n == 1 && s.value[0] == 0xFFFFFFFFu);

    /* Normalising a saturated count keeps the clamp. */
    CHECK(zp_clamp32(zp_norm(0xFFFFFFFFFFFFFFFEull, 144u)) == 0xFFFFFFFFu);
    free(q);
    free(R);
}

static void test_drain_rules(void)
{
    zp_queue* q = new_queue();
    zp_ring* R = new_ring();
    sink_t s = {0};

    /* Two reports in order; the first waits on index 1 (not yet harvested). */
    zp_ring_put(R, 0, 5);
    zp_report a = { .off = 0x30, .from = 0, .to = 2, .main_mem = 1 };
    zp_report b = { .off = 0x34, .from = 2, .to = 3, .main_mem = 1 };
    zp_queue_push(q, &a);
    zp_queue_push(q, &b);
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 0);          /* head waits */
    CHECK(s.n == 0);
    zp_ring_put(R, 2, 7);                                       /* index 1 still missing */
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 0);
    zp_ring_put(R, 1, 4);                                       /* both heads complete, in order */
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 2);
    CHECK(s.n == 2 && s.off[0] == 0x30u && s.value[0] == 9u && s.off[1] == 0x34u && s.value[1] == 7u);

    /* A lost draw: the report keeps its old value (nothing stored) and the queue moves on. */
    s.n = 0;
    zp_ring_put(R, 3, ZP_LOST);
    zp_ring_put(R, 4, 2);
    zp_report c = { .off = 0x38, .from = 3, .to = 4, .main_mem = 0 };
    zp_report d = { .off = 0x3C, .from = 4, .to = 5, .main_mem = 0 };
    zp_queue_push(q, &c);
    zp_queue_push(q, &d);
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);          /* the lost one is not stored */
    CHECK(s.n == 1 && s.off[0] == 0x3Cu && s.value[0] == 2u);

    /* A report with no draws stores 0 (nothing was counted). */
    s.n = 0;
    zp_report e = { .off = 0x40, .from = 5, .to = 5, .main_mem = 0 };
    zp_queue_push(q, &e);
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);
    CHECK(s.n == 1 && s.value[0] == 0u);

    /* A head that never gets its counts is dropped once the ring has moved a full turn past it,
     * so the reports behind it are not blocked forever. */
    s.n = 0;
    zp_report f = { .off = 0x44, .from = 100, .to = 101, .main_mem = 0 };
    zp_queue_push(q, &f);
    zp_report g = { .off = 0x48, .from = 6, .to = 7, .main_mem = 0 };
    zp_ring_put(R, 6, 8);
    zp_queue_push(q, &g);
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 0);          /* head 100 still in flight */
    zp_ring_put(R, 100 + ZP_RING - 1u, 0);                     /* hi moves a full turn past 100 */
    CHECK(zp_queue_drain(q, R, sink_store, &s) == 1);
    CHECK(s.n == 1 && s.off[0] == 0x48u && s.value[0] == 8u);

    free(q);
    free(R);
}

static void test_queue_capacity(void)
{
    zp_queue* q = new_queue();
    zp_report r = { .off = 0, .from = 0, .to = 0, .main_mem = 0 };
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < ZP_PEND + 8u; i++) accepted += (uint32_t)zp_queue_push(q, &r);
    CHECK(accepted == ZP_PEND);
    free(q);
}

int main(void)
{
    test_slot_allocation();
    test_bank_wrap_and_reset();
    test_normalisation();
    test_overflow_clamp();
    test_drain_rules();
    test_queue_capacity();
    if (g_fail) {
        fprintf(stderr, "test_zpass_ring: %d of %d checks FAILED\n", g_fail, g_checks);
        return 1;
    }
    printf("test_zpass_ring: %d checks OK\n", g_checks);
    return 0;
}
