/* Demon's Souls mod menu: the Items page, pure part (docs/NOTES.md fix 255). Header-only, no guest access, no host
 * calls: unit-tested in mac/tests/test_modmenu_items.cpp. The guest side (calling the game's AddInventoryItem, reading
 * the inventory back, the backup) is project/ds_modmenu_items.cpp.
 *
 * 1. The catalog: <gamedata>/modmenu/items.tsv, built LOCALLY from the player's own game files by
 *    tools/make_item_catalog.py (items are never shipped in the repo). Format, UTF-8, LF (CRLF and a BOM are tolerated):
 *        DES_MODMENU_ITEMS 1 <region>
 *        <category> TAB <id, decimal> TAB <maxStack> TAB <name>
 *    The file is NEVER trusted: a bad / unknown header loads nothing, a bad row is skipped, the size and the row count
 *    are capped, names are validated UTF-8 without control characters, nothing in here can crash on garbage.
 * 2. Categories and the item "type" constants the game's AddInventoryItem expects (SCRIPT/event_define.lua):
 *    TYPE_WEAPON 0, TYPE_PROTECTER 0x10000000, TYPE_ACCESSORY 0x20000000, TYPE_GOODS 0x40000000. Shields are weapons
 *    (type 0) in the engine; souls / materials and key items are goods. Spells are NOT inventory items: their id is
 *    a Magic.param id and the game learns them with SetMagicGameDataStateForEvent (cat_type() is unused for them).
 * 3. Search (case-insensitive substring, every word must match), the letter jump, the on-screen letter picker.
 * 4. The quantity logic (1 .. min(maxStack, 99), hold = x10) and the give state machine (gate -> backup -> call). */
#ifndef DS_MODMENU_ITEMS_H
#define DS_MODMENU_ITEMS_H
#include <stdint.h>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_set>
#include "ds_modmenu_world.h"

namespace moditems {

/* ---- 1. categories ----------------------------------------------------------------------------------------- */
enum Cat { C_WEAPON, C_SHIELD, C_ARMOR, C_GOODS, C_SPELL, C_RING, C_MATERIAL, C_KEY, C_N };
inline const char* cat_name(int c)       /* the plural, as the menu shows it */
{
    static const char* const n[C_N] = { "Weapons", "Shields", "Armor", "Goods", "Spells", "Rings", "Souls / materials", "Key items" };
    return c >= 0 && c < C_N ? n[c] : "Items";
}
inline const char* cat_singular(int c)
{
    static const char* const n[C_N] = { "Weapon", "Shield", "Armor", "Goods", "Spell", "Ring", "Material", "Key item" };
    return c >= 0 && c < C_N ? n[c] : "Item";
}
inline uint32_t cat_type(int c)          /* the type constant AddInventoryItem takes */
{
    switch (c) {
    case C_WEAPON: case C_SHIELD: return 0x00000000u;
    case C_ARMOR: return 0x10000000u;
    case C_RING: return 0x20000000u;
    default: return 0x40000000u;
    }
}
inline char lower_ascii(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
inline std::string lower(const std::string& s) { std::string o = s; for (char& c : o) c = lower_ascii(c); return o; }
/* The category column, tolerant of spellings: -1 when unknown. */
inline int cat_from_text(const std::string& t0)
{
    const std::string t = lower(t0);
    static const struct { const char* n; int c; } k[] = {
        { "weapon", C_WEAPON }, { "weapons", C_WEAPON }, { "shield", C_SHIELD }, { "shields", C_SHIELD },
        { "armor", C_ARMOR }, { "armour", C_ARMOR }, { "protector", C_ARMOR }, { "protecter", C_ARMOR }, { "protectors", C_ARMOR },
        { "goods", C_GOODS }, { "good", C_GOODS }, { "consumable", C_GOODS }, { "consumables", C_GOODS }, { "item", C_GOODS }, { "items", C_GOODS },
        { "spell", C_SPELL }, { "spells", C_SPELL }, { "magic", C_SPELL },
        { "ring", C_RING }, { "rings", C_RING }, { "accessory", C_RING }, { "accessories", C_RING },
        { "material", C_MATERIAL }, { "materials", C_MATERIAL }, { "soul", C_MATERIAL }, { "souls", C_MATERIAL }, { "souls/materials", C_MATERIAL }, { "souls_materials", C_MATERIAL },
        { "key", C_KEY }, { "keys", C_KEY }, { "keyitem", C_KEY }, { "keyitems", C_KEY }, { "key_item", C_KEY }, { "key_items", C_KEY }, { "key item", C_KEY }, { "key items", C_KEY },
    };
    for (const auto& e : k) if (t == e.n) return e.c;
    return -1;
}

/* ---- 2. the catalog ---------------------------------------------------------------------------------------- */
enum { kMaxFileBytes = 2 << 20, kMaxRows = 20000, kMaxNameBytes = 60, kQtyCap = 99, kMaxIdValue = 0x0FFFFFFF };
struct Item {
    uint8_t cat = C_GOODS;
    uint32_t id = 0;
    int max = 1;                 /* 1 .. 99 */
    std::string name;            /* validated UTF-8 */
    std::string lname;           /* lower-cased (ASCII) for the search */
};
struct Catalog {
    bool ok = false;             /* a valid header was found */
    std::string region;          /* the header's third word, "" when absent */
    std::vector<Item> items;     /* sorted by name (case-insensitive), then id */
    int ignored = 0;             /* rows skipped as bad / duplicate */
    bool truncated = false;      /* the row cap was hit, or the file was cut */
    std::string err;             /* why nothing was loaded ("" when ok) */
    int count(int cat) const { int n = 0; for (const Item& i : items) n += cat < 0 || i.cat == cat; return n; }
};
/* Is s well-formed UTF-8 (no overlongs, no surrogates, nothing above U+10FFFF) with no control characters? */
inline bool name_ok(const std::string& s)
{
    if (s.empty() || s.size() > (size_t)kMaxNameBytes) return false;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) return false;
        if (c < 0x80) { i++; continue; }
        int n = 0; uint32_t cp = 0, lo = 0;
        if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; lo = 0x80; }
        else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; lo = 0x800; }
        else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; lo = 0x10000; }
        else return false;
        if (i + (size_t)n >= s.size()) return false;      /* the n continuation bytes must exist */
        for (int k = 1; k <= n; k++) {
            const unsigned char d = (unsigned char)s[i + (size_t)k];
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if (cp < lo || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        if (cp >= 0x80 && cp < 0xA0) return false;       /* C1 controls */
        i += (size_t)n + 1;
    }
    return true;
}
inline bool parse_uint(const std::string& s, uint64_t* out, size_t maxdigits = 10)
{
    if (s.empty() || s.size() > maxdigits) return false;
    uint64_t v = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + (uint64_t)(c - '0'); }
    *out = v; return true;
}
inline std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}
inline bool name_less(const Item& a, const Item& b)
{
    if (a.lname != b.lname) return a.lname < b.lname;
    if (a.name != b.name) return a.name < b.name;
    if (a.cat != b.cat) return a.cat < b.cat;
    return a.id < b.id;
}
/* Parse the whole file text. Anything above kMaxFileBytes is refused (nothing loaded). */
inline Catalog parse(const std::string& text0)
{
    Catalog c;
    if (text0.size() > (size_t)kMaxFileBytes) { c.err = "items.tsv is too large"; return c; }
    size_t pos = 0;
    if (text0.compare(0, 3, "\xEF\xBB\xBF") == 0) pos = 3;
    const std::string& text = text0;
    /* the header: first line */
    size_t eol = text.find('\n', pos);
    std::string head = trim(text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos));
    {
        std::vector<std::string> w; std::string cur;
        for (char ch : head) { if (ch == ' ' || ch == '\t') { if (!cur.empty()) { w.push_back(cur); cur.clear(); } } else cur += ch; }
        if (!cur.empty()) w.push_back(cur);
        if (w.size() < 2 || w[0] != "DES_MODMENU_ITEMS" || w[1] != "1") { c.err = "unknown items.tsv header"; return c; }
        if (w.size() >= 3 && w[2].size() <= 8) { bool good = true; for (char ch : w[2]) if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) good = false; if (good) c.region = w[2]; }
    }
    c.ok = true;
    if (eol == std::string::npos) return c;
    pos = eol + 1;
    std::unordered_set<uint64_t> keys;            /* (cat << 32 | id) of the rows kept, for the duplicate check */
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        const size_t end = e == std::string::npos ? text.size() : e;
        std::string line = text.substr(pos, end - pos);
        pos = e == std::string::npos ? text.size() : e + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if ((int)c.items.size() >= kMaxRows) { c.truncated = true; c.ignored++; continue; }
        /* exactly four tab-separated fields */
        std::string f[4]; int nf = 0; size_t a = 0; bool bad = false;
        for (;;) {
            const size_t t = line.find('\t', a);
            if (nf == 3) { f[3] = line.substr(a); break; }
            if (t == std::string::npos) { bad = true; break; }
            f[nf++] = line.substr(a, t - a); a = t + 1;
        }
        if (bad || f[3].find('\t') != std::string::npos) { c.ignored++; continue; }
        const int cat = cat_from_text(trim(f[0]));
        uint64_t id = 0, mx = 0;
        if (cat < 0 || !parse_uint(trim(f[1]), &id) || id > (uint64_t)kMaxIdValue || !parse_uint(trim(f[2]), &mx, 6)) { c.ignored++; continue; }
        const std::string name = trim(f[3]);
        if (!name_ok(name)) { c.ignored++; continue; }
        const uint64_t key = ((uint64_t)(cat == C_SPELL ? 0x80000000u : cat_type(cat)) << 32) | id;   /* the engine's identity of an item: type + id (a spell id is a Magic.param id: its own space) */
        if (!keys.insert(key).second) { c.ignored++; continue; }
        Item it; it.cat = (uint8_t)cat; it.id = (uint32_t)id; it.name = name; it.lname = lower(name);
        int m = mx > (uint64_t)kQtyCap ? kQtyCap : (int)mx;
        if (m <= 0) m = (cat == C_GOODS || cat == C_MATERIAL) ? kQtyCap : 1;     /* 0 = "not known" */
        if (cat != C_GOODS && cat != C_MATERIAL && cat != C_WEAPON) m = 1;     /* only goods, materials and ammo (a weapon row with a stack) stack */
        it.max = m;
        c.items.push_back(it);
    }
    std::sort(c.items.begin(), c.items.end(), name_less);
    return c;
}

/* ---- 3. search, letter jump, the letter picker -------------------------------------------------------------- */
inline std::vector<std::string> words(const std::string& q)
{
    std::vector<std::string> w; std::string cur;
    for (char ch : q) { if (ch == ' ') { if (!cur.empty()) { w.push_back(lower(cur)); cur.clear(); } } else cur += ch; }
    if (!cur.empty()) w.push_back(lower(cur));
    return w;
}
/* The indexes (into c.items, already name-sorted) of the items of category cat (-1 = all) that contain every word of q. */
inline std::vector<int> filter(const Catalog& c, int cat, const std::string& q)
{
    std::vector<int> out; const std::vector<std::string> w = words(q);
    for (size_t i = 0; i < c.items.size(); i++) {
        const Item& it = c.items[i];
        if (cat >= 0 && it.cat != cat) continue;
        bool ok = true;
        for (const std::string& s : w) if (it.lname.find(s) == std::string::npos) { ok = false; break; }
        if (ok) out.push_back((int)i);
    }
    return out;
}
inline int initial_group(const Item& it)        /* 'a'..'z' = itself, anything else = '#' (digits, quotes, non-ASCII) */
{
    const char ch = it.lname.empty() ? '#' : it.lname[0];
    return ch >= 'a' && ch <= 'z' ? ch : '#';
}
/* The list position the cursor jumps to: dir +1 = the first item of the NEXT initial letter, -1 = the first item of
 * the current letter, or of the previous one when already on it. Stays put at the ends. */
inline int jump_letter(const Catalog& c, const std::vector<int>& list, int cur, int dir)
{
    const int n = (int)list.size();
    if (n == 0) return 0;
    cur = cur < 0 ? 0 : cur >= n ? n - 1 : cur;
    const int g = initial_group(c.items[(size_t)list[(size_t)cur]]);
    if (dir > 0) {
        for (int i = cur + 1; i < n; i++) if (initial_group(c.items[(size_t)list[(size_t)i]]) != g) return i;
        return cur;
    }
    int i = cur;
    while (i > 0 && initial_group(c.items[(size_t)list[(size_t)(i - 1)]]) == g) i--;     /* the start of this group */
    if (i != cur) return i;
    if (i == 0) return 0;
    const int pg = initial_group(c.items[(size_t)list[(size_t)(i - 1)]]);
    while (i > 0 && initial_group(c.items[(size_t)list[(size_t)(i - 1)]]) == pg) i--;
    return i;
}
/* The picker's characters: Left / Right cycle, Cross appends. */
inline const char* pick_chars() { return "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 '-"; }
inline int pick_count() { return 26 + 10 + 3; }
inline int pick_step(int idx, int dir) { const int n = pick_count(); return ((idx + dir) % n + n) % n; }
enum { kMaxQuery = 24 };
/* Append a character: no leading space, no double space, at most kMaxQuery bytes. */
inline bool query_append(std::string& q, char ch)
{
    if ((int)q.size() >= kMaxQuery) return false;
    if (ch == ' ' && (q.empty() || q.back() == ' ')) return false;
    q += ch; return true;
}
inline bool query_backspace(std::string& q) { if (q.empty()) return false; q.pop_back(); return true; }

/* ---- 4. quantity -------------------------------------------------------------------------------------------- */
inline int qty_max(const Item& it) { return it.max < 1 ? 1 : it.max > kQtyCap ? kQtyCap : it.max; }
inline int clamp_qty(int q, int max) { const int m = max < 1 ? 1 : max > kQtyCap ? kQtyCap : max; return q < 1 ? 1 : q > m ? m : q; }
/* Left / Right: dir = -1 / +1, big = hold (x10). Stops at the ends (no wrap). */
inline int qty_step(int q, int dir, bool big, int max) { return clamp_qty(q + dir * (big ? 10 : 1), max); }
/* "Hold for x10": the input layer repeats an edge every ~70 ms after 380 ms; a run of presses in the same direction,
 * each within gap_us of the last, counts as held once it has kHoldAfter presses. */
struct HoldTracker {
    int dir = 0, run = 0; uint64_t last = 0;
    enum { kHoldAfter = 4 };
    uint64_t gap_us = 300000;
    /* feed one press; returns true when it counts as "held" (use the x10 step) */
    bool press(int d, uint64_t now)
    {
        if (d == dir && run > 0 && now >= last && now - last <= gap_us) run++; else { dir = d; run = 1; }
        last = now; return run > kHoldAfter;
    }
};

/* ---- 5. the give state machine ------------------------------------------------------------------------------ */
struct Give { int cat = C_GOODS; uint32_t id = 0; int qty = 1; std::string name; int max = kQtyCap; };
struct Cmd {
    enum Type { NONE, FAIL, GIVE } type = NONE;
    Give give; std::string msg;
};
struct Machine {
    enum Phase { IDLE, GATE } phase = IDLE;
    Give cur; uint64_t t0 = 0;
    uint64_t gate_wait_us = 3000000;
    bool busy() const { return phase != IDLE; }
};
/* false (nothing queued) while an earlier give is still waiting */
inline bool enqueue(Machine& m, const Give& g, uint64_t now)
{
    if (m.phase != Machine::IDLE) return false;
    m.cur = g; m.phase = Machine::GATE; m.t0 = now; return true;
}
inline Cmd step(Machine& m, modworld::Gate g, uint64_t now)
{
    Cmd c;
    if (m.phase != Machine::GATE) return c;
    if (g == modworld::G_OK) { c.type = Cmd::GIVE; c.give = m.cur; m.phase = Machine::IDLE; return c; }
    const bool waitable = g == modworld::G_LOADING || g == modworld::G_SETTLING;
    if (!waitable || now < m.t0 || now - m.t0 >= m.gate_wait_us) {
        c.type = Cmd::FAIL; c.msg = modworld::gate_text(g); m.phase = Machine::IDLE;
    }
    return c;
}
/* The banner after a call: ret = the game's answer (1 = added), before / after = the inventory count (-1 = unknown). Spells
 * (category spell) are learned through the game's SetMagicGameDataStateForEvent, not added to the inventory. */
/* A spell: known before / after the call (1 yes, 0 no, -1 could not read); ret = the game's answer. */
inline std::string spell_text(const std::string& name, int ret, int before, int after, bool* bad)
{
    *bad = false;
    if (before == 1) { *bad = true; return "Already known: " + name; }
    if (after == 1 || (after < 0 && ret)) return "Learned " + name;
    *bad = true; return "Not learned: " + name;
}
inline std::string result_text(const std::string& name, int qty, int ret, int before, int after, bool* bad)
{
    *bad = false;
    const bool known = before >= 0 && after >= 0;
    const int got = known ? after - before : (ret ? qty : 0);
    if (!ret && got <= 0) { *bad = true; return "Not added: " + name + " (inventory full or too heavy)"; }
    if (known && got <= 0) { *bad = true; return "Not added: " + name + " (at its limit)"; }
    if (known && got < qty) return "Added " + std::to_string(got) + "x " + name + " (limit reached)";
    return "Added " + std::to_string(got) + "x " + name;
}

/* ---- 6. the guest side + the page's rows (project/ds_modmenu_items.cpp; the unit test does not link it) ------ */
}   // namespace moditems
struct ppu_context;
namespace moditems {
/* The menu's lists the page uses (the numbers are ds_modmenu.cpp's list ids, passed in each call). */
enum IList { IL_PAGE, IL_ITEMS, IL_SEARCH };
enum Nav { NAV_NONE, NAV_OPEN_LIST, NAV_OPEN_SEARCH, NAV_TO_PAGE, NAV_TO_LIST_OR_PAGE };
struct Hooks {
    /* the save backup before the first persistent edit of the session: true = done (or already done); false = refuse, *why says what to tell */
    bool (*ensure_backup)(ppu_context* ctx, std::string* why);
    void (*altered)();                       /* the header's ALTERED SAVE marker */
};
void items_init(ppu_context* ctx, int log, const Hooks& h);          /* once: finds and loads items.tsv */
void items_tick(ppu_context* ctx, uint64_t now_us);                  /* every game step, game thread: runs a queued give when the gate allows */
void items_build_rows(std::vector<modui::Row>* rows, std::vector<int>* ids, int list, int cursor);
Nav items_activate(int id, int dir);                                 /* Cross 0, Left -1, Right +1, Square 2, Triangle 3 */
int items_jump(int dir, int cursor);                                 /* L1 / R1 on the item list: the new cursor row */
bool items_take_message(std::string* msg, bool* bad);
bool items_changed();
std::string items_hint(int list);                                    /* the controls line of a list */
const char* items_title(int list);
bool items_back_to_list();                                           /* Circle on the search page: back to the item list (true) or the page (false) */

}   // namespace moditems
#endif
