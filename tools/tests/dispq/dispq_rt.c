/* dispq_rt.c - the host runtime for dispq_rt.h (Round 51a harness). Deterministic, single-threaded. */
#include "dispq_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

spu_fn g_spu_trampoline_fn;
volatile int g_spu_direct = -1;
volatile int g_yz_lockstep_on;
unsigned g_spu_stack_reset_count;
uint8_t g_spu_stack_reset_hint[1024];
int g_dq_nh;
uint32_t g_dq_probe_hs[8];
int g_dq_probe_n;
spu_fn g_dq_probe_fn;
dq_rec g_dq_log[DQ_LOG_MAX];
int g_dq_nlog;
int g_dq_overflow;
uint32_t g_dq_polls;
void (*g_dq_on_poll)(spu_context*, uint32_t);
uint8_t g_ea[DQ_EA_SIZE];

static struct { uint32_t addr; spu_fn fn; } s_tab[32];
static int s_ntab;

void dq_log(uint32_t tag, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    if (g_dq_nlog >= DQ_LOG_MAX) { g_dq_overflow = 1; return; }
    dq_rec* e = &g_dq_log[g_dq_nlog++];
    e->tag = tag; e->a = a; e->b = b; e->c = c; e->d = d;
}

void dq_clear_table(void) { s_ntab = 0; }

void spu_register_function(uint32_t addr, spu_fn fn)
{
    if (s_ntab < (int)(sizeof s_tab / sizeof s_tab[0])) { s_tab[s_ntab].addr = addr; s_tab[s_ntab].fn = fn; s_ntab++; }
}

static spu_fn lookup(uint32_t pc);

void spu_direct_init(void) { g_spu_direct = 1; }

spu_lifted_fn spu_lifted_lookup(const spu_context* ctx, uint32_t lsa)
{
    (void)ctx;
    return lookup(lsa);
}

void dq_probe(spu_fn f)
{
    if (g_dq_probe_fn && f == g_dq_probe_fn && g_dq_probe_n < 8) g_dq_probe_hs[g_dq_probe_n++] = (uint32_t)g_dq_nh;
}

static spu_fn lookup(uint32_t pc)
{
    for (int i = 0; i < s_ntab; i++)
        if (s_tab[i].addr == pc) return s_tab[i].fn;
    return NULL;
}

uint32_t spu_ls_read32(spu_context* ctx, uint32_t a)
{
    const uint8_t* q = ctx->ls + (a & SPU_LS_MASK);
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | (uint32_t)q[3];
}

void spu_ls_write32(spu_context* ctx, uint32_t a, uint32_t v)
{
    uint8_t* q = ctx->ls + (a & SPU_LS_MASK);
    q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v;
}

static uint32_t ea_r32(uint32_t a)
{
    const uint8_t* q = g_ea + (a & (DQ_EA_SIZE - 1u));
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | (uint32_t)q[3];
}

vec128 spu_il(uint32_t v)
{
    vec128 r;
    for (int i = 0; i < 4; i++) r._u32[i] = v;
    return r;
}

vec128 spu_link(uint32_t ret)
{
    vec128 r;
    memset(&r, 0, sizeof r);
    r._u32[0] = ret & SPU_LS_MASK;   /* preferred word only (spu_helpers.h spu_link) */
    return r;
}

/* MFC command execution. Sizes and LSA/EA are checked; a bad request is logged, not performed. */
static void mfc_exec(spu_context* ctx, uint32_t cmd)
{
    uint32_t sz = ctx->mfc_size;
    uint32_t ea = ctx->mfc_eal & (DQ_EA_SIZE - 1u);
    uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK;
    switch (cmd) {
    case 0x40u:                                   /* GET */
        break;
    case 0x20u:                                   /* PUT */
        break;
    case 0xD0u:                                   /* GETLLAR: one 128-byte line */
        sz = 128u; ea &= ~127u; lsa &= ~127u;
        break;
    case 0xB4u:                                   /* PUTLLC: one 128-byte line, reservation held */
        sz = 128u; ea &= ~127u; lsa &= ~127u;
        break;
    default:
        dq_log(0xEEu, cmd, 0, 0, 0);
        return;
    }
    if (lsa + sz > SPU_LS_SIZE || ea + sz > DQ_EA_SIZE) { dq_log(0xEEu, cmd, ea, lsa, sz); return; }
    switch (cmd) {
    case 0x40u: case 0xD0u:
        memcpy(ctx->ls + lsa, g_ea + ea, sz);
        break;
    case 0x20u:
        memcpy(g_ea + ea, ctx->ls + lsa, sz);
        break;
    default: /* 0xB4 */
        memcpy(g_ea + ea, ctx->ls + lsa, sz);
        ctx->atomic_stat = 0;
        break;
    }
    dq_log('M', cmd, ea, lsa, sz);
}

void spu_wrch(spu_context* ctx, uint32_t ch, vec128 v)
{
    switch (ch) {
    case MFC_LSA: ctx->mfc_lsa = v._u32[0]; return;
    case MFC_EAL: ctx->mfc_eal = v._u32[0]; return;
    case MFC_Size: ctx->mfc_size = v._u32[0]; return;
    case MFC_TagID: ctx->mfc_tag = v._u32[0]; return;
    case MFC_Cmd: mfc_exec(ctx, v._u32[0]); return;
    case SPU_WrEventAck: return;
    default: dq_log(0xEEu, ch, 0, 0, 0); return;
    }
}

void spu_wrch_light(spu_context* ctx, uint32_t ch, vec128 v) { spu_wrch(ctx, ch, v); }

vec128 spu_rdch(spu_context* ctx, uint32_t ch)
{
    vec128 r;
    memset(&r, 0, sizeof r);
    if (ch == MFC_RdAtomicStat) r._u32[0] = ctx->atomic_stat;
    else dq_log(0xEEu, ch, 0, 0, 0);
    return r;
}

/* The dispatch-queue wait: non-zero when the queue in EA has a published command (tail != head). The driver's
 * hook runs first and may publish or halt. */
vec128 spu_rdch_dispq_wait(spu_context* ctx)
{
    vec128 r;
    memset(&r, 0, sizeof r);
    g_dq_polls++;
    dq_log('P', g_dq_polls, 0, 0, 0);
    if (g_dq_on_poll) g_dq_on_poll(ctx, g_dq_polls);
    r._u32[0] = (ea_r32(0x20000u) != ea_r32(0x20004u)) ? 1u : 0u;
    return r;
}

void spu_img_restore(spu_context* ctx, int32_t saved) { ctx->image_id = saved; }

void spu_trace(spu_context* ctx, uint32_t pc)
{
    (void)ctx;
    g_dq_nh++;
    dq_log('H', pc, 0, 0, 0);
}

_Noreturn void spu_halt(spu_context* ctx)
{
    ctx->halted = 1;
    longjmp(ctx->unwind, 1);
}

/* Indirect dispatch: a registered function runs as the next trampoline; anything else is handed back to the
 * host (recorded, then halt). */
void spu_indirect_branch(spu_context* ctx)
{
    spu_fn f = lookup(ctx->pc);
    dq_log('D', ctx->pc, 0, 0, 0);
    if (!f) {
        dq_log('X', ctx->pc, 0, 0, 0);
        spu_halt(ctx);
    }
    g_spu_trampoline_fn = f;
}

/* The host-call drain: run every pending trampoline (a callee's tail chain), then continue the caller if the
 * chain returned to ret. Otherwise restart dispatch at the new pc: unwind to the driver (longjmp value 2). */
void spu_drain_call(spu_context* ctx, uint32_t ret)
{
    while (g_spu_trampoline_fn) {
        spu_fn f = g_spu_trampoline_fn;
        g_spu_trampoline_fn = NULL;
        dq_probe(f);
        ctx->steps++;
        f(ctx);
    }
    if (ctx->pc != ret) {
        dq_log('R', ctx->pc, ret, 0, 0);
        g_spu_trampoline_fn = spu_indirect_branch;
        longjmp(ctx->unwind, 2);
    }
}
