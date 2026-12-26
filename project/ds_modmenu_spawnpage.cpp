/* Demon's Souls mod menu: the Spawn page's guest side (docs/NOTES.md fix 256). The decisions (grouping, slot choice, cap, pool,
 * offsets, the ground check, the request state machine, the banners, the rows) are the pure code in ds_modmenu_spawnpage.h,
 * unit-tested. The mechanism is the spike's (ds_modmenu_spawn.cpp, scratchpad modmenu/spawn_spike.md); US disc only.
 *
 *   character manager  cm = *(*(TOC[-0x788C] - 0x7FFC)): +4 block list (count +8, container i at +0xC + 4i), container +0x28 part list
 *     (count +8, part j at +0xC + 4j), part +4 == 2: an enemy part; part +0x58 -> entity id, +0x5C -> E: E+0xC think / chr+0x5C id,
 *     E+0x18 NpcParam row of the humanoid parts (> 0) else -1. cm+0xC the slot array (count +0x10, n = +0x14), cm+0x1BC the local player.
 *     The slot of a part's own character = the counter of type-2 parts in load order: that character is the "donor" (its model number
 *     chr+0x64, team chr+0x6C and its name object chr+0x2C are read).
 *   create  enemies func_002997A8(cm, nameWstr, blockIdx, container, partIdx, slot) -> chr or 0; humans func_002999C8(cm, nameWstr, 9,
 *     blockIdx, container, partIdx, slot). The part's entity id is patched to -1 for the call (the clone must not answer to the original's id);
 *     a human's E+0x18 is patched to the chosen NpcParam row. Both are restored at once.
 *   team    chr+0x6C = 6 / 12 (unless 5), then [chr+0x20]+0x160 = -1 and +0x170 = 1 (the target cache), as func_004245B8 does by entity id.
 *   place   func_00273BE0(chr, vr2 = x y z 0) (the Teleport page's own placement), at the player's position + the candidate offset.
 *   donor   a clone inherits the STREAMING state of the part it is cloned from (a clone of a part whose own character is streamed out never
 *           appears: position 0,0,0, flag 0x200000 in chr+0x314, whatever the placement). Enemies: the part whose own character is active
 *           and nearest to the player. Humans (all their own characters are streamed out): a part whose ground, the collision part E+0x1C of its
 *           container, is one an active character stands on. No such part = "(far)" and the row is off.
 *   ground  the game has no height query we call, so the character is WATCHED after the placement (modsp::ground_check): fallen far below,
 *           still at 0,0,0 after 2.5 s -> put on the next candidate offset (at most 6), then given up and hidden.
 *   despawn SetDisable(chr, 1) = func_00272E28 ONLY. func_00295EC0 (removal) froze the game in 6 of 7 spike runs: never called.
 *   forget  the manager is re-created on every block load: a signature (cm, block list, cap, n, local player) differing from the one the
 *           characters were made under clears every pointer; every tracked character is also re-checked against the slot array.
 *   pool    humans take one of 16 enemy-data entries (GameDataMan+0x14, GameDataMan = *(u32*)0x01B4EF9C); a NULL entry is free.
 * DES_MODMENU_TEST_SPAWNPAGE="<sec>:<cmd>;..." (test, seconds after the first step): spawn,<model>,<h|f>,<count>[,<row>] | despawn | groups |
 * each,<h|f> (one of every offered group, one after the other). The same code path as the page's Spawn row. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <algorithm>
#include "ppu_recomp.h"
#include "ds_modmenu_spawnpage.h"
#include "ds_modmenu_guest.h"   /* Windows: calls by guest address, no weak symbols */

extern "C" {
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
void ps3_indirect_call(ppu_context* ctx);
unsigned long long ps3_qpc_us(void);
}
#ifndef _WIN32
void func_002997A8(ppu_context* ctx) __attribute__((weak));   /* ChrCreate, enemies */
void func_002999C8(ppu_context* ctx) __attribute__((weak));   /* ChrCreate, humanoid (NpcParam) parts */
void func_00273BE0(ppu_context* ctx) __attribute__((weak));   /* lua_LoadChrPos: place chr at vr2 */
void func_00272E28(ppu_context* ctx) __attribute__((weak));   /* SetDisable impl (chr, b) */
#endif

namespace modsp {
namespace {

typedef void (*GuestFn)(ppu_context*);
GuestFn guest_fn(uint32_t addr)
{
#ifdef _WIN32
    switch (addr) {
    case 0x2997A8: return mm_thunk<0x2997A8>;
    case 0x2999C8: return mm_thunk<0x2999C8>;
    case 0x273BE0: return mm_thunk<0x273BE0>;
    case 0x272E28: return mm_thunk<0x272E28>;
    }
    return nullptr;
#else
    switch (addr) {
    case 0x2997A8: return func_002997A8;
    case 0x2999C8: return func_002999C8;
    case 0x273BE0: return func_00273BE0;
    case 0x272E28: return func_00272E28;
    }
    return nullptr;
#endif
}
class Frame {
public:
    explicit Frame(ppu_context* ctx) : c_(ctx), save_(*ctx) { c_->gpr[1] = (save_.gpr[1] - 0x400) & ~0xFull; }
    ~Frame() { *c_ = save_; }
    Frame(const Frame&) = delete; Frame& operator=(const Frame&) = delete;
    uint32_t scratch() const { return (uint32_t)c_->gpr[1] + 0x200; }
    ppu_context* ctx() { return c_; }
    uint64_t call(uint32_t addr, uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0, uint64_t a6 = 0, uint64_t a7 = 0, uint64_t a8 = 0, uint64_t a9 = 0)
    {
        GuestFn fn = guest_fn(addr);
        if (!fn) return 0;
        c_->gpr[2] = save_.gpr[2];
        c_->gpr[3] = a3; c_->gpr[4] = a4; c_->gpr[5] = a5; c_->gpr[6] = a6; c_->gpr[7] = a7; c_->gpr[8] = a8; c_->gpr[9] = a9;
        c_->lr = 0x0001B8D0; fn(c_);
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c_); }   /* DRAIN_TRAMPOLINE */
        return c_->gpr[3];
    }
private:
    ppu_context* c_; ppu_context save_;
};

/* ---- state ---- */
int g_log = 0, g_on = 0;
std::vector<std::pair<std::string, bool>> g_msgs;
bool g_changed = false;
uint64_t g_t_first = 0, g_t_look = 0, g_t_status = 0, g_t_watch = 0;
std::vector<Group> g_groups;
std::vector<int> g_hrows;
bool g_scanned = false, g_visible = false, g_cursor_reset = false;
std::vector<uint8_t> g_avail;
uint64_t g_t_avail = 0;
Sel g_sel;
Heading g_head;
Machine g_m;
struct Sig { uint32_t cm = 0, bl = 0, cap = 0, n = 0, local = 0; bool operator==(const Sig& o) const { return cm == o.cm && bl == o.bl && cap == o.cap && n == o.n && local == o.local; } } g_sig;
struct Ent { uint32_t chr = 0, slot = 0; int batch = 0, k = 0, idx = 0, n = 1; uint64_t t_place = 0, t_active = 0, t_log = 0; float ref_y = 0; bool done = false, hidden = false, human = false; };
std::vector<Ent> g_ents;
struct BatchRec { Batch b; bool reported = false; };
std::vector<BatchRec> g_batches;
bool g_despawn = false;
int g_free_slots = 0, g_pool = -1, g_alive = 0;
struct TestCmd { double sec; std::string cmd; bool done; };
std::vector<TestCmd> g_test;
std::vector<int> g_each; int g_each_side = S_FRIENDLY;     /* the test: one of every group */

void say(const std::string& t, bool bad)
{
    g_msgs.push_back({ t, bad }); g_changed = true;
    if (g_log) fprintf(stderr, "[modmenu] spawn page: %s%s\n", bad ? "FAILED: " : "", t.c_str());
}
bool plausible(uint32_t a) { return a >= 0x00010000u && a < 0xD0000000u; }
float rdf(uint32_t a) { const uint32_t w = vm_read32(a); float f; memcpy(&f, &w, 4); return f; }

uint32_t chr_man(ppu_context* ctx)
{
    const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t p = t8 ? vm_read32(t8 - 0x7FFC) : 0;
    const uint32_t cm = p ? vm_read32(p) : 0;
    return plausible(cm) ? cm : 0;
}
bool stage_idle(ppu_context* ctx)
{
    const uint32_t p0 = vm_read32((uint32_t)ctx->gpr[2] - 0x7B44);
    const uint32_t p1 = p0 ? vm_read32(p0 - 0x7FFC) : 0, m = p1 ? vm_read32(p1) : 0;
    return m && vm_read8(m + 4) == 0 && vm_read32(m + 8) == 0xFFFFFFFFu;
}
Sig sig_of(uint32_t cm)
{
    Sig s; if (!cm) return s;
    s.cm = cm; s.bl = vm_read32(cm + 4); s.cap = vm_read32(cm + 0x10); s.n = vm_read32(cm + 0x14); s.local = vm_read32(cm + 0x1BC);
    return s;
}
/* the human pool: GameDataMan + 0x14 -> 16 entries, a NULL one is free; -1 = unreadable */
int read_pool()
{
    const uint32_t gm = vm_read32(0x01B4EF9Cu);
    if (!plausible(gm)) return -1;
    const uint32_t arr = vm_read32(gm + 0x14);
    if (!plausible(arr)) return -1;
    uint32_t e[kPoolSize]; for (int i = 0; i < kPoolSize; i++) e[i] = vm_read32(arr + 4u * (uint32_t)i);
    return pool_free(e);
}
bool chr_pos(ppu_context* ctx, uint32_t chr, float p[3])
{
    const uint32_t vt = vm_read32(chr), d = plausible(vt) ? vm_read32(vt + 0x70) : 0;
    if (!plausible(d)) return false;
    Frame f(ctx);
    const uint32_t out = f.scratch();
    for (int i = 0; i < 4; i++) vm_write32(out + 4 * i, 0);
    ppu_context* c = f.ctx();
    c->gpr[3] = out; c->gpr[4] = chr; c->ctr = vm_read32(d); c->gpr[2] = vm_read32(d + 4);
    c->lr = 0x0001B8D0; ps3_indirect_call(c);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(c); }
    for (int i = 0; i < 3; i++) p[i] = rdf(out + 4 * (uint32_t)i);
    return true;
}
void place_at(ppu_context* ctx, uint32_t chr, const float xyz[3])
{
    Frame f(ctx);
    const uint32_t v = f.scratch();
    for (int i = 0; i < 3; i++) { uint32_t w; memcpy(&w, &xyz[i], 4); vm_write32(v + 4 * (uint32_t)i, w); }
    vm_write32(v + 12, 0);
    vm_raw_ld16(&f.ctx()->vr[2], v);
    f.call(0x273BE0, chr);
}
void set_team(uint32_t chr, int team)    /* func_004245B8 by pointer: +0x6C unless 5, the target cache reset in the control block */
{
    if ((int32_t)vm_read32(chr + 0x6C) != 5) vm_write32(chr + 0x6C, (uint32_t)team);
    const uint32_t k = vm_read32(chr + 0x20);
    if (plausible(k)) { vm_write8(k + 0x170, 1); vm_write32(k + 0x160, 0xFFFFFFFFu); }
}
bool slot_holds(uint32_t cm, uint32_t slot, uint32_t chr)
{
    const uint32_t cap = vm_read32(cm + 0x10), arr = vm_read32(cm + 0xC);
    return slot < cap && cap <= (uint32_t)kMaxSlots && plausible(arr) && vm_read32(arr + 4 * slot) == chr;
}

/* ---- reading the block's parts ---- */
void scan(ppu_context* ctx)
{
    (void)ctx;
    g_groups.clear(); g_hrows.clear();
    const uint32_t cm = g_sig.cm;
    std::vector<PartInfo> parts;
    const uint32_t bl = vm_read32(cm + 4), nb = plausible(bl) ? vm_read32(bl + 8) : 0;
    const uint32_t arr = vm_read32(cm + 0xC), cap = vm_read32(cm + 0x10);
    uint32_t counter = 0, total = 0, odd = 0;
    if (plausible(arr) && cap && cap <= (uint32_t)kMaxSlots)
        for (uint32_t b = 0; b < nb && b < 16; b++) {
            const uint32_t C = vm_read32(bl + 0xC + 4 * b), L = plausible(C) ? vm_read32(C + 0x28) : 0, np = plausible(L) ? vm_read32(L + 8) : 0;
            for (uint32_t j = 0; j < np && j < 8192; j++) {
                const uint32_t P = vm_read32(L + 0xC + 4 * j);
                if (!plausible(P) || vm_read32(P + 4) != 2) continue;
                const uint32_t slot = counter++; total++;
                if (slot >= cap) continue;
                const uint32_t E = vm_read32(P + 0x5C), donor = vm_read32(arr + 4 * slot);
                if (!plausible(E) || !plausible(donor)) continue;
                PartInfo p; p.P = P; p.C = C; p.bi = b; p.j = j; p.origslot = slot;
                p.model = (int)vm_read32(donor + 0x64); p.team = (int)vm_read32(donor + 0x6C);
                p.think = (int)vm_read32(E + 0xC); p.coll = (int)vm_read32(E + 0x1C); p.npc = (int)vm_read32(E + 0x18); p.human = p.npc > 0;
                { const uint32_t ep = vm_read32(P + 0x58); p.ent = plausible(ep) ? (int)vm_read32(ep) : -1; }
                /* the donor must really be this part's character (the counter would drift if the loader skipped one): */
                const bool match = p.human ? (p.model == 0) : ((int)vm_read32(donor + 0x5C) == p.think && p.model > 0 && p.model < 20000);
                if (!match) { odd++; continue; }
                parts.push_back(p);
            }
        }
    g_groups = group_parts(parts);
    const Group* hg = nullptr; for (const Group& g : g_groups) if (g.human) hg = &g;
    g_hrows = human_rows(hg);
    sel_rekey(g_sel, g_groups);
    if (g_sel.row >= (int)g_hrows.size()) g_sel.row = 0;
    g_scanned = true; g_changed = true;
    fprintf(stderr, "[modmenu] spawn page: scan cm %08X: %u blocks, %u type-2 parts, %zu usable, %u mismatched -> %zu group(s)%s\n", cm, nb, total, parts.size(), odd, g_groups.size(),
            area_has_enemies(g_groups) ? "" : " (NO enemy part to clone: the page is off here)");
    for (const Group& g : g_groups) {
        std::string rows; for (int r : g.rows) rows += (rows.empty() ? "" : ",") + std::to_string(r);
        std::string vs; for (const Variant& v : g.variants) vs += (vs.empty() ? "" : " ") + std::to_string(v.think) + "x" + std::to_string(v.count) + "@b" + std::to_string(v.rep.bi);
        fprintf(stderr, "[modmenu] spawn page:   group %s model c%d x%d variants %s%s%s\n", g.name.c_str(), g.model, g.count, vs.c_str(), g.human ? " rows " : "", rows.c_str());
    }
}
void forget(const char* why)
{
    if (!g_ents.empty() || g_scanned) fprintf(stderr, "[modmenu] spawn page: forget %zu spawned pointer(s), %s\n", g_ents.size(), why);
    g_ents.clear(); g_batches.clear(); g_groups.clear(); g_hrows.clear(); g_avail.clear(); g_scanned = false; g_alive = 0; g_free_slots = 0; g_pool = -1; g_changed = true;
    g_despawn = false; g_each.clear(); g_cursor_reset = true;      /* a new area: the list starts at its top again */
    g_m = Machine();
}

/* ---- creating ---- */
/* A clone inherits the streaming state of the part it is made from, and that follows the part's GROUND: the collision part it stands on
 * (E+0x1C). A part is "usable" when its own character is active (enemies), or when its ground is one an active character stands on
 * (the humans: their own characters are all streamed out, there is no live position to read). */
struct Active { std::vector<uint64_t> ground; };
uint64_t ground_key(const PartInfo& p) { return ground_id(p.bi, p.coll); }
bool donor_live(ppu_context* ctx, uint32_t arr, const PartInfo& p, float pos[3])
{
    const uint32_t donor = vm_read32(arr + 4 * p.origslot);
    pos[0] = pos[1] = pos[2] = 0;
    return plausible(donor) && (int)vm_read32(donor + 0x64) == p.model && chr_pos(ctx, donor, pos) && donor_active(pos, vm_read32(donor + 0x314));
}
void active_ground(ppu_context* ctx, uint32_t arr, Active* a)
{
    for (const Group& g : g_groups) {
        if (g.human) continue;
        for (const Variant& v : g.variants) for (const PartInfo& p : v.parts) { float q[3]; if (donor_live(ctx, arr, p, q)) a->ground.push_back(ground_key(p)); }
    }
    std::sort(a->ground.begin(), a->ground.end()); a->ground.erase(std::unique(a->ground.begin(), a->ground.end()), a->ground.end());
}
bool ground_active(const Active& a, const PartInfo& p) { return std::binary_search(a.ground.begin(), a.ground.end(), ground_key(p)); }

/* The part to clone: of the chosen variant, else of any variant of the model; among the usable parts the one nearest to the player. */
bool pick_part(ppu_context* ctx, const Group& g, int variant, const float pp[3], PartInfo* out, bool* other_variant)
{
    const uint32_t arr = vm_read32(g_sig.cm + 0xC);
    Active act; if (g.human) active_ground(ctx, arr, &act);
    auto best_of = [&](const std::vector<PartInfo>& parts, PartInfo* o) -> bool {
        std::vector<DonorLook> looks(parts.size());
        for (size_t i = 0; i < parts.size(); i++) {
            float p[3];
            if (g.human) {
                looks[i].active = ground_active(act, parts[i]);
                const float dx = rdf(parts[i].P + 0x14) - pp[0], dy = rdf(parts[i].P + 0x18) - pp[1], dz = rdf(parts[i].P + 0x1C) - pp[2];
                looks[i].d2 = dx * dx + dy * dy + dz * dz;
            } else {
                looks[i].active = donor_live(ctx, arr, parts[i], p);
                const float dx = p[0] - pp[0], dy = p[1] - pp[1], dz = p[2] - pp[2];
                looks[i].d2 = dx * dx + dy * dy + dz * dz;
            }
            if (g_log && i < 24) fprintf(stderr, "[modmenu] spawn page:   part look b%u j%u slot %u think %d coll %d part pos %.1f %.1f %.1f -> %s\n", parts[i].bi, parts[i].j, parts[i].origslot, parts[i].think, parts[i].coll,
                                         (double)rdf(parts[i].P + 0x14), (double)rdf(parts[i].P + 0x18), (double)rdf(parts[i].P + 0x1C), looks[i].active ? "usable" : "not");
        }
        const int k = pick_donor(looks);
        if (k < 0) return false;
        *o = parts[(size_t)k]; return true; };
    *other_variant = false;
    const int vi = variant < 0 || variant >= (int)g.variants.size() ? 0 : variant;
    if (best_of(g.variants[(size_t)vi].parts, out)) return true;
    std::vector<PartInfo> all; for (const Variant& v : g.variants) all.insert(all.end(), v.parts.begin(), v.parts.end());
    if (best_of(all, out)) { *other_variant = g.variants.size() > 1; return true; }
    return false;
}

/* Which groups have a usable part now (guest reads, only while the page is on screen). */
void refresh_avail(ppu_context* ctx)
{
    const uint32_t arr = vm_read32(g_sig.cm + 0xC);
    std::vector<uint8_t> a(g_groups.size(), 0);
    Active act; active_ground(ctx, arr, &act);
    for (size_t i = 0; i < g_groups.size(); i++) {
        const Group& g = g_groups[i];
        for (const Variant& v : g.variants) {
            for (const PartInfo& p : v.parts) { float q[3]; if (g.human ? ground_active(act, p) : donor_live(ctx, arr, p, q)) { a[i] = 1; break; } }
            if (a[i]) break;
        }
    }
    if (a != g_avail) { g_avail = a; g_changed = true; }
}

uint32_t create_one(ppu_context* ctx, const Group& g, const PartInfo& p, uint32_t slot, int row, std::string* err)
{
    const uint32_t cm = g_sig.cm;
    const uint32_t arr = vm_read32(cm + 0xC);
    const uint32_t donor = vm_read32(arr + 4 * p.origslot);
    const uint32_t E = vm_read32(p.P + 0x5C);
    if (!plausible(donor) || !plausible(E) || vm_read32(p.P + 4) != 2 || (int)vm_read32(donor + 0x64) != p.model) { *err = "donor gone"; return 0; }
    if (vm_read32(arr + 4 * slot) != 0) { *err = "slot busy"; return 0; }
    const uint32_t entp = vm_read32(p.P + 0x58);
    const uint32_t save_ent = plausible(entp) ? vm_read32(entp) : 0;
    const uint32_t save18 = vm_read32(E + 0x18);
    if (plausible(entp)) vm_write32(entp, 0xFFFFFFFFu);
    if (g.human && row > 0 && (uint32_t)row != save18) vm_write32(E + 0x18, (uint32_t)row);
    uint32_t ret = 0;
    {
        Frame f(ctx);
        const uint32_t nm = f.scratch() + 0x80;
        for (int i = 0; i < 0x20; i += 4) vm_write32(nm + (uint32_t)i, vm_read32(donor + 0x2C + (uint32_t)i));
        if (g.human) ret = (uint32_t)f.call(0x2999C8, cm, nm, 9, p.bi, p.C, p.j, slot);
        else ret = (uint32_t)f.call(0x2997A8, cm, nm, p.bi, p.C, p.j, slot);
    }
    if (plausible(entp)) vm_write32(entp, save_ent);
    vm_write32(E + 0x18, save18);
    if (!plausible(ret)) { *err = g.human ? "pool full or refused" : "refused"; return 0; }
    if (!slot_holds(cm, slot, ret)) { *err = "not in the slot"; return 0; }
    return ret;
}

int alive_count(ppu_context* ctx)
{
    (void)ctx;
    int n = 0;
    for (const Ent& e : g_ents) if (!e.hidden && g_sig.cm && slot_holds(g_sig.cm, e.slot, e.chr) && (int32_t)vm_read32(e.chr + 0x3C4) > 0) n++;
    return n;
}
void refresh_status(ppu_context* ctx)
{
    if (!g_sig.cm || !g_scanned) { g_free_slots = 0; g_alive = 0; g_pool = -1; return; }
    const uint32_t arr = vm_read32(g_sig.cm + 0xC);
    std::vector<uint32_t> s(g_sig.cap <= (uint32_t)kMaxSlots ? g_sig.cap : 0);
    for (size_t i = 0; i < s.size(); i++) s[i] = vm_read32(arr + 4 * (uint32_t)i);
    const int fs = free_slots(s.data(), (uint32_t)s.size(), g_sig.n), pl = read_pool(), al = alive_count(ctx);
    if (fs != g_free_slots || pl != g_pool || al != g_alive) g_changed = true;
    g_free_slots = fs; g_pool = pl; g_alive = al;
}

void exec_spawn(ppu_context* ctx, const Request& req)
{
    if (req.group < 0 || req.group >= (int)g_groups.size()) { say("Nothing to spawn", true); return; }
    const Group g = g_groups[(size_t)req.group];
    uint32_t pchr = 0; int a = 0, b = 0; float pp[3] = { 0, 0, 0 };
    if (!modworld::guest_player_where(ctx, &pchr, &a, &b, pp) || (pp[0] == 0 && pp[1] == 0 && pp[2] == 0)) { say("Cannot read your position", true); return; }
    const uint32_t cm = g_sig.cm, arr = vm_read32(cm + 0xC);
    std::vector<uint32_t> s(g_sig.cap <= (uint32_t)kMaxSlots ? g_sig.cap : 0);
    for (size_t i = 0; i < s.size(); i++) s[i] = vm_read32(arr + 4 * (uint32_t)i);
    const int want = req.count < 1 ? 1 : req.count > kMaxCount ? kMaxCount : req.count;
    refresh_status(ctx);
    std::string why;
    const int k = allowed_count(want, g_alive, free_slots(s.data(), (uint32_t)s.size(), g_sig.n), g.human, g_pool, &why);
    BatchRec br; br.b.name = g.name; br.b.side = req.side; br.b.human = g.human; br.b.wanted = want; br.b.limit = why;
    if (k <= 0) { say(why.empty() ? "Nothing spawned" : why, true); return; }
    PartInfo donor; bool other = false;
    if (!pick_part(ctx, g, req.variant, pp, &donor, &other)) { say("No " + g.name + " is near enough (they stream in as you get close)", true); return; }
    { const uint32_t d = vm_read32(arr + 4 * donor.origslot); float dp[3] = { 0, 0, 0 }; chr_pos(ctx, d, dp);
      fprintf(stderr, "[modmenu] spawn page: donor part's own position %.2f %.2f %.2f\n", (double)rdf(donor.P + 0x14), (double)rdf(donor.P + 0x18), (double)rdf(donor.P + 0x1C));
      fprintf(stderr, "[modmenu] spawn page: donor part b%u j%u slot %u think %d at %.2f %.2f %.2f flags %08X%s\n", donor.bi, donor.j, donor.origslot, donor.think, (double)dp[0], (double)dp[1], (double)dp[2], vm_read32(d + 0x314), other ? " (another variant: the chosen one is not near)" : ""); }
    const int bid = (int)g_batches.size();
    const int row = g.human && !g_hrows.empty() ? g_hrows[(size_t)wrap(req.row, (int)g_hrows.size())] : 0;
    for (int i = 0; i < k; i++) {
        const int slot = choose_slot(s.data(), (uint32_t)s.size(), g_sig.n);
        if (slot < 0) { if (br.b.limit.empty()) br.b.limit = "No free slot"; break; }
        std::string err;
        const uint32_t chr = create_one(ctx, g, donor, (uint32_t)slot, row, &err);
        if (!chr) {
            fprintf(stderr, "[modmenu] spawn page: create %s slot %d failed: %s\n", g.name.c_str(), slot, err.c_str());
            br.b.failed_create++;
            if (g.human) break;                   /* the pool is a shared limit: the next one fails too */
            continue;
        }
        s[(size_t)slot] = chr;
        set_team(chr, team_of(req.side));
        float c[3] = { pp[0], pp[1] + 0.25f, pp[2] }, dx, dz;
        candidate(g_head, 0, i, k, &dx, &dz); c[0] += dx; c[2] += dz;
        place_at(ctx, chr, c);
        Ent e; e.chr = chr; e.slot = (uint32_t)slot; e.batch = bid; e.k = 0; e.idx = i; e.n = k; e.t_place = ps3_qpc_us(); e.ref_y = pp[1]; e.human = g.human;
        g_ents.push_back(e); br.b.created++;
        fprintf(stderr, "[modmenu] spawn page: created %s chr %08X slot %d team %d hp %d/%d row %d at %.2f %.2f %.2f (player %.2f %.2f %.2f, heading %s %.2f %.2f)\n", g.name.c_str(), chr, slot, (int)vm_read32(chr + 0x6C),
                (int32_t)vm_read32(chr + 0x3C4), (int32_t)vm_read32(chr + 0x3C8), row, (double)c[0], (double)c[1], (double)c[2], (double)pp[0], (double)pp[1], (double)pp[2], g_head.have ? "known" : "unknown", (double)g_head.hx, (double)g_head.hz);
    }
    if (br.b.created == 0) { bool bad; say(batch_text(br.b, &bad), true); refresh_status(ctx); return; }
    g_batches.push_back(br);
    g_changed = true;
    refresh_status(ctx);
}

void exec_despawn(ppu_context* ctx)
{
    int n = 0;
    for (const Ent& e : g_ents)
        if (g_sig.cm && slot_holds(g_sig.cm, e.slot, e.chr)) { Frame f(ctx); f.call(0x272E28, e.chr, 1); n++; }
    g_ents.clear(); g_batches.clear(); g_each.clear();
    say(n ? "Despawned " + std::to_string(n) : "Nothing to despawn", n == 0);
    refresh_status(ctx);
}

/* watch the placed characters: ground check, retry on the next candidate, give up */
void watch(ppu_context* ctx, uint64_t now)
{
    for (Ent& e : g_ents) {
        if (e.done) continue;
        if (!g_sig.cm || !slot_holds(g_sig.cm, e.slot, e.chr)) { e.done = true; e.hidden = true; if (e.batch < (int)g_batches.size()) g_batches[(size_t)e.batch].b.failed_start++; continue; }
        float p[3] = { 0, 0, 0 };
        if (!chr_pos(ctx, e.chr, p)) continue;
        if (g_log && now - e.t_log >= 1000000ull) { e.t_log = now; fprintf(stderr, "[modmenu] spawn page: watch %08X pos %.2f %.2f %.2f hp %d team %u fl310 %08X%08X k %d age %.1f s\n", e.chr, (double)p[0], (double)p[1], (double)p[2], (int32_t)vm_read32(e.chr + 0x3C4), vm_read32(e.chr + 0x6C), vm_read32(e.chr + 0x310), vm_read32(e.chr + 0x314), e.k, (double)(now > e.t_place ? now - e.t_place : 0) / 1e6); }
        const bool nz = p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f;
        if (nz && !e.t_active) e.t_active = now;                    /* the settle time counts from the moment it is active */
        const uint64_t t0 = nz ? e.t_active : e.t_place;
        const uint64_t age = now > t0 ? now - t0 : 0;                  /* the step's clock was read before the creation's */
        const Verdict v = ground_check(e.ref_y, p, age, e.k);
        BatchRec* br = e.batch < (int)g_batches.size() ? &g_batches[(size_t)e.batch] : nullptr;
        if (v == V_OK) { e.done = true; if (br) br->b.ok++; fprintf(stderr, "[modmenu] spawn page: %08X on the ground after %d try(ies): %.2f %.2f %.2f\n", e.chr, e.k + 1, (double)p[0], (double)p[1], (double)p[2]); }
        else if (v == V_RETRY) {
            uint32_t pchr; int a, b; float pp[3];
            fprintf(stderr, "[modmenu] spawn page: %08X at %.2f %.2f %.2f (placed for y %.2f, candidate %d): no ground -> next candidate\n", e.chr, (double)p[0], (double)p[1], (double)p[2], (double)e.ref_y, e.k);
            if (!modworld::guest_player_where(ctx, &pchr, &a, &b, pp)) { e.done = true; e.hidden = true; { Frame f(ctx); f.call(0x272E28, e.chr, 1); } if (br) br->b.failed_ground++; continue; }
            e.k++;
            float dx, dz; candidate(g_head, e.k, e.idx, e.n, &dx, &dz);
            const float c[3] = { pp[0] + dx, pp[1] + 0.25f, pp[2] + dz };
            place_at(ctx, e.chr, c); e.t_place = now; e.t_active = now; e.ref_y = pp[1];
        } else if (v == V_GONE) {
            e.done = true; e.hidden = true; { Frame f(ctx); f.call(0x272E28, e.chr, 1); }
            if (br) br->b.failed_start++;
            fprintf(stderr, "[modmenu] spawn page: %08X never became active (still at 0,0,0 after %.1f s): hidden\n", e.chr, (double)age / 1e6);
        } else if (v == V_FAIL) {
            e.done = true; e.hidden = true; { Frame f(ctx); f.call(0x272E28, e.chr, 1); }
            if (br) br->b.failed_ground++;
            fprintf(stderr, "[modmenu] spawn page: %08X: no ground on any candidate: hidden\n", e.chr);
        }
    }
    /* finished batches say what happened; spawned ones stay in the list (alive count, despawn), the failed ones leave */
    for (size_t i = 0; i < g_batches.size(); i++) {
        BatchRec& r = g_batches[i];
        if (r.reported || r.b.created == 0 || r.b.pending()) continue;
        r.reported = true;
        bool bad; const std::string t = batch_text(r.b, &bad); say(t, bad);
    }
    for (size_t i = g_ents.size(); i-- > 0;) {        /* characters hidden because of no ground are not tracked any more */
        const Ent& e = g_ents[i];
        if (e.done && g_sig.cm && !slot_holds(g_sig.cm, e.slot, e.chr)) g_ents.erase(g_ents.begin() + (long)i);
    }
}

bool request(const Request& r)
{
    if (!g_on) return false;
    if (!enqueue(g_m, r, ps3_qpc_us())) { say("Busy: wait for the last spawn", true); return false; }
    g_changed = true; return true;
}

}   // namespace

/* ---- the menu's side ---- */
bool take_message(std::string* msg, bool* bad)
{
    if (g_msgs.empty()) return false;
    *msg = g_msgs.front().first; *bad = g_msgs.front().second; g_msgs.erase(g_msgs.begin()); return true;
}
bool changed() { const bool c = g_changed; g_changed = false; return c; }
void set_visible(bool on) { g_visible = on; }
bool take_cursor_reset() { const bool r = g_cursor_reset; g_cursor_reset = false; return r; }
void build_page_rows(std::vector<modui::Row>* rows, std::vector<int>* ids)
{
    PageState st;
    modworld::Sample x; const bool have = modworld::world_sample(&x);
    st.player = have && x.chr && !(x.stage_req || x.stage_busy);
    st.gate = modworld::world_gate();
    st.scanned = g_scanned; st.groups = &g_groups; st.hrows = g_hrows; st.avail = g_avail; st.sel = g_sel;
    st.free_slots = g_free_slots; st.pool = g_pool; st.alive = g_alive;
    build_rows(rows, ids, st);
}
bool activate(int id, int dir)
{
    if (!g_on) return false;
    if (g_log) fprintf(stderr, "[modmenu] row spawn page id %d dir %d\n", id, dir);
    const int d = dir == 0 ? +1 : dir;                      /* Cross on a stepper = next */
    const bool step = dir == 0 || dir == -1 || dir == 1;
    switch (id) {
    case SP_MODEL: if (step) sel_model(g_sel, g_groups, d); break;
    case SP_VARIANT: if (step) sel_variant(g_sel, g_groups, d); break;
    case SP_SIDE:  if (step) sel_side(g_sel, d); break;
    case SP_COUNT: if (step) sel_count(g_sel, d); break;
    case SP_ROW:   if (step) sel_row(g_sel, g_hrows, d); break;
    case SP_GO:
        if (dir != 0) break;
        if (!g_scanned || g_groups.empty() || g_sel.model < 0 || g_sel.model >= (int)g_groups.size()) { say("Nothing to clone here", true); break; }
        { Request r; r.group = g_sel.model; r.variant = g_sel.variant; r.side = g_sel.side; r.count = g_sel.count; r.row = g_sel.row; r.name = g_groups[(size_t)g_sel.model].name; request(r); }
        break;
    case SP_DESPAWN: if (dir == 0) g_despawn = true; break;
    default: return false;
    }
    g_changed = true;
    return true;
}

void init(ppu_context* ctx, int log)
{
    (void)ctx;
    g_log = log; g_on = 1; g_t_first = ps3_qpc_us();
    if (const char* e = getenv("DES_MODMENU_TEST_SPAWNPAGE")) {
        while (e && *e) { char* end; const double s = strtod(e, &end); if (*end != ':') break; e = end + 1;
            const char* sc = strchr(e, ';'); std::string cmd = sc ? std::string(e, sc - e) : std::string(e);
            g_test.push_back({ s, cmd, false }); e = sc ? sc + 1 : nullptr; } }
    fprintf(stderr, "[modmenu] spawn page: on (%zu test command(s)); creators %s / %s\n", g_test.size(), guest_fn(0x2997A8) ? "yes" : "MISSING", guest_fn(0x2999C8) ? "yes" : "MISSING");
}

static void run_test(const std::string& cmd)
{
    char w[16] = { 0 };
    if (sscanf(cmd.c_str(), "%15[a-z]", w) < 1) return;
    const std::string k = w;
    if (k == "spawn") {
        int model = -1, count = 1, row = 0; char sd = 'h';
        const int got = sscanf(cmd.c_str(), "spawn,%d,%c,%d,%d", &model, &sd, &count, &row);
        if (got < 1) return;
        int gi = -1; for (size_t i = 0; i < g_groups.size(); i++) if (g_groups[i].model == model) { gi = (int)i; break; }
        if (gi < 0) { say("Test: no group for model " + std::to_string(model), true); return; }
        g_sel.model = gi; g_sel.key_model = g_groups[(size_t)gi].model; g_sel.variant = 0;
        g_sel.side = sd == 'f' ? S_FRIENDLY : S_HOSTILE; g_sel.count = count < 1 ? 1 : count > kMaxCount ? kMaxCount : count; g_sel.row = 0;
        for (size_t i = 0; i < g_hrows.size(); i++) if (g_hrows[i] == row) g_sel.row = (int)i;
        activate(SP_GO, 0);
    } else if (k == "despawn") activate(SP_DESPAWN, 0);
    else if (k == "groups") { fprintf(stderr, "[modmenu] spawn page: groups (%zu, scanned %d)\n", g_groups.size(), g_scanned); }
    else if (k == "each") {
        char sd = 'f'; sscanf(cmd.c_str(), "each,%c", &sd); g_each_side = sd == 'h' ? S_HOSTILE : S_FRIENDLY;
        g_each.clear(); for (size_t i = 0; i < g_groups.size(); i++) if (!g_groups[i].human) g_each.push_back((int)i);
    }
}

void tick(ppu_context* ctx, uint64_t now)
{
    if (!g_on) return;
    for (TestCmd& t : g_test) if (!t.done && now - g_t_first >= (uint64_t)(t.sec * 1e6)) { t.done = true; fprintf(stderr, "[modmenu] spawn page: test command: %s\n", t.cmd.c_str()); run_test(t.cmd); }
    /* the manager: a new signature = a new area / block: forget everything */
    const uint32_t cm = chr_man(ctx);
    const Sig sg = sig_of(cm);
    if (!(sg == g_sig)) { forget(cm ? "the character manager changed (a block was loaded)" : "no character manager"); g_sig = sg; }
    modworld::Gate gate = modworld::world_gate();
    if (now - g_t_look >= 100000ull) {                 /* the heading, from the Teleport module's position samples */
        g_t_look = now;
        modworld::Sample x;
        if (modworld::world_sample(&x) && x.where_ok && x.chr && !x.stage_req && !x.stage_busy) g_head.feed(x.xyz[0], x.xyz[2]);
        else g_head.reset();
    }
    const bool idle = cm && stage_idle(ctx);
    if (cm && !g_scanned && idle && gate == modworld::G_OK) scan(ctx);
    if (g_scanned && now - g_t_status >= 250000ull) { g_t_status = now; refresh_status(ctx); }
    if (g_scanned && g_visible && idle && now - g_t_avail >= 700000ull) { g_t_avail = now; refresh_avail(ctx); }
    if (g_despawn) { g_despawn = false; if (g_ents.empty()) say("Nothing to despawn", true); else if (g_scanned && idle) exec_despawn(ctx); else say("Not now: the game is busy, try again in a moment", true); }
    if (g_m.busy()) {
        const Cmd c = step(g_m, gate, idle, g_scanned, now);
        if (c.type == Cmd::FAIL) say(c.msg, true);
        else if (c.type == Cmd::SPAWN) exec_spawn(ctx, c.req);
    } else if (!g_each.empty() && g_scanned && gate == modworld::G_OK) {         /* test: one group after the other, when the last batch is settled */
        bool pend = false; for (const BatchRec& r : g_batches) if (!r.reported) pend = true;
        if (!pend) { Request r; r.group = g_each.front(); g_each.erase(g_each.begin()); r.side = g_each_side; r.count = 1; r.name = g_groups[(size_t)r.group].name; request(r); }
    }
    if (!g_ents.empty() && now - g_t_watch >= 100000ull) { g_t_watch = now; if (idle) watch(ctx, now); }
}

}   // namespace modsp
