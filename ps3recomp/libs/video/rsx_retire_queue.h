/* rsx_retire_queue.h - fence-tracked deferred COM release (Round 44). Pure C, no D3D12 headers.
 *
 * A COM object the GPU may still be reading is not released at once: it is pushed here with the fence value that
 * marks the last GPU work that could touch it. rsx_retire_drain() releases every entry whose fence has completed.
 *
 *  - Fixed ring of RSX_RETIRE_CAP entries. push returns 0 when full (the caller then has to wait and drain_all).
 *  - push(NULL) is a no-op that returns 1 (nothing to keep alive).
 *  - drain releases every entry with fence <= completed and keeps the rest IN ORDER (stable compaction), so an
 *    out-of-order fence cannot hold back a later entry that is already complete.
 *  - drain_all releases everything in FIFO order (shutdown, or a full ring after the GPU is idle).
 *  - release_cb may be NULL: the entries are then dropped without a call. */
#ifndef RSX_RETIRE_QUEUE_H
#define RSX_RETIRE_QUEUE_H

#include <stdint.h>
#include <stddef.h>

#define RSX_RETIRE_CAP 4096u   /* Round 45: was 512; a 7,000-draw frame could exceed 512 open-frame retirements */

typedef void (*rsx_retire_release_fn)(void* obj);

typedef struct {
    void*    obj;
    uint64_t fence;
} RsxRetireEntry;

typedef struct {
    RsxRetireEntry e[RSX_RETIRE_CAP];
    unsigned head;    /* index of the oldest entry */
    unsigned count;   /* entries held */
} RsxRetireQueue;

static inline void rsx_retire_init(RsxRetireQueue* q)
{
    q->head = 0;
    q->count = 0;
}

static inline int rsx_retire_push(RsxRetireQueue* q, void* obj, uint64_t fence)
{
    if (!obj) return 1;
    if (q->count >= RSX_RETIRE_CAP) return 0;
    unsigned tail = (q->head + q->count) % RSX_RETIRE_CAP;
    q->e[tail].obj = obj;
    q->e[tail].fence = fence;
    q->count++;
    return 1;
}

/* Releases every entry with fence <= completed_fence. Returns how many were released. */
static inline unsigned rsx_retire_drain(RsxRetireQueue* q, uint64_t completed_fence, rsx_retire_release_fn release_cb)
{
    unsigned released = 0, kept = 0;
    const unsigned n = q->count;
    for (unsigned i = 0; i < n; i++) {
        const unsigned src = (q->head + i) % RSX_RETIRE_CAP;
        RsxRetireEntry ent = q->e[src];
        if (ent.fence <= completed_fence) {
            if (release_cb) release_cb(ent.obj);
            released++;
        } else {
            q->e[(q->head + kept) % RSX_RETIRE_CAP] = ent;   /* compact in place, order kept */
            kept++;
        }
    }
    q->count = kept;
    return released;
}

/* Fence value of an entry that is not yet tied to submitted GPU work. A pending entry is never released by
 * rsx_retire_drain (its fence is never <= a completed value) and is stamped by rsx_retire_stamp_pending(). */
#define RSX_RETIRE_PENDING UINT64_MAX

/* Gives every pending entry the fence value of the command list that will use it. Call with the value of the
 * signal issued AFTER that list is executed: that signal is the first one that covers the list. Returns the count. */
static inline unsigned rsx_retire_stamp_pending(RsxRetireQueue* q, uint64_t fence)
{
    unsigned n = 0;
    for (unsigned i = 0; i < q->count; i++) {
        RsxRetireEntry* ent = &q->e[(q->head + i) % RSX_RETIRE_CAP];
        if (ent->fence == RSX_RETIRE_PENDING) { ent->fence = fence; n++; }
    }
    return n;
}

/* Number of entries still pending (not yet stamped). */
static inline unsigned rsx_retire_pending_count(const RsxRetireQueue* q)
{
    unsigned n = 0;
    for (unsigned i = 0; i < q->count; i++)
        if (q->e[(q->head + i) % RSX_RETIRE_CAP].fence == RSX_RETIRE_PENDING) n++;
    return n;
}

/* Releases everything, FIFO. Returns how many were released. */
static inline unsigned rsx_retire_drain_all(RsxRetireQueue* q, rsx_retire_release_fn release_cb)
{
    const unsigned n = q->count;
    for (unsigned i = 0; i < n; i++) {
        const unsigned src = (q->head + i) % RSX_RETIRE_CAP;
        if (release_cb) release_cb(q->e[src].obj);
    }
    q->head = 0;
    q->count = 0;
    return n;
}

#endif /* RSX_RETIRE_QUEUE_H */
