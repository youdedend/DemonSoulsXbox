/* Demon's Souls mod menu: spawn research spike, DYNAMIC angle (observation only, nothing is created or written).
 *
 * DES_MODMENU_TEST_SPAWN=<anything> turns it on. It dumps the character manager (ChrInsMan) of the running game:
 *   cm = *(*(TOC[-0x788C] - 0x7FFC))   (US; the same pointer ds_modmenu_world.cpp's local_player() reads, +0x1BC = local player)
 *   cm+0x00..0x1FF raw header, slot array *(cm+0xC) with count *(cm+0x10) (func_00296BB8: slot idx must be < count),
 *   sorted {entity id s32, slot idx u32} pairs at *(cm+0x190), count *(cm+0x18C),
 * and for every non-null slot the first 0x800 bytes of the ChrIns plus its vtable and position (vtable+0x70 call, as des_chr_where).
 * Dumps go to $DES_LOG_DIR/spawn_<tag>.txt (or $DES_MODMENU_SPAWN_DIR). Automatic: a dump 5 s after the list signature
 * (slot count, pair count, player ptr) has been stable following a change; explicit: DES_MODMENU_TEST_SPAWN="<sec>:dump,<tag>;...".
 * The guest-call machinery is a private copy of ds_modmenu_world.cpp's (save ctx, stack 0x400 down, DRAIN_TRAMPOLINE, restore). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <math.h>
#include "ppu_recomp.h"
#include "ds_modmenu_spawn.h"

#ifdef _WIN32
/* The menu is off on Windows. The spike calls US-lift functions by name, which would not link another region's lift. */
namespace modspawn { void spawn_tick(ppu_context*, uint64_t) {} }
#else
extern "C" {
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
void ps3_indirect_call(ppu_context* ctx);
unsigned long long ps3_qpc_us(void);
}
#ifndef _WIN32
void func_0033BBB8(ppu_context* ctx) __attribute__((weak));   /* map id lookup */
void func_002997A8(ppu_context* ctx) __attribute__((weak));   /* ChrCreate (light path): (cm, nameWstr, blockIdx, container, partIdx, slot) -> chr or 0 */
void func_002999C8(ppu_context* ctx) __attribute__((weak));   /* ChrCreate (NpcParam path): (cm, nameWstr, kind, blockIdx, container, partIdx, slot) -> chr or 0 */
void func_00273BE0(ppu_context* ctx) __attribute__((weak));   /* lua_LoadChrPos: place chr at vr2 */
void func_00272E28(ppu_context* ctx) __attribute__((weak));   /* SetDisable impl (chr, b) */
void func_00295EC0(ppu_context* ctx) __attribute__((weak));   /* remove one chr (cm, chr) */
void func_00296008(ppu_context* ctx) __attribute__((weak));   /* flush deferred removals (cm) */
#endif

namespace modspawn {
namespace {

int g_on = -1;
uint64_t g_t0 = 0, g_t_poll = 0, g_t_change = 0;
struct Cmd { double sec; std::string tag; bool done; };
std::vector<Cmd> g_cmds;
uint32_t g_sig[3] = { 0xFFFFFFFFu, 0, 0 };
bool g_pending = false;
int g_seq = 0;

class Frame {
public:
    explicit Frame(ppu_context* ctx) : c_(ctx), save_(*ctx) { c_->gpr[1] = (save_.gpr[1] - 0x400) & ~0xFull; }
    ~Frame() { *c_ = save_; }
    Frame(const Frame&) = delete; Frame& operator=(const Frame&) = delete;
    uint32_t scratch() const { return (uint32_t)c_->gpr[1] + 0x200; }
    ppu_context* ctx() { return c_; }
    uint64_t call_map(uint32_t a3, uint32_t a4, uint32_t a5)
    {
#ifdef _WIN32
        (void)a3; (void)a4; (void)a5; return 0;
#else
        if (!func_0033BBB8) return 0;
        c_->gpr[2] = save_.gpr[2];
        c_->gpr[3] = a3; c_->gpr[4] = a4; c_->gpr[5] = a5;
        c_->lr = 0x0001B8D0; func_0033BBB8(c_);
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c_); }
        return c_->gpr[3];
#endif
    }
private:
    ppu_context* c_; ppu_context save_;
};

uint32_t chr_man(ppu_context* ctx)
{
    const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t p = t8 ? vm_read32(t8 - 0x7FFC) : 0;
    return p ? vm_read32(p) : 0;
}
uint32_t stage_mgr(ppu_context* ctx)
{
    const uint32_t p0 = vm_read32((uint32_t)ctx->gpr[2] - 0x7B44);
    const uint32_t p1 = p0 ? vm_read32(p0 - 0x7FFC) : 0;
    return p1 ? vm_read32(p1) : 0;
}
bool plausible(uint32_t a) { return a >= 0x00010000u && a < 0xD0000000u; }

/* map id + position of one character (des_chr_where) */
bool where(ppu_context* ctx, uint32_t chr, int* area, int* block, float xyz[3])
{
    const uint32_t t2 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t xp = t2 ? vm_read32(t2 - 0x7E70) : 0, x = xp ? vm_read32(xp) : 0;
    const uint32_t vt = vm_read32(chr), d = plausible(vt) ? vm_read32(vt + 0x70) : 0;
    if (!x || !plausible(d)) return false;
    Frame f(ctx);
    const uint32_t out = f.scratch();
    vm_write32(out, 0xFFFFFFFFu);
    f.call_map(out, vm_read32(x + 0x4), vm_read32(x + 0x30));
    *area = vm_read8(out); *block = vm_read8(out + 1);
    for (int i = 0; i < 4; i++) vm_write32(out + 4 * i, 0);
    ppu_context* c = f.ctx();
    c->gpr[3] = out; c->gpr[4] = chr; c->ctr = vm_read32(d); c->gpr[2] = vm_read32(d + 4);
    c->lr = 0x0001B8D0; ps3_indirect_call(c);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
    for (int i = 0; i < 3; i++) { const uint32_t w = vm_read32(out + 4 * i); memcpy(&xyz[i], &w, 4); }
    return true;
}

void hexdump(FILE* f, const char* label, uint32_t base, uint32_t len)
{
    fprintf(f, "%s %08X +%X\n", label, base, len);
    for (uint32_t o = 0; o < len; o += 16) {
        fprintf(f, "%03X:", o);
        for (uint32_t i = 0; i < 16; i += 4) fprintf(f, " %08X", vm_read32(base + o + i));
        fprintf(f, "\n");
    }
}

void dump(ppu_context* ctx, const std::string& tag)
{
    const char* dir = getenv("DES_MODMENU_SPAWN_DIR"); if (!dir || !*dir) dir = getenv("DES_LOG_DIR"); if (!dir || !*dir) dir = ".";
    const std::string path = std::string(dir) + "/spawn_" + tag + ".txt";
    FILE* f = fopen(path.c_str(), "w");
    if (!f) { fprintf(stderr, "[modmenu] spawn: cannot write %s\n", path.c_str()); return; }
    const uint32_t cm = chr_man(ctx);
    const uint32_t mgr = stage_mgr(ctx);
    { const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C); fprintf(f, "CMPTR t8 %08X cell %08X p %08X\n", t8, t8 - 0x7FFC, vm_read32(t8 - 0x7FFC)); }
    fprintf(f, "TAG %s\nTOC %08X\nCM %08X\nSTAGE_MGR %08X map_word %08X req %02X\n", tag.c_str(), (uint32_t)ctx->gpr[2], cm, mgr, mgr ? vm_read32(mgr + 8) : 0, mgr ? vm_read8(mgr + 4) : 0);
    if (!plausible(cm)) { fprintf(f, "NO CHRMAN\n"); fclose(f); return; }
    hexdump(f, "CMHDR", cm, 0x200);
    const uint32_t slots = vm_read32(cm + 0xC), nslots = vm_read32(cm + 0x10), pairs = vm_read32(cm + 0x190), npairs = vm_read32(cm + 0x18C);
    fprintf(f, "SLOTS arr %08X count %u | PAIRS arr %08X count %u | local %08X\n", slots, nslots, pairs, npairs, vm_read32(cm + 0x1BC));
    for (uint32_t i = 0; i < npairs && i < 4096; i++)
        fprintf(f, "PAIR %u id %d slot %u\n", i, (int32_t)vm_read32(pairs + 8 * i), vm_read32(pairs + 8 * i + 4));
    int shown = 0;
    for (uint32_t i = 0; i < nslots && i < 4096; i++) {
        const uint32_t chr = plausible(slots) ? vm_read32(slots + 4 * i) : 0;
        fprintf(f, "SLOT %u ptr %08X\n", i, chr);
        if (!plausible(chr)) continue;
        int a = -1, b = -1; float p[3] = { 0, 0, 0 };
        const bool ok = where(ctx, chr, &a, &b, p);
        fprintf(f, "CHR %u ptr %08X vtbl %08X where %d area %d block %d xyz %.3f %.3f %.3f hp %d/%d flags310 %08X%08X\n", i, chr, vm_read32(chr), ok, a, b,
                (double)p[0], (double)p[1], (double)p[2], (int32_t)vm_read32(chr + 0x3C4), (int32_t)vm_read32(chr + 0x3C8), vm_read32(chr + 0x310), vm_read32(chr + 0x314));
        hexdump(f, "CHRDUMP", chr, 0x800);
        shown++;
    }
    fprintf(f, "END %d chrs\n", shown);
    fclose(f);
    fprintf(stderr, "[modmenu] spawn: dump '%s': cm %08X slots %u pairs %u (%d chr) -> %s\n", tag.c_str(), cm, nslots, npairs, shown, path.c_str());
}


/* ---------------- SPAWN SPIKE: creation attempts (all env-test only) ---------------- */
typedef void (*Fn)(ppu_context*);
uint64_t gcall(ppu_context* ctx, Fn fn, uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0, uint64_t a7 = 0, uint64_t a8 = 0, uint64_t a9 = 0)
{
    if (!fn) return 0;
    Frame f(ctx); ppu_context* c = f.ctx();
    c->gpr[3] = a3; c->gpr[4] = a4; c->gpr[5] = a5; c->gpr[6] = a6; c->gpr[7] = a7; c->gpr[8] = a8; c->gpr[9] = a9;
    c->lr = 0x0001B8D0; fn(c);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
    return c->gpr[3];
}
uint32_t g_last_chr = 0, g_last_slot = 0;
std::vector<uint32_t> g_spawned;
uint64_t g_t_track = 0;
float rdf(uint32_t a) { uint32_t w = vm_read32(a); float f; memcpy(&f, &w, 4); return f; }
std::string chr_name(uint32_t chr)    /* UTF-16BE inline name at +0x30 */
{
    std::string s;
    for (int i = 0; i < 8; i++) { const uint32_t u = (uint32_t)((vm_read8(chr + 0x30 + 2 * i) << 8) | vm_read8(chr + 0x31 + 2 * i)); if (!u) break; s += (char)(u < 128 ? u : '?'); }
    return s;
}
bool stage_idle(ppu_context* ctx) { const uint32_t m = stage_mgr(ctx); return m && vm_read8(m + 4) == 0 && vm_read32(m + 8) == 0xFFFFFFFFu; }
uint32_t local_chr(uint32_t cm) { return cm ? vm_read32(cm + 0x1BC) : 0; }

FILE* open_out(const std::string& name)
{
    const char* dir = getenv("DES_MODMENU_SPAWN_DIR"); if (!dir || !*dir) dir = getenv("DES_LOG_DIR"); if (!dir || !*dir) dir = ".";
    return fopen((std::string(dir) + "/" + name).c_str(), "w");
}

void cmd_list(ppu_context* ctx, const std::string& tag)
{
    FILE* f = open_out("spawnlist_" + tag + ".txt"); if (!f) return;
    const uint32_t cm = chr_man(ctx);
    if (!plausible(cm)) { fprintf(f, "NO CHRMAN\n"); fclose(f); return; }
    const uint32_t slots = vm_read32(cm + 0xC), cap = vm_read32(cm + 0x10), n = vm_read32(cm + 0x14), loc = local_chr(cm);
    int a = -1, b = -1; float pp[3] = { 0, 0, 0 };
    if (plausible(loc)) where(ctx, loc, &a, &b, pp);
    fprintf(f, "CM %08X cap %u n(+14) %u local %08X at area %d block %d %.2f %.2f %.2f\n", cm, cap, n, loc, a, b, (double)pp[0], (double)pp[1], (double)pp[2]);
    int cnt = 0, nulls = 0;
    for (uint32_t i = 0; i < cap && i < 4096; i++) {
        const uint32_t chr = vm_read32(slots + 4 * i);
        if (!plausible(chr)) { nulls++; fprintf(f, "SLOT %u NULL\n", i); continue; }
        cnt++;
        int aa, bb; float p[3] = { 0, 0, 0 }; where(ctx, chr, &aa, &bb, p);
        const float dx = p[0] - pp[0], dy = p[1] - pp[1], dz = p[2] - pp[2];
        fprintf(f, "SLOT %u chr %08X vt %08X name %s npc %u model %u cls %u team %u hp %d/%d fl310 %08X%08X ent %d pos %.2f %.2f %.2f dist %.2f%s\n", i, chr, vm_read32(chr), chr_name(chr).c_str(), vm_read32(chr + 0x5C), vm_read32(chr + 0x64),
                vm_read32(chr + 0x68), vm_read32(chr + 0x6C), (int32_t)vm_read32(chr + 0x3C4), (int32_t)vm_read32(chr + 0x3C8), vm_read32(chr + 0x310), vm_read32(chr + 0x314), (int32_t)vm_read32(chr + 0x320),
                (double)p[0], (double)p[1], (double)p[2], (double)sqrtf(dx * dx + dy * dy + dz * dz), chr == g_last_chr ? "  <== SPAWNED" : "");
    }
    fprintf(f, "TOTAL chrs %d null slots %d\n", cnt, nulls);
    fclose(f);
    fprintf(stderr, "[modmenu] spawn: list '%s': cm %08X cap %u n %u chrs %d null %d local %08X pos %.2f %.2f %.2f\n", tag.c_str(), cm, cap, n, cnt, nulls, loc, (double)pp[0], (double)pp[1], (double)pp[2]);
}

void cmd_parts(ppu_context* ctx, const std::string& tag)
{
    FILE* f = open_out("spawnparts_" + tag + ".txt"); if (!f) return;
    const uint32_t cm = chr_man(ctx);
    if (!plausible(cm)) { fclose(f); return; }
    const uint32_t bl = vm_read32(cm + 4), nb = plausible(bl) ? vm_read32(bl + 8) : 0;
    fprintf(f, "CM %08X blocklist %08X nblocks %u\n", cm, bl, nb);
    uint32_t counter = 0;
    for (uint32_t bi = 0; bi < nb && bi < 16; bi++) {
        const uint32_t C = vm_read32(bl + 0xC + 4 * bi), L = plausible(C) ? vm_read32(C + 0x28) : 0, np = plausible(L) ? vm_read32(L + 8) : 0;
        fprintf(f, "BLOCK %u C %08X list %08X nparts %u\n", bi, C, L, np);
        for (uint32_t j = 0; j < np && j < 4096; j++) {
            const uint32_t P = vm_read32(L + 0xC + 4 * j);
            if (!plausible(P)) continue;
            const uint32_t ty = vm_read32(P + 4), E = vm_read32(P + 0x5C), ID = vm_read32(P + 0x58);
            if (ty != 2) continue;
            const uint32_t slot = counter++;
            const uint32_t chr = vm_read32(vm_read32(cm + 0xC) + 4 * slot);
            fprintf(f, "PART b%u j%u P %08X E %08X npc %d think %d coll %d ent %d pos %.2f %.2f %.2f | slot~%u chr %08X %s chr.npc %u\n", bi, j, P, E, E ? (int32_t)vm_read32(E + 0x18) : -9, E ? (int32_t)vm_read32(E + 0xC) : -9,
                    E ? (int32_t)vm_read32(E + 0x1C) : -9, ID ? (int32_t)vm_read32(ID) : -9, (double)rdf(P + 0x14), (double)rdf(P + 0x18), (double)rdf(P + 0x1C), slot, chr, plausible(chr) ? chr_name(chr).c_str() : "-", plausible(chr) ? vm_read32(chr + 0x5C) : 0);
        }
    }
    fclose(f);
    fprintf(stderr, "[modmenu] spawn: parts '%s': %u blocks, %u type-2 parts\n", tag.c_str(), nb, counter);
}

/* first type-2 part matching: key >= 100000 -> think/NpcParam id E+0xC (what chr+0x5C shows; enemies have E+0x18 == -1), else E+0x18 (the c0000 humans); also gives the part's load-order slot (= its original chr) */
bool find_part(uint32_t cm, int key, uint32_t* bi, uint32_t* C, uint32_t* j, uint32_t* P, uint32_t* origslot)
{
    const uint32_t bl = vm_read32(cm + 4), nb = plausible(bl) ? vm_read32(bl + 8) : 0;
    uint32_t counter = 0;
    for (uint32_t b = 0; b < nb && b < 16; b++) {
        const uint32_t c = vm_read32(bl + 0xC + 4 * b), L = plausible(c) ? vm_read32(c + 0x28) : 0, np = plausible(L) ? vm_read32(L + 8) : 0;
        for (uint32_t k = 0; k < np && k < 4096; k++) {
            const uint32_t p = vm_read32(L + 0xC + 4 * k);
            if (!plausible(p) || vm_read32(p + 4) != 2) continue;
            const uint32_t slot = counter++;
            const uint32_t E = vm_read32(p + 0x5C); if (!plausible(E)) continue;
            if (key >= 0) { const int32_t v = (int32_t)vm_read32(E + (key >= 100000 ? 0xC : 0x18)); if (v != key) continue; }
            *bi = b; *C = c; *j = k; *P = p; *origslot = slot; return true;
        }
    }
    return false;
}

void place_near(ppu_context* ctx, uint32_t chr, uint32_t cm, float dx, float dz)
{
    const uint32_t loc = local_chr(cm);
    int a, b; float pp[3];
    if (!plausible(loc) || !where(ctx, loc, &a, &b, pp)) { fprintf(stderr, "[modmenu] spawn: place: no player\n"); return; }
    Frame f(ctx);
    const uint32_t v = f.scratch();
    const float xyz[3] = { pp[0] + dx, pp[1], pp[2] + dz };
    for (int i = 0; i < 3; i++) { uint32_t w; memcpy(&w, &xyz[i], 4); vm_write32(v + 4 * i, w); }
    vm_write32(v + 12, 0);
    vm_raw_ld16(&f.ctx()->vr[2], v);
    ppu_context* c = f.ctx(); c->gpr[3] = chr; c->gpr[2] = f.ctx()->gpr[2];
    c->lr = 0x0001B8D0; func_00273BE0(c);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
    fprintf(stderr, "[modmenu] spawn: placed chr %08X at %.2f %.2f %.2f (player %.2f %.2f %.2f)\n", chr, (double)xyz[0], (double)xyz[1], (double)xyz[2], (double)pp[0], (double)pp[1], (double)pp[2]);
}

/* clone,<npc id|-1 any>,<path 0 = func_002997A8, 1 = func_002999C8>,<dx>,<dz>[,<slot override>] */
void set_team(ppu_context* ctx, uint32_t chr, int team);
void cmd_clone(ppu_context* ctx, const std::vector<std::string>& t)
{
    const int npc = t.size() > 1 ? atoi(t[1].c_str()) : -1;
    const int path = t.size() > 2 ? atoi(t[2].c_str()) : 0;
    const float dx = t.size() > 3 ? (float)atof(t[3].c_str()) : 2.0f, dz = t.size() > 4 ? (float)atof(t[4].c_str()) : 0.0f;
    const uint32_t cm = chr_man(ctx);
    if (!plausible(cm) || !stage_idle(ctx)) { fprintf(stderr, "[modmenu] spawn: clone: no manager or a load runs\n"); return; }
    uint32_t bi, C, j, P, os;
    if (!find_part(cm, npc, &bi, &C, &j, &P, &os)) { fprintf(stderr, "[modmenu] spawn: clone: no type-2 part with npc %d\n", npc); return; }
    const uint32_t slots = vm_read32(cm + 0xC), cap = vm_read32(cm + 0x10), n = vm_read32(cm + 0x14);
    int slot = -1;
    if (t.size() > 5) slot = atoi(t[5].c_str());
    if (slot < 0) for (int i = (int)cap - 1; i >= (int)n + 5; i--) if (!vm_read32(slots + 4 * i)) { slot = i; break; }
    if (slot < 0 || (uint32_t)slot >= cap) { fprintf(stderr, "[modmenu] spawn: clone: no free slot (cap %u n %u)\n", cap, n); return; }
    if (vm_read32(slots + 4 * slot)) { fprintf(stderr, "[modmenu] spawn: clone: slot %d busy\n", slot); return; }
    const uint32_t E = vm_read32(P + 0x5C);
    const int32_t npcid = (int32_t)vm_read32(E + 0x18);
    /* a donor chr with this npc id: its name wstring object (chr+0x2C) is copied, so the new chr gets a valid name */
    uint32_t donor = vm_read32(slots + 4 * os);
    fprintf(stderr, "[modmenu] spawn: clone: part b%u j%u P %08X C %08X npc %d think %d ent %d slot %d (cap %u n %u) donor %08X %s path %d\n", bi, j, P, C, npcid, (int32_t)vm_read32(E + 0xC),
            vm_read32(P + 0x58) ? (int32_t)vm_read32(vm_read32(P + 0x58)) : -9, slot, cap, n, donor, donor ? chr_name(donor).c_str() : "-", path);
    const int team = t.size() > 6 ? atoi(t[6].c_str()) : -1;
    const int over = t.size() > 7 ? atoi(t[7].c_str()) : 0;
    const int over18 = t.size() > 8 ? atoi(t[8].c_str()) : 0;
    const uint32_t save18 = vm_read32(E + 0x18);
    if (over18) { vm_write32(E + 0x18, (uint32_t)over18); fprintf(stderr, "[modmenu] spawn: clone: E+0x18 patched %d -> %d for the call\n", (int)save18, over18); }
    const bool overEnt = t.size() > 9 && !t[9].empty();
    const uint32_t entp = vm_read32(P + 0x58);
    const uint32_t saveEnt = plausible(entp) ? vm_read32(entp) : 0;
    if (overEnt && plausible(entp)) { vm_write32(entp, (uint32_t)atoi(t[9].c_str())); fprintf(stderr, "[modmenu] spawn: clone: entity id patched %d -> %d for the call\n", (int)saveEnt, atoi(t[9].c_str())); }
    const uint32_t save_think = vm_read32(E + 0xC);
    if (over) { vm_write32(E + 0xC, (uint32_t)over); fprintf(stderr, "[modmenu] spawn: clone: E+0xC patched %d -> %d for the call\n", (int)save_think, over); }
    uint32_t before = 0; for (uint32_t i = 0; i < cap; i++) if (vm_read32(slots + 4 * i)) before++;
    uint32_t ret = 0;
    {
        Frame f(ctx);
        const uint32_t nm = f.scratch() + 0x80;
        if (donor) for (int i = 0; i < 0x20; i += 4) vm_write32(nm + i, vm_read32(donor + 0x2C + i));
        else { fprintf(stderr, "[modmenu] spawn: clone: no donor chr for the name\n"); return; }
        ppu_context* c = f.ctx(); c->gpr[2] = f.ctx()->gpr[2];
        if (path == 0) { c->gpr[3] = cm; c->gpr[4] = nm; c->gpr[5] = bi; c->gpr[6] = C; c->gpr[7] = j; c->gpr[8] = (uint32_t)slot; c->lr = 0x0001B8D0; func_002997A8(c); }
        else { c->gpr[3] = cm; c->gpr[4] = nm; c->gpr[5] = 9; c->gpr[6] = bi; c->gpr[7] = C; c->gpr[8] = j; c->gpr[9] = (uint32_t)slot; c->lr = 0x0001B8D0; func_002999C8(c); }
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
        ret = (uint32_t)c->gpr[3];
    }
    if (over) vm_write32(E + 0xC, save_think);
    if (overEnt && plausible(entp)) vm_write32(entp, saveEnt);
    if (over18) vm_write32(E + 0x18, save18);
    uint32_t after = 0; for (uint32_t i = 0; i < vm_read32(cm + 0x10); i++) if (vm_read32(vm_read32(cm + 0xC) + 4 * i)) after++;
    fprintf(stderr, "[modmenu] spawn: clone: RETURNED %08X; slot[%d] = %08X; chrs before %u after %u\n", ret, slot, vm_read32(vm_read32(cm + 0xC) + 4 * slot), before, after);
    if (!plausible(ret)) return;
    g_last_chr = ret; g_last_slot = (uint32_t)slot; g_spawned.push_back(ret);
    fprintf(stderr, "[modmenu] spawn: new chr %08X vt %08X name %s npc %u team %u cls %u hp %d/%d fl310 %08X%08X handle %08X ent %d\n", ret, vm_read32(ret), chr_name(ret).c_str(), vm_read32(ret + 0x5C), vm_read32(ret + 0x6C), vm_read32(ret + 0x68),
            (int32_t)vm_read32(ret + 0x3C4), (int32_t)vm_read32(ret + 0x3C8), vm_read32(ret + 0x310), vm_read32(ret + 0x314), vm_read32(ret + 4), (int32_t)vm_read32(ret + 0x320));
    if (team >= 0) set_team(ctx, ret, team);
    place_near(ctx, ret, cm, dx, dz);
}

void set_team(ppu_context* ctx, uint32_t chr, int team)   /* = func_004245B8 by pointer: write +0x6C unless 5, reset the target cache in the control block [chr+0x20] */
{
    if ((int32_t)vm_read32(chr + 0x6C) != 5) vm_write32(chr + 0x6C, (uint32_t)team);
    const uint32_t k = vm_read32(chr + 0x20);
    if (plausible(k)) { vm_write8(k + 0x170, 1); vm_write32(k + 0x160, 0xFFFFFFFFu); }
    fprintf(stderr, "[modmenu] spawn: team of %08X set to %d (now %u)\n", chr, team, vm_read32(chr + 0x6C)); (void)ctx;
}

void cmd_exec(ppu_context* ctx, const std::string& cmd)
{
    std::vector<std::string> t; size_t s0 = 0;
    for (;;) { const size_t k = cmd.find(',', s0); t.push_back(cmd.substr(s0, k == std::string::npos ? std::string::npos : k - s0)); if (k == std::string::npos) break; s0 = k + 1; }
    const std::string& k = t[0];
    const uint32_t cm = chr_man(ctx);
    if (k == "list") cmd_list(ctx, t.size() > 1 ? t[1] : "x");
    else if (k == "parts") cmd_parts(ctx, t.size() > 1 ? t[1] : "x");
    else if (k == "clone") cmd_clone(ctx, t);
    else if (k == "adopt") { const uint32_t sl = t.size() > 1 ? (uint32_t)atoi(t[1].c_str()) : 0; const uint32_t ch = vm_read32(vm_read32(cm + 0xC) + 4 * sl); if (plausible(ch)) { g_last_chr = ch; g_last_slot = sl; g_spawned.push_back(ch); fprintf(stderr, "[modmenu] spawn: adopted slot %u chr %08X %s npc %u team %u fl310 %08X%08X\n", sl, ch, chr_name(ch).c_str(), vm_read32(ch + 0x5C), vm_read32(ch + 0x6C), vm_read32(ch + 0x310), vm_read32(ch + 0x314)); } }
    else if (k == "hp") { if (plausible(g_last_chr) && t.size() > 1) { vm_write32(g_last_chr + 0x3C4, (uint32_t)atoi(t[1].c_str())); fprintf(stderr, "[modmenu] spawn: hp of %08X set to %s\n", g_last_chr, t[1].c_str()); } }
    else if (k == "removeall") {
        const uint32_t slots = vm_read32(cm + 0xC), cap = vm_read32(cm + 0x10); int n = 0;
        for (uint32_t ch : g_spawned) { bool alive = false; for (uint32_t i = 0; i < cap; i++) if (vm_read32(slots + 4 * i) == ch) alive = true; if (!alive) continue; gcall(ctx, func_00295EC0, cm, ch); n++; }
        gcall(ctx, func_00296008, cm); g_spawned.clear(); g_last_chr = 0;
        uint32_t cnt = 0; for (uint32_t i = 0; i < cap; i++) if (vm_read32(slots + 4 * i)) cnt++;
        fprintf(stderr, "[modmenu] spawn: removeall: %d removed, %u chrs left\n", n, cnt);
    }
    else if (k == "disableall") {
        const uint32_t slots = vm_read32(cm + 0xC), cap = vm_read32(cm + 0x10); int n = 0;
        for (uint32_t ch : g_spawned) { bool alive = false; for (uint32_t i = 0; i < cap; i++) if (vm_read32(slots + 4 * i) == ch) alive = true; if (!alive) continue; gcall(ctx, func_00272E28, ch, t.size() > 1 ? atoi(t[1].c_str()) : 1); n++; }
        fprintf(stderr, "[modmenu] spawn: disableall(%s): %d chrs\n", t.size() > 1 ? t[1].c_str() : "1", n);
    }
    else if (k == "place") { if (plausible(g_last_chr)) place_near(ctx, g_last_chr, cm, t.size() > 1 ? (float)atof(t[1].c_str()) : 2.0f, t.size() > 2 ? (float)atof(t[2].c_str()) : 0.0f); }
    else if (k == "team") { if (plausible(g_last_chr) && t.size() > 1) set_team(ctx, g_last_chr, atoi(t[1].c_str())); }
    else if (k == "disable") { if (plausible(g_last_chr)) { gcall(ctx, func_00272E28, g_last_chr, t.size() > 1 ? atoi(t[1].c_str()) : 1); fprintf(stderr, "[modmenu] spawn: SetDisable(%08X)\n", g_last_chr); } }
    else if (k == "remove") { if (plausible(g_last_chr)) { gcall(ctx, func_00295EC0, cm, g_last_chr); gcall(ctx, func_00296008, cm); fprintf(stderr, "[modmenu] spawn: removed %08X; slot now %08X\n", g_last_chr, vm_read32(vm_read32(cm + 0xC) + 4 * g_last_slot)); g_last_chr = 0; } }
    else if (k == "chr") {   /* dump the last spawned chr's head + a state line, tag t[1] */
        if (plausible(g_last_chr)) { FILE* f = open_out("spawnchr_" + (t.size() > 1 ? t[1] : std::string("x")) + ".txt"); if (f) { hexdump(f, "CHR", g_last_chr, 0x800); fclose(f); } }
        int a, b; float p[3] = { 0, 0, 0 };
        if (plausible(g_last_chr) && where(ctx, g_last_chr, &a, &b, p))
            fprintf(stderr, "[modmenu] spawn: chr %08X pos %.2f %.2f %.2f hp %d/%d team %u fl310 %08X%08X\n", g_last_chr, (double)p[0], (double)p[1], (double)p[2], (int32_t)vm_read32(g_last_chr + 0x3C4), (int32_t)vm_read32(g_last_chr + 0x3C8), vm_read32(g_last_chr + 0x6C), vm_read32(g_last_chr + 0x310), vm_read32(g_last_chr + 0x314));
        const uint32_t loc = local_chr(cm); float q[3] = { 0, 0, 0 };
        if (plausible(loc) && where(ctx, loc, &a, &b, q)) fprintf(stderr, "[modmenu] spawn: player pos %.2f %.2f %.2f hp %d\n", (double)q[0], (double)q[1], (double)q[2], (int32_t)vm_read32(loc + 0x3C4));
    }
    fprintf(stderr, "[modmenu] spawn: ran '%s'\n", cmd.c_str());
}
struct Cmd2 { double sec; std::string cmd; bool done; };
std::vector<Cmd2> g_cmds2;

void init()
{
    g_on = 0;
    const char* e = getenv("DES_MODMENU_TEST_SPAWN");
    if (!e || !*e) return;
    g_on = 1; g_t0 = ps3_qpc_us();
    while (e && *e) {
        char* end; const double s = strtod(e, &end);
        if (end != e && *end == ':') {
            e = end + 1; const char* sc = strchr(e, ';'); std::string c = sc ? std::string(e, sc - e) : std::string(e);
            if (c.compare(0, 5, "dump,") == 0) g_cmds.push_back({ s, c.substr(5), false });
            else g_cmds2.push_back({ s, c, false });
            e = sc ? sc + 1 : nullptr;
        } else break;
    }
    fprintf(stderr, "[modmenu] spawn: trace on (%zu explicit dump(s))\n", g_cmds.size());
}
}   // namespace

void spawn_tick(ppu_context* ctx, uint64_t now)
{
    if (g_on == 0) return;
    if (g_on < 0) { init(); if (g_on == 0) return; }
    for (Cmd2& c : g_cmds2) if (!c.done && (int64_t)(now - g_t0) >= (int64_t)(c.sec * 1e6)) { c.done = true; cmd_exec(ctx, c.cmd); }
    for (Cmd& c : g_cmds) if (!c.done && (int64_t)(now - g_t0) >= (int64_t)(c.sec * 1e6)) { c.done = true; dump(ctx, c.tag); }
    if (!g_spawned.empty() && now - g_t_track >= 2000000ull) {
        g_t_track = now;
        const uint32_t cm = chr_man(ctx), loc = local_chr(cm);
        int a, b; float q[3] = { 0, 0, 0 };
        if (plausible(loc)) where(ctx, loc, &a, &b, q);
        for (uint32_t ch : g_spawned) {
            const uint32_t slots = plausible(cm) ? vm_read32(cm + 0xC) : 0; bool alive = false;
            for (uint32_t i = 0; i < vm_read32(cm + 0x10) && slots; i++) if (vm_read32(slots + 4 * i) == ch) alive = true;
            float p[3] = { 0, 0, 0 };
            if (alive && where(ctx, ch, &a, &b, p))
                fprintf(stderr, "[modmenu] spawn: track chr %08X pos %.2f %.2f %.2f dist %.2f hp %d team %u fl310 %08X%08X | player hp %d\n", ch, (double)p[0], (double)p[1], (double)p[2],
                        (double)sqrtf((p[0]-q[0])*(p[0]-q[0])+(p[1]-q[1])*(p[1]-q[1])+(p[2]-q[2])*(p[2]-q[2])), (int32_t)vm_read32(ch + 0x3C4), vm_read32(ch + 0x6C), vm_read32(ch + 0x310), vm_read32(ch + 0x314), plausible(loc) ? (int32_t)vm_read32(loc + 0x3C4) : -1);
            else fprintf(stderr, "[modmenu] spawn: track chr %08X GONE from the slot list\n", ch);
        }
    }
    if (now - g_t_poll < 500000ull) return;
    g_t_poll = now;
    const uint32_t mgr = stage_mgr(ctx);
    if (!mgr || vm_read8(mgr + 4) != 0 || vm_read32(mgr + 8) != 0xFFFFFFFFu) { g_t_change = now; g_pending = true; return; }   /* a load runs: wait */
    const uint32_t cm = chr_man(ctx);
    uint32_t sig[3] = { 0, 0, 0 };
    if (plausible(cm)) { sig[0] = vm_read32(cm + 0x10); sig[1] = vm_read32(cm + 0x18C); sig[2] = vm_read32(cm + 0x1BC); }
    if (sig[0] != g_sig[0] || sig[1] != g_sig[1] || sig[2] != g_sig[2]) {
        memcpy(g_sig, sig, sizeof sig); g_t_change = now; g_pending = true;
        fprintf(stderr, "[modmenu] spawn: list changed: cm %08X slots %u pairs %u local %08X\n", cm, sig[0], sig[1], sig[2]);
        return;
    }
    if (g_pending && sig[2] && now - g_t_change >= 5000000ull && getenv("DES_MODMENU_SPAWN_AUTO")) {
        g_pending = false;
        int a = -1, b = -1; float p[3];
        if (!where(ctx, sig[2], &a, &b, p)) { a = b = -1; }
        char tag[64]; snprintf(tag, sizeof tag, "auto%02d_m%d_%d", g_seq++, a, b);
        dump(ctx, tag);
    }
}
}   // namespace modspawn
#endif   /* !_WIN32 */
