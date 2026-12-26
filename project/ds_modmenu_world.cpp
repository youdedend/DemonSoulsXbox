/* Demon's Souls mod menu: the Teleport page's guest side (docs/NOTES.md fix 253). Everything that touches the game for
 * warps and teleports is in this file; the decisions (tables, spots file, safe-to-act, the action queue as a state
 * machine) are the pure code in ds_modmenu_world.h, unit-tested.
 *
 * Mechanisms (US disc; the addresses are read from the lifted code, see the notes):
 *   guest_call: the pattern of des_chr_where / the lifted hooks: save the ppu_context, move the stack 0x400 below the
 *     live frame, set r3..r8, call the lifted function, drain the trampoline, restore. ONLY from dsmod_step on the
 *     game thread (it borrows the thread's live context).
 *   warp: either the game's own WarpNextStage binding func_00451430 (r4 area, r5 block, r6 = r7 = 0, r8 point; r3 is
 *     ignored) or the raw stage-manager writes DES_WARP_AT makes (mgr + 0x8 = area << 24 | block << 16, mgr + 0xC =
 *     point, mgr + 0x4 = 1). DES_MODMENU_WARP=fn|raw picks (default: see warp_mode()).
 *   place: func_00273BE0(chr, v2 = (x, y, z, 0)) = lua_LoadChrPos, as DES_TELEPORT_AT's des_player_place.
 *   position / block: chr vtable +0x70 and func_0033BBB8 (as des_chr_where). Player: func_004142A8(obj, 10000).
 *   safe to act (see ds_modmenu_world.h Sample / gate_of): the player exists AND equals the character manager's local
 *     player (*(*(TOC[-0x788C] - 0x7FFC)) + 0x1BC), HP > 0, the game's menu mask (func_00720F80) is 0, the stage
 *     manager (*(*(TOC[-0x7B44] - 0x7FFC)): request byte +4 == 0 and map id +8 == -1) is idle, plus a 2 s hold after
 *     every block / player-object change.
 * DES_MODMENU_TEST_WORLD="<sec>:<cmd>;..." (test): the menu's rows at <sec> s after the first step: world,<i> boss,<i>
 * arch up return spot,<n> save,<n> clear,<n> (the same code path as pressing the rows). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <sstream>
#include "ppu_recomp.h"
#include "ds_modmenu_world.h"
#include "ds_modmenu_backup.h"
#include "ds_modmenu_guest.h"   /* Windows: calls by guest address, no weak symbols */

extern "C" {
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
void ps3_indirect_call(ppu_context* ctx);
}
#ifndef _WIN32
void func_00451430(ppu_context* ctx) __attribute__((weak));   /* lua_WarpNextStage */
void func_00273BE0(ppu_context* ctx) __attribute__((weak));   /* lua_LoadChrPos */
void func_00720F80(ppu_context* ctx) __attribute__((weak));   /* the game's menu mask */
void func_004142A8(ppu_context* ctx) __attribute__((weak));   /* chr lookup by entity id */
void func_0033BBB8(ppu_context* ctx) __attribute__((weak));   /* map id lookup */
void func_00447748(ppu_context* ctx) __attribute__((weak));   /* lua_AddInventoryItem (the Items page) */
void func_0043FC58(ppu_context* ctx) __attribute__((weak));   /* lua_GetItem: the 'obtained' popup */
void func_004449F8(ppu_context* ctx) __attribute__((weak));   /* lua_SetMagicGameDataStateForEvent: learn a spell */
#endif
extern "C" unsigned long long ps3_qpc_us(void);

namespace modworld {
namespace {

/* ---- guest_call ---- */
typedef void (*GuestFn)(ppu_context*);
GuestFn guest_fn(uint32_t addr)
{
#ifdef _WIN32
    switch (addr) {
    case 0x451430: return mm_thunk<0x451430>;
    case 0x273BE0: return mm_thunk<0x273BE0>;
    case 0x720F80: return mm_thunk<0x720F80>;
    case 0x4142A8: return mm_thunk<0x4142A8>;
    case 0x33BBB8: return mm_thunk<0x33BBB8>;
    case 0x447748: return mm_thunk<0x447748>;
    case 0x43FC58: return mm_thunk<0x43FC58>;
    case 0x4449F8: return mm_thunk<0x4449F8>;
    }
    return nullptr;
#else
    switch (addr) {
    case 0x451430: return func_00451430;
    case 0x273BE0: return func_00273BE0;
    case 0x720F80: return func_00720F80;
    case 0x4142A8: return func_004142A8;
    case 0x33BBB8: return func_0033BBB8;
    case 0x447748: return func_00447748;
    case 0x43FC58: return func_0043FC58;
    case 0x4449F8: return func_004449F8;
    }
    return nullptr;
#endif
}
/* A frame below the live stack for one or more calls; the registers come back in the destructor. */
class GuestFrame {
public:
    explicit GuestFrame(ppu_context* ctx) : c_(ctx), save_(*ctx) { c_->gpr[1] = (save_.gpr[1] - 0x400) & ~0xFull; }
    ~GuestFrame() { *c_ = save_; }
    GuestFrame(const GuestFrame&) = delete; GuestFrame& operator=(const GuestFrame&) = delete;
    uint32_t scratch() const { return (uint32_t)c_->gpr[1] + 0x200; }      /* between the callees' frames and ours */
    ppu_context* ctx() { return c_; }
    uint64_t call(uint32_t addr, uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0, uint64_t a7 = 0, uint64_t a8 = 0)
    {
        GuestFn fn = guest_fn(addr);
        if (!fn) return 0;
        c_->gpr[2] = save_.gpr[2];
        c_->gpr[3] = a3; c_->gpr[4] = a4; c_->gpr[5] = a5; c_->gpr[6] = a6; c_->gpr[7] = a7; c_->gpr[8] = a8;
        c_->lr = 0x0001B8D0; fn(c_);
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c_); }   /* DRAIN_TRAMPOLINE */
        return c_->gpr[3];
    }
private:
    ppu_context* c_; ppu_context save_;
};
template <class... A> uint64_t guest_call(ppu_context* ctx, uint32_t addr, A... args)
{
    static_assert(sizeof...(A) <= 6, "r3..r8");
    GuestFrame f(ctx); return f.call(addr, (uint64_t)args...);
}

/* ---- state ---- */
int g_log = 0, g_on = 0;
Config g_cfg;
Machine g_m;
bool g_spots_foreign = false;
Settle g_settle;
Sample g_x;
Gate g_gate = G_NO_PLAYER, g_gate_logged = G_NO_PLAYER;
uint64_t g_t_full = 0, g_t_first = 0, g_t_log = 0, g_trace_until = 0, g_t_trace = 0;
Spots g_spots;
std::string g_spots_path;
bool g_have_last = false; int g_last_area = 0, g_last_block = 0; float g_last_xyz[3] = { 0, 0, 0 };
int g_save_pending = -1;
std::vector<std::pair<std::string, bool>> g_msgs;
bool g_changed = false;
bool g_use_fn = true;
struct TestCmd { double sec; std::string cmd; bool done; };
std::vector<TestCmd> g_test;

void say(const std::string& t, bool bad)
{
    g_msgs.push_back({ t, bad }); g_changed = true;
    if (g_log) fprintf(stderr, "[modmenu] world: %s%s\n", bad ? "FAILED: " : "", t.c_str());
}

/* ---- reads ---- */
uint32_t stage_mgr(ppu_context* ctx)       /* the stage manager: *(*(TOC[-0x7B44] - 0x7FFC)) */
{
    const uint32_t p0 = vm_read32((uint32_t)ctx->gpr[2] - 0x7B44);
    const uint32_t p1 = p0 ? vm_read32(p0 - 0x7FFC) : 0;
    return p1 ? vm_read32(p1) : 0;
}
uint32_t local_player(ppu_context* ctx)    /* the character manager's local player: *(*(TOC[-0x788C] - 0x7FFC)) + 0x1BC */
{
    const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t p = t8 ? vm_read32(t8 - 0x7FFC) : 0, cm = p ? vm_read32(p) : 0;
    return cm ? vm_read32(cm + 0x1BC) : 0;
}
uint32_t player_chr(ppu_context* ctx)
{
    const uint32_t toc = vm_read32((uint32_t)ctx->gpr[2] - 0x7884);
    const uint32_t pp = toc ? vm_read32(toc - 0x7F0C) : 0;
    const uint32_t obj = pp ? vm_read32(pp) : 0;
    if (!obj) return 0;
    return (uint32_t)guest_call(ctx, 0x4142A8, obj, 10000, 0, 0);
}
/* area, block and position of a character (des_chr_where) */
bool read_where(ppu_context* ctx, uint32_t chr, int* area, int* block, float xyz[3])
{
    if (!chr || !guest_fn(0x33BBB8)) return false;
    const uint32_t t2 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t xp = t2 ? vm_read32(t2 - 0x7E70) : 0, x = xp ? vm_read32(xp) : 0;
    const uint32_t vt = vm_read32(chr), d = vt ? vm_read32(vt + 0x70) : 0;
    if (!x || !d) return false;
    GuestFrame f(ctx);
    const uint32_t out = f.scratch();
    vm_write32(out, 0xFFFFFFFFu);
    f.call(0x33BBB8, out, vm_read32(x + 0x4), (uint64_t)(int64_t)(int32_t)vm_read32(x + 0x30));
    *area = vm_read8(out); *block = vm_read8(out + 1);
    for (int i = 0; i < 4; i++) vm_write32(out + 4 * i, 0);
    ppu_context* c = f.ctx();
    c->gpr[3] = out; c->gpr[4] = chr; c->ctr = vm_read32(d); c->gpr[2] = vm_read32(d + 4);
    c->lr = 0x0001B8D0; ps3_indirect_call(c);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
    for (int i = 0; i < 3; i++) { const uint32_t w = vm_read32(out + 4 * i); memcpy(&xyz[i], &w, 4); }
    return true;
}
/* The cheap part, every step: the stage manager's request byte and map id. */
void sample_stage(ppu_context* ctx, Sample& x)
{
    const uint32_t mgr = stage_mgr(ctx);
    x.stage_req = mgr && vm_read8(mgr + 4) != 0;
    x.stage_busy = mgr && vm_read32(mgr + 8) != 0xFFFFFFFFu;
}
/* The full look: player, local player, HP, menu mask, area / block / position (a few guest calls). */
void sample_full(ppu_context* ctx, Sample& x)
{
    x.chr = x.chr_match = x.alive = x.where_ok = false; x.chr_ptr = 0; x.menu_mask = 0;
    const uint32_t chr = player_chr(ctx);
    if (chr) {
        x.chr = true; x.chr_ptr = chr;
        x.chr_match = local_player(ctx) == chr;
        x.alive = (int32_t)vm_read32(chr + 0x3C4) > 0;
        int a, b; float p[3];
        if (read_where(ctx, chr, &a, &b, p)) { x.area = a; x.block = b; memcpy(x.xyz, p, sizeof p); x.where_ok = true; }
    }
    if (vm_read32(0x01B4B114)) x.menu_mask = (uint32_t)guest_call(ctx, 0x720F80);
}

/* ---- the spots file ---- */
std::string spots_file()
{
    return (std::filesystem::path(modbackup::gamedata_root()) / "modmenu" / "teleports.txt").string();
}
void spots_load()
{
    g_spots_path = spots_file();
    std::ifstream in(g_spots_path, std::ios::binary);
    if (!in) { if (g_log) fprintf(stderr, "[modmenu] world: no spots file yet (%s)\n", g_spots_path.c_str()); return; }
    std::string text(16385, '\0');                  /* never trusted: at most 16 KB + 1 are ever read */
    in.read(&text[0], (std::streamsize)text.size());
    text.resize((size_t)in.gcount());
    if (text.size() > 16384) text.resize(16384);
    bool ok = false; int bad = 0;
    g_spots = spots_parse(text, &ok, &bad);
    int n = 0; for (int i = 0; i < kSpotSlots; i++) n += g_spots.s[i].used;
    g_spots_foreign = !ok && !text.empty();          /* a file we could not read: kept as .bak before it is replaced */
    fprintf(stderr, "[modmenu] teleports: %s: %d spot(s)%s%s\n", g_spots_path.c_str(), n, ok ? "" : " (unknown file header: ignored)", bad ? ", some lines ignored" : "");
}
bool spots_store()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(g_spots_path), tmp = fs::path(g_spots_path + ".tmp");
    fs::create_directories(p.parent_path(), ec);
    { std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
      if (!o) return false;
      const std::string t = spots_serialize(g_spots);
      o.write(t.data(), (std::streamsize)t.size());
      if (!o) { o.close(); fs::remove(tmp, ec); return false; } }
    if (g_spots_foreign) fs::rename(p, fs::path(g_spots_path + ".bak"), ec);   /* unreadable (newer?) file: not destroyed */
    ec.clear();
    fs::rename(tmp, p, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    g_spots_foreign = false;
    return true;
}

/* ---- doing things ---- */
bool warp_mode_fn()
{
    const char* e = getenv("DES_MODMENU_WARP");
    if (e && !strcmp(e, "raw")) return false;
    return true;
}
void remember_last(ppu_context* ctx)    /* the spot before a warp / teleport: a fresh read */
{
    const uint32_t chr = player_chr(ctx);
    int a, b; float p[3];
    if (chr && read_where(ctx, chr, &a, &b, p) && (p[0] != 0 || p[1] != 0 || p[2] != 0)) {
        g_have_last = true; g_last_area = a; g_last_block = b; memcpy(g_last_xyz, p, sizeof p); g_changed = true;
    }
}
bool do_warp(ppu_context* ctx, int area, int block, int point)
{
    if (g_use_fn) {
        if (!guest_fn(0x451430)) { say("Warp function missing", true); return false; }
        guest_call(ctx, 0x451430, 0, (uint64_t)area, (uint64_t)block, 0, 0, (uint64_t)(int64_t)point);
    } else {
        const uint32_t mgr = stage_mgr(ctx);
        if (!mgr) { say("No stage manager", true); return false; }
        vm_write32(mgr + 0x8, ((uint32_t)area << 24) | ((uint32_t)block << 16)); vm_write32(mgr + 0xC, (uint32_t)point); vm_write8(mgr + 0x4, 1);
    }
    fprintf(stderr, "[modmenu] warp (%s): area %d block %d point %d\n", g_use_fn ? "func_00451430" : "raw stage-manager writes", area, block, point);
    return true;
}
void do_place(ppu_context* ctx, const float xyz[3])
{
    const uint32_t chr = player_chr(ctx);
    if (!chr || !guest_fn(0x273BE0)) { say("No player to move", true); return; }
    GuestFrame f(ctx);
    const uint32_t v = f.scratch();
    for (int i = 0; i < 3; i++) { uint32_t w; memcpy(&w, &xyz[i], 4); vm_write32(v + 4 * i, w); }
    vm_write32(v + 12, 0);
    vm_raw_ld16(&f.ctx()->vr[2], v);
    f.call(0x273BE0, chr);
    if (g_log) fprintf(stderr, "[modmenu] place %.2f %.2f %.2f\n", (double)xyz[0], (double)xyz[1], (double)xyz[2]);
}
void run_cmd(ppu_context* ctx, const Cmd& c, const Sample& x)
{
    switch (c.type) {
    case Cmd::NONE: break;
    case Cmd::FAIL: say(c.msg, true); break;
    case Cmd::DONE: say(c.msg, false); break;
    case Cmd::WARP:
        g_trace_until = ps3_qpc_us() + 25000000ull;
        if (c.record_last) remember_last(ctx);
        if (!do_warp(ctx, c.area, c.block, c.point)) g_m.phase = Machine::IDLE;     /* it said why; no second banner later */
        break;
    case Cmd::PLACE: {
        float p[3] = { c.xyz[0], c.xyz[1], c.xyz[2] };
        if (c.relative) {            /* up: from where the player stands NOW */
            const uint32_t chr = player_chr(ctx); int a, b; float cur[3];
            if (!chr || !read_where(ctx, chr, &a, &b, cur)) { say("Cannot read your position", true); break; }
            p[0] = cur[0]; p[1] = cur[1] + c.xyz[1]; p[2] = cur[2];
        }
        if (c.record_last) remember_last(ctx);
        (void)x;
        g_trace_until = ps3_qpc_us() + 8000000ull;
        do_place(ctx, p);
        if (!c.msg.empty()) say(c.msg, false);
        break; }
    }
}

void queue(const Action& a)
{
    if (!enqueue(g_m, a, g_cfg)) { say("Busy: wait for the last teleport", true); return; }
    g_changed = true;
    if (g_log) fprintf(stderr, "[modmenu] world: queued kind %d %s (area %d block %d point %d)\n", (int)a.kind, a.what.c_str(), a.area, a.block, a.point);
}

}   // namespace

/* ---- the menu's side ---- */
bool world_changed() { const bool c = g_changed; g_changed = false; return c; }
bool world_take_message(std::string* msg, bool* bad)
{
    if (g_msgs.empty()) return false;
    *msg = g_msgs.front().first; *bad = g_msgs.front().second; g_msgs.erase(g_msgs.begin()); return true;
}
PageState world_page_state(bool player_known)
{
    PageState s;
    s.player = player_known && g_x.chr;
    s.gate = g_gate; s.busy = g_m.busy();
    s.have_last = g_have_last; s.last_area = g_last_area; s.last_block = g_last_block;
    s.cur_area = g_x.where_ok ? g_x.area : -1; s.cur_block = g_x.where_ok ? g_x.block : -1;
    s.spots = &g_spots;
    return s;
}
bool world_activate(int id, int dir)
{
    if (!g_on) return false;
    const bool cross = dir == 0, square = dir == 2, tri = dir == 3;
    if (id >= W_SPOT0 && id < (int)W_SPOT0 + (int)kSpotSlots) {
        const int i = id - W_SPOT0;
        if (tri) {
            if (!g_spots.s[i].used) { say("Slot is already empty", true); return true; }
            const Spots keep = g_spots; g_spots.s[i] = Spot();
            if (spots_store()) say("Slot " + std::to_string(i + 1) + " cleared", false); else { g_spots = keep; say("Could not write the spots file", true); }
            g_changed = true;
        } else if (square || (cross && !g_spots.s[i].used)) {
            g_save_pending = i;               /* done in the next tick with a fresh read */
        } else if (cross) {
            const Spot& s = g_spots.s[i];
            Action a; a.kind = Action::GO; a.area = s.area; a.block = s.block; a.xyz[0] = s.x; a.xyz[1] = s.y; a.xyz[2] = s.z;
            const StageDef* st = find_stage(s.area, s.block); a.point = st ? st->point : 0;
            a.what = "Teleported to slot " + std::to_string(i + 1); queue(a);
        }
        return true;
    }
    if (!cross) return true;          /* left / right / square / triangle mean nothing on the other rows */
    if (id >= W_WORLD0 && id < W_WORLD0 + 16) {
        int n; const WorldDef* w = worlds(&n);
        if (id - W_WORLD0 < n) { const WorldDef& d = w[id - W_WORLD0];
            Action a; a.kind = Action::WARP; a.area = d.area; a.block = d.block; a.point = d.point; a.what = std::string("Warped to ") + d.name; queue(a); }
        return true;
    }
    if (id >= W_BOSS0 && id < W_BOSS0 + 32) {
        int n; const BossDef* b = bosses(&n);
        if (id - W_BOSS0 < n) { const BossDef& d = b[id - W_BOSS0];
            Action a; a.kind = d.at_fog ? Action::GO : Action::WARP; a.area = d.area; a.block = d.block; a.point = d.point;
            a.xyz[0] = d.fog[0]; a.xyz[1] = d.fog[1]; a.xyz[2] = d.fog[2];
            a.what = std::string(d.at_fog ? "At the fog: " : "At the arena: ") + d.name; queue(a); }
        return true;
    }
    switch (id) {
    case W_RETURN:
        if (!g_have_last) { say("Nothing to return to", true); break; }
        { Action a; a.kind = Action::GO; a.area = g_last_area; a.block = g_last_block;
          memcpy(a.xyz, g_last_xyz, sizeof a.xyz);
          const StageDef* st = find_stage(a.area, a.block); a.point = st ? st->point : 0;
          a.what = "Returned to your last spot"; queue(a); }
        break;
    case W_UP: { Action a; a.kind = Action::UP; a.dy = 2.0f; a.what = "Moved up 2 m"; queue(a); } break;
    case W_ARCH: {
        const WorldDef* w = archstone_of(g_x.where_ok ? g_x.area : -1);
        if (!w) { say("No archstone for this area", true); break; }
        Action a; a.kind = Action::WARP; a.area = w->area; a.block = w->block; a.point = w->point;
        a.what = std::string("Back at the archstone: ") + w->name; queue(a); } break;
    default: return false;
    }
    return true;
}

/* ---- the Items page's guest calls (ds_modmenu_items.cpp) ---- */
Gate world_gate() { return g_on ? g_gate : G_NO_PLAYER; }
bool give_item_available() { return guest_fn(0x447748) != nullptr; }
/* AddInventoryItem(r4 = id, r5 = type, r6 = quantity); r3 is ignored by the binding. Returns the game's answer (1 = added). */
bool guest_add_item(ppu_context* ctx, uint32_t type, uint32_t id, int qty, int* ret)
{
    if (!guest_fn(0x447748)) return false;
    *ret = (int)(guest_call(ctx, 0x447748, 0, (uint64_t)id, (uint64_t)type, (uint64_t)(int64_t)qty) & 1);
    return true;
}
/* SetMagicGameDataStateForEvent(r4 = Magic.param id): the game's own way to learn a spell (spells are not inventory items).
 * func_004449F8 -> func_00414FE0(PlayerGameData, id) -> func_009163A0(PlayerGameData + 0x470, id, 1); r3 = that call's byte. */
bool guest_learn_spell(ppu_context* ctx, uint32_t id, int* ret)
{
    if (!guest_fn(0x4449F8)) return false;
    *ret = (int)(guest_call(ctx, 0x4449F8, 0, (uint64_t)id) & 0xFF) != 0;
    return true;
}
/* GetItem(r4 = id, r5 = type): the game's 'obtained' popup (the event scripts call it next to AddInventoryItem) */
bool guest_item_popup(ppu_context* ctx, uint32_t type, uint32_t id)
{
    if (!guest_fn(0x43FC58)) return false;
    guest_call(ctx, 0x43FC58, 0, (uint64_t)id, (uint64_t)type);
    return true;
}

bool world_sample(Sample* out) { if (!g_on) return false; *out = g_x; return true; }
bool guest_player_where(ppu_context* ctx, uint32_t* chr, int* area, int* block, float xyz[3])
{
    const uint32_t c = player_chr(ctx);
    if (!c) return false;
    *chr = c;
    return read_where(ctx, c, area, block, xyz);
}

void world_init(ppu_context* ctx, int log)
{
    (void)ctx;
    g_log = log; g_on = 1;
    g_use_fn = warp_mode_fn();
    g_t_first = ps3_qpc_us();
    spots_load();
    if (const char* e = getenv("DES_MODMENU_HOLD_MS")) { long v = atol(e); if (v >= 0 && v <= 10000) g_cfg.hold_us = (uint64_t)v * 1000ull; }
    if (const char* e = getenv("DES_MODMENU_VERIFY_MS")) { long v = atol(e); if (v >= 0 && v <= 30000) g_cfg.verify_us = (uint64_t)v * 1000ull; }
    if (const char* e = getenv("DES_MODMENU_TEST_WORLD")) {
        while (e && *e) { char* end; const double s = strtod(e, &end); if (*end != ':') break; e = end + 1;
            const char* sc = strchr(e, ';'); std::string cmd = sc ? std::string(e, sc - e) : std::string(e);
            g_test.push_back({ s, cmd, false }); e = sc ? sc + 1 : nullptr; } }
    fprintf(stderr, "[modmenu] teleport: warp via %s, settle hold %llu ms, verify %llu ms, %zu test command(s)\n",
            g_use_fn ? "func_00451430 (the game's own warp)" : "raw stage-manager writes", (unsigned long long)g_cfg.hold_us / 1000, (unsigned long long)g_cfg.verify_us / 1000, g_test.size());
}

void world_tick(ppu_context* ctx, uint64_t now)
{
    if (!g_on) return;
    /* test commands */
    for (TestCmd& t : g_test) if (!t.done && now - g_t_first >= (uint64_t)(t.sec * 1e6)) {
        t.done = true;
        int n = 0; char w[16] = { 0 };
        if (sscanf(t.cmd.c_str(), "%15[a-z],%d", w, &n) >= 1) {
            const std::string k = w;
            if (k == "world") world_activate(W_WORLD0 + n, 0);
            else if (k == "boss") world_activate(W_BOSS0 + n, 0);
            else if (k == "arch") world_activate(W_ARCH, 0);
            else if (k == "warp") { int a = 0, b = 0, pt = 0; if (sscanf(t.cmd.c_str(), "warp,%d,%d,%d", &a, &b, &pt) == 3) { Action ac; ac.kind = Action::WARP; ac.area = a; ac.block = b; ac.point = pt; ac.what = "test warp"; queue(ac); } }
            else if (k == "up") world_activate(W_UP, 0);
            else if (k == "return") world_activate(W_RETURN, 0);
            else if (k == "spot") world_activate(W_SPOT0 + n - 1, 0);
            else if (k == "save") world_activate(W_SPOT0 + n - 1, 2);
            else if (k == "clear") world_activate(W_SPOT0 + n - 1, 3);
        }
        fprintf(stderr, "[modmenu] test command: %s\n", t.cmd.c_str());
    }
    /* sampling: the stage manager every step, the rest 10 Hz while something runs, else 4 Hz */
    sample_stage(ctx, g_x);
    const uint64_t every = (g_m.busy() || g_save_pending >= 0) ? 100000ull : 250000ull;
    if (g_x.stage_req || g_x.stage_busy) {                          /* a load: the guest lookups would run on a half-built world */
        g_x.chr = false; g_x.where_ok = false; g_x.chr_match = false; g_x.menu_mask = 0;
    } else if (now - g_t_full >= every) { g_t_full = now; sample_full(ctx, g_x); }
    settle_update(g_settle, g_x, now);
    if (g_log && now - g_t_log >= 3000000ull) { g_t_log = now;
        fprintf(stderr, "[modmenu] world: at %d,%d %.2f %.2f %.2f chr %08X local %08X req %d map %08X hp>0 %d mask %08X gate %s\n", g_x.area, g_x.block, (double)g_x.xyz[0], (double)g_x.xyz[1], (double)g_x.xyz[2],
                g_x.chr_ptr, local_player(ctx), g_x.stage_req, stage_mgr(ctx) ? vm_read32(stage_mgr(ctx) + 8) : 0u, g_x.alive, g_x.menu_mask, gate_text(g_gate)); }
    g_gate = gate_of(g_settle, g_x, now, g_cfg.hold_us);
    if (g_log && now < g_trace_until && now - g_t_trace >= 200000ull) { g_t_trace = now;       /* after a warp / place: a 5 Hz trail */
        fprintf(stderr, "[modmenu] trace %d,%d %.2f %.2f %.2f hp %d chr %08X gate %s\n", g_x.area, g_x.block, (double)g_x.xyz[0], (double)g_x.xyz[1], (double)g_x.xyz[2],
                g_x.chr_ptr ? (int)(int32_t)vm_read32(g_x.chr_ptr + 0x3C4) : -1, g_x.chr_ptr, gate_text(g_gate)); }
    if (g_gate != g_gate_logged) {
        if (g_log) fprintf(stderr, "[modmenu] world: gate %s (chr %08X req %d busy %d match %d mask %08X map %d,%d)\n", gate_text(g_gate), g_x.chr_ptr, g_x.stage_req, g_x.stage_busy, g_x.chr_match, g_x.menu_mask, g_x.area, g_x.block);
        g_gate_logged = g_gate; g_changed = true;
    }
    /* Save here: a fresh read, needs a player in a known map */
    if (g_save_pending >= 0) {
        const int i = g_save_pending; g_save_pending = -1;
        const uint32_t chr = player_chr(ctx); int a, b; float p[3];
        if (!chr || !read_where(ctx, chr, &a, &b, p)) say("Not now: no player", true);
        else if (g_gate != G_OK && g_gate != G_SETTLING) say(gate_text(g_gate), true);
        else if (!spot_ids_ok(a, b) || !spot_coords_ok(p[0], p[1], p[2]) || (p[0] == 0 && p[1] == 0 && p[2] == 0)) say("Cannot save a spot here", true);
        else {
            Spot s; s.used = true; s.area = a; s.block = b; s.x = p[0]; s.y = p[1]; s.z = p[2];
            const Spots keep = g_spots; g_spots.s[i] = s;
            if (spots_store()) say("Saved slot " + std::to_string(i + 1) + ": " + stage_text(a, b), false);
            else { g_spots = keep; say("Could not write the spots file", true); }
        }
    }
    /* the queue */
    if (g_m.busy()) {
        const Cmd c = step(g_m, g_gate, g_x, now, g_cfg);
        if (c.type != Cmd::NONE) { run_cmd(ctx, c, g_x); g_changed = true; }
        if (!g_m.busy()) g_changed = true;
    }
}

}   // namespace modworld
