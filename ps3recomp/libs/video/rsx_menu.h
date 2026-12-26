/* In-game menu state (owner request 2026-12-12): hold L3+R3 (XInput
 * LEFT_THUMB + RIGHT_THUMB) for 600 ms while a game is running to open a
 * small overlay; its first row turns the launcher's "Boot Directly"
 * option off (the shell applies + persists the request from its frame
 * loop -- this header carries state only, no file IO).
 *
 * Written by cellPad.c (the XInput poll owns the chord + navigation),
 * read by rsx_hud.c (the overlay draws it). Both TUs live under
 * ps3recomp/libs, so the relative includes work on host and UWP builds
 * alike; no platform headers keep it compiling everywhere (cellPad also
 * builds on the Linux host-regressions job). */
#ifndef RSX_MENU_H
#define RSX_MENU_H

typedef struct rsx_menu_state {
    volatile int open;     /* 1 while the menu is shown; the guest pad is
                            * fed neutral buttons so menu presses never
                            * reach the game */
    volatile int sel;      /* highlighted row: 0 = action, 1 = close */
    volatile int off_done; /* the player confirmed the direct-boot-off
                            * action (the row shows it took effect for the
                            * next launch) */
} rsx_menu_state;

extern rsx_menu_state g_rsx_menu;

/* Raised by cellPad.c when the player confirms "turn direct boot off";
 * XboxShell.cpp reads + clears it every frame and persists the setting
 * with its own writer (settings.ini stays the single source of truth). */
extern volatile int g_ds_menu_direct_boot_off_request;

#endif /* RSX_MENU_H */
