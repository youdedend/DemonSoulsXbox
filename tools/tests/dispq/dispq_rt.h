/* dispq_rt.h - minimal SPU runtime for the Round 51a dispatcher harness (host only, no game code).
 *
 * It models just what the synthetic fixture (spu_recomp_fixture.c) emits: local store, the MFC channels
 * (GET, PUT, GETLLAR, PUTLLC), the dispatch queue wait, the trampoline drain (spu_drain_call), host-call
 * unwind (longjmp back to the driver on halt or on a restart), and indirect dispatch (spu_indirect_branch).
 * The SPU_DIRECT / SPU_RET macros keep the statement shapes of runtime/spu/spu_context.h: a direct transfer
 * returns to the drain loop with the target pending, and a return with host_depth == 0 dispatches gpr[0].
 */
#ifndef DISPQ_RT_H
#define DISPQ_RT_H

#include <setjmp.h>
#include <stdint.h>

/* Round 51b: the runtime names the native pop uses (runtime/spu/spu_context.h, spu_interp.h, spu_lockstep.h). */
#define SPU_THREAD_LOCAL _Thread_local
#define SPU_STATUS_STOPPED_BY_HALT 0x4
#define SPU_LS_SIZE 0x40000u
#define SPU_LS_MASK (SPU_LS_SIZE - 1u)
#define DQ_EA_SIZE 0x40000u
#define DQ_LOG_MAX 262144

/* SPU channel numbers (spu_helpers.h / SPU ISA). */
#define SPU_RdEventStat 0
#define SPU_WrEventAck 2
#define MFC_LSA 16
#define MFC_EAL 17
#define MFC_Size 19
#define MFC_TagID 20
#define MFC_Cmd 21
#define MFC_RdAtomicStat 27

typedef union { uint32_t _u32[4]; uint8_t _u8[16]; } vec128;

typedef struct spu_context spu_context;
typedef void (*spu_fn)(spu_context*);
typedef spu_fn spu_lifted_fn;

struct spu_context {
    vec128 gpr[128];
    uint8_t ls[SPU_LS_SIZE];
    uint32_t pc;
    int32_t image_id;
    int32_t module_img_a00;
    int host_depth;
    int int_enable;
    int status;
    int policy_mode;
    int resident_task;
    int resident_ovl;
    uint32_t event_status;
    uint32_t event_mask;
    uint64_t steps;
    uint32_t mfc_lsa, mfc_eal, mfc_size, mfc_tag, atomic_stat;
    int halted;
    jmp_buf unwind;
};

/* Trace record: tag 'H' handler entry (a = pc), 'M' MFC op (a = cmd, b = EA, c = LSA, d = size),
 * 'P' dispatch-queue poll (a = poll number), 'D' indirect dispatch (a = pc), 'X' handoff to the host
 * (a = pc the image could not run), 'R' drain restart (a = pc, b = expected return pc). */
typedef struct { uint32_t tag, a, b, c, d; } dq_rec;
extern dq_rec g_dq_log[DQ_LOG_MAX];
extern int g_dq_nlog;
extern int g_dq_overflow;
extern uint32_t g_dq_polls;
extern void (*g_dq_on_poll)(spu_context*, uint32_t);
extern uint8_t g_ea[DQ_EA_SIZE];
extern spu_fn g_spu_trampoline_fn;

void dq_log(uint32_t tag, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
void dq_clear_table(void);
void dq_probe(spu_fn f);                       /* records the H count when f is entered by a trampoline drain */

/* Round 51b: the gate and the lifted-function lookup the native pop reads (spu_context.h / spu_interp.h). */
extern volatile int g_spu_direct;             /* -1 unread, 0 off, 1 on */
extern volatile int g_yz_lockstep_on;
extern unsigned g_spu_stack_reset_count;
extern uint8_t g_spu_stack_reset_hint[1024];
extern int g_dq_nh;                           /* 'H' records so far */
extern uint32_t g_dq_probe_hs[8];
extern int g_dq_probe_n;
extern spu_fn g_dq_probe_fn;
void spu_direct_init(void);
spu_lifted_fn spu_lifted_lookup(const spu_context* ctx, uint32_t lsa);
void spu_register_function(uint32_t addr, spu_fn fn);
void spu_recomp_register(void);   /* defined by the fixture */

uint32_t spu_ls_read32(spu_context* ctx, uint32_t a);
void spu_ls_write32(spu_context* ctx, uint32_t a, uint32_t v);
vec128 spu_il(uint32_t v);
vec128 spu_link(uint32_t ret);
void spu_wrch(spu_context* ctx, uint32_t ch, vec128 v);
void spu_wrch_light(spu_context* ctx, uint32_t ch, vec128 v);
vec128 spu_rdch(spu_context* ctx, uint32_t ch);
vec128 spu_rdch_dispq_wait(spu_context* ctx);
void spu_indirect_branch(spu_context* ctx);
void spu_drain_call(spu_context* ctx, uint32_t ret);
void spu_img_restore(spu_context* ctx, int32_t saved);
void spu_trace(spu_context* ctx, uint32_t pc);
_Noreturn void spu_halt(spu_context* ctx);

/* A direct transfer: set pc, leave the target pending for the drain loop, and return. */
#define SPU_DIRECT(ctx, PC, FN) do { (ctx)->pc = (PC); g_spu_trampoline_fn = (FN); return; } while (0)
/* A return through gpr[0]: a host return inside a host call, else a dispatch of gpr[0]. */
#define SPU_RET(ctx) do { (ctx)->pc = (ctx)->gpr[0]._u32[0]; if ((ctx)->host_depth > 0) return; \
                          g_spu_trampoline_fn = spu_indirect_branch; return; } while (0)

#endif /* DISPQ_RT_H */
