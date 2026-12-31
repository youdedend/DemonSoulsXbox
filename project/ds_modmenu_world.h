/* Demon's Souls mod menu: the Teleport page's pure part (project/ds_modmenu_world.cpp is the guest side).
 * Header-only, no guest access, no host calls beyond <string>/<vector>: unit-tested in mac/tests/test_modmenu_world.cpp.
 *
 *   1. The world and boss tables (US disc ids: area, block, spawn point) and the English names.
 *   2. The saved-spots file (modmenu/teleports.txt): parse / serialise / validate. The file is never trusted.
 *   3. The "safe to act" predicate and the settle hold: a pure function of one Sample of the game's state.
 *   4. The queue of world actions as a state machine (Machine / step): it tells the guest side WHAT to do (warp,
 *      place, fail with a banner, done) and the guest side does it; the machine never touches the game.
 *   5. The Teleport page's rows (the Row list for ds_modmenu_ui's View).
 *
 * Ids: area = the map folder number (1 Nexus, 2 Boletarian Palace, 3 Shrine of Storms, 4 Tower of Latria, 5 Valley of
 * Defilement, 6 Stonefang Tunnel; 7 Northern Limit, 8 tutorial), block = the stage inside it, point = the spawn point
 * (999 = the first archstone, 998..995 = the later ones, -1 = the block's default spawn). docs/NOTES.md fix 253. */
#ifndef DS_MODMENU_WORLD_H
#define DS_MODMENU_WORLD_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <cmath>    /* std::isfinite (the Windows headers do not give it through math.h) */
#include <string>
#include <vector>
#include "ds_modmenu_ui.h"

struct ppu_context;
namespace modworld {

/* ---- 1. tables --------------------------------------------------------------------------------------------- */
struct WorldDef { int area, block, point; const char* name; const char* tag; };
/* The worlds, as the game's own hub lists them: the Nexus, the five worlds' first archstone (point 999), then the two
 * Northern Limit areas (area 7; NL1 first, so archstone_of(7) is NL1). */
inline const WorldDef* worlds(int* n)
{
    static const WorldDef k[] = {
        { 1, 0,  -1, "Nexus",               "Hub" },
        { 2, 0, 999, "Boletarian Palace",   "1-1" },
        { 6, 0, 999, "Stonefang Tunnel",    "2-1" },
        { 4, 0, 999, "Tower of Latria",     "3-1" },
        { 3, 1, 999, "Shrine of Storms",    "4-1" },
        { 5, 0, 999, "Valley of Defilement", "5-1" },
        { 7, 0, 999, "Northern Limit 1",    "Unfinished" },
        { 7, 1, 999, "Northern Limit 2",    "Unfinished" },
    };
    *n = (int)(sizeof k / sizeof k[0]);
    return k;
}
/* Every boss arena's fog gate (docs/NOTES.md, tools/boss_rush/bossrush.lua BR_B + the MSB boss fog regions, y raised
 * 0.5 m). point = the spawn point used to load the block (the block's first one the game has: 999 in block 0 of a
 * world and in 3,1 (outside the arena), else the block's own archstone point, which is inside the arena). */
struct BossDef { const char* name; int area, block, point; float fog[3]; bool at_fog = true; /* false: no floor at the fog (False King: the top of his elevator) -> warp only, to the arena's archstone */ };
inline const BossDef* bosses(int* n)
{
    static const BossDef k[] = {
        /* Boletarian Palace (world 1) */
        { "Phalanx",         2, 0, 999, {  17.5f,  30.6f,  -42.1f } },
        { "Tower Knight",    2, 1, 997, {  16.0f,  48.5f,  422.2f } },
        { "Penetrator",      2, 2, 996, {-125.6f,  90.2f,  702.0f } },
        { "False King",      2, 3, 995, { -10.9f, 207.5f, 1000.3f }, false },
        /* Stonefang Tunnel (world 2) */
        { "Armor Spider",    6, 0, 999, { 177.0f,   0.0f,  171.0f } },
        { "Flamelurker",     6, 1, 997, { 139.1f, -83.0f,  -46.9f } },
        { "Dragon God",      6, 2, 996, { 139.1f, -90.5f, -176.0f } },
        /* Tower of Latria (world 3) */
        { "Fool's Idol",     4, 0, 999, { 187.7f,  -8.5f,  -90.8f } },
        { "Maneater",        4, 1, 997, { 457.9f, 154.3f, -159.9f } },
        { "Old Monk",        4, 2, 996, { 571.0f, 205.5f, -160.1f } },
        /* Shrine of Storms (world 4) */
        { "Adjudicator",     3, 1, 999, {  -5.6f,  90.4f, -445.4f } },
        { "Old Hero",        3, 2, 996, {  -5.0f,   5.7f, -389.0f } },
        { "Storm King",      3, 3, 995, {  -5.3f,   7.0f, -455.5f } },
        /* Valley of Defilement (world 5) */
        { "Leechmonger",     5, 0, 999, {   1.2f,  15.2f,    2.0f } },
        { "Dirty Colossus",  5, 1, 997, {  98.5f, -21.7f, -397.3f } },
        { "Maiden Astraea",  5, 2, 996, { 124.8f, -52.6f, -475.6f } },
    };
    *n = (int)(sizeof k / sizeof k[0]);
    return k;
}
/* The stages the menu can warp to (every block that has a spawn point), with the point that loads it. */
struct StageDef { int area, block, point; };
inline const StageDef* stages(int* n)
{
    static const StageDef k[] = {
        { 1, 0, -1 },
        { 2, 0, 999 }, { 2, 1, 997 }, { 2, 2, 996 }, { 2, 3, 995 },
        { 3, 1, 999 }, { 3, 2, 996 }, { 3, 3, 995 },
        { 4, 0, 999 }, { 4, 1, 997 }, { 4, 2, 996 },
        { 5, 0, 999 }, { 5, 1, 997 }, { 5, 2, 996 },
        { 6, 0, 999 }, { 6, 1, 997 }, { 6, 2, 996 },
        { 7, 0, 999 }, { 7, 1, 999 },       /* Northern Limit 1 and 2: the unfinished areas, reached by the warp helper */
    };
    *n = (int)(sizeof k / sizeof k[0]);
    return k;
}
inline const StageDef* find_stage(int area, int block)
{
    int n; const StageDef* s = stages(&n);
    for (int i = 0; i < n; i++) if (s[i].area == area && s[i].block == block) return &s[i];
    return nullptr;
}
/* The current world's first archstone ("Back to archstone"): the world's row of worlds(); null for areas without one. */
inline const WorldDef* archstone_of(int area)
{
    int n; const WorldDef* w = worlds(&n);
    for (int i = 0; i < n; i++) if (w[i].area == area) return &w[i];
    return nullptr;
}
inline const char* area_name(int area)
{
    switch (area) {
    case 1: return "Nexus";
    case 2: return "Boletarian Palace";
    case 3: return "Shrine of Storms";
    case 4: return "Tower of Latria";
    case 5: return "Valley of Defilement";
    case 6: return "Stonefang Tunnel";
    case 7: return "Northern Limit";
    case 8: return "Tutorial";
    default: return "Unknown area";
    }
}
/* The in-game stage number ("1-1" ... "5-3", "Hub" for the Nexus; "" for unknown ones). */
inline std::string stage_tag(int area, int block)
{
    if (area == 7) return "NL" + std::to_string(block + 1);     /* Northern Limit 1 and 2 */
    int world = 0;
    switch (area) { case 2: world = 1; break; case 6: world = 2; break; case 4: world = 3; break; case 3: world = 4; break; case 5: world = 5; break; case 1: return "Hub"; default: return ""; }
    const int st = area == 3 ? block : block + 1;      /* the Shrine of Storms has no block 0 */
    char b[16]; snprintf(b, sizeof b, "%d-%d", world, st); return b;
}
inline std::string stage_text(int area, int block)     /* "Boletarian Palace 1-1" */
{
    const std::string t = stage_tag(area, block);
    std::string s = area_name(area);
    if (area == 1) return s;
    if (!t.empty()) s += " " + t; else { char b[24]; snprintf(b, sizeof b, " (%d,%d)", area, block); s += b; }
    return s;
}

/* ---- 2. the saved spots ------------------------------------------------------------------------------------ */
enum { kSpotSlots = 8 };
struct Spot { bool used = false; int area = 0, block = 0; float x = 0, y = 0, z = 0; };
struct Spots { Spot s[kSpotSlots]; };
inline const char* spots_header() { return "DES_MODMENU_TELEPORTS 1"; }
/* The world is a few hundred metres across (every table value is inside x, z +-1100, y -600..500): a coordinate outside
 * these bounds is not a place, and a placement there drops the player into the void -- such a line is ignored. */
constexpr float kMaxXZ = 3000.0f, kMaxY = 1500.0f;
inline float clamp_coord(float v) { return v < -kMaxXZ ? -kMaxXZ : v > kMaxXZ ? kMaxXZ : v; }   /* last line of defence when writing */
inline float clamp_y(float v) { return v < -kMaxY ? -kMaxY : v > kMaxY ? kMaxY : v; }
inline bool spot_coords_ok(float x, float y, float z)
{
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && fabsf(x) <= kMaxXZ && fabsf(z) <= kMaxXZ && fabsf(y) <= kMaxY;
}
inline bool spot_ids_ok(int area, int block) { return area >= 1 && area <= 99 && block >= 0 && block <= 15; }
/* Parse the file text. Never trusted: the header must be there with a version we know (else nothing is loaded,
 * *ok = false), every other line is "slot <1..8> <area> <block> <x> <y> <z>" -- anything else (unknown words,
 * out-of-range ids, non-finite, missing or out-of-bounds numbers, a slot repeated, over-long lines) is ignored.
 * Comment lines start with '#'. */
inline Spots spots_parse(const std::string& text, bool* ok = nullptr, int* ignored = nullptr)
{
    Spots r; int bad = 0; bool head = false, good = false;
    size_t pos = 0; int lines = 0;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) pos = 3;   /* a UTF-8 BOM (Notepad) */
    while (pos <= text.size() && lines < 200) {
        size_t e = text.find('\n', pos); if (e == std::string::npos) e = text.size();
        std::string ln = text.substr(pos, e - pos); pos = e + 1; lines++;
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ' || ln.back() == '\t')) ln.pop_back();
        size_t b = 0; while (b < ln.size() && (ln[b] == ' ' || ln[b] == '\t')) b++;
        ln = ln.substr(b);
        if (ln.empty() || ln[0] == '#') continue;
        if (ln.size() > 160) { bad++; continue; }
        if (!head) {
            if (ln == spots_header()) { head = true; good = true; continue; }
            good = false; bad++; break;                 /* wrong first line or version: load nothing */
        }
        int n = 0, area = 0, block = 0, consumed = 0; float x, y, z;
        if (sscanf(ln.c_str(), "slot %d %d %d %f %f %f%n", &n, &area, &block, &x, &y, &z, &consumed) != 6) { bad++; continue; }
        for (size_t i = (size_t)consumed; i < ln.size(); i++) if (ln[i] != ' ' && ln[i] != '\t') { consumed = -1; break; }
        if (consumed < 0 || n < 1 || n > kSpotSlots || !spot_ids_ok(area, block) || !spot_coords_ok(x, y, z)) { bad++; continue; }
        Spot& s = r.s[n - 1];
        if (s.used) { bad++; continue; }                /* a repeated slot: the first one stands */
        s.used = true; s.area = area; s.block = block; s.x = x; s.y = y; s.z = z;
    }
    if (ok) *ok = good;
    if (ignored) *ignored = bad;
    if (!good) r = Spots();
    return r;
}
inline std::string spots_serialize(const Spots& sp)
{
    std::string o = spots_header(); o += "\n# slot <1..8> <area> <block> <x> <y> <z>   (edited by the mod menu; bad lines are ignored)\n";
    for (int i = 0; i < kSpotSlots; i++) if (sp.s[i].used) {
        char b[160];
        snprintf(b, sizeof b, "slot %d %d %d %.3f %.3f %.3f\n", i + 1, sp.s[i].area, sp.s[i].block, (double)clamp_coord(sp.s[i].x), (double)clamp_y(sp.s[i].y), (double)clamp_coord(sp.s[i].z));
        o += b;
    }
    return o;
}

/* ---- 3. safe to act, settle -------------------------------------------------------------------------------- */
enum Gate { G_OK, G_NO_PLAYER, G_LOADING, G_MENU, G_DEAD, G_SETTLING };
inline const char* gate_text(Gate g)
{
    switch (g) {
    case G_OK: return "Ready";
    case G_NO_PLAYER: return "Not now: no player";
    case G_LOADING: return "Not now: loading";
    case G_MENU: return "Not now: in a menu";
    case G_DEAD: return "Not now: you are dead";
    case G_SETTLING: return "Not now: settling";
    }
    return "Not now";
}
/* One look at the game. All of it is read by the guest side (ds_modmenu_world.cpp). */
struct Sample {
    bool chr = false;            /* the player's character exists (func_004142A8(.., 10000) != 0) */
    bool chr_match = false;      /* ... and equals the character manager's local player (mgr + 0x1BC) */
    bool alive = false;          /* HP > 0 */
    uint32_t chr_ptr = 0;
    uint32_t menu_mask = 0;      /* the game's menu mask (func_00720F80); 0 = no game menu open */
    bool stage_req = false;      /* the stage manager's request byte (+4) is set: a warp is queued */
    bool stage_busy = false;     /* its map id (+8) is not -1: a load is under way */
    bool where_ok = false;       /* area / block / position were read */
    int area = -1, block = -1;
    float xyz[3] = { 0, 0, 0 };
};
inline int stage_id(const Sample& x) { return (x.area << 8) | (x.block & 0xFF); }
/* The settle hold: restarted when the player's object or the block changes, and reset by a load; once it has run
 * for hold_us the game is "settled" (the floor-drop rule: a block that has just loaded streams its collision in
 * over the next second or two; docs/NOTES.md fix 57). */
struct Settle { uint32_t chr = 0; int stage = -1; uint64_t since = 0; };    /* since == 0: not stable (loading) */
inline void settle_update(Settle& s, const Sample& x, uint64_t now)
{
    const bool loading = !x.chr || x.stage_req || x.stage_busy || !x.where_ok || !x.chr_match;
    if (loading) { s = Settle(); return; }
    const int st = stage_id(x);
    if (!s.since || s.chr != x.chr_ptr || s.stage != st) { s.chr = x.chr_ptr; s.stage = st; s.since = now ? now : 1; }
}
inline Gate gate_of(const Settle& s, const Sample& x, uint64_t now, uint64_t hold_us)
{
    if (!x.chr) return (x.stage_req || x.stage_busy) ? G_LOADING : G_NO_PLAYER;
    if (x.stage_req || x.stage_busy || !x.chr_match || !x.where_ok) return G_LOADING;
    if (x.menu_mask != 0) return G_MENU;
    if (!x.alive) return G_DEAD;
    if (!s.since || now < s.since || now - s.since < hold_us) return G_SETTLING;
    return G_OK;
}

/* ---- 4. the action queue ----------------------------------------------------------------------------------- */
struct Action {
    enum Kind { WARP, GO, UP } kind = WARP;
    int area = 0, block = 0, point = 0;        /* WARP: where; GO: the block to be in (point loads it when it is another block) */
    float xyz[3] = { 0, 0, 0 };                /* GO: where to stand */
    float dy = 0;                              /* UP: metres up */
    std::string what;                          /* for the banner: "Phalanx", "Slot 3" ... */
};
struct Config {
    uint64_t hold_us = 2000000;                /* the settle hold after any block change */
    uint64_t gate_wait_us = 3000000;           /* how long a LOADING / SETTLING gate is waited for before "Not now: ..." */
    uint64_t start_timeout_us = 5000000;       /* a warp that never starts loading */
    uint64_t load_timeout_us = 60000000;       /* a warp that never finishes */
    float same_lift = 0.25f;                   /* metres added when placing inside the current block */
    float warp_lift = 1.0f;                    /* metres added when placing after a warp (the floor drop) */
    uint64_t verify_us = 8000000;              /* a placement is re-sent until the player is where it should be, for at most this long */
    uint64_t reassert_every_us = 150000;
    float verify_radius = 1.5f;                /* "is there": horizontal distance in metres (the height settles by gravity) */
    size_t max_queue = 4;
};
struct Cmd {
    enum Type { NONE, WARP, PLACE, FAIL, DONE } type = NONE;
    int area = 0, block = 0, point = 0;
    float xyz[3] = { 0, 0, 0 };
    bool relative = false;                     /* PLACE: xyz[1] is a height to ADD to the current position */
    bool record_last = false;                  /* the guest side remembers the position before this command */
    std::string msg;                           /* FAIL: the banner; DONE: the success banner */
};
struct Machine {
    enum Phase { IDLE, GATE, WARP_START, LOADING, VERIFY } phase = IDLE;
    std::vector<Action> q;
    Action cur;
    uint64_t t_phase = 0, t_last = 0;
    uint32_t chr0 = 0; int stage0 = -1;
    float lift = 0;                            /* the height added to the target of a GO being verified */
    bool busy() const { return phase != IDLE || !q.empty(); }
};
/* Queue an action; false (and nothing queued) when the queue is full. */
inline bool enqueue(Machine& m, const Action& a, const Config& c)
{
    if (m.q.size() >= c.max_queue) return false;
    m.q.push_back(a); return true;
}
inline Cmd cmd_fail(const std::string& msg) { Cmd c; c.type = Cmd::FAIL; c.msg = msg; return c; }
inline Cmd cmd_done(const std::string& msg) { Cmd c; c.type = Cmd::DONE; c.msg = msg; return c; }
inline Cmd cmd_place(const float xyz[3], float lift, bool record)
{
    Cmd c; c.type = Cmd::PLACE; c.xyz[0] = xyz[0]; c.xyz[1] = xyz[1] + lift; c.xyz[2] = xyz[2]; c.record_last = record; return c;
}
/* One step: g = the gate NOW, x = the latest sample. Returns what the guest side must do. At most one command per call. */
inline Cmd step(Machine& m, Gate g, const Sample& x, uint64_t now, const Config& c)
{
    switch (m.phase) {
    case Machine::IDLE:
        if (m.q.empty()) return Cmd();
        m.cur = m.q.front(); m.q.erase(m.q.begin());
        m.phase = Machine::GATE; m.t_phase = now;
        /* fall through: try at once */
    case Machine::GATE: {
        if (g != G_OK) {
            const bool wait = (g == G_LOADING || g == G_SETTLING) && now - m.t_phase < c.gate_wait_us;
            if (wait) return Cmd();
            m.phase = Machine::IDLE; return cmd_fail(gate_text(g));
        }
        const Action& a = m.cur;
        if (a.kind == Action::UP) {
            Cmd r = cmd_place(a.xyz, 0, true); r.relative = true; r.xyz[1] = a.dy;
            m.phase = Machine::IDLE; r.msg = a.what.empty() ? "Moved up" : a.what; return r;
        }
        if (a.kind == Action::GO && x.area == a.area && x.block == a.block) {
            Cmd r = cmd_place(a.xyz, c.same_lift, true);
            m.lift = c.same_lift; m.phase = Machine::VERIFY; m.t_phase = now; m.t_last = now;
            return r;
        }
        if (!find_stage(a.area, a.block)) { m.phase = Machine::IDLE; return cmd_fail("Cannot warp there"); }
        Cmd r; r.type = Cmd::WARP; r.area = a.area; r.block = a.block; r.point = a.point; r.record_last = true;
        m.chr0 = x.chr_ptr; m.stage0 = stage_id(x);
        m.phase = Machine::WARP_START; m.t_phase = now;
        return r;
    }
    case Machine::WARP_START: {
        const bool started = !x.chr || x.stage_req || x.stage_busy || x.chr_ptr != m.chr0;   /* (a failed position read is no sign of a load) */
        if (started) { m.phase = Machine::LOADING; m.t_phase = now; return Cmd(); }
        if (now - m.t_phase >= c.start_timeout_us) {
            if (stage_id(x) == (m.cur.area << 8 | m.cur.block)) { m.phase = Machine::LOADING; m.t_phase = now; return Cmd(); }   /* a warp to where we are: nothing to wait for */
            m.phase = Machine::IDLE; return cmd_fail("Warp did not start");
        }
        return Cmd();
    }
    case Machine::LOADING: {
        const Action& a = m.cur;
        if (g == G_OK && x.area == a.area && x.block == a.block) {
            if (a.kind == Action::GO) {
                Cmd r = cmd_place(a.xyz, c.warp_lift, false);
                m.lift = c.warp_lift; m.phase = Machine::VERIFY; m.t_phase = now; m.t_last = now;
                return r;
            }
            m.phase = Machine::IDLE; return cmd_done(a.what.empty() ? "Warped" : a.what);
        }
        if (now - m.t_phase >= c.load_timeout_us) { m.phase = Machine::IDLE; return cmd_fail("Warp timed out"); }
        return Cmd();
    }
    case Machine::VERIFY: {
        /* the game ignores a position request while a character that has just arrived is not ready (a warp's
         * intro): the request is repeated until the player stands there, then the banner */
        const Action& a = m.cur;
        if (!x.chr || x.stage_req || x.stage_busy) { m.phase = Machine::IDLE; return cmd_fail("Interrupted by a load"); }
        if (g != G_OK && g != G_SETTLING) { m.phase = Machine::IDLE; return cmd_fail(gate_text(g)); }    /* dead, in a menu, ...: stop placing */
        if (x.where_ok) {
            const float dx = x.xyz[0] - a.xyz[0], dz = x.xyz[2] - a.xyz[2];
            if (dx * dx + dz * dz <= c.verify_radius * c.verify_radius) { m.phase = Machine::IDLE; return cmd_done(a.what.empty() ? "Teleported" : a.what); }
        }
        if (now - m.t_phase >= c.verify_us) { m.phase = Machine::IDLE; return cmd_fail("Teleport did not take"); }
        if (now - m.t_last >= c.reassert_every_us) { m.t_last = now; return cmd_place(a.xyz, m.lift, false); }
        return Cmd();
    }
    }
    return Cmd();
}

/* ---- 5. the Teleport page's rows --------------------------------------------------------------------------- */
enum ListId { L_TELEPORT, L_WORLDS, L_BOSSES, L_SPOTS };
enum RowIdW { W_WORLDS = 1, W_BOSSES, W_SPOTS, W_RETURN, W_UP, W_ARCH, W_STATUS, W_BACK, W_WORLD0 = 100, W_BOSS0 = 200, W_SPOT0 = 300 };
struct PageState {
    bool player = false;        /* a player exists (the actions are enabled) */
    Gate gate = G_NO_PLAYER;
    bool busy = false;          /* an action is queued / running */
    bool have_last = false; int last_area = 0, last_block = 0;
    int cur_area = -1, cur_block = -1;
    const Spots* spots = nullptr;
};
struct RowOut { std::vector<modui::Row> rows; std::vector<int> ids; };
inline void row_add(RowOut& r, int id, modui::Row::Kind k, const std::string& label, const std::string& value, const std::string& help, bool enabled = true)
{
    modui::Row x; x.kind = k; x.label = label; x.value = value; x.help = help; x.enabled = enabled;
    r.rows.push_back(x); r.ids.push_back(id);
}
inline void build_rows(RowOut& r, int list, const PageState& st)
{
    const char* need = "Needs a player in the world.";
    const bool pl = st.player;
    if (list == L_TELEPORT) {
        row_add(r, W_WORLDS, modui::Row::SUBPAGE, "Worlds", "", "Warp to the Nexus or a world's first archstone.");
        row_add(r, W_BOSSES, modui::Row::SUBPAGE, "Boss arenas", "", "Warp to a boss's fog gate (all 16 bosses).");
        row_add(r, W_SPOTS, modui::Row::SUBPAGE, "Saved spots", "", "Eight places of your own: save here, go back later.");
        row_add(r, W_RETURN, modui::Row::ACTION, "Return to last spot",
                st.have_last ? stage_tag(st.last_area, st.last_block) : "", st.have_last ? "Back to where you stood before the last warp or teleport." : "Nothing to return to yet.", st.have_last && pl);
        row_add(r, W_UP, modui::Row::ACTION, "Teleport up 2 m", "", pl ? "Stuck, or fell through the floor? Lifts you 2 metres." : need, pl);
        const WorldDef* w = archstone_of(st.cur_area);
        row_add(r, W_ARCH, modui::Row::ACTION, "Back to archstone", w ? w->tag : "", pl ? "Warp to this world's first archstone." : need, pl);
        row_add(r, W_STATUS, modui::Row::READOUT, "Status", st.busy ? "Working..." : (st.gate == G_OK ? "Ready" : gate_text(st.gate) + 9 /* skip "Not now: " */),
                "Ready = a warp or teleport can run now. Loading / settling clear by themselves.");
    } else if (list == L_WORLDS) {
        int n; const WorldDef* w = worlds(&n);
        for (int i = 0; i < n; i++)
            row_add(r, W_WORLD0 + i, modui::Row::ACTION, w[i].name, w[i].tag, pl ? "Warp to its archstone. Loads the world." : need, pl);
        row_add(r, W_BACK, modui::Row::BACK, "Back", "", "Return to the Teleport page.");
    } else if (list == L_BOSSES) {
        int n; const BossDef* b = bosses(&n);
        for (int i = 0; i < n; i++)
            row_add(r, W_BOSS0 + i, modui::Row::ACTION, stage_tag(b[i].area, b[i].block) + "  " + b[i].name, area_name(b[i].area),
                    pl ? (b[i].at_fog ? "Warp to the arena and stand at the fog gate." : "Warp to the arena (his fog is above an elevator).") : need, pl);
        row_add(r, W_BACK, modui::Row::BACK, "Back", "", "Return to the Teleport page.");
    } else {
        for (int i = 0; i < kSpotSlots; i++) {
            const Spot& s = st.spots->s[i];
            char lab[16]; snprintf(lab, sizeof lab, "Slot %d", i + 1);
            if (!s.used) row_add(r, W_SPOT0 + i, modui::Row::ACTION, lab, "empty", pl ? "Empty. Cross or Square saves your position here." : need, pl);
            else {
                char h[96]; snprintf(h, sizeof h, "%.1f / %.1f / %.1f.  Cross go, Square save here, Triangle clear.", (double)s.x, (double)s.y, (double)s.z);
                row_add(r, W_SPOT0 + i, modui::Row::ACTION, lab, stage_text(s.area, s.block), h, true);
            }
        }
        row_add(r, W_BACK, modui::Row::BACK, "Back", "", "Return to the Teleport page.");
    }
}


/* ---- 6. the guest side (project/ds_modmenu_world.cpp; the unit test does not link it) ------------------------ */
void world_init(ppu_context* ctx, int log);             /* once, from the menu's init: loads the saved spots, reads the test script */
void world_tick(ppu_context* ctx, uint64_t now_us);     /* every game step, on the game thread (dsmod_step only) */
/* The menu's rows: Cross (dir 0) / Square (2) / Triangle (3) on row id. Returns true when the row was one of ours. */
bool world_activate(int id, int dir);
PageState world_page_state(bool player_known);
bool world_take_message(std::string* msg, bool* bad);   /* the next banner, if any */
bool world_changed();                                     /* the page's data changed since the last call (redraw) */
/* for the Items page (ds_modmenu_items.cpp), game thread only */
Gate world_gate();                                        /* the current safe-to-act gate */
bool give_item_available();
bool guest_add_item(ppu_context* ctx, uint32_t type, uint32_t id, int qty, int* ret);   /* func_00447748; ret = 1 when the game says added */
bool guest_learn_spell(ppu_context* ctx, uint32_t id, int* ret);                                  /* func_004449F8 */
bool guest_item_popup(ppu_context* ctx, uint32_t type, uint32_t id);                    /* func_0043FC58 */
/* for the Spawn page (ds_modmenu_spawnpage.cpp), game thread only */
bool world_sample(Sample* out);                           /* the latest look at the game (player, area / block, position; 4-10 Hz) */
bool guest_player_where(ppu_context* ctx, uint32_t* chr, int* area, int* block, float xyz[3]);   /* a FRESH read of the player's character and position */

}   // namespace modworld
#endif
