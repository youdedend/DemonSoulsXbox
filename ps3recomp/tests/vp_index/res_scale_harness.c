/* Host ASan/UBSan check for the internal resolution scale rules (rsx_res_scale.h).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o res_scale_harness ps3recomp/tests/vp_index/res_scale_harness.c && ./res_scale_harness
 * Checks: parse rules (missing/garbage/NaN -> 1.0, clamp 3.0); scale 1.0 is the identity for every
 * size (bit-identical guarantee); shadow maps, tiny luminance targets, float readback targets and
 * oversized targets stay 1x; canvas-size colour/depth targets scale with rounding. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "rsx_res_scale.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main(void)
{
    /* parse */
    CHECK(rsx_res_scale_parse(NULL) == 1.0f);
    CHECK(rsx_res_scale_parse("") == 1.0f);
    CHECK(rsx_res_scale_parse("abc") == 1.0f);
    CHECK(rsx_res_scale_parse("nan") == 1.0f);
    CHECK(rsx_res_scale_parse("0.5") == 1.0f);
    CHECK(rsx_res_scale_parse("-2") == 1.0f);
    CHECK(rsx_res_scale_parse("1.5") == 1.5f);
    CHECK(rsx_res_scale_parse("2") == 2.0f);
    CHECK(rsx_res_scale_parse("9") == 3.0f);
    CHECK(rsx_res_scale_parse("inf") == 3.0f);

    /* scale 1.0: identity for every size, never scaled */
    static const unsigned sizes[][2] = {
        {1280,720},{1024,720},{640,480},{256,256},{128,128},{64,64},{16,16},{2048,2048},{1,1},{0,0},{4096,256}};
    for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
        for (int fr = 0; fr < 2; fr++) {
            unsigned ow = 0, oh = 0;
            int r = rsx_res_scale_target(sizes[i][0], sizes[i][1], fr, 1.0f, &ow, &oh);
            CHECK(r == 0 && ow == sizes[i][0] && oh == sizes[i][1]);
        }
    }
    /* px identity at 1.0 */
    for (unsigned v = 0; v < 5000; v += 37) CHECK(rsx_res_scale_px(v, 1.0f) == v);

    /* scaled targets */
    unsigned ow, oh;
    CHECK(rsx_res_scale_target(1280, 720, 0, 2.0f, &ow, &oh) == 1 && ow == 2560 && oh == 1440);
    CHECK(rsx_res_scale_target(1280, 720, 0, 1.5f, &ow, &oh) == 1 && ow == 1920 && oh == 1080);
    CHECK(rsx_res_scale_target(640, 480, 0, 1.5f, &ow, &oh) == 1 && ow == 960 && oh == 720);
    CHECK(rsx_res_scale_target(128, 128, 0, 2.0f, &ow, &oh) == 1 && ow == 256 && oh == 256);
    CHECK(rsx_res_scale_px(3, 1.5f) == 5);  /* 4.5 + 0.5 rounds up */

    /* kept at 1x */
    CHECK(rsx_res_scale_target(2048, 2048, 0, 2.0f, &ow, &oh) == 0 && ow == 2048 && oh == 2048); /* shadow map */
    CHECK(rsx_res_scale_target(1280, 720, 1, 2.0f, &ow, &oh) == 0);       /* float readback */
    CHECK(rsx_res_scale_target(64, 64, 0, 2.0f, &ow, &oh) == 0);          /* luminance chain */
    CHECK(rsx_res_scale_target(16, 16, 0, 2.0f, &ow, &oh) == 0);
    CHECK(rsx_res_scale_target(127, 720, 0, 2.0f, &ow, &oh) == 0);        /* below 128 in one dimension */
    CHECK(rsx_res_scale_target(1280, 127, 0, 2.0f, &ow, &oh) == 0);
    CHECK(rsx_res_scale_target(1281, 720, 0, 2.0f, &ow, &oh) == 0);       /* above canvas */
    CHECK(rsx_res_scale_target(0, 720, 0, 2.0f, &ow, &oh) == 0);

    printf("res_scale_harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
