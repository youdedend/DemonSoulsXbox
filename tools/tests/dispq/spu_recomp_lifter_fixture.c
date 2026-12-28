/* spu_recomp_lifter_fixture.c - SYNTHETIC dispatcher image in the REAL lifter's shapes (Round 51c). Not game code.
 *
 * The same 15-function chain and the same behavior as spu_recomp_fixture.c, written as tools/spu_lifter.py emits the
 * private TU: names carry the image prefix; brsl and the computed bi are single lines (spu_lifter.py:931 and :975);
 * chunk-merged groups hold their members inline with loc_ labels and the merged-entry check (merge_chunk_groups):
 * 3C90 holds 3D18 inline, C358 holds C438, C490, C408 and C418 inline; the standalone 3D18 and C438..C418 remain.
 */
#include "dispq_rt.h"

void spu_0001_at_0176C200_spu_func_00004808(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004618(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004694(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00005120(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004804(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004958(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_000049C0(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004A08(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00003C90(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00003D18(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_0000C358(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_0000C438(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_0000C490(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_0000C408(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_0000C418(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00003D68(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00004130(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_000129F0(spu_context* ctx);
void spu_0001_at_0176C200_spu_func_00007000(spu_context* ctx);

/* The drain loop: a brsl to 3C90 (bookkeeping), then the queue pop at 4618. */
void spu_0001_at_0176C200_spu_func_00004808(spu_context* ctx) {
    ctx->gpr[0] = spu_link(0x4818); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_00003C90(ctx); spu_drain_call(ctx, 0x4818); ctx->host_depth--; spu_img_restore(ctx, _si); }
    { SPU_DIRECT(ctx, 0x4618, spu_0001_at_0176C200_spu_func_00004618); }
}

/* GETLLAR of queue line 0 into LS 0x13400, then the compare at 4694. */
void spu_0001_at_0176C200_spu_func_00004618(spu_context* ctx) {
    ctx->gpr[54] = spu_il(0x13400u);
    spu_wrch(ctx, MFC_LSA, ctx->gpr[54]);
    ctx->gpr[55] = spu_il(0x20000u);
    spu_wrch(ctx, MFC_EAL, ctx->gpr[55]);
    ctx->gpr[56] = spu_il(128u);
    spu_wrch(ctx, MFC_Size, ctx->gpr[56]);
    ctx->gpr[53] = spu_il(0xD0u);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[53]);
    /* HALT-ASSERT: the reservation line can never read back as all ones (queue line 0 never holds it). */
    if (spu_ls_read32(ctx, 0x13400u) == 0xFFFFFFFFu) { spu_halt(ctx); return; }
    { SPU_DIRECT(ctx, 0x4694, spu_0001_at_0176C200_spu_func_00004694); }
}

/* Compare the cursors, GET the entry line, PUTLLC the queue line, cursor PUT (C358), then the jump table. */
void spu_0001_at_0176C200_spu_func_00004694(spu_context* ctx) {
    ctx->gpr[10]._u32[0] = spu_ls_read32(ctx, 0x13400u);            /* tail */
    ctx->gpr[11]._u32[0] = spu_ls_read32(ctx, 0x13404u);            /* head */
    if (ctx->gpr[10]._u32[0] == ctx->gpr[11]._u32[0]) { SPU_DIRECT(ctx, 0x5120, spu_0001_at_0176C200_spu_func_00005120); }
    ctx->gpr[12]._u32[0] = 0x20080u + 4u * (ctx->gpr[10]._u32[0] & 511u);   /* the entry's EA */
    ctx->gpr[13]._u32[0] = ctx->gpr[12]._u32[0] & ~127u;                    /* its line */
    /* 128-byte GET of the entry line into LS 0x13480. */
    ctx->gpr[14] = spu_il(0x13480u);
    spu_wrch(ctx, MFC_LSA, ctx->gpr[14]);
    ctx->gpr[15] = spu_il(ctx->gpr[13]._u32[0]);
    spu_wrch(ctx, MFC_EAL, ctx->gpr[15]);
    ctx->gpr[16] = spu_il(128u);
    spu_wrch(ctx, MFC_Size, ctx->gpr[16]);
    ctx->gpr[17] = spu_il(0x40u);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[17]);
    ctx->gpr[5]._u32[0] = spu_ls_read32(ctx, 0x13480u + (ctx->gpr[12]._u32[0] & 127u));   /* the command word */
    /* PUTLLC: the queue line with tail + 1 (spu_wrch_light, Fix 111). */
    spu_ls_write32(ctx, 0x13400u, ctx->gpr[10]._u32[0] + 1u);
    ctx->gpr[14] = spu_il(0x13400u);
    spu_wrch(ctx, MFC_LSA, ctx->gpr[14]);
    ctx->gpr[15] = spu_il(0x20000u);
    spu_wrch(ctx, MFC_EAL, ctx->gpr[15]);
    ctx->gpr[16] = spu_il(128u);
    spu_wrch(ctx, MFC_Size, ctx->gpr[16]);
    ctx->gpr[6] = spu_il(180u);
    spu_wrch_light(ctx, MFC_Cmd, ctx->gpr[6]);
    ctx->gpr[2] = spu_rdch(ctx, MFC_RdAtomicStat);
    /* The cursor PUT chain: brsl to C358, then the return to 0x4734. */
    ctx->gpr[0] = spu_link(0x4734); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_0000C358(ctx); spu_drain_call(ctx, 0x4734); ctx->host_depth--; spu_img_restore(ctx, _si); }
    /* Computed jump: the handler for the command word's low 6 bits (the lifter's bi on gpr[2]). */
    ctx->gpr[2]._u32[0] = spu_ls_read32(ctx, 0x13600u + 4u * (ctx->gpr[5]._u32[0] & 63u));
    ctx->pc = ctx->gpr[2]._u32[0]; g_spu_trampoline_fn = spu_indirect_branch; return;
}

/* The idle poll: loop on the queue wait until a command is published, then back to the drain loop. */
void spu_0001_at_0176C200_spu_func_00005120(spu_context* ctx) {
loc_00005120:
    ctx->gpr[2] = spu_rdch_dispq_wait(ctx);
    if (ctx->gpr[2]._u32[0] == 0u) goto loc_00005120;
    { SPU_DIRECT(ctx, 0x4808, spu_0001_at_0176C200_spu_func_00004808); }
}

/* The fall-through entry in front of 4808. */
void spu_0001_at_0176C200_spu_func_00004804(spu_context* ctx) {
    { SPU_DIRECT(ctx, 0x4808, spu_0001_at_0176C200_spu_func_00004808); }
}

/* Command 7: count it, then back to the drain loop. */
void spu_0001_at_0176C200_spu_func_00004958(spu_context* ctx) {
    spu_trace(ctx, 0x4958u);
    spu_ls_write32(ctx, 0x13500u, spu_ls_read32(ctx, 0x13500u) + 1u);
    { SPU_DIRECT(ctx, 0x4808, spu_0001_at_0176C200_spu_func_00004808); }
}

/* Command 8: falls through to 4A08. */
void spu_0001_at_0176C200_spu_func_000049C0(spu_context* ctx) {
    spu_trace(ctx, 0x49C0u);
    spu_ls_write32(ctx, 0x13504u, spu_ls_read32(ctx, 0x13504u) + 1u);
    { SPU_DIRECT(ctx, 0x4A08, spu_0001_at_0176C200_spu_func_00004A08); }
}

void spu_0001_at_0176C200_spu_func_00004A08(spu_context* ctx) {
    spu_trace(ctx, 0x4A08u);
    spu_ls_write32(ctx, 0x13508u, spu_ls_read32(ctx, 0x13508u) + 1u);
    { SPU_DIRECT(ctx, 0x4808, spu_0001_at_0176C200_spu_func_00004808); }
}

/* The bookkeeping call (brsl from 4808), a chunk-merged group: 3D18 is inline (loc_00003D18), no free slot -> 3D68,
   command 35 -> 4130, else the 3D18 tail. */
void spu_0001_at_0176C200_spu_func_00003C90(spu_context* ctx) {
    if (spu_ls_read32(ctx, 0x13384u) <= spu_ls_read32(ctx, 0x13388u)) { SPU_DIRECT(ctx, 0x3D68, spu_0001_at_0176C200_spu_func_00003D68); }
    if ((ctx->gpr[5]._u32[0] & 255u) == 35u) { SPU_DIRECT(ctx, 0x4130, spu_0001_at_0176C200_spu_func_00004130); }
    if (spu_ls_read32(ctx, 0x13390u) == 0xBEEF0001u) goto loc_00003C9C;
    goto loc_00003D18;
/* A brsl to 129F0 from 3C90 at 0x3C9C (not the C438 call): never taken (guard word 0xBEEF0001), kept verbatim. */
loc_00003C9C:
    ctx->gpr[0] = spu_link(0x3CA0); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_000129F0(ctx); spu_drain_call(ctx, 0x3CA0); ctx->host_depth--; spu_img_restore(ctx, _si); }
    goto loc_00003D18;
loc_00003D18:
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ctx->pc = 0x3D18; g_spu_trampoline_fn = spu_0001_at_0176C200_spu_func_00003D18; return; }
    spu_ls_write32(ctx, 0x13510u, spu_ls_read32(ctx, 0x13510u) + 1u);
    SPU_RET(ctx);
}

/* The standalone 3D18 chunk (also a function of its own). */
void spu_0001_at_0176C200_spu_func_00003D18(spu_context* ctx) {
    spu_ls_write32(ctx, 0x13510u, spu_ls_read32(ctx, 0x13510u) + 1u);
    SPU_RET(ctx);
}

/* Cursor PUT, a chunk-merged group: C438, C490, C408 and C418 inline. Part 1 is C358. */
void spu_0001_at_0176C200_spu_func_0000C358(spu_context* ctx) {
    spu_ls_write32(ctx, 0x13700u, spu_ls_read32(ctx, 0x13400u));
    goto loc_0000C438;
loc_0000C438:
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ctx->pc = 0xC438; g_spu_trampoline_fn = spu_0001_at_0176C200_spu_func_0000C438; return; }
    if (spu_ls_read32(ctx, 0x13704u) == 0xDEAD0001u) {
        ctx->gpr[0] = spu_link(0xC48C); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_000129F0(ctx); spu_drain_call(ctx, 0xC48C); ctx->host_depth--; spu_img_restore(ctx, _si); }
    }
    goto loc_0000C490;
loc_0000C490:
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ctx->pc = 0xC490; g_spu_trampoline_fn = spu_0001_at_0176C200_spu_func_0000C490; return; }
    goto loc_0000C408;
loc_0000C408:
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ctx->pc = 0xC408; g_spu_trampoline_fn = spu_0001_at_0176C200_spu_func_0000C408; return; }
    goto loc_0000C418;
loc_0000C418:
    if (ctx->int_enable && (ctx->event_status & ctx->event_mask)) { ctx->pc = 0xC418; g_spu_trampoline_fn = spu_0001_at_0176C200_spu_func_0000C418; return; }
    ctx->gpr[21] = spu_il(0x13700u);
    spu_wrch(ctx, MFC_LSA, ctx->gpr[21]);
    ctx->gpr[22] = spu_il(0x21000u);
    spu_wrch(ctx, MFC_EAL, ctx->gpr[22]);
    ctx->gpr[23] = spu_il(16u);
    spu_wrch(ctx, MFC_Size, ctx->gpr[23]);
    ctx->gpr[24] = spu_il(0x20u);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[24]);
    SPU_RET(ctx);
}

/* Cursor PUT, part 2 (standalone): a host call to 129F0 that never runs in the scenarios (guard word 0xDEAD0001).
   The brsl sits at 0xC488, so the lifter links and drains at 0xC48C (spu_lifter.py: addr + 4). */
void spu_0001_at_0176C200_spu_func_0000C438(spu_context* ctx) {
    if (spu_ls_read32(ctx, 0x13704u) == 0xDEAD0001u) {
        ctx->gpr[0] = spu_link(0xC48C); { int32_t _si = (int32_t)ctx->image_id; ctx->host_depth++; spu_0001_at_0176C200_spu_func_000129F0(ctx); spu_drain_call(ctx, 0xC48C); ctx->host_depth--; spu_img_restore(ctx, _si); }
    }
    SPU_DIRECT(ctx, 0xC490, spu_0001_at_0176C200_spu_func_0000C490);
}

void spu_0001_at_0176C200_spu_func_0000C490(spu_context* ctx) {
    SPU_DIRECT(ctx, 0xC408, spu_0001_at_0176C200_spu_func_0000C408);
}

void spu_0001_at_0176C200_spu_func_0000C408(spu_context* ctx) {
    SPU_DIRECT(ctx, 0xC418, spu_0001_at_0176C200_spu_func_0000C418);
}

/* Cursor PUT, part 3 (standalone): the 16-byte cursor to EA 0x21000, then the return (bi $r0). */
void spu_0001_at_0176C200_spu_func_0000C418(spu_context* ctx) {
    ctx->gpr[21] = spu_il(0x13700u);
    spu_wrch(ctx, MFC_LSA, ctx->gpr[21]);
    ctx->gpr[22] = spu_il(0x21000u);
    spu_wrch(ctx, MFC_EAL, ctx->gpr[22]);
    ctx->gpr[23] = spu_il(16u);
    spu_wrch(ctx, MFC_Size, ctx->gpr[23]);
    ctx->gpr[24] = spu_il(0x20u);
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[24]);
    SPU_RET(ctx);
}

/* Cross-function targets that are not in the 15: the lifter's stubs (computed dispatch to the target). */
void spu_0001_at_0176C200_spu_func_00003D68(spu_context* ctx) { ctx->pc = 0x3D68u; g_spu_trampoline_fn = spu_indirect_branch; return; }
void spu_0001_at_0176C200_spu_func_00004130(spu_context* ctx) { ctx->pc = 0x4130u; g_spu_trampoline_fn = spu_indirect_branch; return; }
void spu_0001_at_0176C200_spu_func_000129F0(spu_context* ctx) { ctx->pc = 0x129F0u; g_spu_trampoline_fn = spu_indirect_branch; return; }

/* A registered external command handler (command 9): counts, then back to the drain loop. */
void spu_0001_at_0176C200_spu_func_00007000(spu_context* ctx) {
    spu_trace(ctx, 0x7000u);
    { SPU_DIRECT(ctx, 0x4808, spu_0001_at_0176C200_spu_func_00004808); }
}

/* The function table the lifter emits (spu_register_function, one per function that has a start address). */
void spu_recomp_register(void) {
    spu_register_function(0x4808u, spu_0001_at_0176C200_spu_func_00004808);
    spu_register_function(0x4618u, spu_0001_at_0176C200_spu_func_00004618);
    spu_register_function(0x4694u, spu_0001_at_0176C200_spu_func_00004694);
    spu_register_function(0x5120u, spu_0001_at_0176C200_spu_func_00005120);
    spu_register_function(0x4804u, spu_0001_at_0176C200_spu_func_00004804);
    spu_register_function(0x4958u, spu_0001_at_0176C200_spu_func_00004958);
    spu_register_function(0x49C0u, spu_0001_at_0176C200_spu_func_000049C0);
    spu_register_function(0x4A08u, spu_0001_at_0176C200_spu_func_00004A08);
    spu_register_function(0x3C90u, spu_0001_at_0176C200_spu_func_00003C90);
    spu_register_function(0x3D18u, spu_0001_at_0176C200_spu_func_00003D18);
    spu_register_function(0xC358u, spu_0001_at_0176C200_spu_func_0000C358);
    spu_register_function(0xC438u, spu_0001_at_0176C200_spu_func_0000C438);
    spu_register_function(0xC490u, spu_0001_at_0176C200_spu_func_0000C490);
    spu_register_function(0xC408u, spu_0001_at_0176C200_spu_func_0000C408);
    spu_register_function(0xC418u, spu_0001_at_0176C200_spu_func_0000C418);
    spu_register_function(0x7000u, spu_0001_at_0176C200_spu_func_00007000);
}
