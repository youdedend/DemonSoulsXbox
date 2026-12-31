/* Demon's Souls mod menu: the Spawn page, pure part (docs/NOTES.md fix 256). Header-only, no guest access, no host
 * calls: unit-tested in mac/tests/test_modmenu_spawn.cpp. The guest side (scanning the character manager's MSB parts,
 * calling the game's own character creators, placing, SetDisable) is project/ds_modmenu_spawnpage.cpp.
 *
 * What the page does (the research is the spike: scratchpad modmenu/spawn_spike.md, fixes 251-255):
 *   The game builds every enemy of a block from an MSB "part" (model + think id + NpcParam row + position). The page
 *   CLONES such a part into a free slot of the live character manager with the game's own creator (func_002997A8 for
 *   enemies, func_002999C8 for the humanoid c0000 parts), patches the part's entity id to -1 for the call, writes the
 *   team (6 hostile / 12 friendly) and places the new character in front of the player. So only models that the current
 *   map placed can be offered (a model is loaded per map), and nothing of it is stored in the save.
 *
 * 1. Names, blocked models, grouping of the parts by model + think id.
 * 2. Slot choice, the spawn cap, the 16-slot human pool arithmetic.
 * 3. Where to put the character: the heading, the candidate offsets, the ground check on what the game then does.
 * 4. The request state machine (gate -> create), the batch banner.
 * 5. The page's selection and rows.                                                                                 */
#ifndef DS_MODMENU_SPAWNPAGE_H
#define DS_MODMENU_SPAWNPAGE_H
#include <stdint.h>
#include <math.h>
#include <string>
#include <vector>
#include <algorithm>
#include "ds_modmenu_world.h"

namespace modsp {

/* ---- 1. names, blocked models, grouping --------------------------------------------------------------------- */
struct ModelName { int model; const char* name; };
/* The US models with a name from the game's own NPC-name text (FMG 18), as far as that text has one. Everything else shows as "cNNNN". */
inline const ModelName* model_names(int* n)
{
    static const ModelName t[] = {
        { 0, "Human" }, { 2000, "Dregling" }, { 2010, "Soldier" }, { 2020, "Knight" }, { 2030, "Assassin" }, { 2070, "Prisoner" },
        { 2080, "Warden" }, { 2100, "Depraved One" }, { 2110, "Scale Miner" }, { 2120, "Shadow Man" }, { 2130, "Shadow Woman" },
        { 3010, "War Dog" }, { 3030, "Hawk" }, { 3040, "Maneater" }, { 3050, "Gargoyle" }, { 3060, "Plague Rat" },
        { 3070, "Giant Slug" }, { 3080, "Jellyfish" }, { 3090, "Giant Mosquito" }, { 3100, "Rock Worm" }, { 3110, "Crystal Lizard" },
        { 3130, "Giant Bearbug" }, { 3180, "Giant Tick" }, { 4020, "Skeleton" }, { 4030, "Octopus Man" },
        { 5000, "Phalanx Jr" }, { 5031, "Baby Stingray" }, { 5060, "Fool's Idol" }, { 5070, "Chimera Horde" }, { 6041, "Filthy One" },
    };
    *n = (int)(sizeof t / sizeof t[0]);
    return t;
}
inline std::string model_name(int model)
{
    int n; const ModelName* t = model_names(&n);
    for (int i = 0; i < n; i++) if (t[i].model == model) return t[i].name;
    return "c" + std::to_string(model);
}
/* Models that are bosses / story characters / event props: never offered (they carry entity-id scripts, boss health bars,
 * fog gates ...). The donor character's team type 7 (Boss) blocks a model too, whatever its number. */
inline bool blocked_model(int model, int donor_team)
{
    static const int boss[] = { 1000, 1001, 1030, 4000, 4050, 4060, 5001, 5010, 5020, 5030, 5040, 5080, 5090, 5100, 5110, 5120, 5130,
                                6020, 6030, 6040, 6050 };
    if (donor_team == 7) return true;
    if (model >= 7000) return true;                               /* c7xxx: events, props, story characters */
    for (int b : boss) if (b == model) return true;
    return false;
}
/* One placed enemy part (a type-2 MSB part) of the loaded blocks, as the guest side read it. */
struct PartInfo {
    uint32_t P = 0, C = 0;       /* the part and its block container (guest addresses) */
    uint32_t bi = 0, j = 0;      /* block index, part index in the container */
    uint32_t origslot = 0;       /* the slot of the part's own character (the donor: its name object is copied) */
    int model = 0;               /* the donor's model number (chr+0x64): 2000 = Dregling, 0 = the humanoid c0000 */
    int think = 0;               /* E+0xC: the id shown at chr+0x5C, an enemy's NpcParam / think row */
    int npc = -1;                /* E+0x18: > 0 for humanoid parts (the NpcParam row), -1 for enemies */
    int team = 0;                /* the donor's team type (chr+0x6C) */
    int ent = -1;                /* entity id (patched to -1 for the call) */
    int coll = -1;               /* E+0x1C: the collision part (index in the same container) the character stands on: its ground */
    bool human = false;          /* npc > 0 */
};
struct Variant {
    int think = 0;               /* E+0xC: the enemy's NpcParam / think row (gear, health, souls differ between variants of one model) */
    int count = 0;               /* parts of this variant placed here */
    PartInfo rep;                /* the first part of the variant in load order */
    std::vector<PartInfo> parts; /* all of them: the one to clone is chosen when the spawn runs (pick_donor) */
};
struct Group {
    int model = 0;               /* the model: 2000 = Dregling, 0 = the humanoid c0000 (one group, the row is picked separately) */
    bool human = false;
    int count = 0;               /* parts of the model placed here */
    std::vector<Variant> variants;   /* most placed first, then by think id; humans: exactly one (think 0) */
    std::vector<int> rows;       /* humans: the NpcParam rows of the group's parts, in load order, no duplicates */
    std::string name;
    const PartInfo& rep(int v) const { return variants[(size_t)(v < 0 || v >= (int)variants.size() ? 0 : v)].rep; }
};
/* Group the parts by model (one entry per model, its variants by think id; all humanoids into one group). Blocked models and
 * parts without a donor are dropped. An enemy group needs the donor on team 6 (Enemy): the Nexus' friendly NPCs are not
 * enemies. Sorted by name (named models first, "cNNNN" after), then model. */
inline std::vector<Group> group_parts(const std::vector<PartInfo>& parts)
{
    std::vector<Group> g;
    for (const PartInfo& p : parts) {
        if (p.P == 0 || p.C == 0) continue;
        const bool human = p.npc > 0;
        const int model = human ? 0 : p.model;
        if (!human && (model <= 0 || p.team != 6)) continue;
        if (blocked_model(model, p.team)) continue;
        const int think = human ? 0 : p.think;
        Group* f = nullptr;
        for (Group& x : g) if (x.model == model && x.human == human) { f = &x; break; }
        if (!f) { g.emplace_back(); f = &g.back(); f->model = model; f->human = human; f->name = model_name(model); }
        f->count++;
        Variant* v = nullptr;
        for (Variant& x : f->variants) if (x.think == think) { v = &x; break; }
        if (!v) { f->variants.emplace_back(); v = &f->variants.back(); v->think = think; v->rep = p; }
        v->count++; v->parts.push_back(p);
        if (human && std::find(f->rows.begin(), f->rows.end(), p.npc) == f->rows.end() && f->rows.size() < 32) f->rows.push_back(p.npc);
    }
    auto numeric = [](const std::string& n) { return n.size() > 1 && n[0] == 'c' && n[1] >= '0' && n[1] <= '9'; };
    for (Group& x : g) std::stable_sort(x.variants.begin(), x.variants.end(), [](const Variant& a, const Variant& b) { return a.count != b.count ? a.count > b.count : a.think < b.think; });
    std::stable_sort(g.begin(), g.end(), [&](const Group& a, const Group& b) {
        const bool an = numeric(a.name), bn = numeric(b.name);
        if (an != bn) return !an;
        if (a.name != b.name) return a.name < b.name;
        return a.model < b.model; });
    return g;
}
/* An area "has something to clone" when at least one ENEMY group (not only humans) exists: the Nexus (friendly NPCs only,
 * no team-6 part) has none, and the page then refuses everything. */
inline bool area_has_enemies(const std::vector<Group>& g) { for (const Group& x : g) if (!x.human) return true; return false; }

/* Humanoid rows: the rows of the block's own c0000 parts (the game built characters from them, so they exist) first, then
 * the rows the spike proved by creating them (37 hp 938, 50 hp 616, 27 hp 1717). No other row is ever offered. */
inline std::vector<int> human_rows(const Group* human_group)
{
    static const int proven[] = { 37, 50, 27 };
    std::vector<int> r;
    if (human_group) for (int x : human_group->rows) if (x > 0 && std::find(r.begin(), r.end(), x) == r.end()) r.push_back(x);
    for (int x : proven) if (std::find(r.begin(), r.end(), x) == r.end()) r.push_back(x);
    return r;
}

/* Which part to clone. A new character inherits the streaming state of the part it is made from: a clone of a part that is far
 * from the player (its own character streamed out: position 0,0,0, flag 0x200000 of chr+0x314) is itself streamed out and never
 * appears (seen in the game: the most placed Dregling variant, 15 parts far away, never appeared; the nearby one worked at once).
 * So the part is the one whose own character is ACTIVE now and nearest to the player. look: one per candidate part. -1 = none. */
struct DonorLook { bool active = false; float d2 = 0; };
inline int pick_donor(const std::vector<DonorLook>& looks)
{
    int best = -1;
    for (size_t i = 0; i < looks.size(); i++) if (looks[i].active && (best < 0 || looks[i].d2 < looks[(size_t)best].d2)) best = (int)i;
    return best;
}
inline bool donor_active(const float pos[3], uint32_t fl314)
{
    return !(pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 0.0f) && (fl314 & 0x00200000u) == 0;
}

/* The ground check of a part: the collision part it stands on (E+0x1C, per container) is the same one an active character stands on. */
inline uint64_t ground_id(uint32_t block_index, int coll) { return ((uint64_t)block_index << 32) | (uint32_t)coll; }

/* ---- 2. slots, cap, pool ------------------------------------------------------------------------------------- */
enum { kMaxAlive = 10, kMaxCount = 5, kMaxSlots = 4096, kPoolSize = 16, kFirstSlotMargin = 5 };
/* The highest free slot >= n + 5 (n = [cm+0x14]: the parts' characters, then the local player, the net players and a dummy
 * chr occupy n .. n + 4); -1 when none. slots = the slot array's pointers, cap = [cm+0x10]. */
inline int choose_slot(const uint32_t* slots, uint32_t cap, uint32_t n)
{
    if (!slots || cap == 0 || cap > (uint32_t)kMaxSlots || n > cap) return -1;
    for (int i = (int)cap - 1; i >= (int)n + kFirstSlotMargin; i--) if (slots[i] == 0) return i;
    return -1;
}
inline int free_slots(const uint32_t* slots, uint32_t cap, uint32_t n)
{
    if (!slots || cap == 0 || cap > (uint32_t)kMaxSlots || n > cap) return 0;
    int c = 0;
    for (int i = (int)n + kFirstSlotMargin; i < (int)cap; i++) c += slots[i] == 0;
    return c;
}
/* How many of `want` may be created now: the cap on living spawned characters, then the free slots (and for humans the
 * pool). Returns the number; *why = the banner when it is less than want ("" when all). */
inline int allowed_count(int want, int alive, int slots_free, bool human, int pool_free, std::string* why)
{
    why->clear();
    int n = want < 1 ? 1 : want > kMaxCount ? kMaxCount : want;
    if (alive >= kMaxAlive) { *why = "Spawn limit: " + std::to_string(kMaxAlive) + " alive (Despawn all)"; return 0; }
    if (n > kMaxAlive - alive) { n = kMaxAlive - alive; *why = "Spawn limit: " + std::to_string(kMaxAlive) + " alive"; }
    if (human && pool_free <= 0) { *why = "Humans: pool full"; return 0; }
    if (human && n > pool_free) { n = pool_free; *why = "Humans: pool full"; }
    if (slots_free <= 0) { *why = "No free slot"; return 0; }
    if (n > slots_free) { n = slots_free; *why = "No free slot"; }
    return n;
}
/* The human pool: GameDataMan + 0x14 -> 16 pointers; func_0090DDD0 takes the first NULL one (and allocates into it). */
inline int pool_free(const uint32_t* entries, int n = kPoolSize)
{
    int f = 0; if (!entries) return 0;
    for (int i = 0; i < n && i < kPoolSize; i++) f += entries[i] == 0;
    return f;
}

/* ---- 3. where to put it -------------------------------------------------------------------------------------- */
/* The player's heading from his own movement (the character's facing is not read): the direction of the last movement of at
 * least 0.8 m. A jump of more than 6 m between two looks (a teleport, a warp) forgets it. */
struct Heading {
    bool have = false, anchored = false;
    float hx = 0, hz = 1;          /* unit vector (x, z) */
    float ax = 0, az = 0;          /* the anchor: the position the movement is measured from */
    void reset() { *this = Heading(); }
    void feed(float x, float z)
    {
        if (!anchored) { ax = x; az = z; anchored = true; return; }
        const float dx = x - ax, dz = z - az, d = sqrtf(dx * dx + dz * dz);
        if (d > 6.0f) { reset(); ax = x; az = z; anchored = true; return; }
        if (d >= 0.8f) { hx = dx / d; hz = dz / d; have = true; ax = x; az = z; }
    }
};
enum { kCandidates = 6 };
inline float spawn_distance() { return 2.8f; }
/* Candidate k (0 .. kCandidates - 1) for character i of n: a position offset (dx, dz) from the player.
 * k = 0: a fan straight ahead, 0.9 m between the characters, 2.8 m out. k = 1, 2: the same 2.8 m but turned 40 deg to the
 * right / left; k = 3, 4: 80 deg; k = 5: 2.2 m ahead (close to the player: a ledge edge 3 m away may be a floor 2 m away).
 * Without a known heading the "ahead" is +z. */
inline void candidate(const Heading& h, int k, int i, int n, float* dx, float* dz)
{
    const float hx = h.have ? h.hx : 0.0f, hz = h.have ? h.hz : 1.0f;
    const float rx = hz, rz = -hx;                        /* to the right of the heading (x right, z forward, as seen from above) */
    const float spread = ((float)i - 0.5f * (float)(n - 1)) * 0.9f;
    if (k <= 0) { *dx = hx * spawn_distance() + rx * spread; *dz = hz * spawn_distance() + rz * spread; return; }
    float deg = 0, r = spawn_distance();
    switch (k) { case 1: deg = 40; break; case 2: deg = -40; break; case 3: deg = 80; break; case 4: deg = -80; break; default: deg = 0; r = 2.2f; break; }
    const float a = deg * 3.14159265f / 180.0f + ((float)i - 0.5f * (float)(n - 1)) * 0.21f * (k >= 5 ? 0.0f : 1.0f);   /* 12 deg between the characters */
    const float c = cosf(a), s = sinf(a);
    const float ox = hx * c + rx * s, oz = hz * c + rz * s;
    float sp = k >= 5 ? spread : 0.0f;
    *dx = ox * r + rx * sp; *dz = oz * r + rz * sp;
}
/* The ground check: the game has no height query we can call, so the placed character is watched. Falling through the
 * floor / over a ledge shows as a height far below where it was put. Verdicts: keep watching, fine, put it on the next
 * candidate, give up. ref_y = the height it was placed at (the player's height). */
enum Verdict { V_WAIT, V_OK, V_RETRY, V_FAIL, V_GONE };
struct GroundCfg {
    uint64_t first_look_us = 500000;       /* before this: the character is not active yet */
    uint64_t zero_grace_us = 9000000;      /* a character still at 0,0,0 after this never became active (the game activates a new one after a few seconds) */
    uint64_t settle_us = 1500000;          /* it must stay up for this long */
    float max_drop = 2.5f, max_rise = 25.0f;     /* a flyer (hawk, mosquito, jellyfish) rises: only an absurd height counts as lost */
};
inline Verdict ground_check(float ref_y, const float pos[3], uint64_t age_us, int k, const GroundCfg& c = GroundCfg())
{
    const bool more = k + 1 < kCandidates;
    const bool zero = pos[0] == 0.0f && pos[1] == 0.0f && pos[2] == 0.0f;
    if (zero) return age_us < c.zero_grace_us ? V_WAIT : V_GONE;
    if (pos[1] < ref_y - c.max_drop || pos[1] > ref_y + c.max_rise) return more ? V_RETRY : V_FAIL;
    if (age_us < c.first_look_us || age_us < c.settle_us) return V_WAIT;
    return V_OK;
}

/* ---- 4. the request, the batch banner ------------------------------------------------------------------------ */
enum Side { S_HOSTILE, S_FRIENDLY };
inline int team_of(int side) { return side == S_FRIENDLY ? 12 : 6; }
inline const char* side_name(int side) { return side == S_FRIENDLY ? "friendly" : "hostile"; }
struct Request { int group = 0, variant = 0, side = S_HOSTILE, count = 1, row = 0; std::string name; };
struct Cmd { enum Type { NONE, FAIL, SPAWN } type = NONE; Request req; std::string msg; };
struct Machine {
    enum Phase { IDLE, GATE } phase = IDLE;
    Request cur; uint64_t t0 = 0, gate_wait_us = 3000000;
    bool busy() const { return phase != IDLE; }
};
inline bool enqueue(Machine& m, const Request& r, uint64_t now)
{
    if (m.phase != Machine::IDLE) return false;
    m.cur = r; m.phase = Machine::GATE; m.t0 = now; return true;
}
/* The gate is the Teleport page's safe-to-act (player alive, no game menu, no load, settled), `stage_idle` the stage
 * manager's idle check, `scanned` = the block's parts are read. */
inline Cmd step(Machine& m, modworld::Gate g, bool stage_idle, bool scanned, uint64_t now)
{
    Cmd c;
    if (m.phase != Machine::GATE) return c;
    if (g == modworld::G_OK && stage_idle && scanned) { c.type = Cmd::SPAWN; c.req = m.cur; m.phase = Machine::IDLE; return c; }
    const bool waitable = (g == modworld::G_LOADING || g == modworld::G_SETTLING) || (g == modworld::G_OK && (!stage_idle || !scanned));
    if (!waitable || now < m.t0 || now - m.t0 >= m.gate_wait_us) {
        c.type = Cmd::FAIL; c.msg = g != modworld::G_OK ? modworld::gate_text(g) : "Not now: loading"; m.phase = Machine::IDLE;
    }
    return c;
}
/* One request's outcome, filled as the characters are created and checked. */
struct Batch {
    std::string name; int side = S_HOSTILE; bool human = false;
    int wanted = 0, created = 0, ok = 0, failed_ground = 0, failed_create = 0, failed_start = 0;
    std::string limit;               /* why fewer than wanted were tried ("" = none) */
    bool pending() const { return ok + failed_ground + failed_start < created; }
};
inline std::string batch_text(const Batch& b, bool* bad)
{
    *bad = false;
    if (b.ok > 0) {
        std::string t = "Spawned " + std::to_string(b.ok) + "x " + b.name + " (" + side_name(b.side) + ")";
        if (b.ok < b.wanted) {
            if (!b.limit.empty()) t += ", " + b.limit;
            else if (b.failed_create > 0) t += ", " + std::to_string(b.failed_create) + " not created";
            else if (b.failed_ground > 0) t += ", " + std::to_string(b.failed_ground) + " had no ground";
            else if (b.failed_start > 0) t += ", " + std::to_string(b.failed_start) + " did not appear";
        } else if (b.human) t += ". Kills give real souls";
        return t;
    }
    *bad = true;
    if (!b.limit.empty()) return b.limit;
    if (b.failed_ground > 0) return "No safe ground in front of you";
    if (b.failed_start > 0) return "Did not appear: try again";
    if (b.failed_create > 0) return b.human ? "Humans: pool full" : "Could not create " + b.name;
    return "Nothing spawned";
}

/* ---- 5. the page ---------------------------------------------------------------------------------------------- */
enum { SP_MODEL = 1, SP_VARIANT, SP_SIDE, SP_COUNT, SP_ROW, SP_GO, SP_DESPAWN, SP_SLOTS, SP_POOL, SP_ALIVE, SP_NOTE_FRIEND, SP_NOTE_SOULS };
struct Sel {
    int model = 0, variant = 0, side = S_HOSTILE, count = 1, row = 0;     /* model: index in the groups; variant: in its variants; row: in the human rows */
    int key_model = -1;                                                  /* the model `model` pointed at, to keep it across a rescan */
};
inline int wrap(int v, int n) { return n <= 0 ? 0 : ((v % n) + n) % n; }
inline void sel_model(Sel& s, const std::vector<Group>& g, int dir)
{
    if (g.empty()) { s.model = 0; return; }
    s.model = wrap(s.model + dir, (int)g.size());
    s.key_model = g[(size_t)s.model].model; s.variant = 0;
}
inline void sel_variant(Sel& s, const std::vector<Group>& g, int dir)
{
    if (g.empty() || s.model < 0 || s.model >= (int)g.size()) { s.variant = 0; return; }
    s.variant = wrap(s.variant + dir, (int)g[(size_t)s.model].variants.size());
}
inline void sel_side(Sel& s, int) { s.side = s.side == S_HOSTILE ? S_FRIENDLY : S_HOSTILE; }
inline void sel_count(Sel& s, int dir) { s.count = s.count + dir; if (s.count < 1) s.count = kMaxCount; if (s.count > kMaxCount) s.count = 1; }
inline void sel_row(Sel& s, const std::vector<int>& rows, int dir) { s.row = rows.empty() ? 0 : wrap(s.row + dir, (int)rows.size()); }
/* After a rescan: keep pointing at the same model when it is still there, else the first; the variant restarts. */
inline void sel_rekey(Sel& s, const std::vector<Group>& g)
{
    s.variant = 0;
    for (size_t i = 0; i < g.size(); i++) if (g[i].model == s.key_model) { s.model = (int)i; return; }
    s.model = 0;
    s.key_model = g.empty() ? -1 : g[0].model;
}
struct PageState {
    bool player = false;                 /* a player exists */
    modworld::Gate gate = modworld::G_NO_PLAYER;
    bool scanned = false;                /* the parts of this block are read */
    const std::vector<Group>* groups = nullptr;
    std::vector<int> hrows;              /* the humanoid rows offered (human_rows) */
    std::vector<uint8_t> avail;          /* per group: one of its parts has an active character now (a clone of a far part never appears); empty = unknown = yes */
    Sel sel;
    int free_slots = 0, pool = -1, alive = 0;   /* pool: -1 unknown */
};
/* A group is available when any of its parts is usable. */
inline bool group_available(const std::vector<DonorLook>& looks) { return pick_donor(looks) >= 0; }
inline void build_rows(std::vector<modui::Row>* rows, std::vector<int>* ids, const PageState& st)
{
    auto add = [&](int id, modui::Row::Kind k, const std::string& label, const std::string& value, const std::string& help, bool enabled = true) {
        modui::Row x; x.kind = k; x.label = label; x.value = value; x.help = help; x.enabled = enabled;
        rows->push_back(x); ids->push_back(id); };
    const std::vector<Group> none;
    const std::vector<Group>& g = st.groups ? *st.groups : none;
    const bool have = st.scanned && area_has_enemies(g);
    const Group* cur = (have && st.sel.model >= 0 && st.sel.model < (int)g.size()) ? &g[(size_t)st.sel.model] : nullptr;
    const bool is_near = cur && (st.avail.size() <= (size_t)st.sel.model || st.avail[(size_t)st.sel.model]);
    const char* why = !st.player ? "Needs a player in the world." : !st.scanned ? "Reading this area's characters..." : "Nothing to clone here. Works in stages with enemies (1-1 ...).";
    if (cur) {
        char h[160];
        if (cur->human) snprintf(h, sizeof h, "Humanoid (c0000), %d placed here. Left / Right picks.", cur->count);
        else snprintf(h, sizeof h, "c%d, %d placed here (%d variant%s). Left / Right picks.", cur->model, cur->count, (int)cur->variants.size(), cur->variants.size() == 1 ? "" : "s");
        add(SP_MODEL, modui::Row::STEPPER, "Character", is_near ? cur->name : cur->name + " (far)", is_near ? h : "All of them are far away: walk closer, they stream in.");
        const int vi = wrap(st.sel.variant, (int)cur->variants.size());
        const Variant& v = cur->variants[(size_t)vi];
        if (cur->human) add(SP_VARIANT, modui::Row::STEPPER, "Variant", "-", "Humans are picked with Human type.", false);
        else add(SP_VARIANT, modui::Row::STEPPER, "Variant", std::to_string(vi + 1) + " / " + std::to_string(cur->variants.size()),
                 "Think row " + std::to_string(v.think) + " (gear and health), " + std::to_string(v.count) + " placed.", cur->variants.size() > 1);
    } else {
        add(SP_MODEL, modui::Row::STEPPER, "Character", "none here", why, false);
        add(SP_VARIANT, modui::Row::STEPPER, "Variant", "-", why, false);
    }
    add(SP_SIDE, modui::Row::STEPPER, "Side", st.sel.side == S_FRIENDLY ? "Friendly" : "Hostile",
        st.sel.side == S_FRIENDLY ? "Friendly: does not attack you. It wanders; it does not follow." : "Hostile: attacks you on sight.", cur != nullptr);
    add(SP_COUNT, modui::Row::STEPPER, "Count", std::to_string(st.sel.count), "How many to spawn at once (1 to 5; 10 alive at most).", cur != nullptr);
    if (cur && cur->human && !st.hrows.empty()) {
        const int r = st.hrows[(size_t)wrap(st.sel.row, (int)st.hrows.size())];
        add(SP_ROW, modui::Row::STEPPER, "Human type", "Row " + std::to_string(r), "Which human (an NpcParam row the game itself uses). Left / Right.");
    } else add(SP_ROW, modui::Row::STEPPER, "Human type", "-", "Only for the Human character.", false);
    add(SP_GO, modui::Row::ACTION, "Spawn", "", cur ? (is_near ? "About 3 m ahead: the way you last walked." : "None of them is near enough yet. Walk closer.") : why, cur != nullptr && st.player && is_near);
    add(SP_DESPAWN, modui::Row::ACTION, "Despawn all spawned", st.alive > 0 ? "(" + std::to_string(st.alive) + ")" : "",
        "Hides every spawned character (they are gone when you leave the area).", st.alive > 0);
    add(SP_SLOTS, modui::Row::READOUT, "Free slots", st.scanned ? std::to_string(st.free_slots) : "-", "Spare slots in this area's character list. Hidden ones keep theirs.");
    add(SP_POOL, modui::Row::READOUT, "Human pool", st.pool >= 0 ? std::to_string(st.pool) + " free of " + std::to_string(kPoolSize) : "-", "Humans share 16 data slots; when it is full no more humans.");
    add(SP_ALIVE, modui::Row::READOUT, "Spawned alive", std::to_string(st.alive) + " / " + std::to_string(kMaxAlive), "The spawn limit.");
    add(SP_NOTE_FRIEND, modui::Row::READOUT, "Friendly ones", "wander", "They do not follow you and do not fight for you.");
    add(SP_NOTE_SOULS, modui::Row::READOUT, "Kills give", "real souls", "Killing spawned characters, humans too, gives real souls.");
}


/* ---- 6. the guest side (project/ds_modmenu_spawnpage.cpp; the unit test does not link it) ----------------------- */
}   // namespace modsp
struct ppu_context;
namespace modsp {
void init(ppu_context* ctx, int log);                     /* once, from the menu's init */
void tick(ppu_context* ctx, uint64_t now_us);             /* every game step, game thread (dsmod_step only) */
void set_visible(bool on);                                /* the Spawn page is on screen: the groups' availability is refreshed (a few guest reads, ~1.5 Hz) */
void build_page_rows(std::vector<modui::Row>* rows, std::vector<int>* ids);
bool activate(int id, int dir);                           /* Cross 0, Left -1, Right +1, Square 2, Triangle 3; true when the row is ours */
bool take_message(std::string* msg, bool* bad);
bool changed();
bool take_cursor_reset();                                 /* the area changed: put the page's cursor back on its first row */
}   // namespace modsp
#endif
