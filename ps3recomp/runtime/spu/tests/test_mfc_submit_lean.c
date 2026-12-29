/* test_mfc_submit_lean.c - mfc_submit_lean (spu_dma.h, fix 119) against mfc_submit. Host test, no game.
 *
 * For every covered command (GET/GETB/GETF, PUT/PUTB/PUTF, BARRIER/EIEIO/SYNC) the lean path must leave the same
 * guest memory, local store and tag-completion state as mfc_submit does on an identical starting state. The lean
 * path returns 1 when it handled the command; mfc_submit's return value is not compared (the caller ignores it
 * on the handled path). Excluded commands (list forms, POISON-range PUTs, 368-byte GETs, the wws-batch GET at
 * 0xC00 in image 2, size/alignment/LS/EA/page failures) must return 0 and change nothing.
 *
 * Build (ASan + UBSan, -Werror; from the repository root):
 *   cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *      -Wno-unused-parameter -Wno-misleading-indentation -Wno-unused-variable -Wno-unused-function \
 *      -I ps3recomp/include -I ps3recomp/runtime/spu -I ps3recomp/runtime/platform \
 *      ps3recomp/runtime/spu/tests/test_mfc_submit_lean.c ps3recomp/runtime/platform/win32_compat.c \
 *      -lpthread -lm -o /tmp/test_mfc_submit_lean
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../spu_dma.h"

#define MEM_SIZE 0x80000u

static uint8_t g_mem[MEM_SIZE];
static uint8_t g_mem_snap[MEM_SIZE];
uint8_t* vm_base = g_mem;
uint8_t g_vm_page_bitmap[65536 / 8];
int g_cri_video_dma;
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
uint32_t g_barrier_sync_watch;
void (*g_spu_put_hook)(uint32_t, uint32_t);
void* volatile g_sn_defer_ctx;
volatile unsigned g_sn_defer;
unsigned long long ps3_ms_now(void) { return 0; }
unsigned spu_sn_defer_ticks(void) { return 0; }
unsigned* spu_ls_watch_list(int* n) { *n = 0; return NULL; }
void spu_overlay_note_get(spu_context* c, uint32_t ea, const uint8_t* p, uint32_t n)
{ (void)c; (void)ea; (void)p; (void)n; }
int spu_coh_is_reserved(uint32_t ea) { (void)ea; return 0; }
void spu_coh_notify_write(uint32_t ea) { (void)ea; }
void spu_coh_notify_write_except(uint32_t ea, const void* c) { (void)ea; (void)c; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockguard_check(spu_context* c, uint32_t ea, const uint8_t* p, uint32_t n, const char* what)
{ (void)c; (void)ea; (void)p; (void)n; (void)what; }
void spu_ch_wake(spu_context* c) { (void)c; }
int spu_coh_range_reserved(uint32_t a0, uint32_t a1) { (void)a0; (void)a1; return 0; }
void spu_halt(spu_context* c) { (void)c; abort(); }
uint32_t g_ydkj_real_taskset_ea;
SPU_THREAD_LOCAL volatile unsigned g_wws_batch_gets;

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

typedef struct {
    uint32_t cmd, lsa, ea32, size, tag, img;
} scase;

static void setup(spu_context* ctx, mfc_engine* mfc, const scase* c)
{
    memset(ctx, 0, sizeof *ctx);
    spu_context_init(ctx, 0);
    ctx->image_id = (int)c->img;
    ctx->policy_mode = 0;
    ctx->list_stall_mask = 0;
    ctx->mfc_lsa = c->lsa;
    ctx->mfc_eah = 0;
    ctx->mfc_eal = c->ea32;
    ctx->mfc_size = c->size;
    ctx->mfc_tag = c->tag;
    mfc_engine_init(mfc);
    mfc->tag_completed = 0x5A5A5A5Au;   /* a pattern so the tag bit change is visible */
    for (uint32_t i = 0; i < SPU_LS_SIZE; i++) ctx->ls[i] = (uint8_t)(i * 7u + 3u);
}

static void seed_memory(void)
{
    for (uint32_t i = 0; i < MEM_SIZE; i++) g_mem[i] = (uint8_t)(i * 13u + 5u);
}

/* Compare lean and mfc_submit memory images explicitly: each path starts from the same snapshot. */
static void pair_check(const char* name, const scase* c, int expect_lean)
{
    static uint8_t mem_lean[MEM_SIZE], mem_ref[MEM_SIZE];
    static uint8_t ls_lean[SPU_LS_SIZE], ls_ref[SPU_LS_SIZE];
    seed_memory();
    memcpy(g_mem_snap, g_mem, MEM_SIZE);

    spu_context* ca = (spu_context*)calloc(1, sizeof *ca);
    spu_context* cb = (spu_context*)calloc(1, sizeof *cb);
    mfc_engine ma, mb;
    setup(ca, &ma, c);
    setup(cb, &mb, c);
    uint32_t tag_before = ma.tag_completed;

    int rc = mfc_submit_lean(&ma, ca, c->cmd);
    memcpy(mem_lean, g_mem, MEM_SIZE);
    memcpy(ls_lean, ca->ls, SPU_LS_SIZE);

    if (!expect_lean) {
        /* excluded: must return 0 and leave everything as it was */
        CHECK(rc == 0);
        CHECK(ma.tag_completed == tag_before);
        CHECK(memcmp(g_mem, g_mem_snap, MEM_SIZE) == 0);
        int same_ls = 1;
        for (uint32_t i = 0; i < SPU_LS_SIZE; i++) if (ca->ls[i] != cb->ls[i]) { same_ls = 0; break; }
        CHECK(same_ls);
        if (rc != 0 || ma.tag_completed != tag_before)
            printf("  (excluded case %s changed state)\n", name);
        free(ca); free(cb);
        return;
    }

    CHECK(rc == 1);
    memcpy(g_mem, g_mem_snap, MEM_SIZE);
    (void)mfc_submit(&mb, cb, c->cmd);
    memcpy(mem_ref, g_mem, MEM_SIZE);
    memcpy(ls_ref, cb->ls, SPU_LS_SIZE);

    int mem_eq = memcmp(mem_lean, mem_ref, MEM_SIZE) == 0;
    int ls_eq = memcmp(ls_lean, ls_ref, SPU_LS_SIZE) == 0;
    int tag_eq = ma.tag_completed == mb.tag_completed;
    if (!mem_eq || !ls_eq || !tag_eq)
        printf("  mismatch %s: mem=%d ls=%d tag=%d (lean 0x%08X ref 0x%08X)\n",
               name, mem_eq, ls_eq, tag_eq, ma.tag_completed, mb.tag_completed);
    CHECK(mem_eq);
    CHECK(ls_eq);
    CHECK(tag_eq);
    free(ca); free(cb);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    seed_memory();
    memset(g_vm_page_bitmap, 0xFF, sizeof g_vm_page_bitmap);   /* every page committed unless a case clears one */

    /* ---- covered: each opcode x several shapes, through the same helper paths ---- */
    static const uint32_t gets[] = { MFC_GET_CMD, MFC_GETB_CMD, MFC_GETF_CMD };
    static const uint32_t puts_[] = { MFC_PUT_CMD, MFC_PUTB_CMD, MFC_PUTF_CMD };
    static const uint32_t syncs[] = { MFC_BARRIER_CMD, MFC_EIEIO_CMD, MFC_SYNC_CMD };
    static const uint32_t sizes[] = { 16, 32, 0x80, 0x1000, 0x4000 };
    char name[96];
    int n = 0;

    for (size_t g = 0; g < 3; g++)
        for (size_t s = 0; s < 5; s++) {
            scase c = { gets[g], 0x100u, 0x20000u + (uint32_t)s * 0x100u, sizes[s], (uint32_t)(s * 5u + g) & 31u, 1 };
            snprintf(name, sizeof name, "GET-family cmd=0x%02X size=0x%X", c.cmd, c.size);
            pair_check(name, &c, 1); n++;
        }
    for (size_t p = 0; p < 3; p++)
        for (size_t s = 0; s < 5; s++) {
            scase c = { puts_[p], 0x400u, 0x30000u + (uint32_t)s * 0x100u, sizes[s], (uint32_t)(s * 3u + p) & 31u, 1 };
            snprintf(name, sizeof name, "PUT-family cmd=0x%02X size=0x%X", c.cmd, c.size);
            pair_check(name, &c, 1); n++;
        }
    for (size_t k = 0; k < 3; k++) {
        scase c = { syncs[k], 0x100u, 0x20000u, 0x40u, (uint32_t)k + 2u, 1 };
        snprintf(name, sizeof name, "sync cmd=0x%02X", c.cmd);
        pair_check(name, &c, 1); n++;
    }
    /* image 2 at lsa 0xC00: the wws probe is keyed on MFC_GET_CMD only, so GETB stays lean and GET is excluded. */
    { scase c = { MFC_GETB_CMD, 0xC00u, 0x20000u, 0x80u, 1, 2 }; pair_check("GETB image2 0xC00", &c, 1); n++; }
    { scase c = { MFC_GET_CMD,  0xC00u, 0x20000u, 0x80u, 1, 2 }; pair_check("GET image2 0xC00 (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0xC00u, 0x20000u, 0x80u, 1, 1 }; pair_check("GET image1 0xC00", &c, 1); n++; }

    /* ---- excluded ---- */
    { scase c = { MFC_GET_CMD,  0x100u, 0x20000u, 368u, 1, 1 }; pair_check("GET size 368 (excluded)", &c, 0); n++; }
    { scase c = { MFC_GETB_CMD, 0x100u, 0x20000u, 368u, 1, 1 }; pair_check("GETB size 368 (excluded)", &c, 0); n++; }
    { scase c = { MFC_PUT_CMD,  0x400u, 0x40002F00u, 0x200u, 1, 1 }; pair_check("PUT POISON overlap (excluded)", &c, 0); n++; }
    { scase c = { MFC_PUTB_CMD, 0x400u, 0x40002F00u, 0x200u, 1, 1 }; pair_check("PUTB POISON overlap (excluded)", &c, 0); n++; }
    { scase c = { MFC_PUTF_CMD, 0x400u, 0x40004F00u, 0x200u, 1, 1 }; pair_check("PUTF POISON overlap (excluded)", &c, 0); n++; }
    { scase c = { MFC_GETL_CMD, 0x100u, 0x20000u, 0x80u, 1, 1 }; pair_check("GETL list (excluded)", &c, 0); n++; }
    { scase c = { MFC_PUTL_CMD, 0x100u, 0x20000u, 0x80u, 1, 1 }; pair_check("PUTL list (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0x100u, 0x0FFF0u, 0x80u, 1, 1 }; pair_check("EA below 0x10000 (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0x100u, 0x20000u, 0u,    1, 1 }; pair_check("size 0 (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0x100u, 0x20000u, 0x14u, 1, 1 }; pair_check("size not 16-aligned (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0x104u, 0x20000u, 0x80u, 1, 1 }; pair_check("lsa/ea misaligned (excluded)", &c, 0); n++; }
    { scase c = { MFC_GET_CMD,  0x3FF80u, 0x20000u, 0x100u, 1, 1 }; pair_check("LS overflow (excluded)", &c, 0); n++; }
    { /* page 5 (EA 0x50000) unmapped: the lean page check must refuse */
      scase c = { MFC_PUTB_CMD, 0x100u, 0x50000u, 0x80u, 1, 1 };
      g_vm_page_bitmap[5 >> 3] &= (uint8_t)~(1u << (5 & 7));
      pair_check("unmapped page (excluded)", &c, 0); n++;
      g_vm_page_bitmap[5 >> 3] |= (uint8_t)(1u << (5 & 7)); }
    { scase c = { 0x7Fu, 0x100u, 0x20000u, 0x80u, 1, 1 }; pair_check("unrelated opcode (excluded)", &c, 0); n++; }

    printf("test_mfc_submit_lean: %d cases, %d checks, %d failures\n", n, checks, fails);
    if (fails) return 1;
    printf("PASS\n");
    return 0;
}
