/* Calling lifted guest functions from the mod menu on Windows (docs/NOTES.md fix 321).
 *
 * Linux and macOS reference the few lifted functions the menu needs (player lookup func_004142A8, map lookup
 * func_0033BBB8, the lua bindings ...) as WEAK symbols, so that every region's lift still links. A Windows COFF
 * link has no weak symbols, so there the call goes by guest address through the runtime's own dispatcher
 * (ps3_indirect_call: CTR = the address, the registered lifted function runs, the trampoline is drained). The
 * caller still sets r1 / r2 / r3.. and LR itself, exactly as it does for a direct call; the menu is US-disc only
 * and checks the TOC before it turns on, so the addresses are the US ones.
 *
 *   mm_thunk<0x4142A8> is a ppu_context* function pointer that calls guest address 0x4142A8. */
#ifndef DS_MODMENU_GUEST_H
#define DS_MODMENU_GUEST_H
#ifdef _WIN32
#include <stdint.h>
#include "ppu_recomp.h"
extern "C" void ps3_indirect_call(ppu_context* ctx);
template <uint32_t ADDR> void mm_thunk(ppu_context* ctx) { ctx->ctr = ADDR; ps3_indirect_call(ctx); }
#endif
#endif
