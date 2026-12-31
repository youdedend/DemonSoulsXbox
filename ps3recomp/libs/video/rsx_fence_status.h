#ifndef RSX_FENCE_STATUS_H
#define RSX_FENCE_STATUS_H
#include <stdint.h>
/* D3D12 uses UINT64_MAX as a removal sentinel, not a completed fence. */
static inline int rsx_fence_device_removed(uint64_t completed)
{
    return completed == UINT64_MAX;
}
#endif
