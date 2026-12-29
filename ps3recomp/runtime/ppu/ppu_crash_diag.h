/* ppu_crash_diag.h -- the guest-context line of the crash log (Round 55, Task 1A).
 *
 * ppu_crash_diag_format is pure: no heap, no locks, no CRT stream calls, nothing but snprintf into the caller's
 * buffer. ppu_loader.cpp (ppu_crash_diag_line) feeds it the thread-local guest context; the host test
 * (runtime/ppu/tests/test_crash_diag.c) feeds it values directly.
 *
 * Returns the number of bytes written into out (excluding the NUL), or 0 on bad arguments. */
#ifndef PPU_CRASH_DIAG_H
#define PPU_CRASH_DIAG_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

static inline int ppu_crash_diag_format(char* out, size_t cap, int have_ctx, uint64_t tid, uint64_t cia,
                                        uint64_t lr, const uint32_t r[4], const void* vm_base, const char* caller)
{
    if (!out || cap == 0) return 0;
    int n;
    if (have_ctx) {
        n = snprintf(out, cap,
            "guest_tid=%llu cia=0x%08llX lr=0x%08llX r3=0x%08X r4=0x%08X r5=0x%08X r6=0x%08X vm_base=%p caller=%s",
            (unsigned long long)tid, (unsigned long long)cia, (unsigned long long)lr,
            (unsigned)r[0], (unsigned)r[1], (unsigned)r[2], (unsigned)r[3],
            vm_base, caller ? caller : "?");
    } else {
        n = snprintf(out, cap, "guest=none vm_base=%p", vm_base);
    }
    if (n < 0) return 0;
    return (size_t)n < cap ? n : (int)(cap - 1);
}

#endif /* PPU_CRASH_DIAG_H */
