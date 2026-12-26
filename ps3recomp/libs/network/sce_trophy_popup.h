/*
 * Trophy unlock popup: a card with the trophy icon, name, detail and grade
 * colour, drawn on the CPU into a premultiplied RGBA8 picture and shown on the
 * renderer's image overlay (ps3_overlay_image) for a few seconds.
 *
 * The overlay is one slot shared with other users (the boss rush timer). A new
 * popup replaces whatever is on it; the hide timer only hides the picture it
 * started, so an older timer never hides a newer popup.
 */
#ifndef SCE_TROPHY_POPUP_H
#define SCE_TROPHY_POPUP_H

#include <stddef.h>
#include <stdint.h>

#include "sce_trophy_data.h"

#define SCE_TROPHY_POPUP_MS 4500

/* Build the card. Returns 0 and sets *out_rgba (malloc'd, premultiplied RGBA8,
 * *out_w x *out_h; the caller frees it) on success. icon_png may be NULL: the
 * card is then drawn without the icon. t is required; game_title may be NULL. */
int sce_trophy_popup_render(const sce_trophy_info* t, const char* game_title,
                            const uint8_t* icon_png, size_t icon_len,
                            uint8_t** out_rgba, int* out_w, int* out_h);

/* Render and post the card to the image overlay, then hide it after
 * SCE_TROPHY_POPUP_MS. Never blocks on the timer. */
void sce_trophy_popup_show(const sce_trophy_info* t, const char* game_title,
                           const uint8_t* icon_png, size_t icon_len);

#endif /* SCE_TROPHY_POPUP_H */
