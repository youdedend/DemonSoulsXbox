/* The renderer has one image overlay (ps3_overlay_image). Three things draw into it: the boss rush timer, the
 * trophy popup (ds_trophies.cpp) and the mod menu's panel (ds_modmenu.cpp; never together with boss rush). They go
 * through ds_overlay_image(owner, ...), which shows the popup while it is up, else the mod menu, else the timer, and
 * gives the one underneath its picture back after (NOTES fixes 227 and 251). rgba NULL hides that owner's picture. */
#pragma once
enum { DS_OV_BOSSRUSH = 0, DS_OV_TROPHY = 1, DS_OV_MODMENU = 2, DS_OV_COUNT = 3 };
#ifdef __cplusplus
extern "C" {
#endif
void ds_overlay_image(int owner, const void* rgba, int w, int h, float cx, float bottom, float height);
#ifdef __cplusplus
}
#endif
