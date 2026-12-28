/* Host test: vertex-fetch fast path (rsx_vf_cache.h), Round 52 Task 2.
 *
 * The state is changed through rsx_process_method, the same write path the FIFO uses (attribute FORMAT and OFFSET
 * registers, FREQUENCY_DIVIDER_OPERATION, VERTEX_DATA4F). After every draw the cached path (one RsxVfCache, kept
 * across draws) is compared with a forced full rebuild (a zeroed RsxVfCache) on:
 *   - the active list (count, has_freq, every field except the page memo);
 *   - the attribute-state hash;
 *   - the vertex_data4f copy;
 *   - the page memos: kept on a fast-path draw under the same map generation, reset when the map generation changes.
 *
 * Also checked:
 *   - every write through the method path that changes a covered field takes a new stamp (vf_attrib_gen covers
 *     vertex_attribs[] and frequency_divider_op, vf_data4f_gen covers vertex_data4f[]);
 *   - rsx_state_init takes new stamps, so a re-initialised state can never hit a stale key;
 *   - a negative control: when a covered field is written directly, skipping the stamp, the cached path goes stale
 *     and the comparison reports it (so the comparison is not vacuous).
 *
 * Build (ASan + UBSan, -Werror; from the repository root):
 *   cc -std=gnu17 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1 \
 *      -I ps3recomp/include -I ps3recomp/libs/video ps3recomp/libs/video/tests/test_vf_fastpath.c \
 *      ps3recomp/libs/video/rsx_commands.c -o vf_fastpath_test -lm
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rsx_commands.h"
#include "rsx_vf_cache.h"

/* rsx_commands.c reaches the guest VM, the IO map and the boot log; none is used here. */
uint32_t ppu_hle_inject_base;
void vm_write32(uint32_t addr, uint32_t value) { (void)addr; (void)value; }
void ps3_ms(const char* key) { (void)key; }
uint32_t gcm_io_offset_to_ea(uint32_t io) { (void)io; return 0; }
unsigned long long ps3_ms_now(void) { return 0; }

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define M_FORMAT 0x1740u   /* 16 registers */
#define M_OFFSET 0x1680u   /* 16 registers */
#define M_FREQOP 0x1FC0u
#define M_DATA4F 0x1C00u   /* 16 attributes x 4 lanes, 16 bytes apart */

static uint64_t rng = 0x243F6A8885A308D3ull;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng % n); }
static uint32_t rnd32(void) { return (uint32_t)(rng ^ (rng >> 32)) ^ rnd(0xFFFFFFFFu); }

/* A FORMAT value: type, size (0 disables the array), stride, and a divisor (0, 1, or a small number). */
static uint32_t rnd_format(void)
{
    static const uint32_t freqs[] = { 0u, 1u, 1u, 2u, 3u, 7u, 0x1234u };
    const uint32_t type = rnd(8);
    const uint32_t size = rnd(6);            /* 0 and 5 exercise the disabled and the clamp paths */
    const uint32_t stride = rnd(4) ? (4u + rnd(60)) : 0u;
    const uint32_t freq = freqs[rnd(7)];
    return type | (size << 4) | (stride << 8) | (freq << 16);
}

static uint32_t rnd_offset(void)
{
    return (rnd(2) ? 0x80000000u : 0u) | (rnd(1u << 22) & ~3u);
}

/* Snapshot of everything the stamps cover, to see whether a method changed it. */
typedef struct { rsx_vertex_attrib at[RSX_MAX_VERTEX_ATTRIBS]; float d4[RSX_MAX_VERTEX_ATTRIBS][4]; u32 fdo; } CoveredSnap;
static void snap(const rsx_state* st, CoveredSnap* s)
{
    memcpy(s->at, st->vertex_attribs, sizeof s->at);
    memcpy(s->d4, st->vertex_data4f, sizeof s->d4);
    s->fdo = st->frequency_divider_op;
}

static int same_active(const VFActiveAttr* a, const VFActiveAttr* b)
{
    return a->off_base == b->off_base && a->stride == b->stride && a->freq == b->freq
        && a->idx == b->idx && a->type == b->type && a->size == b->size
        && a->dma_main == b->dma_main && a->freq_mode == b->freq_mode;
}

/* Compares the cached path with a forced rebuild. Returns the number of differences (0 = equal). */
static int compare_draw(const rsx_state* st, RsxVfCache* fast, uint32_t mask, int nofreq, uint32_t map_gen, int* was_fast)
{
    RsxVfCache ref;
    memset(&ref, 0, sizeof ref);
    rsx_vf_begin(&ref, st, mask, nofreq, 1, map_gen);

    const uint64_t fast_before = fast->n_fast;
    rsx_vf_begin(fast, st, mask, nofreq, 1, map_gen);
    *was_fast = fast->n_fast != fast_before;

    int diff = 0;
    if (fast->nactive != ref.nactive) diff++;
    if (fast->has_freq != ref.has_freq) diff++;
    for (uint32_t i = 0; i < ref.nactive && i < fast->nactive; i++)
        if (!same_active(&fast->active[i], &ref.active[i])) diff++;
    if (fast->state_hash != ref.state_hash) diff++;
    if (memcmp(fast->base, st->vertex_data4f, sizeof fast->base) != 0) diff++;
    if (memcmp(ref.base, st->vertex_data4f, sizeof ref.base) != 0) diff++;
    return diff;
}

/* A page memo as fetch would leave it: any key, so a kept memo is visible. */
static void simulate_fetch_memo(RsxVfCache* c)
{
    for (uint32_t i = 0; i < c->nactive; i++) c->active[i].page_key = 0x100u + rnd(1000u);
}

static int g_stat_diff_total;

/* Main randomised run. Every draw: a few random method writes, then a draw with random mask/nofreq/map gen. */
static void case_random_methods(void)
{
    static rsx_state st;
    static RsxVfCache fast;
    rsx_state_init(&st);
    memset(&fast, 0, sizeof fast);
    uint32_t map_gen = 1;
    uint32_t mask = 0xFFFFu;
    int nofreq = 0;
    uint64_t n_fast_draws = 0, n_full_draws = 0, n_page_kept = 0, n_page_reset = 0;

    for (int draw = 0; draw < 40000; draw++) {
        const int nwrites = rnd(4) == 0 ? 0 : (int)rnd(4);
        for (int w = 0; w < nwrites; w++) {
            CoveredSnap before, after;
            snap(&st, &before);
            const uint32_t gA = st.vf_attrib_gen, gD = st.vf_data4f_gen;
            uint32_t method, data;
            switch (rnd(4)) {
            case 0: method = M_FORMAT + 4u * rnd(16); data = rnd_format(); break;
            case 1: method = M_OFFSET + 4u * rnd(16); data = rnd_offset(); break;
            case 2: method = M_FREQOP; data = rnd(0x10000u); break;
            default: method = M_DATA4F + 16u * rnd(16) + 4u * rnd(4); data = rnd32(); break;
            }
            rsx_process_method(&st, method, data);
            snap(&st, &after);
            /* A covered field that changed must have taken a new stamp. */
            const int attr_changed = memcmp(before.at, after.at, sizeof before.at) != 0 || before.fdo != after.fdo;
            const int data_changed = memcmp(before.d4, after.d4, sizeof before.d4) != 0;
            if (attr_changed) CHECK(st.vf_attrib_gen != gA);
            if (data_changed) CHECK(st.vf_data4f_gen != gD);
        }
        if (rnd(60) == 0) {
            /* A state re-init: every stamp must move, so the cache cannot hit. */
            const uint32_t gA = st.vf_attrib_gen, gD = st.vf_data4f_gen;
            rsx_state_init(&st);
            CHECK(st.vf_attrib_gen != gA && st.vf_data4f_gen != gD);
        }
        if (rnd(5) == 0) mask = rnd(0x10000u);
        if (rnd(40) == 0) nofreq = (int)rnd(2);
        if (rnd(30) == 0) map_gen += 1u + rnd(3);
        if (rnd(8) == 0) mask = 0xFFFFu;   /* a common mask, so the fast path is hit often */

        /* The memo the fetch left on the previous draw, to check that it is kept or reset. */
        const int had_memo = fast.key_ok && fast.nactive > 0;
        const uint32_t prev_map = fast.map_gen;
        if (had_memo) simulate_fetch_memo(&fast);
        VFActiveAttr memo_before[RSX_MAX_VERTEX_ATTRIBS];
        memcpy(memo_before, fast.active, sizeof memo_before);

        int was_fast = 0;
        const int diff = compare_draw(&st, &fast, mask, nofreq, map_gen, &was_fast);
        g_stat_diff_total += diff;
        CHECK(diff == 0);
        if (was_fast) n_fast_draws++; else n_full_draws++;

        if (had_memo && was_fast) {
            if (map_gen == prev_map) {
                /* Same map generation: the memo written by the previous draw is still there. */
                int kept = 1;
                for (uint32_t i = 0; i < fast.nactive; i++)
                    if (fast.active[i].page_key != memo_before[i].page_key) kept = 0;
                CHECK(kept);
                n_page_kept++;
            } else {
                int reset = 1;
                for (uint32_t i = 0; i < fast.nactive; i++)
                    if (fast.active[i].page_key != RSX_VF_PAGE_INVALID) reset = 0;
                CHECK(reset);
                n_page_reset++;
            }
        }
    }
    CHECK(g_stat_diff_total == 0);
    CHECK(n_fast_draws > 1000);    /* the fast path is exercised, not only the full pass */
    CHECK(n_full_draws > 1000);
    CHECK(n_page_kept > 100);
    CHECK(n_page_reset > 10);
    printf("  random run: %llu fast, %llu full draws; memo kept %llu, reset %llu\n",
           (unsigned long long)n_fast_draws, (unsigned long long)n_full_draws,
           (unsigned long long)n_page_kept, (unsigned long long)n_page_reset);
}

/* Negative control: direct writes that skip the stamps must be caught by the comparison. */
static void case_negative_control(void)
{
    static rsx_state st;
    static RsxVfCache fast;
    rsx_state_init(&st);
    memset(&fast, 0, sizeof fast);
    int stale = 0;
    rsx_process_method(&st, M_FORMAT + 0, 0x00000001u | (4u << 4) | (16u << 8));
    rsx_process_method(&st, M_OFFSET + 0, 0x1000u);
    int was_fast = 0;
    compare_draw(&st, &fast, 0xFFFFu, 0, 1, &was_fast);
    for (int i = 0; i < 2000; i++) {
        /* A write that bypasses the method path (and so the stamp). */
        st.vertex_attribs[0].stride = (uint8_t)(16u + (i & 15));
        st.vertex_data4f[2][1] = (float)i;
        const int d = compare_draw(&st, &fast, 0xFFFFu, 0, 1, &was_fast);
        if (d != 0) stale++;
    }
    CHECK(stale > 0);
    printf("  negative control: %d of 2000 direct writes detected as stale\n", stale);
}

/* Stamps: every method that changes a covered field takes a new stamp, and the init stamps differ from the
 * previous state's. Also the stamp is never 0. */
static void case_stamps(void)
{
    static rsx_state a, b;
    rsx_state_init(&a);
    rsx_state_init(&b);
    CHECK(a.vf_attrib_gen != 0 && a.vf_data4f_gen != 0);
    CHECK(a.vf_attrib_gen != b.vf_attrib_gen && a.vf_data4f_gen != b.vf_data4f_gen);
    CHECK(a.vf_attrib_gen != a.vf_data4f_gen);
    const uint32_t g0 = a.vf_attrib_gen;
    rsx_process_method(&a, M_FORMAT, 0x00000001u | (4u << 4) | (16u << 8));
    CHECK(a.vf_attrib_gen != g0);
    const uint32_t g1 = a.vf_attrib_gen;
    rsx_process_method(&a, M_OFFSET, 0x2000u);
    CHECK(a.vf_attrib_gen != g1);
    const uint32_t g2 = a.vf_attrib_gen;
    rsx_process_method(&a, M_FREQOP, 0x5u);
    CHECK(a.vf_attrib_gen != g2);
    const uint32_t g3 = a.vf_attrib_gen;
    const uint32_t d0 = a.vf_data4f_gen;
    rsx_process_method(&a, M_DATA4F + 16u * 3u + 4u, 0x3F800000u);
    CHECK(a.vf_data4f_gen != d0);
    CHECK(a.vf_attrib_gen == g3);   /* a constant write does not touch the attribute stamp */
    const uint32_t d1 = a.vf_data4f_gen;
    rsx_process_method(&a, M_FORMAT, 0x00000001u | (4u << 4) | (16u << 8));
    CHECK(a.vf_data4f_gen == d1);   /* nor the reverse */
    CHECK(a.vf_attrib_gen != g3);
}

int main(void)
{
    case_stamps();
    case_random_methods();
    case_negative_control();
    printf("test_vf_fastpath: %s (%d checks, %d failures)\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
