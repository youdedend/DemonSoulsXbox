/* Demon's Souls mod menu: spawn research spike (observation only). Env-gated by DES_MODMENU_TEST_SPAWN; no menu UI.
 * Dumps the game's live character manager (list of ChrIns) to files so the layout can be analysed offline. */
#pragma once
#include <stdint.h>
#include "ppu_recomp.h"

namespace modspawn {
void spawn_tick(ppu_context* ctx, uint64_t now_us);   /* every game step, on the game thread (from dsmod_step); a no-op unless the env is set */
}
