/*
 * xbox/ci_stub_recomp/ppu_recomp.h -- CI-only stub of the lifter's generated
 * ppu_recomp.h for Demon's Souls Recomp.
 *
 * The real ppu_recomp.h is generated per-game by tools/ppu_lifter.py and lives
 * in project/recompiled/. That output is hundreds of lifted TUs and is not
 * committed to this repo (it is produced by the lifter, not by the port). For
 * the UWP CI job we need the project/ CMakeLists to configure, compile and
 * link the ENTIRE ps3recomp_runtime + project/ + xbox/XboxShell.cpp + xbox/
 * uwp_fs.c without the lifted game code, so this stub supplies exactly the
 * declarations the scaffold sources (ppu_loader.cpp, ppu_hle.cpp, ppu_fs.cpp,
 * ppu_sysprx.cpp, main.cpp, stubs.cpp) pull from ppu_recomp.h -- and nothing
 * else. The companion ci_stub_recomp.c defines the (empty) function_table that
 * ppu_loader.cpp's ppu_recomp_register() iterates.
 *
 * This is NOT used by any real build. The real build points -DRECOMP_DIR= at
 * the lifter's output and gets the full header + lifted sources from there.
 */
#pragma once

#include <stdint.h>
#include <string.h>

/* Guest memory barriers: the lowering of sync/lwsync/eieio/isync/ptesync.
 * Same definition as the lifter's FENCE_PREAMBLE -- x86-64 emits no
 * instruction for acquire/release/acq_rel. */
#ifndef PPU_FENCE
#  ifdef __cplusplus
#    include <atomic>
#    define PPU_FENCE(o) std::atomic_thread_fence(std::memory_order_##o)
#  else
#    include <stdatomic.h>
#    define PPU_FENCE(o) atomic_thread_fence(memory_order_##o)
#  endif
#endif

/* 128-bit vector register for VMX/AltiVec. */
typedef union {
    uint8_t  b[16];
    uint16_t h[8];
    uint32_t w[4];
    uint64_t d[2];
    float    f[4];
} ppu_vr;

/* Field order and types match runtime/ppu/ppu_context.h exactly. */
typedef struct ppu_context {
    uint64_t gpr[32];
    double   fpr[32];
#ifdef _MSC_VER
    __declspec(align(16)) ppu_vr vr[32];
#else
    ppu_vr   vr[32] __attribute__((aligned(16)));
#endif
    uint32_t cr;
    uint64_t lr;
    uint64_t ctr;
    uint32_t xer;
    uint32_t fpscr;
    uint32_t vscr;
    uint64_t cia;
    uint64_t thread_id;
    uint64_t reserve_addr;
    uint64_t reserve_value;
    int      reserve_valid;
    uint32_t vrsave;
} ppu_context;

/* The lifter-emitted function table: one entry per lifted PPU function.
 * Declared here; defined (empty) in ci_stub_recomp.c. */
typedef struct {
    uint64_t    addr;
    void (*func)(ppu_context*);
    const char* name;
} func_entry;

/* Defined in ci_stub_recomp.c, a C TU, and referenced from C++ TUs
 * (ppu_loader.cpp, stubs.cpp). At C++ linkage the two never meet at link time,
 * hence "undefined symbol: function_table" -- the real lifter header emits
 * these inside its extern "C" block. */
#ifdef __cplusplus
extern "C" {
#endif
extern const func_entry function_table[];
extern const uint64_t   function_table_count;
#ifdef __cplusplus
}
#endif
/* Memory access helpers (provided by the runtime / ppu_loader.cpp). */
#ifdef __cplusplus
extern "C" {
#endif
uint8_t  vm_read8 (uint64_t addr);
uint16_t vm_read16(uint64_t addr);
uint32_t vm_read32(uint64_t addr);
uint64_t vm_read64(uint64_t addr);
void     vm_write8 (uint64_t addr, uint8_t  val);
void     vm_write16(uint64_t addr, uint16_t val);
void     vm_write32(uint64_t addr, uint32_t val);
void     vm_write64(uint64_t addr, uint64_t val);
int      ppu_stwcx32(uint64_t addr, uint32_t expected, uint32_t val);
int      ppu_stdcx64(uint64_t addr, uint64_t expected, uint64_t val);
#ifdef __cplusplus
}
#endif

/* Inline guest-load/store fast paths. The scaffold declares PPU_NO_INLINE_LOADS
 * / PPU_NO_INLINE_STORES and provides its own out-of-line versions, so these
 * are not needed here, but the real header carries them and other lifted code
 * may reference the externs. */
/*
 * These four are defined by C TUs (host/host_main.c and host/host_stubs.c) and
 * the real lifter header declares them inside its extern "C" block. Declaring
 * them at C++ linkage here made project/main.cpp's own definition inside
 * extern "C" a conflict -- "declaration of 'vm_base' has a different language
 * linkage" -- only under this CI stub, so match the real header exactly.
 */
#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t*  vm_base;
extern int       vm_inline_ok;
extern int       vm_inline_st_ok;
extern uint32_t  ppu_vm_size;
extern uint32_t  ppu_hle_inject_base;
#ifdef __cplusplus
}
#endif

/* The lifter's HEADER_PREAMBLE (tools/ppu_lifter.py) also bakes in PPU_THREAD_LOCAL and the 16-byte raw
 * vector load/store used by the lifted VMX code, and project/ds_modmenu_world.cpp calls vm_raw_ld16. The stub
 * carries the same names: the qualifier exactly, the raw helpers as a plain memcpy through vm_base (the real
 * header uses relaxed atomic word accesses; nothing in CI runs guest code, so the copy is equivalent here). */
#ifndef PPU_THREAD_LOCAL
#  ifdef _MSC_VER
#    define PPU_THREAD_LOCAL __declspec(thread)
#  else
#    define PPU_THREAD_LOCAL __thread
#  endif
#endif
static inline void vm_raw_ld16(void* dst, uint64_t ea) { memcpy(dst, vm_base + (uint32_t)ea, 16); }
static inline void vm_raw_st16(uint64_t ea, const void* src) { memcpy(vm_base + (uint32_t)ea, src, 16); }
