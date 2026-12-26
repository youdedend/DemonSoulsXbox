/* Raw-byte VCACHE key for indexed strips/fans (Round 32, Task 1).
 *
 * A cache hit on an indexed strip used to need the materialized index sequence, which means
 * reading and byte-swapping every guest index first. This key is computed from the raw guest
 * index bytes (big-endian, exactly as they sit in guest memory) plus everything the expansion
 * reads, so a hit can be taken before anything is materialized.
 *
 * Pure C, no backend state. Tested by tests/vp_index/test_raw_strip_key.c. */
#ifndef PS3RECOMP_RSX_RAW_STRIP_H
#define PS3RECOMP_RSX_RAW_STRIP_H

#include <stdint.h>
#include "rsx_vc_hash.h"

/* Everything other than the bytes that the expansion of one strip/fan depends on. */
typedef struct {
    uint32_t ea;             /* guest address of the first index this draw reads */
    uint32_t sixteen;        /* index width: 1 = 16-bit, 0 = 32-bit */
    uint32_t rst;            /* restart active (rsx_restart_active) */
    uint32_t restart_index;
    uint32_t fan;            /* 1 = fan, 0 = strip */
    uint32_t run_open;       /* carry-in run (rsx_strip_run) */
    uint32_t run_seg;
    uint32_t run_last0;
    uint32_t run_last1;
    uint32_t run_apex;
    uint32_t count;          /* index count of this draw */
} rsx_raw_strip_fields;

/* True when the guest offsets [off_lo, off_hi] map to one linear EA range: the bytes read for
 * this span are then contiguous in guest memory, so one pointer and one length cover them.
 * Both ends must be ordered; a page-split span fails the linear check and takes the fallback. */
static inline int rsx_idx_span_contiguous(uint32_t ea_lo, uint32_t ea_hi,
                                          uint64_t off_lo, uint64_t off_hi)
{
    if (off_hi < off_lo || ea_hi < ea_lo) return 0;
    return (uint64_t)(ea_hi - ea_lo) == off_hi - off_lo;
}

/* Key for the raw index bytes [bytes, bytes + nb) under the fields above. Every field is folded
 * through rsx_vch_step (a bijection in each word), then the bytes are hashed: full loop when
 * `full` is set, otherwise rsx_vc_hash_sampled. */
static inline uint64_t rsx_raw_strip_key(const uint8_t* bytes, uint64_t nb,
                                         const rsx_raw_strip_fields* f, int full)
{
    uint64_t h = 1469598103934665603ull;
    h = rsx_vch_step(h, f->ea);
    h = rsx_vch_step(h, f->sixteen);
    h = rsx_vch_step(h, f->rst);
    h = rsx_vch_step(h, f->restart_index);
    h = rsx_vch_step(h, f->fan);
    h = rsx_vch_step(h, f->run_open);
    h = rsx_vch_step(h, f->run_seg);
    h = rsx_vch_step(h, f->run_last0);
    h = rsx_vch_step(h, f->run_last1);
    h = rsx_vch_step(h, f->run_apex);
    h = rsx_vch_step(h, f->count);
    return full ? rsx_vc_hash_bytes(bytes, nb, h) : rsx_vc_hash_sampled(bytes, nb, h);
}

#endif /* PS3RECOMP_RSX_RAW_STRIP_H */
