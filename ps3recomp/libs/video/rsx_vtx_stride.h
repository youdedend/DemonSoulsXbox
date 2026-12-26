/* Compact VP vertex strides (Round 30, Task 1).
 *
 * A VP vertex is a run of float4 attribute slots, slot i = ATTRi. The backend used to
 * write all 16 slots (256 B) per vertex, although a draw's vertex program reads only a
 * few attributes (Nexus: 3.47 on average). A draw is put in the smallest bucket whose
 * slot prefix covers every attribute the program reads:
 *
 *   bucket 0: attrs 0..3  -> 4 slots,  stride  64 B
 *   bucket 1: attrs 0..7  -> 8 slots,  stride 128 B
 *   bucket 2: attrs 0..15 -> 16 slots, stride 256 B (the old layout)
 *
 * The mask is the program's exact input mask (rsx_vp_analyze_inputs), so the bucket covers
 * every attribute the vertex shader declares. An inexact analysis gives 0xFFFF: bucket 2.
 *
 * Invariant kept by the backend: the VP vertex-buffer offset is a multiple of 256 at every
 * draw boundary (a compact draw rounds its end up to 256). Every stride divides 256, so the
 * start of a draw is aligned to its stride and BaseVertexLocation = byte_offset / stride is
 * exact. Pure C, no D3D calls: host-tested by tests/vp_index/test_vtx_stride.c. */
#ifndef PS3RECOMP_RSX_VTX_STRIDE_H
#define PS3RECOMP_RSX_VTX_STRIDE_H

#include <stdint.h>

#define RSX_VTX_SLOT_BYTES   16u    /* one float4 attribute slot */
#define RSX_VTX_BUCKETS      3u
#define RSX_VTX_BASE_STRIDE 256u    /* the bucket-2 stride, and the invariant alignment */

/* Bucket from the attribute mask (low 16 bits). */
static inline unsigned rsx_vtx_bucket(uint32_t attr_mask)
{
    const uint32_t m = attr_mask & 0xFFFFu;
    if ((m & 0xFFF0u) == 0) return 0;      /* attrs 0..3 only */
    if ((m & 0xFF00u) == 0) return 1;      /* attrs 0..7 */
    return 2;                              /* any attribute 8..15 */
}

/* Float4 slots per vertex in the bucket: 4, 8, 16. */
static inline unsigned rsx_vtx_slots(unsigned bucket)
{
    return 4u << (bucket > 2u ? 2u : bucket);
}

/* Bytes per vertex in the bucket: 64, 128, 256. */
static inline unsigned rsx_vtx_stride(unsigned bucket)
{
    return rsx_vtx_slots(bucket) * RSX_VTX_SLOT_BYTES;
}

/* Smallest multiple of align (align > 0) that is >= off. */
static inline uint64_t rsx_vtx_align_up(uint64_t off, uint64_t align)
{
    return (off + align - 1u) / align * align;
}

/* 1 when a draw starting at byte_off can index vertices as byte_off / stride. */
static inline int rsx_vtx_aligned(uint64_t byte_off, unsigned stride)
{
    return stride != 0 && byte_off % stride == 0;
}

/* BaseVertexLocation for a draw starting at byte_off (must be aligned to stride). */
static inline int32_t rsx_vtx_base_vertex(uint64_t byte_off, unsigned stride)
{
    return stride ? (int32_t)(byte_off / stride) : 0;
}

#endif /* PS3RECOMP_RSX_VTX_STRIDE_H */
