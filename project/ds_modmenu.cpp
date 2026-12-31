/* Demon's Souls in-game mod menu (docs/MOD_MENU_PROPOSAL.md, docs/NOTES.md "Mod menu").
 *
 * Opt-in with DES_MODMENU=1; with the variable unset nothing changes. Open it with F10 (keyboard) or SELECT + L3
 * held (pad). D-pad up / down moves (holding repeats), left / right changes a value, Cross toggles / runs the row,
 * L1 / R1 switch page, Circle goes back out of a sub-page and closes the menu, the chord closes it too. Defaults:
 * the chord in libs/input/modmenu_input.h, the rows and their text in build_rows() below, the look (colours, sizes)
 * in ds_modmenu_ui.h's Theme / Metrics.
 *
 * Who does what:
 *   cellPad.c (pad_modmenu_apply, on whichever thread polls the pad): the chord, the input masking and the menu's
 *     edges (with auto-repeat), through the pure logic in libs/input/modmenu_input.h. It only publishes
 *     g_ps3_modmenu_open and one counter per edge; it touches no game state.
 *   dsmod_step (the game thread, once per game step, called from br_step() = the top of the lifted per-step
 *     function func_0001B8D0, so before anything that can return early): reads those, moves the cursor, changes
 *     settings, applies them to the game's memory, and redraws the panel when something changed. ALL guest memory
 *     access is in this file.
 *   ds_modmenu_ui.cpp: the toolkit (pure CPU): lists of rows -> a premultiplied RGBA picture with TrueType text,
 *     sent through ds_overlay_image(DS_OV_MODMENU) ONLY when it changed. That is the renderer's single image slot,
 *     shared (project/ds_overlay.h) with the trophy popup, which wins while it is up; the boss rush timer owns it
 *     otherwise, so the menu is hard-disabled with DES_BOSS_RUSH (and with co-op, coop_mode()).
 *   ds_modmenu_backup.h: the save-folder backup (pure std::filesystem) that precedes the first souls write.
 *
 * Rows (every one has a one-line help text):
 *   Player: God mode, Easy mode damage, Mana regen, Infinite stamina (settings, applied every step), Heal now (one
 *     refill), Souls +1,000 / +10,000 / +100,000 (PERSISTENT: backup first, see below).
 *   Info: live readouts at ~4 Hz (area, block, spawn point, position, HP / MP / stamina, souls, game step, steps a
 *     second) and a sub-page "Save backups". Action rows are greyed out while there is no player (title, loading).
 *
 *   Spawn (ds_modmenu_spawnpage.*, docs/NOTES.md fix 256): clones a placed enemy part of the current area with the game's own character creators,
 *     hostile or friendly, 1 to 5, about 3 m ahead; humans from a few NpcParam rows; Despawn all (SetDisable only). Nothing persists.
 *
 *   Items (ds_modmenu_items.*, docs/NOTES.md fix 255): a searchable list of every item from <gamedata>/modmenu/items.tsv (built locally by
 *     tools/make_item_catalog.py); Cross gives the chosen amount through the game's AddInventoryItem / SetMagicGameDataStateForEvent.
 *
 * Persistent edits (souls, items): before the FIRST one of a session the save folder of this title is copied to
 * <gamedata>/modmenu_backups/<UTC timestamp>/ (ds_modmenu_backup.h). If that copy fails the souls are NOT written and
 * the panel says "Backup failed: souls not changed". After a persistent edit the header shows ALTERED SAVE.
 *
 * The lifted per-step block (patches/lifted-code.patch) keeps DES_GOD / DES_EASY / DES_MANA_REGEN in function-local
 * statics read once, which this file does not edit. So dsmod_step does the god / mana writes itself (the same
 * addresses and the same logic as that block) and drives Easy mode through the lifted code's own global
 * g_des_easy_pct. The one catch: that block only looks up the player's character for the damage hook while its
 * own DES_EASY is on, so an enabled menu sets DES_EASY=1 in the process before the first step (the percent is
 * then ours: 100 = off).
 *
 * Demon's Souls never pauses: the menu does NOT stop the world (the player can be hit while it is open). US disc
 * only for now: the guest addresses are checked against the US TOC and the menu stays off on any other build.
 * DES_MODMENU_LOG=1 logs what the menu does; DES_MODMENU_FONT=<file.ttf> picks another font; DES_MODMENU_TEST_HURT=
 * <sec> (test) drops the player to 1 HP / 0 MP / 0 stamina once, <sec> seconds after the first step. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <cerrno>
#include <map>
#include <vector>
#include <string>
#include <algorithm>
#include "ppu_recomp.h"
#include "ds_modmenu.h"
#include "ds_modmenu_ui.h"
#include "ds_modmenu_backup.h"
#include "ds_modmenu_world.h"
#include "ds_modmenu_items.h"
#include "ds_modmenu_spawn.h"
#include "ds_modmenu_spawnpage.h"
#include "ds_modmenu_guest.h"   /* Windows: calls by guest address, no weak symbols */
#include "ds_overlay.h"   /* the one image slot, shared with the trophy popup */
#include "des_live_visuals.h"   /* Round 75: the Display page changes the live visuals (cellPad.c owns the state) */
#include "../xbox/ui/des_ini.h"   /* Round 77: DesIniMerge, the same merge the Settings page uses (no second copy) */
extern "C" int des_screen_picture(int* aw, int* ah);   /* libs/video/des_screen.c: 0 = 16:9 guest picture, else the DES_SCREEN shape */
/* This tree has no DES_SCREEN shape (the upstream des_screen.c is not carried): the guest picture is always 16:9. */
extern "C" int des_screen_picture(int*, int*) { return 0; }

extern "C" {
extern volatile int g_ps3_modmenu_allow;
extern void (*volatile g_ps3_modmenu_tick)(void);   /* cellPad.c: the per-flip tick (dsmod_step_here) */
extern void (*g_ps3_modmenu_arm)(void);             /* cellPad.c: called from cellPadInit */
int ps3_savedata_busy(void);        /* cellSaveData.c: saves in flight */
unsigned ps3_savedata_seq(void);    /* cellSaveData.c: saves started so far */
extern volatile int g_ps3_modmenu_open;
extern volatile int g_ps3_modmenu_circle_back;
extern volatile unsigned g_ps3_modmenu_ev[11];   /* one counter per MM_EV_* bit */
/* Share of a hit's HP damage the player takes (100 = Easy off). Defined here, not in the stub: the US lift does not
 * define it, and the lifted hit hook (when present) reads it. volatile: written by the menu, read by the hook. */
volatile int g_des_easy_pct = 100;   /* C linkage: inside the extern "C" block above */
extern PPU_THREAD_LOCAL ppu_context* g_active_ctx;
extern PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
unsigned long long ps3_qpc_us(void);
void ps3_indirect_call(ppu_context* ctx);
int coop_mode(void);
uint32_t des_easy_damage(uint32_t chr, uint32_t damage);   /* the lifted hit hook's scaler: 100 -> the percent once g_des_player_chr is set */
/* Fallback for a lift without the Easy-mode hit scaler (the lifted-code patch defines the real one, which wins at link
 * time): no change, i.e. Easy mode off. */
#if defined(PS3RECOMP_UWP)
/* COFF has no weak symbols: this is the one definition. The US lift does not define des_easy_damage. */
extern "C" uint32_t des_easy_damage(uint32_t chr, uint32_t damage) { (void)chr; return damage; }
#else
extern "C" __attribute__((weak)) uint32_t des_easy_damage(uint32_t chr, uint32_t damage) { (void)chr; return damage; }
#endif
}

/* The player lookup and the map lookup are lifted functions whose names differ per region (US func_004142A8 /
 * func_0033BBB8; EU func_00415098, ...). They are referenced weakly so that every region's lift still links; on a
 * region that does not define them (and in init, which also checks the US TOC) the menu stays off. */
#ifndef _WIN32
void func_004142A8(ppu_context* ctx) __attribute__((weak));
void func_0033BBB8(ppu_context* ctx) __attribute__((weak));
#else
/* Windows (COFF) has no weak symbols: the same two, by guest address through the dispatcher (ds_modmenu_guest.h). The
 * menu only turns on for the US disc (init checks the TOC), whose addresses these are. */
static void (* const mm_player_lookup)(ppu_context*) = mm_thunk<0x4142A8>;
static void (* const mm_map_lookup)(ppu_context*) = mm_thunk<0x33BBB8>;
#define func_004142A8 mm_player_lookup
#define func_0033BBB8 mm_map_lookup
#endif

DsModSettings g_dsmod = { 0, 100, 0, 180, 0 };

namespace {

namespace ui = modui;

/* event counter indices (= bit numbers of MM_EV_*) */
enum { EV_UP, EV_DOWN, EV_CROSS, EV_CLOSED, EV_LEFT, EV_RIGHT, EV_TRIANGLE, EV_SQUARE, EV_L1, EV_R1, EV_CIRCLE, EV_N };

/* ---- the rows (edit here) ---- */
enum RowId {
    R_GOD, R_EASY, R_MANA, R_STAM, R_HEAL, R_S1, R_S10, R_S100,                                    /* page Player */
    I_AREA, I_BLOCK, I_SPAWN, I_X, I_Y, I_Z, I_HP, I_MP, I_SP, I_SOULS, I_STEP, I_SPS, I_BACKUPS,  /* page Info */
    B_COUNT, B_LAST, B_WHERE, B_BACK,                                                              /* sub-page Save backups */
    D_COLOR, D_FRACT, D_AA, D_SHARP, D_GAMMA, D_HUD, R_DISP_SAVE                                   /* page Display (live; the last row saves to des.ini) */
};
enum { PG_PLAYER, PG_INFO, PG_TELEPORT, PG_ITEMS, PG_SPAWN, PG_DISPLAY, PG_N, SUB_BACKUPS = PG_N, SUB_WORLDS, SUB_BOSSES, SUB_SPOTS, SUB_ITEMLIST, SUB_SEARCH, LIST_N };   /* the lists: the first three are the pages, the rest sub-pages (g_sub) */
const int kEasySteps[] = { 100, 75, 50, 25 };    /* 100 = off */
const int kEasyN = (int)(sizeof kEasySteps / sizeof kEasySteps[0]);
const char* const kPageTitle[PG_N] = { "MOD MENU / PLAYER", "MOD MENU / INFO", "MOD MENU / TELEPORT", "MOD MENU / ITEMS", "MOD MENU / SPAWN", "MOD MENU / DISPLAY" };
const char* const kTitlePrefix = "BLUS30443";    /* the US disc's save folders (BLUS30443DEMONSS005) */
const uint32_t kSoulsMax = 99999999u;            /* Demon's Souls' displayed / kept maximum (see souls_cap) */

/* ---- state ---- */
int g_state = -1;            /* -1 not initialised, 0 off, 1 on */
int g_log = 0;
int g_open = 0, g_shown = 0, g_dirty = 0;
int g_page = PG_PLAYER, g_sub = 0;      /* g_sub: 0 none, else the sub-page list (SUB_*) */
int g_cur[LIST_N] = { 0 }, g_first[LIST_N] = { 0 };
unsigned g_ev_seen[EV_N];
uint32_t g_god_chr = 0;      /* the character we set the "does not die" bit on (0 = we set none): only that one is cleared */
float g_mana_acc = 0.0f;
unsigned long long g_t_first = 0, g_t_log = 0, g_t_info = 0;
long g_hurt_at[4] = { -1, -1, -1, -1 };   /* DES_MODMENU_TEST_HURT=<sec>[,<sec>...] (seconds after the first step) */
int g_hurt_n = 0;
long g_tsouls_at = -1; long long g_tsouls_n = 0;   /* DES_MODMENU_TEST_SOULS=<sec>:<n> (test): a souls action of n, through the same path as the rows */
std::string g_last_sig;
/* actions queued by the menu, run on the next apply (still inside dsmod_step, on the game thread) */
int g_act_heal = 0;
long long g_act_souls = 0;
/* banner (a transient message in the footer) */
std::string g_banner; int g_banner_bad = 0; unsigned long long g_banner_until = 0;
/* persistent edits */
int g_altered = 0, g_backed_up = 0, g_backup_fail = 0, g_backup_n = 0;
std::string g_backup_dir;
/* the info readouts, refreshed at ~4 Hz while the menu is open */
struct Info {
    bool player = false, pos = false, area_ok = false;
    int area = 0, block = 0, spawn = -1;
    float xyz[3] = { 0, 0, 0 };
    int hp = 0, hpm = 0, mp = 0, mpm = 0, sp = 0, spm = 0;
    bool souls_ok = false; int64_t souls = 0;
    float step = 0, sps = 0;
} g_info;
unsigned long long g_steps = 0, g_steps_log = 0, g_info_steps = 0;

/* setenv / unsetenv, portably: the lifted per-step block reads these with getenv once, in the same process */
void set_env(const char* n, const char* v)
{
#ifdef _WIN32
    _putenv_s(n, v ? v : "");        /* an empty value removes the variable */
#else
    if (v) setenv(n, v, 1); else unsetenv(n);
#endif
}

bool env_on(const char* n) { const char* e = getenv(n); return e && *e && *e != '0'; }

void set_banner(const std::string& t, bool bad)
{
    g_banner = t; g_banner_bad = bad; g_banner_until = ps3_qpc_us() + 3500000ull; g_dirty = 1;
    if (g_log) fprintf(stderr, "[modmenu] banner: %s\n", t.c_str());
}

std::string fmt_int(int64_t v)      /* 12,345 */
{
    char b[32]; snprintf(b, sizeof b, "%lld", (long long)(v < 0 ? -v : v));
    std::string s = b, o;
    for (size_t i = 0; i < s.size(); i++) { if (i && (s.size() - i) % 3 == 0) o += ','; o += s[i]; }
    return v < 0 ? "-" + o : o;
}

/* ---- the game: the lifted per-step block's logic, from project code ---- */
uint32_t player_chr(ppu_context* ctx)
{
    const uint32_t toc = vm_read32((uint32_t)ctx->gpr[2] - 0x7884);
    const uint32_t pp = toc ? vm_read32(toc - 0x7F0C) : 0;
    const uint32_t obj = pp ? vm_read32(pp) : 0;
    if (!obj) return 0;
    if (!func_004142A8) return 0;
    ppu_context save = *ctx;
    ctx->gpr[1] = (save.gpr[1] - 0x400) & ~0xFull;      /* below the caller's frame: the callee's own frames go there */
    ctx->gpr[3] = obj; ctx->gpr[4] = 10000; ctx->gpr[5] = 0; ctx->gpr[6] = 0;
    ctx->lr = 0x0001B8D0; func_004142A8(ctx);
    while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(ctx); }   /* DRAIN_TRAMPOLINE */
    const uint32_t chr = (uint32_t)ctx->gpr[3];
    *ctx = save;
    return chr;
}

/* PlayerGameData = *(*(*(TOC[-0x788C] - 0x8000)) + 8) (as func_00414F88 -> func_00224B10 and boss rush's souls); souls at +0x78 */
uint32_t player_data(ppu_context* ctx, uint32_t* pool_out = nullptr)
{
    const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    if (pool_out) *pool_out = t8;
    const uint32_t q1 = t8 ? vm_read32(t8 - 0x8000) : 0, q2 = q1 ? vm_read32(q1) : 0;
    return q2 ? vm_read32(q2 + 0x8) : 0;
}
/* The souls limit. The game's own clamp in func_004176F8 (the souls penalty) uses an int limit read from
 * *(*(TOC[-0x788C] - 0x7F20)), which holds 999,999,999 on the US disc (read in a run, logged below) -- a generic
 * 32-bit-safe ceiling, not the displayed maximum. Demon's Souls shows and keeps at most 99,999,999 (boss rush caps its
 * souls at the same figure, docs/NOTES.md fix on the souls multiplier), so the limit is the smaller of the two. */
uint32_t souls_cap(ppu_context* ctx)
{
    uint32_t t8 = 0;
    (void)player_data(ctx, &t8);
    const uint32_t p = t8 ? vm_read32(t8 - 0x7F20) : 0;
    const uint32_t v = p ? vm_read32(p) : 0;
    return (v >= 9999999u && v < kSoulsMax) ? v : kSoulsMax;
}

/* area / block / position of the player: the same lookups as the lifted des_chr_where (DES_WHERE), read-only */
void read_where(ppu_context* ctx, uint32_t chr, Info& n)
{
    if (!chr || !func_0033BBB8) return;
    const uint32_t t2 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t xp = t2 ? vm_read32(t2 - 0x7E70) : 0, x = xp ? vm_read32(xp) : 0;
    const uint32_t vt = vm_read32(chr), d = vt ? vm_read32(vt + 0x70) : 0;
    ppu_context save = *ctx;
    ctx->gpr[1] = (save.gpr[1] - 0x400) & ~0xFull;
    const uint32_t out = (uint32_t)ctx->gpr[1] + 0x200;   /* between the callees' frames and ours */
    if (x) {
        vm_write32(out, 0xFFFFFFFFu);
        ctx->gpr[3] = out; ctx->gpr[4] = vm_read32(x + 0x4); ctx->gpr[5] = (int64_t)(int32_t)vm_read32(x + 0x30);
        ctx->lr = 0x0001B8D0; func_0033BBB8(ctx);
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(ctx); }
        n.area = vm_read8(out); n.block = vm_read8(out + 1); n.area_ok = true;
    }
    if (d) {
        for (int i = 0; i < 4; i++) vm_write32(out + 4 * i, 0);
        ctx->gpr[3] = out; ctx->gpr[4] = chr;
        ctx->ctr = vm_read32(d); ctx->gpr[2] = vm_read32(d + 4);
        ctx->lr = 0x0001B8D0; ps3_indirect_call(ctx);
        while (g_trampoline_fn) { void (*tf)(void*) = g_trampoline_fn; g_trampoline_fn = 0; tf(ctx); }
        for (int i = 0; i < 3; i++) { const uint32_t w = vm_read32(out + 4 * i); memcpy(&n.xyz[i], &w, 4); }
        n.pos = true;
    }
    *ctx = save;
}

void refresh_info(ppu_context* ctx, unsigned long long now)
{
    Info n;
    const uint32_t chr = player_chr(ctx);
    n.player = chr != 0;
    if (chr) {
        n.hp = (int32_t)vm_read32(chr + 0x3C4); n.hpm = (int32_t)vm_read32(chr + 0x3C8);
        n.mp = (int32_t)vm_read32(chr + 0x3CC); n.mpm = (int32_t)vm_read32(chr + 0x3D0);
        n.sp = (int32_t)vm_read32(chr + 0x3D4); n.spm = (int32_t)vm_read32(chr + 0x3D8);
        read_where(ctx, chr, n);
        const uint32_t pd = player_data(ctx);
        if (pd) { n.souls = (int32_t)vm_read32(pd + 0x78); n.souls_ok = true; }
        /* the stage manager's last spawn point request (DES_WARP_AT's mgr + 0xC): where the last warp / archstone put us */
        const uint32_t p0 = vm_read32((uint32_t)ctx->gpr[2] - 0x7B44);
        const uint32_t p1 = p0 ? vm_read32(p0 - 0x7FFC) : 0, mgr = p1 ? vm_read32(p1) : 0;
        if (mgr) n.spawn = (int32_t)vm_read32(mgr + 0xC);
    }
    const uint32_t w = vm_read32(0x018C8DB4); memcpy(&n.step, &w, 4);
    if (g_t_info && now > g_t_info) n.sps = (float)((double)(g_steps - g_info_steps) * 1e6 / (double)(now - g_t_info));
    g_t_info = now; g_info_steps = g_steps;
    g_info = n;
}

/* ---- the menu's lists, built from the live state ---- */
struct Rows { std::vector<ui::Row> rows; std::vector<int> ids; };
void add(Rows& r, int id, ui::Row::Kind k, const char* label, const std::string& value, const char* help, bool on = false, bool enabled = true)
{
    ui::Row x; x.kind = k; x.label = label; x.value = value; x.help = help; x.on = on; x.enabled = enabled;
    r.rows.push_back(x); r.ids.push_back(id);
}
std::string f2(float v) { char b[32]; snprintf(b, sizeof b, "%.2f", v); return b; }

bool is_world_list(int l) { return l == PG_TELEPORT || l == SUB_WORLDS || l == SUB_BOSSES || l == SUB_SPOTS; }
bool is_items_list(int l) { return l == PG_ITEMS || l == SUB_ITEMLIST || l == SUB_SEARCH; }
bool is_spawn_list(int l) { return l == PG_SPAWN; }
void build_rows(Rows& r, int list)
{
    const bool pl = g_info.player;
    if (list == PG_PLAYER) {
        add(r, R_GOD, ui::Row::TOGGLE, "God mode", g_dsmod.god ? "ON" : "OFF", "You cannot die: HP, MP and stamina stay full.", g_dsmod.god);
        char ev[16]; if (g_dsmod.easy_pct >= 100) snprintf(ev, sizeof ev, "OFF"); else snprintf(ev, sizeof ev, "%d%%", g_dsmod.easy_pct);
        add(r, R_EASY, ui::Row::STEPPER, "Easy mode damage", ev, "Share of each hit's HP damage you take (OFF = normal).");
        add(r, R_MANA, ui::Row::TOGGLE, "Mana regen", g_dsmod.mana ? "ON" : "OFF", "Slowly refills MP as time passes.", g_dsmod.mana);
        add(r, R_STAM, ui::Row::TOGGLE, "Infinite stamina", g_dsmod.stamina ? "ON" : "OFF", "Stamina is refilled every step. Not saved.", g_dsmod.stamina);
        add(r, R_HEAL, ui::Row::ACTION, "Heal now", "", pl ? "Refill HP, MP and stamina once." : "Needs a player in the world.", false, pl);
        add(r, R_S1,   ui::Row::ACTION, "Souls +1,000",   "", pl ? "Adds souls to your save. Backs it up first." : "Needs a player in the world.", false, pl);
        add(r, R_S10,  ui::Row::ACTION, "Souls +10,000",  "", pl ? "Adds souls to your save. Backs it up first." : "Needs a player in the world.", false, pl);
        add(r, R_S100, ui::Row::ACTION, "Souls +100,000", "", pl ? "Adds souls to your save. Backs it up first." : "Needs a player in the world.", false, pl);
    } else if (list == PG_INFO) {
        const Info& n = g_info;
        const std::string dash = "-";
        add(r, I_AREA,  ui::Row::READOUT, "Area",  n.area_ok ? std::to_string(n.area) : dash, "Area (world) number of the current map.");
        add(r, I_BLOCK, ui::Row::READOUT, "Block", n.area_ok ? std::to_string(n.block) : dash, "Block (stage) number inside the area.");
        add(r, I_SPAWN, ui::Row::READOUT, "Spawn point", n.spawn >= 0 ? std::to_string(n.spawn) : dash, "The last spawn point the game was asked for.");
        add(r, I_X, ui::Row::READOUT, "Position X", n.pos ? f2(n.xyz[0]) : dash, "Your position in the current block, east-west.");
        add(r, I_Y, ui::Row::READOUT, "Position Y", n.pos ? f2(n.xyz[1]) : dash, "Your position in the current block, height.");
        add(r, I_Z, ui::Row::READOUT, "Position Z", n.pos ? f2(n.xyz[2]) : dash, "Your position in the current block, north-south.");
        add(r, I_HP, ui::Row::READOUT, "HP",      n.player ? fmt_int(n.hp) + " / " + fmt_int(n.hpm) : dash, "Hit points now / maximum.");
        add(r, I_MP, ui::Row::READOUT, "MP",      n.player ? fmt_int(n.mp) + " / " + fmt_int(n.mpm) : dash, "Magic points now / maximum.");
        add(r, I_SP, ui::Row::READOUT, "Stamina", n.player ? fmt_int(n.sp) + " / " + fmt_int(n.spm) : dash, "Stamina now / maximum.");
        add(r, I_SOULS, ui::Row::READOUT, "Souls", n.souls_ok ? fmt_int(n.souls) : dash, "The souls you carry.");
        char b[32]; snprintf(b, sizeof b, "%.2f ms", n.step * 1000.0f);
        add(r, I_STEP, ui::Row::READOUT, "Game step", n.step > 0 ? b : dash, "Game time the game advances each step.");
        snprintf(b, sizeof b, "%.1f", n.sps);
        add(r, I_SPS, ui::Row::READOUT, "Steps per second", n.sps > 0 ? b : dash, "How many game steps run each second (60 = full speed).");
        add(r, I_BACKUPS, ui::Row::SUBPAGE, "Save backups", "", "Copies of your save made by this menu.");
    } else if (list == PG_DISPLAY) {
        /* Round 75: the renderer's post-process and HUD, changed live. The values are read from the shared state, so a
         * change made here shows on the next frame, and the sticks follow Fractured Mode at once. Changes stay in memory until the Save row writes des.ini (Round 77). */
        DesLiveVisuals lv;
        des_live_visuals_get(&lv, nullptr);
        static const char* const kColorNames[8] = { "Off", "Subtle", "Vivid", "Remake", "Noir", "Sepia", "Dark", "Autumn" };
        static const char* const kSharpNames[4] = { "Off", "Low", "Med", "High" };
        static const char* const kHudNames[3] = { "Off", "FPS", "Full" };
        add(r, D_COLOR, ui::Row::STEPPER, "Color filter", kColorNames[des_live_clamp(lv.color, 0, 7)],
            "Color grade of the whole picture. Cycles Off, Subtle, Vivid, Remake, Noir, Sepia, Dark, Autumn.");
        add(r, D_FRACT, ui::Row::TOGGLE, "Fractured mode", lv.fractured ? "ON" : "OFF",
            "Mirrors the world left to right, and flips the sticks to match. Takes effect at once.", lv.fractured != 0);
        add(r, D_AA, ui::Row::TOGGLE, "Anti-aliasing", lv.aa ? "FXAA" : "OFF",
            "Smooths jagged edges (FXAA). Costs a little GPU time.", lv.aa != 0);
        add(r, D_SHARP, ui::Row::STEPPER, "Sharpen", kSharpNames[des_live_clamp(lv.sharpen, 0, 3)],
            "Contrast-adaptive sharpening: Off, Low, Med, High.");
        add(r, D_GAMMA, ui::Row::STEPPER, "Gamma", f2(lv.gamma_pct / 100.0f),
            "Brightness curve, 0.50 to 2.00 in steps of 0.05. 1.00 is the game's own.");
        add(r, D_HUD, ui::Row::STEPPER, "Performance HUD", kHudNames[des_live_clamp(lv.hud, 0, 2)],
            "On-screen stats: Off, FPS only, or the full panel.");
        add(r, R_DISP_SAVE, ui::Row::ACTION, "Save to des.ini", "",
            "Writes these six Display settings to des.ini, so they are used at next launch.");
    } else if (is_spawn_list(list)) {
        modsp::build_page_rows(&r.rows, &r.ids);
    } else if (is_items_list(list)) {
        moditems::items_build_rows(&r.rows, &r.ids, list == PG_ITEMS ? moditems::IL_PAGE : list == SUB_ITEMLIST ? moditems::IL_ITEMS : moditems::IL_SEARCH, g_cur[list]);
    } else if (is_world_list(list)) {
        modworld::RowOut ro; modworld::build_rows(ro, list == PG_TELEPORT ? modworld::L_TELEPORT : list == SUB_WORLDS ? modworld::L_WORLDS : list == SUB_BOSSES ? modworld::L_BOSSES : modworld::L_SPOTS,
                                                  modworld::world_page_state(true));
        r.rows = ro.rows; r.ids = ro.ids;
    } else {
        add(r, B_COUNT, ui::Row::READOUT, "Backups this session", std::to_string(g_backup_n), "One is made before the first change to your save.");
        const std::string last = g_backup_dir.empty() ? "-" : g_backup_dir.substr(g_backup_dir.find_last_of("/\\") == std::string::npos ? 0 : g_backup_dir.find_last_of("/\\") + 1);
        add(r, B_LAST, ui::Row::READOUT, "Latest", last, "Folder name = when it was made (UTC).");
        add(r, B_WHERE, ui::Row::READOUT, "Folder", "gamedata/modmenu_backups", "Your game's gamedata folder; copy a savedata folder back to restore.");
        add(r, B_BACK, ui::Row::BACK, "Back", "", "Return to the Info page.");
    }
}
int cur_list() { return g_sub ? g_sub : g_page; }

int g_want[LIST_N] = { -1 }; struct WantInit { WantInit() { for (int& w : g_want) w = -1; } } g_want_init;   /* per list: the row the cursor was on before it was parked */
void select_valid(Rows& r, int list)
{
    std::vector<unsigned char> sel(r.rows.size());
    for (size_t i = 0; i < sel.size(); i++) sel[i] = r.rows[i].selectable();
    if (r.rows.empty()) { g_cur[list] = 0; return; }
    g_cur[list] = ui::clampi(g_cur[list], 0, (int)r.rows.size() - 1);
    /* A row that is greyed out for a while (the player is absent during a warp) must not lose the cursor for good:
     * the cursor is parked on the first selectable row and goes back to the remembered row when it is enabled again,
     * unless the user moved meanwhile (g_want is cleared by any input). */
    if (g_want[list] >= 0) {
        if (g_want[list] < (int)sel.size() && sel[g_want[list]]) { g_cur[list] = g_want[list]; g_want[list] = -1; }
        else if (g_want[list] >= (int)sel.size()) g_want[list] = -1;
    }
    if (!sel[g_cur[list]]) {
        if (g_want[list] < 0) g_want[list] = g_cur[list];
        g_cur[list] = ui::first_selectable(sel.data(), (int)sel.size(), g_cur[list]);
    }
}

void draw()
{
    if (!g_open) {
        if (g_shown) { ds_overlay_image(DS_OV_MODMENU, nullptr, 0, 0, 0, 0, 0); g_shown = 0; g_last_sig.clear(); }
        return;
    }
    const int list = cur_list();
    Rows r; build_rows(r, list);
    select_valid(r, list);
    ui::View v;
    static const char* const kSubTitle[] = { "SAVE BACKUPS", "WORLDS", "BOSS ARENAS", "SAVED SPOTS", "", "" };
    v.title = g_sub == SUB_ITEMLIST ? moditems::items_title(moditems::IL_ITEMS) : g_sub == SUB_SEARCH ? moditems::items_title(moditems::IL_SEARCH) : g_sub ? kSubTitle[g_sub - SUB_BACKUPS] : kPageTitle[g_page];
    v.page = g_page + 1; v.pages = g_sub ? 1 : PG_N;
    v.altered = g_altered != 0;
    v.rows = std::move(r.rows); v.cursor = g_cur[list];
    v.hint = g_sub == SUB_ITEMLIST ? moditems::items_hint(moditems::IL_ITEMS) : g_sub == SUB_SEARCH ? moditems::items_hint(moditems::IL_SEARCH) : g_sub == SUB_SPOTS ? "X Go   SQUARE Save here   TRIANGLE Clear   O Back" : g_sub == SUB_WORLDS || g_sub == SUB_BOSSES ? "UP/DOWN Move   X Warp   O Back" : g_sub ? "UP/DOWN Move   O or X Back" : "";
    ui::Metrics m;
    g_first[list] = ui::scroll_first(v.cursor, g_first[list], m.visible, (int)v.rows.size());
    v.first = g_first[list];
    v.banner = g_banner; v.banner_bad = g_banner_bad != 0;
    /* redraw only when something visible changed: a signature of everything the picture is made of */
    std::string sig = v.title + "|" + std::to_string(v.page) + "|" + std::to_string(v.altered) + "|" + std::to_string(v.cursor) + "|" + std::to_string(v.first) + "|" + v.banner + std::to_string(v.banner_bad);
    /* only the rows that can be on the picture (the window plus one) matter; the count covers the rest */
    sig += "#" + std::to_string(v.rows.size());
    for (int i = ui::clampi(v.first, 0, (int)v.rows.size()), e = std::min((int)v.rows.size(), i + m.visible + 1); i < e; i++) { const ui::Row& x = v.rows[(size_t)i]; sig += "|" + x.label + "=" + x.value + (x.on ? "+" : "-") + (x.enabled ? "e" : "d"); }
    /* the picture's shape: in a narrower picture (4:3) the 2D layer is laid out for 16:9, so the panel is shown smaller in the same
     * proportion (A / (16/9)); then its left margin and width are the same fractions of the picture as in 16:9 */
    float aspect = 16.0f / 9.0f;
    { int aw = 0, ah = 0; if (des_screen_picture(&aw, &ah) && aw > 0 && ah > 0) aspect = (float)aw / (float)ah; }
    const float pscale = aspect < 16.0f / 9.0f - 0.001f ? aspect / (16.0f / 9.0f) : 1.0f;
    sig += "@" + std::to_string((int)(pscale * 1000.0f));
    if (g_shown && sig == g_last_sig) return;
    g_last_sig = sig;
    ui::Image im; ui::Theme th;
    ui::render(v, th, m, &im);
    /* the panel is shown at height / 720 of the picture (1 texel = 1 px at 720p) times pscale; its width follows from its own aspect,
     * so as a fraction of the picture it is w / (720 * aspect) * pscale (16:9: w / 1280); the left margin is 3% of the picture */
    const float hf = (float)im.h / 720.0f * pscale, wf = (float)im.w * pscale / (720.0f * aspect);
    ds_overlay_image(DS_OV_MODMENU, im.px.data(), im.w, im.h, 0.03f + wf * 0.5f, 0.07f + hf, hf);
    g_shown = 1;
}

/* ---- the game side ---- */
void do_backup_then(long long souls_add, ppu_context* ctx);

void apply_game(ppu_context* ctx)
{
    g_steps++;
    /* Easy mode: the lifted hit function reads g_des_easy_pct (it needs the lifted block's player lookup, see the header) */
    if (g_des_easy_pct != g_dsmod.easy_pct) g_des_easy_pct = g_dsmod.easy_pct;
    const int god = g_dsmod.god, mana = g_dsmod.mana, stam = g_dsmod.stamina;
    const unsigned long long now = ps3_qpc_us();
    int hurt = 0;
    for (int i = 0; i < g_hurt_n; i++)
        if (g_hurt_at[i] >= 0 && now - g_t_first >= (unsigned long long)g_hurt_at[i] * 1000000ull) { g_hurt_at[i] = -1; hurt = 1; }
    const int want_log = g_log && now - g_t_log >= 1000000ull;      /* the 1 s state line also reads the player with everything off */
    if (g_tsouls_at >= 0 && now - g_t_first >= (unsigned long long)g_tsouls_at * 1000000ull) { g_tsouls_at = -1; g_act_souls += g_tsouls_n; }
    const int act = g_act_heal || g_act_souls;
    if (!(god || mana || stam || g_god_chr || hurt || want_log || act)) { g_mana_acc = 0; return; }
    const uint32_t chr = player_chr(ctx);
    if (!chr) {                                            /* loading: the old object is gone */
        g_mana_acc = 0; g_god_chr = 0;
        if (act) { g_act_heal = 0; g_act_souls = 0; set_banner("No player in the world", true); }
        return;
    }
    if (g_god_chr && g_god_chr != chr) g_god_chr = 0;      /* a new player object: our bit was on the old one */
    const uint64_t fl = vm_read64(chr + 0x310);
    if (hurt) {                                           /* test: knock the player down to 1 HP, 0 MP, 0 stamina, once */
        vm_write32(chr + 0x3C4, 1); vm_write32(chr + 0x3CC, 0); vm_write32(chr + 0x3D4, 0);
        fprintf(stderr, "[modmenu] TEST hurt: player %08X set to 1 HP / 0 MP / 0 stamina (god %d)\n", chr, god);
    }
    if (g_act_heal) {                                     /* Heal now: HP / MP / stamina to their maxima, once (not a dead player) */
        g_act_heal = 0;
        const int32_t hp = (int32_t)vm_read32(chr + 0x3C4);
        if (hp > 0) {
            vm_write32(chr + 0x3C4, vm_read32(chr + 0x3C8));
            vm_write32(chr + 0x3CC, vm_read32(chr + 0x3D0));
            vm_write32(chr + 0x3D4, vm_read32(chr + 0x3D8));
            set_banner("Healed", false);
        } else set_banner("Cannot heal: you are dead", true);
    }
    if (g_act_souls) { const long long a = g_act_souls; g_act_souls = 0; do_backup_then(a, ctx); }
    if (god) {
        /* flag bit 0x10 "the player does not die" (what SetDeadMode(10000, true) sets), then HP / MP / stamina to max */
        if (!(fl & 0x10)) { vm_write64(chr + 0x310, fl | 0x10); g_god_chr = chr; }   /* a bit the game set itself is not ours to clear */
        const int32_t hp = (int32_t)vm_read32(chr + 0x3C4), hp_max = (int32_t)vm_read32(chr + 0x3C8);
        if (hp > 0 && hp < hp_max) vm_write32(chr + 0x3C4, (uint32_t)hp_max);
        const int32_t mp = (int32_t)vm_read32(chr + 0x3CC), mp_max = (int32_t)vm_read32(chr + 0x3D0);
        if (mp >= 0 && mp < mp_max) vm_write32(chr + 0x3CC, (uint32_t)mp_max);
    } else if (g_god_chr) {                               /* turned off: take OUR flag bit away again, on that character only */
        vm_write64(chr + 0x310, fl & ~0x10ull);
        g_god_chr = 0;
        if (g_log) fprintf(stderr, "[modmenu] god mode off: flag bit cleared on %08X\n", chr);
    }
    if (god || stam) {                                    /* stamina: refilled every step, no flag */
        const int32_t sp = (int32_t)vm_read32(chr + 0x3D4), sp_max = (int32_t)vm_read32(chr + 0x3D8);
        if (sp < sp_max) vm_write32(chr + 0x3D4, (uint32_t)sp_max);
    }
    if (mana && !god) {
        const int32_t hp = (int32_t)vm_read32(chr + 0x3C4);
        const int32_t mp = (int32_t)vm_read32(chr + 0x3CC), mp_max = (int32_t)vm_read32(chr + 0x3D0);
        if (hp > 0 && mp >= 0 && mp < mp_max) {
            const uint32_t w = vm_read32(0x018C8DB4); float st; memcpy(&st, &w, 4);   /* game seconds per step */
            if (st > 0.0f && st < 0.5f) g_mana_acc += st * (float)g_dsmod.mana_rate / 60.0f;
            if (g_mana_acc >= 1.0f) { const int32_t add = (int32_t)g_mana_acc; g_mana_acc -= (float)add;
                vm_write32(chr + 0x3CC, (uint32_t)(mp + add < mp_max ? mp + add : mp_max)); }
        } else g_mana_acc = 0.0f;
    }
    if (want_log) {
        g_t_log = now;
        const uint32_t stw = vm_read32(0x018C8DB4); float stf; memcpy(&stf, &stw, 4);
        const uint32_t pd = player_data(ctx);
        fprintf(stderr, "[modmenu] state (%llu steps, step %.4f) god=%d easy=%d%% (a 100 hit does %u) mana=%d stam=%d | chr %08X flags %016llX hp %d/%d mp %d/%d sp %d/%d souls %d\n",
                g_steps - g_steps_log, stf, god, g_dsmod.easy_pct, des_easy_damage(chr, 100), mana, stam, chr, (unsigned long long)vm_read64(chr + 0x310),
                (int32_t)vm_read32(chr + 0x3C4), (int32_t)vm_read32(chr + 0x3C8),
                (int32_t)vm_read32(chr + 0x3CC), (int32_t)vm_read32(chr + 0x3D0),
                (int32_t)vm_read32(chr + 0x3D4), (int32_t)vm_read32(chr + 0x3D8), pd ? (int32_t)vm_read32(pd + 0x78) : -1);
        g_steps_log = g_steps;
    }
}

/* The persistent edit: souls. The save folder is backed up BEFORE the first one of the session; if the backup
 * fails nothing is written. Saturating add, capped at the game's own limit. */
static unsigned g_seq0 = 0;
static bool save_moved() { return ps3_savedata_busy() != 0 || ps3_savedata_seq() != g_seq0; }
/* The save-folder backup before the FIRST persistent edit of a session (souls, items). true = a backup exists (made now or
 * earlier); false = refuse the edit, *why = what to tell. */
bool ensure_backup(ppu_context* ctx, std::string* why)
{
    (void)ctx;
    if (g_backed_up) return true;
    if (ps3_savedata_busy()) { *why = "Save in progress, try again"; return false; }   /* the game writes its save files in place */
    g_seq0 = ps3_savedata_seq();
    const modbackup::Result res = modbackup::backup_saves(modbackup::gamedata_root(), kTitlePrefix, modbackup::utc_stamp(time(nullptr)), 256ull << 20, save_moved);
    if (!res.ok) {
        if (res.err.compare(0, 6, "a save") == 0) { fprintf(stderr, "[modmenu] save backup discarded: %s\n", res.err.c_str()); *why = "Save in progress, try again"; return false; }
        g_backup_fail = 1;
        fprintf(stderr, "[modmenu] save backup FAILED: %s -- nothing changed\n", res.err.c_str());
        *why = "Backup failed: save not changed";
        return false;
    }
    g_backed_up = 1; g_backup_n++; g_backup_dir = res.dir;
    fprintf(stderr, "[modmenu] save backup: %s (%d files, %llu bytes%s)\n", res.dir.c_str(), res.files, (unsigned long long)res.bytes, res.skipped ? ", symlinked files NOT copied" : "");
    if (res.skipped) fprintf(stderr, "[modmenu] WARNING: %d symbolic link(s) inside the save folder were not copied\n", res.skipped);
    return true;
}
void mark_altered() { g_altered = 1; g_dirty = 1; }
void do_backup_then(long long add, ppu_context* ctx)
{
    const uint32_t pd = player_data(ctx);
    if (!pd) { set_banner("No player data: souls not changed", true); return; }
    { std::string why;
      if (!ensure_backup(ctx, &why)) { set_banner(why == "Backup failed: save not changed" ? "Backup failed: souls not changed" : why, true); return; } }
    const uint32_t cap = souls_cap(ctx);
    const int64_t was = (int32_t)vm_read32(pd + 0x78);
    int64_t now_v = was + add;
    if (now_v > (int64_t)cap) now_v = cap;
    if (now_v < was) now_v = was;       /* never lower souls that are already above the cap */
    if (now_v < 0) now_v = 0;
    vm_write32(pd + 0x78, (uint32_t)now_v);
    g_altered = 1; g_dirty = 1;
    fprintf(stderr, "[modmenu] souls %lld -> %lld (cap %u, the game's own clamp value %u)\n", (long long)was, (long long)now_v, cap, [&]{ uint32_t t8 = 0; (void)player_data(ctx, &t8); const uint32_t q = t8 ? vm_read32(t8 - 0x7F20) : 0; return q ? vm_read32(q) : 0u; }());
    set_banner(now_v == was ? "Souls at the maximum" : "Souls " + fmt_int(was) + " -> " + fmt_int(now_v), now_v == was);
}

/* Round 77: "Save to des.ini". The six Display values are merged into the file named by DES_INI_PATH (set by
 * XboxShell to LocalState\des.ini; "des.ini" if unset). DesIniMerge keeps comments, unknown keys and order. The
 * merged text goes to a .tmp file first and only then replaces the old file, so a failed write never leaves a
 * half-written des.ini. An existing file that cannot be read is not overwritten. */
void save_display_to_des_ini()
{
    DesLiveVisuals lv;
    des_live_visuals_get(&lv, nullptr);
    static const char* const kColorKeys[8] = { "off", "subtle", "vivid", "remake", "noir", "sepia", "dark", "autumn" };
    static const char* const kSharpKeys[4] = { "off", "low", "med", "high" };
    static const char* const kHudKeys[3] = { "0", "1", "2" };
    char gamma[16];
    snprintf(gamma, sizeof gamma, "%.2f", des_live_clamp(lv.gamma_pct, 50, 200) / 100.0);
    const std::map<std::string, std::string> updates = {
        { "DES_COLOR",     kColorKeys[des_live_clamp(lv.color, 0, 7)] },
        { "DES_FRACTURED", lv.fractured ? "1" : "0" },
        { "DES_AA",        lv.aa ? "fxaa" : "off" },
        { "DES_SHARPEN",   kSharpKeys[des_live_clamp(lv.sharpen, 0, 3)] },
        { "DES_GAMMA",     gamma },
        { "DES_HUD",       kHudKeys[des_live_clamp(lv.hud, 0, 2)] },
    };
    const char* env = getenv("DES_INI_PATH");
    const std::string path = (env && *env) ? std::string(env) : std::string("des.ini");
    const std::string tmp = path + ".tmp";
    const size_t kMaxIni = 1u << 20;
    std::string existing;
    if (FILE* in = fopen(path.c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0 && existing.size() <= kMaxIni) existing.append(buf, n);
        const bool bad = ferror(in) != 0 || existing.size() > kMaxIni;
        fclose(in);
        if (bad) { set_banner("Could not read des.ini. Nothing saved.", true); return; }
    } else if (errno != ENOENT) {
        set_banner("Could not open des.ini. Nothing saved.", true);
        return;
    }
    const std::string text = xbox::ui::DesIniMerge(existing, updates);
    FILE* out = fopen(tmp.c_str(), "wb");
    if (!out) { set_banner("Could not save des.ini.", true); return; }
    const bool wrote = fwrite(text.data(), 1, text.size(), out) == text.size();
    const bool closed = fclose(out) == 0;
    if (!wrote || !closed) { std::remove(tmp.c_str()); set_banner("Could not save des.ini.", true); return; }
    bool moved = std::rename(tmp.c_str(), path.c_str()) == 0;
    if (!moved) { std::remove(path.c_str()); moved = std::rename(tmp.c_str(), path.c_str()) == 0; }
    if (!moved) { std::remove(tmp.c_str()); set_banner("Could not save des.ini.", true); return; }
    if (g_log) fprintf(stderr, "[modmenu] Display saved to %s\n", path.c_str());
    set_banner("Saved 6 Display settings to des.ini.", false);
}

/* ---- the menu's input ---- */
/* Round 75: one Display row changed (dir: -1 / +1 = left / right; Cross counts as +1 on a stepper, flips a toggle).
 * Reads the live state, steps it, and writes it back at once. Gamma steps on the 5% grid (50..200). */
void display_step(int id, int dir)
{
    DesLiveVisuals lv;
    des_live_visuals_get(&lv, nullptr);
    const int step = dir ? dir : 1;
    switch (id) {
    case D_COLOR: lv.color = ((lv.color + step) % 8 + 8) % 8; break;
    case D_FRACT: lv.fractured = !lv.fractured; break;
    case D_AA:    lv.aa = !lv.aa; break;
    case D_SHARP: lv.sharpen = ((lv.sharpen + step) % 4 + 4) % 4; break;
    case D_GAMMA: {
        int gi = (lv.gamma_pct - 50 + 2) / 5;                /* nearest 5% step, 0..30 */
        gi = ((gi + step) % 31 + 31) % 31;
        lv.gamma_pct = 50 + gi * 5;
        break;
    }
    case D_HUD:   lv.hud = ((lv.hud + step) % 3 + 3) % 3; break;
    default: return;
    }
    des_live_visuals_set(&lv);
}

void activate(int id, int dir)    /* dir: 0 = Cross, -1 / +1 = left / right, 2 = Square, 3 = Triangle */
{
    const int list = cur_list();
    if (is_spawn_list(list)) {                                  /* the Spawn page (ds_modmenu_spawnpage.cpp) */
        modsp::activate(id, dir);
        g_dirty = 1;
        return;
    }
    if (is_items_list(list)) {                                  /* the Items page and its sub-pages (ds_modmenu_items.cpp) */
        const moditems::Nav nav = moditems::items_activate(id, dir);
        if (nav == moditems::NAV_OPEN_LIST) { g_sub = SUB_ITEMLIST; g_cur[SUB_ITEMLIST] = 0; g_first[SUB_ITEMLIST] = 0; }
        else if (nav == moditems::NAV_OPEN_SEARCH) { g_sub = SUB_SEARCH; g_cur[SUB_SEARCH] = 0; }
        g_dirty = 1;
        return;
    }
    if (is_world_list(list)) {          /* the Teleport page and its sub-pages (ds_modmenu_world.cpp) */
        switch (id) {
        case modworld::W_WORLDS: if (!dir) { g_sub = SUB_WORLDS; g_cur[SUB_WORLDS] = 0; } break;
        case modworld::W_BOSSES: if (!dir) { g_sub = SUB_BOSSES; g_cur[SUB_BOSSES] = 0; } break;
        case modworld::W_SPOTS:  if (!dir) { g_sub = SUB_SPOTS;  g_cur[SUB_SPOTS] = 0; } break;
        case modworld::W_BACK:   if (!dir) g_sub = 0; break;
        default: modworld::world_activate(id, dir); break;
        }
        g_dirty = 1;
        return;
    }
    switch (id) {
    case R_GOD:  g_dsmod.god = !g_dsmod.god; break;
    case R_MANA: g_dsmod.mana = !g_dsmod.mana; break;
    case R_STAM: g_dsmod.stamina = !g_dsmod.stamina; break;
    case R_EASY: { int i = 0; while (i < kEasyN && kEasySteps[i] != g_dsmod.easy_pct) i++;
                   g_dsmod.easy_pct = kEasySteps[((i + (dir ? dir : 1)) % kEasyN + kEasyN) % kEasyN]; } break;
    case R_HEAL: if (!dir) g_act_heal = 1; break;
    case R_S1:   if (!dir) g_act_souls += 1000; break;
    case R_S10:  if (!dir) g_act_souls += 10000; break;
    case R_S100: if (!dir) g_act_souls += 100000; break;
    case I_BACKUPS: if (!dir) { g_sub = SUB_BACKUPS; g_cur[SUB_BACKUPS] = 0; } break;
    case B_BACK: if (!dir) g_sub = 0; break;
    case D_COLOR: case D_FRACT: case D_AA: case D_SHARP: case D_GAMMA: case D_HUD:
        display_step(id, dir); break;
    case R_DISP_SAVE: if (!dir) save_display_to_des_ini(); break;
    default: return;
    }
    g_dirty = 1;
    if (g_log) fprintf(stderr, "[modmenu] row %d dir %d -> god=%d easy=%d%% mana=%d stam=%d\n", id, dir, g_dsmod.god, g_dsmod.easy_pct, g_dsmod.mana, g_dsmod.stamina);
}

void handle_input(const unsigned d[EV_N])
{
    { bool any = false; for (int e = 0; e < EV_N; e++) if (d[e]) { any = true; break; }
      if (!any) { g_ps3_modmenu_circle_back = g_sub ? 1 : 0; return; } }      /* no input this step: do not rebuild the rows (the item list has ~1600) */
    int list = cur_list();
    Rows r; build_rows(r, list);
    select_valid(r, list);
    std::vector<unsigned char> sel(r.rows.size());
    for (size_t i = 0; i < sel.size(); i++) sel[i] = r.rows[i].selectable();
    if (!g_sub) {                                          /* pages */
        for (unsigned k = 0; k < d[EV_R1]; k++) g_page = ui::page_cycle(g_page + 1, PG_N, +1) - 1;
        for (unsigned k = 0; k < d[EV_L1]; k++) g_page = ui::page_cycle(g_page + 1, PG_N, -1) - 1;
        if (d[EV_L1] || d[EV_R1]) { g_dirty = 1; list = cur_list(); r = Rows(); build_rows(r, list); select_valid(r, list);
                                    sel.assign(r.rows.size(), 0); for (size_t i = 0; i < sel.size(); i++) sel[i] = r.rows[i].selectable(); }
    }
    if (g_sub == SUB_ITEMLIST && (d[EV_L1] || d[EV_R1]) && !r.rows.empty()) {          /* the item list: L1 / R1 jump a letter */
        int c = g_cur[list];
        for (unsigned k = 0; k < d[EV_R1]; k++) c = moditems::items_jump(+1, c);
        for (unsigned k = 0; k < d[EV_L1]; k++) c = moditems::items_jump(-1, c);
        g_cur[list] = c; g_dirty = 1;
    }
    const int nn = (int)r.rows.size();
    if (d[EV_DOWN] || d[EV_UP] || d[EV_CROSS] || d[EV_CIRCLE] || d[EV_L1] || d[EV_R1]) for (int& w : g_want) w = -1;     /* the user moved: no restore */
    for (unsigned k = 0; k < d[EV_DOWN]; k++) { g_cur[list] = ui::step_cursor(sel.data(), nn, g_cur[list], +1); g_dirty = 1; }
    for (unsigned k = 0; k < d[EV_UP];   k++) { g_cur[list] = ui::step_cursor(sel.data(), nn, g_cur[list], -1); g_dirty = 1; }
    const int cur = ui::clampi(g_cur[list], 0, nn > 0 ? nn - 1 : 0);
    if (g_log && (d[EV_DOWN] || d[EV_UP] || d[EV_R1] || d[EV_L1])) fprintf(stderr, "[modmenu] input: list %d page %d sub %d cursor %d of %d (down %u up %u l1 %u r1 %u)\n", list, g_page, g_sub, cur, nn, d[EV_DOWN], d[EV_UP], d[EV_L1], d[EV_R1]);
    const int id = nn > 0 ? r.ids[cur] : -1;
    const bool en = nn > 0 && r.rows[cur].enabled;
    for (unsigned k = 0; k < d[EV_LEFT]  && en; k++) activate(id, -1);
    for (unsigned k = 0; k < d[EV_RIGHT] && en; k++) activate(id, +1);
    for (unsigned k = 0; k < d[EV_SQUARE]   && en; k++) activate(id, 2);
    for (unsigned k = 0; k < d[EV_TRIANGLE] && en; k++) activate(id, 3);
    if (en) { const int sub0 = g_sub;
        for (unsigned k = 0; k < d[EV_CROSS]; k++) {
            activate(id, 0);
            if (g_sub != sub0) break;                     /* the list changed under the cursor */
        } }
    if (d[EV_CIRCLE] && g_sub) { g_sub = (g_sub == SUB_SEARCH && moditems::items_back_to_list()) ? SUB_ITEMLIST : 0; g_dirty = 1; if (g_log) fprintf(stderr, "[modmenu] Circle: back from the sub-page\n"); }
    g_ps3_modmenu_circle_back = g_sub ? 1 : 0;
}

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
/* Desktop Windows only (NOTES fix 321): the lifted per-step block's F9 (god mode) and F7 (Easy mode) hotkeys keep working with the
 * menu on, but through the menu's own settings. The lifted block runs after dsmod_step and shares ps3_host_hotkey's edge
 * state, so asking first here takes the press and the lifted block never sees it (its own god / easy / mana are off: init
 * removed DES_GOD / DES_MANA_REGEN, and its DES_EASY is only there for the player lookup). The window title's
 * "[GOD MODE - F9]" / "[EASY MODE - F7]" suffix is the menu's state too: the lifted block shows [EASY MODE] at its start
 * because init forces DES_EASY=1, so the right suffix is sent again at a few steps and with every change. */
extern "C" int ps3_host_hotkey(int vk);
extern "C" void ps3_host_title_suffix(const char* s);
void win_hotkeys()
{
    static int easy_last = 50;
    static std::string sent;
    static unsigned long long n = 0;
    int force = (n++ % 120 == 0 && n < 1000);
    if (ps3_host_hotkey(0x78 /* VK_F9 */)) {
        g_dsmod.god = !g_dsmod.god; force = 1;
        fprintf(stderr, "[des] god mode %s (F9, mod menu)\n", g_dsmod.god ? "ON" : "OFF");
    }
    if (ps3_host_hotkey(0x76 /* VK_F7 */)) {
        if (g_dsmod.easy_pct < 100) { easy_last = g_dsmod.easy_pct; g_dsmod.easy_pct = 100; } else g_dsmod.easy_pct = easy_last;
        force = 1;
        fprintf(stderr, "[des] easy mode %s (F7, mod menu)\n", g_dsmod.easy_pct < 100 ? "ON" : "OFF");
    }
    std::string s;
    if (g_dsmod.god) s += "  [GOD MODE - F9]";
    if (g_dsmod.easy_pct < 100) s += "  [EASY MODE - F7]";
    if (s != sent || force) { sent = s; ps3_host_title_suffix(s.c_str()); }
}
#endif

bool load_font()
{
    std::vector<std::string> tries;
    const char* e = getenv("DES_MODMENU_FONT");
    if (e && *e) tries.push_back(e);
    tries.push_back("fonts/modmenu/Oswald-Variable.ttf");                 /* next to the game, like textures/kbm and mods/ */
    const char* h = getenv("PS3_HDD0_ROOT");                              /* ... or beside the hdd0 folder's parent, like bossrush/ */
    if (h && *h) {
        std::string d = h; while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
        const size_t cut = d.find_last_of("/\\");
        tries.push_back((cut == std::string::npos ? std::string(".") : d.substr(0, cut)) + "/fonts/modmenu/Oswald-Variable.ttf");
    }
    for (const std::string& p : tries)
        if (ui::font_load(p.c_str())) { fprintf(stderr, "[modmenu] font: %s\n", p.c_str()); return true; }
    fprintf(stderr, "[modmenu] font file not found (fonts/modmenu/Oswald-Variable.ttf): using the built-in 5x7 font\n");
    return false;
}

void init(ppu_context* ctx)
{
    g_state = 0;
    if (!env_on("DES_MODMENU")) return;
    g_log = env_on("DES_MODMENU_LOG");
    if (env_on("DES_BOSS_RUSH")) { fprintf(stderr, "[modmenu] DES_MODMENU ignored: boss rush owns the overlay\n"); return; }
    if (coop_mode() != 0) { fprintf(stderr, "[modmenu] DES_MODMENU ignored: co-op is on\n"); return; }
    const uint32_t r2 = (uint32_t)ctx->gpr[2];
    if (!(r2 == 0x019B5040u || r2 == 0x019D3BACu || r2 == 0x019C448Cu)) {
        fprintf(stderr, "[modmenu] DES_MODMENU ignored: not the US disc (TOC 0x%08X); the menu knows the US addresses only\n", r2);
        return;
    }
    /* initial values: the same variables the lifted block reads */
    g_dsmod.god = env_on("DES_GOD") && *getenv("DES_GOD") == '1';
    g_dsmod.mana = env_on("DES_MANA_REGEN") && *getenv("DES_MANA_REGEN") == '1';
    { const char* r = getenv("DES_MANA_REGEN_RATE"); if (r && *r) { int v = atoi(r); if (v >= 1 && v <= 600) g_dsmod.mana_rate = v; } }
    g_dsmod.easy_pct = 100;
    { const char* e = getenv("DES_EASY");
      if (e && *e == '1') {
          int p = 50; const char* d = getenv("DES_EASY_DAMAGE"); if (d && *d) { int v = atoi(d); if (v >= 1 && v <= 99) p = v; }
          int best = kEasySteps[1];                       /* the table's nearest step (75 / 50 / 25) */
          for (int i = 1; i < kEasyN; i++) if (abs(kEasySteps[i] - p) < abs(best - p)) best = kEasySteps[i];
          g_dsmod.easy_pct = best; } }
#ifndef _WIN32
    if (!func_004142A8 || !func_0033BBB8) { fprintf(stderr, "[modmenu] DES_MODMENU ignored: this region's lift has no func_004142A8 / func_0033BBB8 (US only for now)\n"); return; }
#endif
    /* see the header comment: keeps the lifted block's player lookup running for the damage hook */
    set_env("DES_EASY", "1");
    /* ... and the menu owns god mode and mana regen: the lifted block must not also apply (or never undo) them */
    set_env("DES_GOD", nullptr); set_env("DES_MANA_REGEN", nullptr);
    { const char* h = getenv("DES_MODMENU_TEST_HURT");
      while (h && *h && g_hurt_n < 4) { g_hurt_at[g_hurt_n++] = strtol(h, (char**)&h, 10); while (*h == ',' || *h == ' ') h++; } }
    { const char* t = getenv("DES_MODMENU_TEST_SOULS"); if (t && *t) { g_tsouls_at = strtol(t, (char**)&t, 10); if (*t == ':') g_tsouls_n = strtoll(t + 1, nullptr, 10); } }
    load_font();
    modworld::world_init(ctx, g_log);
    modsp::init(ctx, g_log);
    { moditems::Hooks h; h.ensure_backup = ensure_backup; h.altered = mark_altered; moditems::items_init(ctx, g_log, h); }
    g_t_first = ps3_qpc_us();
    g_state = 1;
    g_ps3_modmenu_allow = 1;                              /* cellPad.c now looks for the chord */
    fprintf(stderr, "[modmenu] on (DES_MODMENU): F10 or SELECT+L3 opens it; god %d, easy %d%%, mana regen %d\n",
            g_dsmod.god, g_dsmod.easy_pct, g_dsmod.mana);
}

} // namespace

extern "C" void dsmod_step(ppu_context* ctx)
{
    if (__builtin_expect(g_state == 0, 1)) return;
    if (g_state < 0) { init(ctx); if (g_state == 0) return; }
    /* the menu's input, from cellPad.c */
    const int open = g_ps3_modmenu_open;
    unsigned ev[EV_N];
    for (int i = 0; i < EV_N; i++) ev[i] = g_ps3_modmenu_ev[i];
    if (open != g_open) {
        g_open = open; g_dirty = 1;
        if (open) { g_t_info = 0; g_info_steps = g_steps; refresh_info(ctx, ps3_qpc_us()); g_t_info = ps3_qpc_us(); g_info_steps = g_steps; }
        else { g_sub = 0; g_ps3_modmenu_circle_back = 0; }
        if (g_log) fprintf(stderr, "[modmenu] menu %s\n", open ? "OPEN" : "closed");
    }
    if (g_open) {
        unsigned d[EV_N];
        for (int i = 0; i < EV_N; i++) { d[i] = ev[i] - g_ev_seen[i]; g_ev_seen[i] = ev[i]; }
        handle_input(d);
        const unsigned long long now = ps3_qpc_us();
        if (now - g_t_info >= 250000ull) { refresh_info(ctx, now); g_dirty = 1; }     /* ~4 Hz: the readouts and the enabled state of the actions */
        if (!g_banner.empty() && now >= g_banner_until) { g_banner.clear(); g_dirty = 1; }
    } else for (int i = 0; i < EV_N; i++) g_ev_seen[i] = ev[i];
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    win_hotkeys();   /* keyboard F9 / F7 are desktop only; UWP input is the controller */
#endif
    modworld::world_tick(ctx, ps3_qpc_us());              /* the Teleport page's queue; cheap when idle */
    moditems::items_tick(ctx, ps3_qpc_us());              /* the Items page's give; cheap when idle */
    modsp::set_visible(g_open && !g_sub && g_page == PG_SPAWN);
    modsp::tick(ctx, ps3_qpc_us());                       /* the Spawn page: scan, spawn, watch the ground; cheap when idle */
    modspawn::spawn_tick(ctx, ps3_qpc_us());              /* SPAWN SPIKE (research, DES_MODMENU_TEST_SPAWN only; no-op otherwise) */
    { std::string wm; bool wbad = false; while (modworld::world_take_message(&wm, &wbad)) set_banner(wm, wbad); }
    { std::string im; bool ibad = false; while (moditems::items_take_message(&im, &ibad)) set_banner(im, ibad); }
    { std::string sm; bool sbad = false; while (modsp::take_message(&sm, &sbad)) set_banner(sm, sbad); }
    if (modsp::take_cursor_reset()) { g_cur[PG_SPAWN] = 0; g_first[PG_SPAWN] = 0; g_want[PG_SPAWN] = -1; g_dirty = 1; }
    if ((modworld::world_changed() + moditems::items_changed() + modsp::changed()) && g_open) g_dirty = 1;
    if (g_dirty) { g_dirty = 0; draw(); }
    apply_game(ctx);
    if (g_dirty) { g_dirty = 0; draw(); }                 /* an action's banner / ALTERED SAVE marker, same step */
}

extern "C" void dsmod_step_here(void)
{
    if (__builtin_expect(g_state == 0, 1)) {
        /* init refused (boss rush, co-op, not the US disc): stop the per-flip call so the pad path is one load again */
        if (g_ps3_modmenu_allow) { g_ps3_modmenu_allow = 0; g_ps3_modmenu_tick = nullptr; }
        return;
    }
    ppu_context* ctx = g_active_ctx;
    if (ctx) dsmod_step(ctx);
}

/* Arms the menu at guest start (cellPad.c calls this from cellPadInit, after des.ini). DES_MODMENU unset or 0:
 * nothing is set, so the pad path, the tick and the overlay stay at zero work. Idempotent. */
extern "C" void dsmod_arm(void)
{
    static bool done = false;
    if (done) return;
    done = true;
    if (!env_on("DES_MODMENU")) return;
    g_ps3_modmenu_tick = &dsmod_step_here;
    g_ps3_modmenu_allow = 1;
    fprintf(stderr, "[modmenu] active (SELECT + L3)\n");
}

/* Registers the arm hook with cellPad.c at static init. The environment is only read in dsmod_arm. */
static const bool s_dsmod_arm_registered = (g_ps3_modmenu_arm = &dsmod_arm, true);
