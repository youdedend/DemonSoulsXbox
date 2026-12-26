#ifndef PS3RECOMP_RSX_PRESENT_POLICY_H
#define PS3RECOMP_RSX_PRESENT_POLICY_H

static inline int rsx_present_flip_already_rendered(
    unsigned clear_present_count,
    unsigned last_clear_presented_flip,
    unsigned current_flip)
{
    /* current_flip == 0 means flip counting is inactive (boot before the
     * first SetFlip, or a title that never flips): there is no flip identity
     * to deduplicate on, and the main loop's fc==0 branch presents freely to
     * keep the boot window from going blank. */
    return clear_present_count != 0 &&
           current_flip != 0 &&
           last_clear_presented_flip == current_flip;
}

#endif
