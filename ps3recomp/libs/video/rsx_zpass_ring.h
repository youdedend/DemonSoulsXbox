/* rsx_zpass_ring.h -- ZPASS occlusion bookkeeping for the D3D12 backend (DES_OCCLUSION).
 *
 * Pure C, header-only, no D3D12 calls: the host test (tests/vp_index/test_zpass_ring.c) builds it
 * on its own. The backend drives it:
 *
 *   producer (FIFO thread)  zp_stamp() gives each recorded draw a global index (tag = index + 1).
 *                           Reports are queued in the bank that recorded them.
 *   render thread           per-bank query slices: query = (bank % ZP_BANKS) * ZP_QPER + draw index.
 *                           After the bank's parity fence completes, the readback is written
 *                           into the ring by global index, and queued reports are summed.
 *
 * A report is the sum over [from, to) of the draws counted since the last clear. A draw that was
 * never drawn counts 0. A report whose draws were lost keeps its old value (the guest reads the
 * previous result), as the Vulkan path does. Samples counted at scale s are normalised back to the
 * 1x guest pixel count by s*s (a16 = round(s*s*16); a16 <= 16 means no change).
 */
#ifndef RSX_ZPASS_RING_H
#define RSX_ZPASS_RING_H

#include <stddef.h>
#include <stdint.h>

#define ZP_QPER   8192u            /* queries per bank: must equal the backend's MAX_DRAWS */
#define ZP_BANKS  3u               /* frame banks (= backend FRAME_COUNT, asserted there) */
#define ZP_NONE   0xFFFFFFFFu      /* no query slot */
#define ZP_RING   65536u           /* per-draw counts by global index (a ring) */
#define ZP_PEND   4096u            /* reports waiting for their counts */
#define ZP_REP    256u             /* reports recorded per bank */
#define ZP_LOST   (~(uint64_t)0)   /* the draw's query never ran */

typedef struct {
    uint32_t off, from, to;
    int      main_mem;
} zp_report;

typedef struct {
    uint64_t val[ZP_RING];
    uint32_t tag[ZP_RING];         /* index + 1 whose count val holds; 0 = empty */
    uint32_t hi;                   /* one past the highest index written */
} zp_ring;

typedef struct {
    zp_report r[ZP_PEND];
    uint32_t  h, t;                /* next free / oldest */
} zp_queue;

/* Slot allocation: the query for draw d of bank seq. ZP_NONE when d is out of the slice. */
static inline uint32_t zp_query_index(uint32_t seq, uint32_t d)
{
    if (d >= ZP_QPER) return ZP_NONE;
    return (seq % ZP_BANKS) * ZP_QPER + d;
}

/* Scale factor of the bank: round(s*s*16); 16 (no change) at or below 1.0x. */
static inline uint32_t zp_a16_from_scale(double scale)
{
    if (!(scale > 1.0)) return 16u;
    double a = scale * scale * 16.0 + 0.5;
    if (a >= 4294967295.0) return 0xFFFFFFFFu;
    return (uint32_t)a;
}

/* Samples at scale back to 1x guest pixels: ceil(n * 16 / a16), saturating. */
static inline uint64_t zp_norm(uint64_t n, uint32_t a16)
{
    if (a16 <= 16u) return n;
    if (n > (~(uint64_t)0 - 15u) / 16u) return ~(uint64_t)0 / a16;   /* saturate before the multiply */
    return (n * 16u + a16 - 1u) / a16;
}

static inline uint32_t zp_clamp32(uint64_t s)
{
    return s > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)s;
}

static inline void zp_ring_put(zp_ring* R, uint32_t g, uint64_t v)
{
    R->val[g % ZP_RING] = v;
    R->tag[g % ZP_RING] = g + 1u;
    if (g + 1u > R->hi) R->hi = g + 1u;
}

/* 1 and *v set when index g is still in the ring; 0 when it was never written or is overwritten. */
static inline int zp_ring_get(const zp_ring* R, uint32_t g, uint64_t* v)
{
    if (R->tag[g % ZP_RING] != g + 1u) return 0;
    *v = R->val[g % ZP_RING];
    return 1;
}

static inline void zp_queue_reset(zp_queue* Q) { Q->h = Q->t = 0; }

static inline int zp_queue_push(zp_queue* Q, const zp_report* rp)
{
    if (Q->h - Q->t >= ZP_PEND) return 0;
    Q->r[Q->h++ % ZP_PEND] = *rp;
    return 1;
}

/* Store every queued report whose draws are all readable, oldest first. store(main_mem, off,
 * value, ctx) receives each stored value. Stops at the first report still waiting for counts.
 * A report waiting on indices the ring can no longer hold (ring.hi has moved a full ring past its
 * start) is dropped as lost, so one stuck draw cannot block every later report. Returns the number
 * of reports stored; lost ones are popped silently. */
typedef void (*zp_store_fn)(int main_mem, uint32_t off, uint32_t value, void* ctx);

static inline uint32_t zp_queue_drain(zp_queue* Q, const zp_ring* R, zp_store_fn store, void* ctx)
{
    uint32_t stored = 0;
    while (Q->t != Q->h) {
        const zp_report* rp = &Q->r[Q->t % ZP_PEND];
        uint64_t sum = 0;
        int lost = 0, waiting = 0;
        uint32_t g = rp->from;
        for (; g != rp->to; g++) {
            uint64_t v;
            if (!zp_ring_get(R, g, &v)) { waiting = 1; break; }
            if (v == ZP_LOST) { lost = 1; continue; }
            sum += v;
            if (sum < v) sum = ~(uint64_t)0;      /* saturate */
        }
        if (waiting) {
            /* Not written yet (the report starts at or past hi), or still in flight: wait. Only a
             * start a full ring behind hi can be overwritten: that one is lost. */
            if (R->hi <= rp->from || R->hi - rp->from < ZP_RING - 1u) return stored;
            lost = 1;
        }
        Q->t++;
        if (lost) continue;                       /* keeps its old value */
        if (store) store(rp->main_mem, rp->off, zp_clamp32(sum), ctx);
        stored++;
    }
    return stored;
}

#endif /* RSX_ZPASS_RING_H */
