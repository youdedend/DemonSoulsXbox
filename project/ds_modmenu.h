/* Demon's Souls in-game mod menu (spike; project/ds_modmenu.cpp). Opt-in: DES_MODMENU=1. Off by default: with the
 * variable unset nothing in the game changes (dsmod_step is one load and a return, cellPad.c's hook one load). */
#ifndef DS_MODMENU_H
#define DS_MODMENU_H
#ifdef __cplusplus
extern "C" {
#endif

struct ppu_context;

/* The live settings. Written by the menu (on the game thread, inside dsmod_step), read by dsmod_step and by the
 * damage hook (g_des_easy_pct is the lifted code's own global, set from easy_pct). Initialised from the same
 * environment variables the lifted per-step block reads (DES_GOD, DES_EASY / DES_EASY_DAMAGE, DES_MANA_REGEN). */
typedef struct {
    volatile int god;        /* 0/1 */
    volatile int easy_pct;   /* share of a hit's HP damage the player takes: 100 = off, else 75 / 50 / 25 */
    volatile int mana;       /* 0/1 */
    volatile int mana_rate;  /* MP a minute of game time (DES_MANA_REGEN_RATE, default 180) */
    volatile int stamina;    /* 0/1: stamina refilled every step */
} DsModSettings;
extern DsModSettings g_dsmod;

/* Once per game step, on the game thread, with the thread's ppu_context: reads the menu's input, applies the
 * settings to the game (all guest memory access is in here) and redraws the panel when something changed. */
void dsmod_step(struct ppu_context* ctx);
/* The same, taking the calling thread's context (g_active_ctx): what br_step() (called at the top of the lifted
 * per-step function func_0001B8D0) uses, so the spike needs no change to the lifted code. */
void dsmod_step_here(void);

#ifdef __cplusplus
}
#endif
#endif
