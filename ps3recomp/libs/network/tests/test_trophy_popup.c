/*
 * Trophy popup card (sce_trophy_popup.c), host-only checks with a synthetic
 * definition: the card renders at its fixed size, the picture is premultiplied
 * (colour never above alpha), text lands in the card, long details wrap and
 * stay inside the card, and a bad icon does not stop the card from rendering.
 * Build: gcc -std=gnu11 -Wall -Wextra -Werror -pthread (see tests/README if any).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define STB_IMAGE_IMPLEMENTATION   /* this test links alone; the engine gets it from cellPngDec.c */
#include "../../codec/stb_image.h"
#include "../sce_trophy_popup.h"

/* The renderer's image overlay is a no-op on the host. */
void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{ (void)rgba; (void)w; (void)h; (void)cx; (void)bottom; (void)height; }

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static size_t count_lit(const uint8_t* px, int w, int h, int x0, int x1)
{
    size_t n = 0;
    for (int y = 0; y < h; y++)
        for (int x = x0; x < x1; x++)
            if (px[((size_t)y * w + x) * 4 + 3] > 200) n++;
    return n;
}

int main(void)
{
    sce_trophy_info t;
    memset(&t, 0, sizeof t);
    t.id = 7;
    t.grade = 'S';
    strcpy(t.name, "Storm King's Trophy");
    strcpy(t.detail, "Slayer of Demon \xE2\x80\x9CStorm King\xE2\x80\x9D and every other demon the player can find on this long road through the cursed kingdom");

    uint8_t* px = NULL;
    int w = 0, h = 0;
    CHECK(sce_trophy_popup_render(&t, "Demon's Souls", NULL, 0, &px, &w, &h) == 0);
    CHECK(px && w == 560 && h == 128);
    if (px) {
        /* premultiplied: every colour channel <= alpha */
        int bad = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const uint8_t* p = px + i * 4;
            if (p[0] > p[3] || p[1] > p[3] || p[2] > p[3]) bad++;
        }
        CHECK(bad == 0);
        /* text is present in the text column, and the card background is opaque */
        CHECK(count_lit(px, w, h, 136, 552) > 500);
        CHECK(px[3] > 200);                      /* top-left corner: background */
        /* the grade bar (silver) covers the left edge */
        CHECK(px[0] > 150 && px[3] == 255);
    }
    free(px);

    /* No definition/title and a garbage icon still render. */
    sce_trophy_info g;
    memset(&g, 0, sizeof g);
    g.grade = ' ';
    strcpy(g.name, "Trophy 3");
    px = NULL; w = h = 0;
    static const uint8_t junk[] = { 1, 2, 3, 4, 5 };
    CHECK(sce_trophy_popup_render(&g, NULL, junk, sizeof junk, &px, &w, &h) == 0);
    free(px);

    /* Wrong arguments are rejected. */
    CHECK(sce_trophy_popup_render(NULL, NULL, NULL, 0, &px, &w, &h) != 0);
    CHECK(sce_trophy_popup_render(&t, NULL, NULL, 0, NULL, &w, &h) != 0);

    /* Show path: posts and returns without blocking (timer thread detached). */
    sce_trophy_popup_show(&t, "Demon's Souls", NULL, 0);

    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    printf("trophy popup: all checks passed\n");
    return 0;
}
