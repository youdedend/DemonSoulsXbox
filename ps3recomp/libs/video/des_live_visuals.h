/* des_live_visuals.h -- Round 75: display settings that the in-game L3+Select menu changes while the game runs.
 *
 * The state is defined once, in ps3recomp/libs/input/cellPad.c. That file is compiled into every target that uses
 * these functions. The renderer (rsx_d3d12_backend.c, rsx_hud.c) and the pad (cellPad.c, for Fractured Mode) read it,
 * and the mod menu (project/ds_modmenu.cpp) writes it. Nothing here is weak and nothing is a non-static global
 * definition, so the header is safe to include from C and C++ alike.
 *
 * Values (the same numbers the renderer's rsx_post.h uses):
 *   color      0 off, 1 subtle, 2 vivid, 3 remake, 4 noir, 5 sepia, 6 dark, 7 autumn
 *   aa         0 off, 1 FXAA
 *   sharpen    0 off, 1 low, 2 med, 3 high
 *   gamma_pct  50..200 (100 = 1.00)
 *   fractured  0 / 1 (world mirror; the left and right stick X are mirrored with it)
 *   hud        0 off, 1 FPS, 2 full
 *
 * The launcher's des.ini is never written from here. These are session-live changes. */
#ifndef PS3RECOMP_DES_LIVE_VISUALS_H
#define PS3RECOMP_DES_LIVE_VISUALS_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DesLiveVisuals {
    int initialized;   /* 1 once des_live_visuals_init or des_live_visuals_set has run */
    int color;         /* 0..7 */
    int aa;            /* 0..1 */
    int sharpen;       /* 0..3 */
    int gamma_pct;     /* 50..200 */
    int fractured;     /* 0..1 */
    int hud;           /* 0..2 */
} DesLiveVisuals;

/* Stores the launch values (already clamped). Called once per game launch, after des.ini. Bumps the version. */
void des_live_visuals_init(int color, int aa, int sharpen, int gamma_pct, int fractured, int hud);

/* Copies the current state into *out. ver_out (may be NULL) receives a counter that changes on every init or set.
 * Returns 1 when the state was initialised. Otherwise *out holds the defaults, and the function returns 0. */
int des_live_visuals_get(DesLiveVisuals* out, uint32_t* ver_out);

/* Clamps every field into its range, stores it, marks the state initialised and bumps the version. NULL is ignored. */
void des_live_visuals_set(const DesLiveVisuals* in);

/* Fractured mode for the pad: 1 or 0 once initialised, -1 before that (the caller then keeps DES_FRACTURED). */
int des_live_visuals_fractured(void);

/* Initial HUD mode from the environment. It matches the pre-Round-75 renderer exactly, for both the
 * shown/hidden decision (rsx_d3d12_backend.c presence gate) and the mode (rsx_hud.c):
 *   DES_HUD set and non-empty: hidden when atoi() == 0; else mode 1 when its first character is '1', otherwise 2.
 *   otherwise HUD set (even empty): hidden when atoi() == 0, else 2. HUD never picks a mode.
 *   otherwise 2 (the stock default: full slab, shown). */
static inline int des_live_hud_from_env(const char* des_hud, const char* hud)
{
    /* Same rule as the pre-Round-75 renderer, so a launch shows the same HUD it always did:
     *   shown (the presence gate in rsx_d3d12_backend.c): DES_HUD when set, as atoi() != 0; else HUD as atoi(), default on.
     *   mode (rsx_hud.c): DES_HUD's first character 0 = off, 1 = FPS, anything else = full. HUD never picks a mode. */
    if (des_hud && *des_hud) {
        if (atoi(des_hud) == 0) return 0;
        return des_hud[0] == '1' ? 1 : 2;
    }
    if (hud) return atoi(hud) != 0 ? 2 : 0;
    return 2;
}

/* Clamps one field. Shared so the menu, the setter and the tests agree. */
static inline int des_live_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_DES_LIVE_VISUALS_H */
