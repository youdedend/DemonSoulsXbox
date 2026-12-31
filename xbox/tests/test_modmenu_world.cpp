/* Host test for the Teleport page's world table (project/ds_modmenu_world.h): the Northern Limit 1 and 2 entries.
 * Ported in spirit from upstream 34718f0; the upstream test file (mac/tests) is not in this tree.
 *
 *   clang++ -std=c++17 -I. xbox/tests/test_modmenu_world.cpp -o .modmenu_world_test && ./.modmenu_world_test
 */
#include <cassert>
#include <cstdio>
#include <set>
#include <string>
#include <utility>
#include "project/ds_modmenu_world.h"

using namespace modworld;

static int checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static int test_tables()
{
    int n = 0;
    const WorldDef* w = worlds(&n);
    CHECK(n == 8);                                   /* Nexus, five worlds, Northern Limit 1 and 2 */
    std::set<std::pair<int, int>> seen;
    for (int i = 0; i < n; i++) {
        CHECK(w[i].area >= 1 && w[i].area <= 8 && w[i].block >= 0 && w[i].block <= 3 && w[i].name && *w[i].name);
        const StageDef* st = find_stage(w[i].area, w[i].block);
        CHECK(st && st->point == w[i].point);
        CHECK(w[i].area == 1 ? w[i].point == -1 : w[i].point == 999);   /* archstone 999 in every world */
        CHECK(seen.insert({ w[i].area, w[i].block }).second);          /* no duplicates */
    }
    /* Northern Limit: area 7, blocks 0 and 1, both with the first archstone */
    CHECK(w[6].area == 7 && w[6].block == 0 && std::string(w[6].name) == "Northern Limit 1");
    CHECK(w[7].area == 7 && w[7].block == 1 && std::string(w[7].name) == "Northern Limit 2");
    CHECK(archstone_of(7) == &w[6] && archstone_of(7)->block == 0);     /* NL2 shares its area with NL1 */
    CHECK(archstone_of(8) == nullptr);
    /* stages: 7,0 and 7,1 exist, 7,2 does not, 7,5 does not (the warp refuses it: "Cannot warp there") */
    CHECK(find_stage(7, 0) && find_stage(7, 0)->point == 999);
    CHECK(find_stage(7, 1) && find_stage(7, 1)->point == 999);
    CHECK(!find_stage(7, 2) && !find_stage(7, 5));
    CHECK(!find_stage(3, 0) && !find_stage(2, 4));                      /* unchanged */
    /* names and tags */
    CHECK(area_name(7) == std::string("Northern Limit"));
    CHECK(stage_tag(7, 0) == "NL1" && stage_tag(7, 1) == "NL2");
    CHECK(stage_text(7, 1) == "Northern Limit NL2");
    CHECK(stage_tag(2, 0) == "1-1" && stage_tag(5, 2) == "5-3" && stage_tag(1, 0) == "Hub");   /* unchanged */
    return 0;
}

static int test_rows()
{
    PageState st;
    st.player = true;
    RowOut r;
    build_rows(r, L_WORLDS, st);
    CHECK(r.rows.size() == 9);                         /* 8 worlds + Back */
    CHECK(r.rows[0].label == "Nexus" && r.rows[1].label == "Boletarian Palace");
    CHECK(r.rows[6].label == "Northern Limit 1" && r.rows[6].value == "Unfinished");
    CHECK(r.rows[7].label == "Northern Limit 2" && r.rows[7].value == "Unfinished");
    CHECK(r.rows[8].kind == modui::Row::BACK && r.ids[8] == W_BACK);
    CHECK(r.ids[6] == W_WORLD0 + 6 && r.ids[7] == W_WORLD0 + 7);
    CHECK(r.rows[6].enabled && r.rows[7].enabled);
    /* the Teleport page's "Back to archstone" while standing in NL2 points at NL1's archstone (the area's first) */
    st.cur_area = 7; st.cur_block = 1;
    RowOut t;
    build_rows(t, L_TELEPORT, st);
    bool found = false;
    for (size_t i = 0; i < t.rows.size(); i++)
        if (t.ids[i] == W_ARCH) { found = true; CHECK(t.rows[i].value == "Unfinished"); }
    CHECK(found);
    /* without a player the world rows are disabled */
    PageState off;
    RowOut u;
    build_rows(u, L_WORLDS, off);
    CHECK(u.rows.size() == 9 && !u.rows[6].enabled && !u.rows[7].enabled);
    return 0;
}

int main()
{
    if (test_tables() != 0) return 1;
    if (test_rows() != 0) return 1;
    std::printf("modmenu world: %d checks, 0 failures\n", checks);
    return 0;
}
