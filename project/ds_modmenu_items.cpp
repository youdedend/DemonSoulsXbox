/* Demon's Souls mod menu: the Items page's guest side (docs/NOTES.md fix 255). The decisions (catalog parser, search,
 * quantity, the give state machine) are the pure code in ds_modmenu_items.h, unit-tested.
 *
 * Mechanism (US disc; addresses read from the lifted code):
 *   give: the game's own lua binding AddInventoryItem = func_00447748 (r3 ignored, r4 = item id, r5 = type constant,
 *     r6 = quantity; it calls func_008FB4F0(PlayerGameData + 0x128, type, id, qty, 1, 1) and returns 1 when it added
 *     something), through modworld's guest_call from dsmod_step on the game thread, only when the world module's
 *     safe-to-act gate is open (player exists, alive, no game menu, no load, settled).
 *   popup: func_0043FC58 (GetItem(id, type), the 'obtained' popup the event scripts call next to AddInventoryItem).
 *     DES_MODMENU_ITEM_POPUP=1 / 0 (default: see item_popup_default() below, decided by a real run).
 *   read-back: the inventory object (PlayerGameData + 0x128): +0xD8 = number of entries, +0xDC = the entry array,
 *     entries are 0x20 bytes: +0 type, +4 id, +8 count, +0x14 byte != 0 when the slot is used (read from the weight loop
 *     in func_008FB4F0). The give compares the count of that (type, id) before and after.
 *   persistence: the add is in the live game state and reaches the save at the game's next autosave, so the FIRST give of
 *     a session makes the same save-folder backup the souls rows make (hook ensure_backup); if it fails nothing is added.
 * The catalog is <gamedata>/modmenu/items.tsv, built locally by tools/make_item_catalog.py; nothing of it is in the repo.
 * Test: DES_MODMENU_TEST_ITEM="<sec>:<category>,<id>,<qty>;..." (a give through the same path as the Cross button), and
 * DES_MODMENU_ITEM_DEBUG=1 dumps the inventory object around a give. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <string>
#include <vector>
#include <fstream>
#include <filesystem>
#include "ppu_recomp.h"
#include "ds_modmenu_items.h"
#include "ds_modmenu_backup.h"

extern "C" unsigned long long ps3_qpc_us(void);

namespace moditems {
namespace {

enum { IT_STATUS = 1, IT_ALL = 2, IT_CAT0 = 10, IT_SEARCH = 30, IT_RELOAD = 31, IT_CLEARQ = 32,
       SP_QUERY = 40, SP_MATCH = 41, SP_LETTER = 42, SP_APPEND = 43, SP_DEL = 44, SP_CLEAR = 45, SP_DONE = 46, ITEM0 = 1000 };

int g_log = 0, g_debug = 0, g_on = 0;
Hooks g_hooks = { nullptr, nullptr };
Catalog g_catalog;
std::string g_path, g_status = "not loaded";
bool g_have_file = false;
int g_cat_sel = -1;                         /* the category the item list shows (-1 = all) */
std::string g_query;
std::vector<int> g_list;                    /* indexes into g_catalog.items: the current item list */
bool g_list_dirty = true;
int g_qty = 1, g_pick = 0;
bool g_from_list = false;                   /* the search page was opened from the item list */
HoldTracker g_hold;
Machine g_m;
std::vector<std::pair<std::string, bool>> g_msgs;
bool g_changed = false;
bool g_popup = false;
struct TestGive { double sec; int cat; uint32_t id; int qty; bool done; };
std::vector<TestGive> g_test;
uint64_t g_t_first = 0;

void say(const std::string& t, bool bad)
{
    g_msgs.push_back({ t, bad }); g_changed = true;
    if (g_log) fprintf(stderr, "[modmenu] items: %s%s\n", bad ? "FAILED: " : "", t.c_str());
}

/* ---- the catalog file ---- */
std::string items_file() { return (std::filesystem::path(modbackup::gamedata_root()) / "modmenu" / "items.tsv").string(); }
void load_catalog()
{
    g_path = items_file(); g_catalog = Catalog(); g_have_file = false; g_list_dirty = true;
    std::ifstream in(g_path, std::ios::binary);
    if (!in) { g_status = "missing"; fprintf(stderr, "[modmenu] items: no list at %s (build it with tools/make_item_catalog.py)\n", g_path.c_str()); return; }
    g_have_file = true;
    std::string text((size_t)kMaxFileBytes + 1, '\0');               /* never trusted: at most 2 MB + 1 are read */
    in.read(&text[0], (std::streamsize)text.size());
    text.resize((size_t)in.gcount());
    g_catalog = parse(text);
    if (!g_catalog.ok) { g_status = "unreadable"; fprintf(stderr, "[modmenu] items: %s: %s\n", g_path.c_str(), g_catalog.err.c_str()); return; }
    g_status = "ok";
    fprintf(stderr, "[modmenu] items: %s: %zu item(s)%s%s, %d row(s) ignored\n", g_path.c_str(), g_catalog.items.size(),
            g_catalog.region.empty() ? "" : ", region ", g_catalog.region.c_str(), g_catalog.ignored);
}
void refresh_list()
{
    if (!g_list_dirty) return;
    g_list = g_catalog.ok ? filter(g_catalog, g_cat_sel, g_query) : std::vector<int>();
    g_list_dirty = false;
}

/* ---- the inventory read-back ---- */
uint32_t inv_object(ppu_context* ctx)
{
    const uint32_t t8 = vm_read32((uint32_t)ctx->gpr[2] - 0x788C);
    const uint32_t q1 = t8 ? vm_read32(t8 - 0x8000) : 0, q2 = q1 ? vm_read32(q1) : 0;
    const uint32_t pd = q2 ? vm_read32(q2 + 0x8) : 0;
    return pd ? pd + 0x128 : 0;
}
/* the count of (type, id) in the inventory; 0 = none; -1 = cannot read */
int inv_count(ppu_context* ctx, uint32_t type, uint32_t id)
{
    const uint32_t inv = inv_object(ctx);
    if (!inv) return -1;
    const int32_t n = (int32_t)vm_read32(inv + 0xD8);
    const uint32_t base = vm_read32(inv + 0xDC);
    if (n < 0 || n > 8192 || !base) return -1;
    int64_t sum = 0;
    for (int32_t i = 0; i < n; i++) {
        const uint32_t e = base + 0x20u * (uint32_t)i;
        if (vm_read8(e + 0x14) && vm_read32(e) == type && vm_read32(e + 4) == id) sum += (int32_t)vm_read32(e + 8);
    }
    return sum > 100000 ? 100000 : (int)sum;
}
void debug_dump(ppu_context* ctx, const char* when)
{
    const uint32_t inv = inv_object(ctx);
    if (!inv) { fprintf(stderr, "[modmenu] items: inv dump %s: no inventory object\n", when); return; }
    const int32_t n = (int32_t)vm_read32(inv + 0xD8);
    const uint32_t base = vm_read32(inv + 0xDC);
    fprintf(stderr, "[modmenu] items: inv dump %s: obj %08X entries %d array %08X cap/other +CC=%08X +D0=%08X +D4=%08X +E0=%08X\n", when, inv, n, base,
            vm_read32(inv + 0xCC), vm_read32(inv + 0xD0), vm_read32(inv + 0xD4), vm_read32(inv + 0xE0));
    if (n > 0 && n < 8192 && base)
        for (int32_t i = 0; i < n && i < 400; i++) {
            const uint32_t e = base + 0x20u * (uint32_t)i;
            if (vm_read8(e + 0x14)) fprintf(stderr, "[modmenu] items: inv[%d] type %08X id %u count %d (+C %08X +10 %08X +14 %02X)\n", i, vm_read32(e), vm_read32(e + 4), (int32_t)vm_read32(e + 8), vm_read32(e + 0xC), vm_read32(e + 0x10), vm_read8(e + 0x14));
        }
}

/* The magic list: PlayerGameData + 0x470 -> list object, +8 = count, entries 0x10 bytes from +0xC: {1 = used, Magic.param id,
 * value, 0} (read from a dump before / after a learn: count 11 -> 12). 1 = known, 0 = not, -1 = cannot read. */
int spell_known(ppu_context* ctx, uint32_t id)
{
    const uint32_t inv = inv_object(ctx);
    if (!inv) return -1;
    const uint32_t m = vm_read32(inv - 0x128 + 0x470);
    if (!m) return -1;
    const int32_t n = (int32_t)vm_read32(m + 8);
    if (n < 0 || n > 512) return -1;
    for (int32_t i = 0; i < n; i++) { const uint32_t e = m + 0xC + 0x10u * (uint32_t)i; if (vm_read32(e) == 1 && vm_read32(e + 4) == id) return 1; }
    return 0;
}
std::string result_text_spell(const std::string& n, int ret, int b, int a, bool* bad) { return spell_text(n, ret, b, a, bad); }
void debug_spells(ppu_context* ctx, const char* when)     /* the magic list object, PlayerGameData + 0x470: raw words, to find where a learned spell shows */
{
    const uint32_t inv = inv_object(ctx);
    if (!inv) return;
    const uint32_t pd = inv - 0x128, mg = pd + 0x470;
    fprintf(stderr, "[modmenu] items: magic dump %s @%08X:", when, mg);
    for (int i = 0; i < 24; i++) fprintf(stderr, " %08X", vm_read32(mg + 4u * (uint32_t)i));
    fprintf(stderr, "\n");
    for (int w = 0; w < 0; w++) {                  /* (off) what the pointer-looking words point at */
        const uint32_t p = vm_read32(mg + 4u * (uint32_t)w);
        if (p < 0x10000000u || p > 0x30000000u) continue;
        fprintf(stderr, "[modmenu] items: magic %s word %d -> %08X:", when, w, p);
        for (int i = 0; i < 40; i++) fprintf(stderr, " %08X", vm_read32(p + 4u * (uint32_t)i));
        fprintf(stderr, "\n");
    }
}

bool item_popup_default() { return false; }

/* ---- doing it ---- */
void exec_give(ppu_context* ctx, const Give& g)
{
    std::string why;
    if (!modworld::give_item_available()) { say("Item function missing", true); return; }
    const uint32_t type = cat_type(g.cat);
    /* the early-outs come BEFORE the backup (nothing to change: no backup), the gate is checked again after it (a copy takes a while) */
    auto backup = [&](const char* fail) -> bool {
        if (!g_hooks.ensure_backup || !g_hooks.ensure_backup(ctx, &why)) { say(why.empty() ? fail : why, true); return false; }
        const modworld::Gate gt = modworld::world_gate();
        if (gt != modworld::G_OK) { say(modworld::gate_text(gt), true); return false; }
        return true;
    };
    if (g.cat == C_SPELL) {                         /* learned, not added: the game's own event call */
        int r = 0; bool bad0 = false;
        const int k0 = spell_known(ctx, g.id);
        if (k0 == 1) { say(spell_text(g.name, 0, 1, 1, &bad0), true); return; }       /* nothing to change: no backup either */
        if (!backup("Backup failed: spell not learned")) return;
        if (g_debug) debug_spells(ctx, "before");
        if (!modworld::guest_learn_spell(ctx, g.id, &r)) { say("Spell function missing", true); return; }
        if (g_debug) debug_spells(ctx, "after");
        const int k1 = spell_known(ctx, g.id);
        fprintf(stderr, "[modmenu] items: learn spell %u: game says %d, known %d -> %d\n", g.id, r, k0, k1);
        const std::string t0 = result_text_spell(g.name, r, k0, k1, &bad0);
        if (!bad0 && g_hooks.altered) g_hooks.altered();
        say(t0, bad0); return;
    }
    const int before = inv_count(ctx, type, g.id);
    if (g_debug) debug_dump(ctx, "before");
    /* The game keeps at most 99 of a stackable item and refuses the WHOLE add that would pass it (seen in a run: 18 + 99 -> the
     * call returns 0 and nothing changes), so the amount is cut to the room that is left. */
    int qty = g.qty;
    const int limit = clamp_qty(g.max, g.max);     /* the item's own stack limit (1 for everything that does not stack) */
    if (before >= 0 && (g.qty > 1 || before >= limit)) {
        const int room = limit - before;
        if (room <= 0) { say("Not added: " + g.name + " (you already carry " + std::to_string(before) + ")", true); return; }
        if (qty > room) qty = room;
    }
    if (!backup("Backup failed: item not added")) return;
    int ret = 0;
    if (!modworld::guest_add_item(ctx, type, g.id, qty, &ret)) { say("Item function missing", true); return; }
    const int after = inv_count(ctx, type, g.id);
    if (g_debug) debug_dump(ctx, "after");
    if (ret && g_popup) modworld::guest_item_popup(ctx, type, g.id);
    fprintf(stderr, "[modmenu] items: give type %08X id %u qty %d (asked %d): game says %d, inventory count %d -> %d%s\n", type, g.id, qty, g.qty, ret, before, after, g_popup ? " (popup)" : "");
    bool bad = false;
    const std::string t = result_text(g.name, g.qty, ret, before, after, &bad);
    if (!bad && g_hooks.altered) g_hooks.altered();
    say(t, bad);
}
void queue_give(const Item& it, int qty, uint64_t now)
{
    Give g; g.cat = it.cat; g.id = it.id; g.qty = clamp_qty(qty, qty_max(it)); g.max = qty_max(it); g.name = it.name;
    if (!enqueue(g_m, g, now)) { say("Busy: wait for the last item", true); return; }
    if (g_log) fprintf(stderr, "[modmenu] items: queued %s (%s id %u) x%d\n", g.name.c_str(), cat_singular(g.cat), g.id, g.qty);
    g_changed = true;
}

}   // namespace

/* ---- the menu's side ---- */
void items_init(ppu_context* ctx, int log, const Hooks& h)
{
    (void)ctx;
    g_log = log; g_on = 1; g_hooks = h; g_t_first = ps3_qpc_us();
    g_debug = getenv("DES_MODMENU_ITEM_DEBUG") && *getenv("DES_MODMENU_ITEM_DEBUG") == '1';
    g_popup = item_popup_default();
    if (const char* e = getenv("DES_MODMENU_ITEM_POPUP")) { if (*e == '1') g_popup = true; else if (*e == '0') g_popup = false; }
    load_catalog();
    if (const char* e = getenv("DES_MODMENU_TEST_ITEM")) {
        while (e && *e) { char* end; const double s = strtod(e, &end); if (*end != ':') break; e = end + 1;
            const char* sc = strchr(e, ';'); std::string cmd = sc ? std::string(e, sc - e) : std::string(e);
            const size_t c1 = cmd.find(','), c2 = c1 == std::string::npos ? c1 : cmd.find(',', c1 + 1);
            if (c2 != std::string::npos) { const int cat = cat_from_text(cmd.substr(0, c1)); if (cat >= 0) g_test.push_back({ s, cat, (uint32_t)strtoul(cmd.c_str() + c1 + 1, nullptr, 10), atoi(cmd.c_str() + c2 + 1), false }); }
            e = sc ? sc + 1 : nullptr; } }
    fprintf(stderr, "[modmenu] items: popup %s, %zu test give(s)\n", g_popup ? "on" : "off", g_test.size());
}
bool items_take_message(std::string* msg, bool* bad)
{
    if (g_msgs.empty()) return false;
    *msg = g_msgs.front().first; *bad = g_msgs.front().second; g_msgs.erase(g_msgs.begin()); return true;
}
bool items_changed() { const bool c = g_changed; g_changed = false; return c; }
bool items_back_to_list() { return g_from_list; }
const char* items_title(int list) { return list == IL_SEARCH ? "SEARCH ITEMS" : list == IL_ITEMS ? (g_cat_sel >= 0 ? cat_name(g_cat_sel) : "ALL ITEMS") : "MOD MENU / ITEMS"; }
std::string items_hint(int list)
{
    if (list == IL_ITEMS) return "X Add   </> Amount   L1/R1 Letter   SQ Search   TRI Clear   O Back";
    if (list == IL_SEARCH) return "</> Letter   X Add letter   O Back";
    return "";
}

void items_tick(ppu_context* ctx, uint64_t now)
{
    if (!g_on) return;
    for (TestGive& t : g_test) if (!t.done && now - g_t_first >= (uint64_t)(t.sec * 1e6)) {
        t.done = true;
        Item it; it.cat = (uint8_t)t.cat; it.id = t.id; it.max = kQtyCap; it.name = "test item " + std::to_string(t.id);
        for (const Item& c : g_catalog.items) if (c.cat == t.cat && c.id == t.id) { it = c; break; }
        fprintf(stderr, "[modmenu] test give: %s %u x%d\n", cat_singular(t.cat), t.id, t.qty);
        queue_give(it, t.qty, now);
    }
    if (!g_m.busy()) return;
    const Cmd c = step(g_m, modworld::world_gate(), now);
    if (c.type == Cmd::FAIL) say(c.msg, true);
    else if (c.type == Cmd::GIVE) exec_give(ctx, c.give);
    if (c.type != Cmd::NONE) g_changed = true;
}

void items_build_rows(std::vector<modui::Row>* rows, std::vector<int>* ids, int list, int cursor)
{
    auto add = [&](int id, modui::Row::Kind k, const std::string& label, const std::string& value, const std::string& help, bool enabled = true) {
        modui::Row x; x.kind = k; x.label = label; x.value = value; x.help = help; x.enabled = enabled;
        rows->push_back(x); ids->push_back(id);
    };
    if (list == IL_PAGE) {
        char b[48];
        const bool ok = g_catalog.ok && !g_catalog.items.empty();
        if (ok) { snprintf(b, sizeof b, "%zu items", g_catalog.items.size());
                  add(IT_STATUS, modui::Row::READOUT, "Items list", b, g_catalog.region.empty() ? "Read from your own game files." : "Read from your own game files (region " + g_catalog.region + ")."); }
        else if (g_have_file) add(IT_STATUS, modui::Row::READOUT, "Items list", "unreadable", "items.tsv is not valid: run tools/make_item_catalog.py again.");
        else add(IT_STATUS, modui::Row::READOUT, "Items list", "missing", "Run tools/make_item_catalog.py (or the updater), then Reload.");
        if (ok) {
            add(IT_ALL, modui::Row::SUBPAGE, "All items", std::to_string(g_catalog.count(-1)), "Every item, A to Z. Cross opens the list.");
            for (int c = 0; c < C_N; c++) {
                const int n = g_catalog.count(c);
                add(IT_CAT0 + c, modui::Row::SUBPAGE, cat_name(c), std::to_string(n), n ? "Cross opens the list." : "None in your list.", n > 0);
            }
            add(IT_SEARCH, modui::Row::SUBPAGE, "Search", g_query.empty() ? "" : g_query, "Type part of a name with the pad; the lists then show only matches.");
            add(IT_CLEARQ, modui::Row::ACTION, "Clear search", "", g_query.empty() ? "No search is set." : "Show every item again.", !g_query.empty());
        }
        add(IT_RELOAD, modui::Row::ACTION, "Reload items list", "", "Read gamedata/modmenu/items.tsv again (after running the update).");
    } else if (list == IL_ITEMS) {
        refresh_list();
        const int n = (int)g_list.size();
        if (n == 0) {
            add(0, modui::Row::READOUT, "No items match", "", g_query.empty() ? "This list is empty." : "Nothing matches '" + g_query + "'. Triangle clears the search.");
            return;
        }
        const int cur = cursor < 0 ? 0 : cursor >= n ? n - 1 : cursor;
        for (int i = 0; i < n; i++) {
            const Item& it = g_catalog.items[(size_t)g_list[(size_t)i]];
            std::string val, help;
            if (i == cur) {
                char b[32]; snprintf(b, sizeof b, "< x%d >", clamp_qty(g_qty, qty_max(it))); val = b;
                char h[96]; snprintf(h, sizeof h, "%s, id %u, up to %d.  X adds it to your inventory.", cat_singular(it.cat), it.id, qty_max(it)); help = h;
            } else if (g_cat_sel < 0) val = cat_singular(it.cat);
            add(ITEM0 + i, modui::Row::ACTION, it.name, val, help);
        }
    } else {
        std::string q = g_query + "_";
        add(SP_QUERY, modui::Row::READOUT, "Search", q, "What the lists are filtered by.");
        refresh_list();
        add(SP_MATCH, modui::Row::READOUT, "Matches", std::to_string(g_list.size()), "How many items match in the list you came from.");
        const char c = pick_chars()[g_pick];
        add(SP_LETTER, modui::Row::STEPPER, "Letter", std::string("< ") + (c == ' ' ? "space" : std::string(1, c)) + " >", "Left / Right choose a letter (hold to run). Cross adds it.");
        add(SP_APPEND, modui::Row::ACTION, "Add letter", "", "Adds the chosen letter to the search.");
        add(SP_DEL, modui::Row::ACTION, "Delete last", "", "Removes the last letter.", !g_query.empty());
        add(SP_CLEAR, modui::Row::ACTION, "Clear", "", "Empties the search.", !g_query.empty());
        add(SP_DONE, modui::Row::BACK, "Done", "", "Show the matching items.");
    }
}

Nav items_activate(int id, int dir)
{
    const uint64_t now = ps3_qpc_us();
    if (g_log) fprintf(stderr, "[modmenu] items: activate row %d dir %d (cat %d, query '%s')\n", id, dir, g_cat_sel, g_query.c_str());
    if (id >= ITEM0) {                                                  /* an item row */
        refresh_list();
        const int i = id - ITEM0;
        if (i < 0 || i >= (int)g_list.size()) return NAV_NONE;
        const Item& it = g_catalog.items[(size_t)g_list[(size_t)i]];
        if (dir == 0) queue_give(it, it.cat == C_SPELL ? 1 : g_qty, now);
        else if (dir == -1 || dir == 1) { const bool big = g_hold.press(dir, now); g_qty = qty_step(clamp_qty(g_qty, qty_max(it)), dir, big, qty_max(it)); g_changed = true; }
        return NAV_NONE;
    }
    if (dir == 2 || dir == 3) {                                         /* Square / Triangle on the item list: search / clear */
        if (id == 0 || id >= ITEM0) {
            if (dir == 2) { g_from_list = true; return NAV_OPEN_SEARCH; }
            if (!g_query.empty()) { g_query.clear(); g_list_dirty = true; g_changed = true; say("Search cleared", false); }
        }
        return NAV_NONE;
    }
    switch (id) {
    case IT_ALL: if (dir) break; g_cat_sel = -1; g_list_dirty = true; return NAV_OPEN_LIST;
    case IT_SEARCH: if (dir) break; g_from_list = false; g_cat_sel = -1; g_list_dirty = true; return NAV_OPEN_SEARCH;     /* from the page: search every item, not the last category */
    case IT_CLEARQ: if (dir) break; g_query.clear(); g_list_dirty = true; g_changed = true; break;
    case IT_RELOAD: if (dir) break; load_catalog(); say(g_status == "ok" ? "Items list loaded: " + std::to_string(g_catalog.items.size()) + " items" : g_status == "missing" ? std::string("Items list missing: run update") : "Items list " + g_status + ": run update", g_status != "ok"); break;
    case SP_LETTER: if (dir) { g_pick = pick_step(g_pick, dir); g_changed = true; } else { if (query_append(g_query, pick_chars()[g_pick])) { g_list_dirty = true; g_changed = true; } } break;
    case SP_APPEND: if (!dir && query_append(g_query, pick_chars()[g_pick])) { g_list_dirty = true; g_changed = true; } break;
    case SP_DEL: if (!dir && query_backspace(g_query)) { g_list_dirty = true; g_changed = true; } break;
    case SP_CLEAR: if (!dir && !g_query.empty()) { g_query.clear(); g_list_dirty = true; g_changed = true; } break;
    case SP_DONE: if (dir) break; if (!g_from_list) { /* from the page: the list of the chosen category */ } return NAV_OPEN_LIST;
    default:
        if (id >= (int)IT_CAT0 && id < (int)IT_CAT0 + (int)C_N && !dir) { g_cat_sel = id - IT_CAT0; g_list_dirty = true; return NAV_OPEN_LIST; }
        break;
    }
    return NAV_NONE;
}

int items_jump(int dir, int cursor)
{
    refresh_list();
    return jump_letter(g_catalog, g_list, cursor, dir);
}

}   // namespace moditems
