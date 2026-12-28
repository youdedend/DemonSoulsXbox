/* dispq_driver.c - the nine Round 51a scenarios over the synthetic dispatcher (spu_recomp_fixture.c).
 *
 * Each scenario resets the machine, publishes commands into the EA queue, runs the image from 4808 until it halts
 * (a poll limit, or a handoff to the host), and checks the handler order, the poll count, the handoff pc, the tail
 * and (where stated) the MFC op count. Then it prints a digest over local store, the queue and cursor memory, the
 * registers the image uses, pc, and the whole trace. Round 51b compares the native path's digest to these.
 *
 * Round 51b: the same driver builds against the native pop (spu_recomp_native.c, generated from the fixture by
 * tools/spu_opt.py pass_dispq_native, built with -DDQ_NATIVE_BUILD). The lifted build checks the full digests against the
 * 51a goldens. The native build cannot (its dispatch records differ by design), so it checks the observable state
 * (obs: queue and cursor memory, the handler sequence, polls, handoff pc, tail), and the trace without 'D' records (trace).
 * The gate-closed run is the lifted run in either build, so its full digest must equal the same-line golden.
 *
 * Exit status 0 only when every scenario passes. Output: one PASS or FAIL line per scenario.
 */
#include "dispq_rt.h"

/* Round 51c: the lifter-shape fixture names its functions with the image prefix (spu_recomp_lifter_fixture.c). */
#ifdef DQ_LIFTER_SHAPE
#define spu_func_00004808 spu_0001_at_0176C200_spu_func_00004808
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static spu_context s_ctx;
static int s_fail;

typedef struct {
    uint32_t handled[512];
    int nhandled;
    uint32_t polls;
    uint32_t handoff;
    uint32_t tail;
    int nmfc;
    int halted;
    uint64_t digest;
    uint64_t obs;
    uint64_t trace;
    int nd;
} dq_res;

/* The 51a lifted-path digests (full digest, all records and registers). Gate-closed repeats the same-line digest. */
static const uint64_t k_golden[9] = {
    0x5336c9ef0259e920ull, 0x7a12a2cde2014482ull, 0x1dc559631a9de15cull, 0x83b19d82c6e6000aull,
    0x2aeb04be4a4821beull, 0x426cad29f490e3b7ull, 0x3a21f94ec041a94dull, 0x4017bfbedbebd849ull,
    0x5336c9ef0259e920ull,
};
#ifdef DQ_NATIVE_BUILD
#define DQ_GOLD(k) 0
#else
#define DQ_GOLD(k) k_golden[k]
#endif
void spu_func_00004808(spu_context* ctx);

static void ea_w32(uint32_t a, uint32_t v)
{
    uint8_t* q = g_ea + (a & (DQ_EA_SIZE - 1u));
    q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v;
}

static uint32_t ea_r32(uint32_t a)
{
    const uint8_t* q = g_ea + (a & (DQ_EA_SIZE - 1u));
    return ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) | ((uint32_t)q[2] << 8) | (uint32_t)q[3];
}

static uint64_t fnv(uint64_t h, const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

/* The registers the image reads or writes (the lifter's gpr numbers in spu_recomp_fixture.c). */
static const int k_regs[] = { 0, 2, 5, 6, 10, 11, 12, 13, 14, 15, 16, 17, 21, 22, 23, 24, 53, 54, 55, 56 };

static void reset_machine(void)
{
    memset(s_ctx.gpr, 0, sizeof s_ctx.gpr);
    memset(s_ctx.ls, 0, SPU_LS_SIZE);
    memset(g_ea, 0, sizeof g_ea);
    s_ctx.pc = 0;
    s_ctx.image_id = 1;
    s_ctx.module_img_a00 = 0;
    s_ctx.host_depth = 0;
    s_ctx.int_enable = 0;
    s_ctx.event_status = 0;
    s_ctx.event_mask = 0;
    s_ctx.steps = 0;
    s_ctx.mfc_lsa = s_ctx.mfc_eal = s_ctx.mfc_size = s_ctx.mfc_tag = s_ctx.atomic_stat = 0;
    s_ctx.halted = 0;
    g_dq_nlog = 0;
    g_dq_overflow = 0;
    g_dq_polls = 0;
    g_dq_on_poll = NULL;
    g_spu_trampoline_fn = NULL;
    g_dq_nh = 0;
    g_dq_probe_n = 0;
    g_dq_probe_fn = spu_func_00004808;
    /* The no-free-slot pair (3C90 compares them): free by default. */
    spu_ls_write32(&s_ctx, 0x13384u, 0x100u);
    spu_ls_write32(&s_ctx, 0x13388u, 0x10u);
    /* The handler table: everything to the registered external handler 7000 (command 9), then 7 and 8 and 0x23. */
    for (uint32_t i = 0; i < 64u; i++) spu_ls_write32(&s_ctx, 0x13600u + 4u * i, 0x7000u);
    spu_ls_write32(&s_ctx, 0x13600u + 4u * 7u, 0x4958u);
    spu_ls_write32(&s_ctx, 0x13600u + 4u * 8u, 0x49C0u);
    spu_ls_write32(&s_ctx, 0x13600u + 4u * 0x23u, 0x4130u);
    dq_clear_table();
    spu_recomp_register();
}

/* Publish n command words at queue indices tail .. tail+n-1 and set the head. */
static void publish(uint32_t tail, const uint32_t* cmds, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) ea_w32(0x20080u + 4u * ((tail + i) & 511u), cmds[i]);
    ea_w32(0x20000u, tail);
    ea_w32(0x20004u, tail + n);
}

/* Run from 4808 until a halt. Returns 1 when halted (a poll limit or a host handoff). */
static int run_from_4808(void)
{
    s_ctx.pc = 0x4808u;
    s_ctx.halted = 0;
    s_ctx.host_depth = 0;
    g_spu_trampoline_fn = spu_indirect_branch;
    if (setjmp(s_ctx.unwind) != 0) {
        if (s_ctx.halted) return 1;
        s_ctx.host_depth = 0;                 /* a drain restart: the host frames are gone */
    }
    for (;;) {
        spu_fn f = g_spu_trampoline_fn;
        if (!f) break;
        g_spu_trampoline_fn = NULL;
        dq_probe(f);
        s_ctx.steps++;
        f(&s_ctx);
    }
    return s_ctx.halted;
}

static void collect(dq_res* r)
{
    memset(r, 0, sizeof *r);
    for (int i = 0; i < g_dq_nlog; i++) {
        const dq_rec* e = &g_dq_log[i];
        if (e->tag == 'H') { if (r->nhandled < 512) r->handled[r->nhandled++] = e->a; }
        else if (e->tag == 'X') { if (!r->handoff) r->handoff = e->a; }
        else if (e->tag == 'M') r->nmfc++;
        else if (e->tag == 'D') r->nd++;
    }
    r->polls = g_dq_polls;
    r->tail = ea_r32(0x20000u);
    r->halted = s_ctx.halted;

    uint64_t h = 1469598103934665603ull;
    h = fnv(h, s_ctx.ls + 0x13000u, 0x1000u);
    h = fnv(h, g_ea + 0x20000u, 0x1100u);
    for (size_t k = 0; k < sizeof k_regs / sizeof k_regs[0]; k++) h = fnv(h, s_ctx.gpr[k_regs[k]]._u8, 16);
    h = fnv(h, &s_ctx.pc, sizeof s_ctx.pc);
    h = fnv(h, &s_ctx.host_depth, sizeof s_ctx.host_depth);
    h = fnv(h, g_dq_log, (size_t)g_dq_nlog * sizeof g_dq_log[0]);
    r->digest = h;

    uint64_t o = 1469598103934665603ull;     /* observable state */
    o = fnv(o, g_ea + 0x20000u, 0x1100u);
    o = fnv(o, s_ctx.ls + 0x13400u, 4u);      /* the tail word; the head copy is a cache, refreshed by the next GETLLAR */
    o = fnv(o, s_ctx.ls + 0x13480u, 0x80u);
    o = fnv(o, s_ctx.ls + 0x13500u, 0x300u);
    o = fnv(o, &s_ctx.pc, sizeof s_ctx.pc);
    o = fnv(o, &s_ctx.host_depth, sizeof s_ctx.host_depth);
    o = fnv(o, r->handled, (size_t)r->nhandled * sizeof r->handled[0]);
    o = fnv(o, &r->polls, sizeof r->polls);
    o = fnv(o, &r->handoff, sizeof r->handoff);
    o = fnv(o, &r->halted, sizeof r->halted);
    o = fnv(o, &r->tail, sizeof r->tail);
    r->obs = o;

    uint64_t t = 1469598103934665603ull;     /* every record but the dispatches */
    for (int i = 0; i < g_dq_nlog; i++)
        if (g_dq_log[i].tag != 'D') t = fnv(t, &g_dq_log[i], sizeof g_dq_log[i]);
    r->trace = t;
}

/* A scenario's expectations. nmfc < 0 and digest_want == 0 mean "not checked". */
static void check(const char* name, const dq_res* r, const uint32_t* seq, int nseq, uint32_t polls,
                  uint32_t handoff, uint32_t tail, int nmfc, uint64_t digest_want)
{
    int ok = !g_dq_overflow && r->halted && r->nhandled == nseq && r->polls == polls &&
             r->handoff == handoff && r->tail == tail;
    for (int i = 0; ok && i < nseq; i++) ok = r->handled[i] == seq[i];
    if (nmfc >= 0) ok = ok && r->nmfc == nmfc;
    if (digest_want) ok = ok && r->digest == digest_want;
    printf("%s dispq %s: handled=%d polls=%u handoff=0x%05X tail=%u mfc=%d nd=%d obs=%016llx trace=%016llx digest=%016llx\n",
           ok ? "PASS" : "FAIL", name, r->nhandled, (unsigned)r->polls, (unsigned)r->handoff, (unsigned)r->tail,
           r->nmfc, r->nd, (unsigned long long)r->obs, (unsigned long long)r->trace, (unsigned long long)r->digest);
    if (!ok) s_fail++;
}

/* Hooks. */
static void halt_at_5(spu_context* ctx, uint32_t p) { if (p >= 5u) spu_halt(ctx); }
static void idle_then_publish(spu_context* ctx, uint32_t p)
{
    if (p == 100u) { const uint32_t c[1] = { 7u }; publish(0u, c, 1u); }
    if (p >= 105u) spu_halt(ctx);
}

static void scen_same_line_batch(void)
{
    reset_machine();
    const uint32_t c[3] = { 7u, 7u, 7u };
    publish(0u, c, 3u);
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[3] = { 0x4958u, 0x4958u, 0x4958u };
    check("same-line-batch", &r, want, 3, 5u, 0u, 3u, -1, DQ_GOLD(0));
}

static void scen_cmd8_chain(void)
{
    reset_machine();
    const uint32_t c[2] = { 8u, 8u };
    publish(0u, c, 2u);
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[4] = { 0x49C0u, 0x4A08u, 0x49C0u, 0x4A08u };
    check("cmd8-chain", &r, want, 4, 5u, 0u, 2u, -1, DQ_GOLD(1));
}

static void scen_cross_line(void)
{
    reset_machine();
    const uint32_t c[5] = { 7u, 8u, 7u, 8u, 7u };
    publish(30u, c, 5u);                       /* ring indices 30..34: slots 30, 31 in line 0x20080, 32.. in 0x20100 */
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[7] = { 0x4958u, 0x49C0u, 0x4A08u, 0x4958u, 0x49C0u, 0x4A08u, 0x4958u };
    check("cross-line", &r, want, 7, 5u, 0u, 35u, -1, DQ_GOLD(2));
}

static void scen_rare_35(void)
{
    reset_machine();
    const uint32_t c[1] = { 0x9023u };         /* command 35 */
    publish(0u, c, 1u);
    run_from_4808();
    dq_res r; collect(&r);
    check("rare-35", &r, NULL, 0, 0u, 0x4130u, 1u, -1, DQ_GOLD(3));
}

static void scen_no_free_slot(void)
{
    reset_machine();
    spu_ls_write32(&s_ctx, 0x13384u, 0x10u);   /* LS[0x13384] <= LS[0x13388]: no free slot */
    spu_ls_write32(&s_ctx, 0x13388u, 0x20u);
    const uint32_t c[1] = { 7u };
    publish(0u, c, 1u);
    run_from_4808();
    dq_res r; collect(&r);
    check("no-free-slot", &r, NULL, 0, 0u, 0x3D68u, 0u, 0, DQ_GOLD(4));
}

static void scen_burst(void)
{
    reset_machine();
    uint32_t c[300];
    for (uint32_t i = 0; i < 300u; i++) c[i] = 7u;
    publish(0u, c, 300u);
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    static uint32_t want[300];
    for (uint32_t i = 0; i < 300u; i++) want[i] = 0x4958u;
    check("burst-300", &r, want, 300, 5u, 0u, 300u, -1, DQ_GOLD(5));
#ifdef DQ_NATIVE_BUILD
    if (!(getenv("DES_DISPQ_NATIVE") && getenv("DES_DISPQ_NATIVE")[0] == '0')) {
    /* Native: the drain loop gets the image back once per DES_DISPQ_BURST commands: the probes are the start (H = 0) and
     * the one burst handoff (H = 256); the second activation finishes the 44 commands and the idle polls. */
    if (g_dq_probe_n == 2 && g_dq_probe_hs[0] == 0u && g_dq_probe_hs[1] == 256u)
        printf("PASS handoff dispq burst-300 native: handoff at H=256, probes=%d\n", g_dq_probe_n);
    else { printf("FAIL handoff dispq burst-300 native: probes=%d h1=%u\n", g_dq_probe_n, (unsigned)g_dq_probe_hs[1]); s_fail++; }
    }
#endif
}

static void scen_idle_then_publish(void)
{
    reset_machine();
    g_dq_on_poll = idle_then_publish;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[1] = { 0x4958u };
    check("idle-100-then-publish", &r, want, 1, 105u, 0u, 1u, -1, DQ_GOLD(6));
}

static void scen_external_handler(void)
{
    reset_machine();
    const uint32_t c[1] = { 0x0009u };         /* command 9: the table's external handler, 7000 */
    publish(0u, c, 1u);
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[1] = { 0x7000u };
    check("external-indirect-7000", &r, want, 1, 5u, 0u, 1u, -1, DQ_GOLD(7));
}

static void scen_gate_closed(void)
{
    /* The native gate (g_spu_direct, steps, interrupts, lockstep, stack hint) does not exist in the lifted image:
     * the closed-gate run must be the lifted run, bit for bit. */
    reset_machine();
    s_ctx.int_enable = 1;
    const uint32_t c[3] = { 7u, 7u, 7u };
    publish(0u, c, 3u);
    g_dq_on_poll = halt_at_5;
    run_from_4808();
    dq_res r; collect(&r);
    const uint32_t want[3] = { 0x4958u, 0x4958u, 0x4958u };
    check("gate-closed", &r, want, 3, 5u, 0u, 3u, -1, k_golden[8]);
}

int main(void)
{
    scen_same_line_batch();
    scen_cmd8_chain();
    scen_cross_line();
    scen_rare_35();
    scen_no_free_slot();
    scen_burst();
    scen_idle_then_publish();
    scen_external_handler();
    scen_gate_closed();
    if (s_fail) { printf("dispq_driver: FAIL (%d)\n", s_fail); return 1; }
#ifdef DQ_NATIVE_BUILD
    printf("dispq_driver: PASS (9 scenarios, native path)\n");
#else
    printf("dispq_driver: PASS (9 scenarios, lifted path)\n");
#endif
    return 0;
}
