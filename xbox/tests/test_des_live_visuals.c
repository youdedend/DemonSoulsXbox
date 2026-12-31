/* test_des_live_visuals.c -- Round 75: the live display state (the L3+Select Display page).
 *
 * init / get / set, clamping of every field, the version counter, the Fractured Mode value the pad reads, the HUD
 * rule at launch, and no torn snapshot under concurrent set/get.
 *
 * pad_fractured_mode() itself exists only in the XInput (Windows / UWP) backend, so this host test checks the function
 * it reads, des_live_visuals_fractured(). The Windows compile covers the wrapper.
 *
 * The state lives in cellPad.c, so this test compiles cellPad.c itself. That needs SDL2 headers and the SDL2 library.
 * Two warnings that cellPad.c and pad_input_map.h already emit on this host are disabled by name. Nothing else is:
 *   cc -std=gnu17 -Wall -Wextra -Werror -Wno-misleading-indentation -Wno-unused-variable -D_GNU_SOURCE \
 *      -fsanitize=address,undefined -I<sdl2 include root> -I ps3recomp/include -I ps3recomp/libs/video \
 *      -I ps3recomp/libs/input -I ps3recomp/runtime/platform -I ps3recomp/runtime/ppu \
 *      xbox/tests/test_des_live_visuals.c -lSDL2 -lpthread -lm -o t && ./t
 * The stubs below are the ones the pad tests use: guest memory, reservations and GCM hooks that cellPad.c references
 * but this test never reaches. */
#include "../../ps3recomp/libs/input/cellPad.c"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
u32 cellGcm_flip_request_count(void) { return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void ps3_host_quit(const char* why) { (void)why; }
unsigned long long ps3_qpc_us(void) { return 0; }
void spu_coh_notify_write_ppu(uint32_t a) { (void)a; }

static int g_checks, g_fails;
#define CHECK(c, ...)                                                \
    do {                                                             \
        g_checks++;                                                  \
        if (!(c)) {                                                  \
            g_fails++;                                               \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);     \
            fprintf(stderr, __VA_ARGS__);                            \
            fputc('\n', stderr);                                     \
        }                                                            \
    } while (0)

/* A snapshot is consistent when every field follows the writer's rule for its `color` (see the stress test). */
static int consistent(const DesLiveVisuals* v)
{
    return v->aa == (v->color & 1) && v->sharpen == (v->color & 3) && v->gamma_pct == 50 + v->color &&
           v->fractured == ((v->color >> 1) & 1) && v->hud == v->color % 3;
}

static atomic_int s_stop;
static atomic_long s_torn;
static void* writer(void* arg)
{
    (void)arg;
    for (int i = 0; i < 200000 && !atomic_load(&s_stop); i++) {
        const int c = i % 8;
        DesLiveVisuals w = { 1, c, c & 1, c & 3, 50 + c, (c >> 1) & 1, c % 3 };
        des_live_visuals_set(&w);
    }
    return NULL;
}
static void* reader(void* arg)
{
    (void)arg;
    DesLiveVisuals v;
    for (int i = 0; i < 200000; i++) {
        if (des_live_visuals_get(&v, NULL) && !consistent(&v)) atomic_fetch_add(&s_torn, 1);
    }
    return NULL;
}

int main(void)
{
    setenv("PS3_PAD_SDL", "0", 1);
    vm_base = mmap(NULL, 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(vm_base != MAP_FAILED);

    printf("-- before init\n");
    {
        /* Before init the pad keeps its DES_FRACTURED env rule: the live value reports -1 ("not set, use the env"). */
        CHECK(des_live_visuals_fractured() == -1, "before init, des_live_visuals_fractured() is -1 (use the env)");
        DesLiveVisuals v;
        uint32_t ver = 99;
        CHECK(des_live_visuals_get(&v, &ver) == 0, "get before init returns 0");
        CHECK(v.gamma_pct == 100 && v.hud == 2 && v.color == 0 && v.aa == 0 && v.sharpen == 0 && v.fractured == 0,
              "get before init fills the defaults (gamma 100, hud 2, everything else off)");
        CHECK(ver == 0, "the version is 0 before any init");
    }

    printf("-- init, get, version\n");
    {
        des_live_visuals_init(2, 1, 3, 150, 1, 1);
        DesLiveVisuals v;
        uint32_t ver1 = 0;
        CHECK(des_live_visuals_get(&v, &ver1) == 1, "get after init returns 1");
        CHECK(v.initialized == 1 && v.color == 2 && v.aa == 1 && v.sharpen == 3 && v.gamma_pct == 150 &&
              v.fractured == 1 && v.hud == 1, "init stores the values it was given");
        CHECK(ver1 > 0, "init bumps the version");

        des_live_visuals_init(99, -5, 9, 500, 7, -3);
        DesLiveVisuals c;
        uint32_t ver2 = 0;
        des_live_visuals_get(&c, &ver2);
        CHECK(c.color == 7 && c.aa == 0 && c.sharpen == 3 && c.gamma_pct == 200 && c.fractured == 1 && c.hud == 0,
              "init clamps: color 7, aa 0, sharpen 3, gamma 200, fractured 1, hud 0");
        CHECK(ver2 > ver1, "a second init bumps the version again");

        des_live_visuals_get(&c, NULL);   /* NULL version is allowed */
        CHECK(c.gamma_pct == 200, "get with a NULL version still copies the state");
    }

    printf("-- set: clamping and version bumps\n");
    {
        DesLiveVisuals w = { 1, -1, 2, -4, 10, 5, 9 };
        uint32_t before = 0, after = 0;
        des_live_visuals_get(NULL, &before);
        des_live_visuals_set(&w);
        des_live_visuals_get(NULL, &after);
        DesLiveVisuals v;
        des_live_visuals_get(&v, NULL);
        CHECK(v.color == 0 && v.aa == 1 && v.sharpen == 0 && v.gamma_pct == 50 && v.fractured == 1 && v.hud == 2,
              "set clamps: color -1 -> 0, aa 2 -> 1, sharpen -4 -> 0, gamma 10 -> 50, fractured 5 -> 1, hud 9 -> 2");
        CHECK(after > before, "set bumps the version");

        DesLiveVisuals hi = { 1, 8, 0, 4, 201, 0, 3 };
        des_live_visuals_set(&hi);
        des_live_visuals_get(&v, NULL);
        CHECK(v.color == 7 && v.sharpen == 3 && v.gamma_pct == 200 && v.hud == 2,
              "set clamps the top of each range too: color 7, sharpen 3, gamma 200, hud 2");

        uint32_t v0 = 0, v1 = 0;
        des_live_visuals_get(NULL, &v0);
        des_live_visuals_set(NULL);
        des_live_visuals_get(NULL, &v1);
        CHECK(v0 == v1, "set(NULL) is ignored and does not bump the version");
    }

    printf("-- Fractured Mode (the value the pad reads once it is >= 0)\n");
    {
        DesLiveVisuals on = { 1, 0, 0, 0, 100, 1, 2 };
        des_live_visuals_set(&on);
        CHECK(des_live_visuals_fractured() == 1, "fractured on in the menu is visible to the pad at once");
        DesLiveVisuals off = { 1, 0, 0, 0, 100, 0, 2 };
        des_live_visuals_set(&off);
        CHECK(des_live_visuals_fractured() == 0, "fractured off in the menu is visible to the pad at once");
    }

    printf("-- HUD rule at launch (des_live_hud_from_env)\n");
    {
        CHECK(des_live_hud_from_env(NULL, NULL) == 2, "neither set: full (2)");
        CHECK(des_live_hud_from_env("", "") == 0, "empty DES_HUD and empty HUD: hidden, as the base presence gate did");
        CHECK(des_live_hud_from_env("0", NULL) == 0, "DES_HUD=0: off");
        CHECK(des_live_hud_from_env("1", NULL) == 1, "DES_HUD=1: FPS");
        CHECK(des_live_hud_from_env("2", NULL) == 2, "DES_HUD=2: full");
        CHECK(des_live_hud_from_env("0", "1") == 0, "DES_HUD wins over HUD");
        CHECK(des_live_hud_from_env(NULL, "0") == 0, "HUD=0 (no DES_HUD): off");
        CHECK(des_live_hud_from_env(NULL, "1") == 2, "HUD=1 (no DES_HUD): full, as the renderer always drew it");
        CHECK(des_live_hud_from_env("x", NULL) == 0 && des_live_hud_from_env("x", "1") == 0,
              "DES_HUD=x: atoi reads 0, so hidden, and it wins over HUD (as the base presence gate did)");
        CHECK(des_live_hud_from_env(NULL, "") == 0,
              "an empty HUD (no DES_HUD) is hidden, as the base presence gate did");
        CHECK(des_live_hud_from_env("10", NULL) == 1, "DES_HUD=10: shown as FPS (the first character is 1), as the base mode rule did");
        CHECK(des_live_hud_from_env("1", "0") == 1, "DES_HUD=1 wins over HUD=0: FPS, shown");
    }

    printf("-- concurrent set and get: no torn snapshot\n");
    {
        pthread_t wt[2], rt[2];
        DesLiveVisuals start = { 1, 0, 0, 0, 50, 0, 0 };   /* a consistent starting state (color 0 rule) */
        des_live_visuals_set(&start);
        atomic_store(&s_stop, 0);
        atomic_store(&s_torn, 0);
        for (int i = 0; i < 2; i++) pthread_create(&wt[i], NULL, writer, NULL);
        for (int i = 0; i < 2; i++) pthread_create(&rt[i], NULL, reader, NULL);
        for (int i = 0; i < 2; i++) pthread_join(rt[i], NULL);
        atomic_store(&s_stop, 1);
        for (int i = 0; i < 2; i++) pthread_join(wt[i], NULL);
        CHECK(atomic_load(&s_torn) == 0, "400k reads under 2 writers never see a mixed set of fields (torn: %ld)",
              (long)atomic_load(&s_torn));
    }

    munmap(vm_base, 1u << 20);
    printf("\nResults: %s (%d checks, %d failure(s))\n", g_fails ? "FAIL" : "OK", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
