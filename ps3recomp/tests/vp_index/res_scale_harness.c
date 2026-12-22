/* Host ASan/UBSan check for the internal resolution scale rules (rsx_res_scale.h).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o res_scale_harness ps3recomp/tests/vp_index/res_scale_harness.c && ./res_scale_harness
 * Checks: parse rules (missing/garbage/NaN -> 1.0, clamp 3.0); scale 1.0 is the identity for every
 * size (bit-identical guarantee); shadow maps, tiny luminance targets, float readback targets and
 * oversized targets stay 1x; canvas-size colour/depth targets scale with rounding; the DES_RES row
 * names map to scales; viewport/scissor rects scale with host/guest, clamped, at 1.0x/1.5x/2.0x/3.0x
 * for 1280x720 and 640x360, including sub-viewports. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "rsx_res_scale.h"
#include <stdlib.h>
#ifndef _WIN32
int setenv(const char* name, const char* value, int overwrite);   /* POSIX; the host build is c11 */
#endif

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

    /* DES_RES row names */
    float rs = -1.0f;
    CHECK(rsx_res_scale_named(NULL, &rs) == 0);
    CHECK(rsx_res_scale_named("", &rs) == 0);
    CHECK(rsx_res_scale_named("auto", &rs) == 0);
    CHECK(rsx_res_scale_named("8k", &rs) == 0);
    CHECK(rsx_res_scale_named("720p-extra-long", &rs) == 0);
    CHECK(rsx_res_scale_named("720p", &rs) == 1 && rs == 1.0f);
    CHECK(rsx_res_scale_named("1080p", &rs) == 1 && rs == 1.5f);
    CHECK(rsx_res_scale_named("1440P", &rs) == 1 && rs == 2.0f);
    CHECK(rsx_res_scale_named("4K", &rs) == 1 && rs == 3.0f);

    /* viewport / scissor scaling */
    static const float gsz[][2] = {{1280.0f,720.0f},{640.0f,360.0f}};
    static const float scl[] = {1.0f, 1.5f, 2.0f, 3.0f};
    for (size_t g = 0; g < 2; g++) {
        for (size_t k = 0; k < 4; k++) {
            float gw = gsz[g][0], gh = gsz[g][1];
            unsigned tw = 0, th = 0;
            int sc = rsx_res_scale_target((unsigned)gw, (unsigned)gh, 0, scl[k], &tw, &th);
            float hw = (float)tw, hh = (float)th;
            float ox, oy, ow2, oh2;
            /* full-surface viewport */
            rsx_res_scale_rect(0.0f, 0.0f, gw, gh, gw, gh, hw, hh, &ox, &oy, &ow2, &oh2);
            if (sc) {
                CHECK(ox == 0.0f && oy == 0.0f);
                CHECK(fabsf(ow2 - hw) < 1e-3f && fabsf(oh2 - hh) < 1e-3f);
            } else {
                /* 1.0x and unscaled targets keep the guest rect exactly (identity) */
                CHECK(ow2 == gw && oh2 == gh);
            }
            /* sub-viewport (top-right quarter, guest coords) */
            rsx_res_scale_rect(gw * 0.5f, 0.0f, gw * 0.5f, gh * 0.5f, gw, gh, hw, hh, &ox, &oy, &ow2, &oh2);
            if (sc) {
                CHECK(fabsf(ox - hw * 0.5f) < 1e-3f && fabsf(oy) < 1e-3f);
                CHECK(fabsf(ow2 - hw * 0.5f) < 1e-3f && fabsf(oh2 - hh * 0.5f) < 1e-3f);
            } else {
                CHECK(ox == gw * 0.5f && ow2 == gw * 0.5f);
            }
            /* viewport past the surface is clamped to the host target */
            rsx_res_scale_rect(gw * 0.9f, gh * 0.9f, gw * 0.5f, gh * 0.5f, gw, gh, hw, hh, &ox, &oy, &ow2, &oh2);
            CHECK(ox + ow2 <= hw + 1e-3f && oy + oh2 <= hh + 1e-3f);
            CHECK(ow2 >= 0.0f && oh2 >= 0.0f);
            /* negative origin is clamped to 0 */
            rsx_res_scale_rect(-10.0f, -10.0f, gw, gh, gw, gh, hw, hh, &ox, &oy, &ow2, &oh2);
            CHECK(ox == 0.0f && oy == 0.0f);
        }
    }
    /* the scaled-target sizes the backend expects */
    unsigned tw2, th2;
    CHECK(rsx_res_scale_target(1280, 720, 0, 3.0f, &tw2, &th2) == 1 && tw2 == 3840 && th2 == 2160);
    CHECK(rsx_res_scale_target(640, 360, 0, 1.5f, &tw2, &th2) == 1 && tw2 == 960 && th2 == 540);
    CHECK(rsx_res_scale_target(640, 360, 0, 3.0f, &tw2, &th2) == 1 && tw2 == 1920 && th2 == 1080);
    /* 1.0x identity with sub-viewport through the rect helper */
    CHECK(rsx_res_scale_px(640, 1.0f) == 640);

    /* unscaled classes at every scale: shadow maps, tiny targets, float readback */
    static const unsigned unscaled[][2] = {{2048,2048},{16,16},{64,64}};
    for (size_t i = 0; i < 3; i++) {
        for (size_t k = 0; k < 4; k++) {
            int r = rsx_res_scale_target(unscaled[i][0], unscaled[i][1], 0, scl[k], &ow, &oh);
            CHECK(r == 0 && ow == unscaled[i][0] && oh == unscaled[i][1]);
        }
    }
    for (size_t k = 0; k < 4; k++) {
        int r = rsx_res_scale_target(1280, 720, 1, scl[k], &ow, &oh);
        CHECK(r == 0 && ow == 1280 && oh == 720);
    }

    /* Late environment (des.ini is applied after the backend init): the resolver reads the value as it is now,
     * never a value latched earlier. Uses the real getenv, with _putenv_s-equivalent setenv on the host. */
    {
#ifdef _WIN32
        _putenv_s("DES_RES", "1080p");
        _putenv_s("DES_RES_SCALE", "");
        _putenv_s("LD_RES_SCALE", "");
#else
        setenv("DES_RES", "1080p", 1); setenv("DES_RES_SCALE", "", 1); setenv("LD_RES_SCALE", "", 1);
#endif
        CHECK(rsx_res_scale_from_env() == 1.5f);                 /* DES_RES names 1080p */
#ifdef _WIN32
        _putenv_s("DES_RES", "4k");
#else
        setenv("DES_RES", "4k", 1);
#endif
        CHECK(rsx_res_scale_from_env() == 3.0f);                 /* a later write is seen, no latch */
#ifdef _WIN32
        _putenv_s("DES_RES", "auto"); _putenv_s("DES_RES_SCALE", "2.0");
#else
        setenv("DES_RES", "auto", 1); setenv("DES_RES_SCALE", "2.0", 1);
#endif
        CHECK(rsx_res_scale_from_env() == 2.0f);                 /* auto falls through to DES_RES_SCALE */
#ifdef _WIN32
        _putenv_s("DES_RES", ""); _putenv_s("DES_RES_SCALE", ""); _putenv_s("LD_RES_SCALE", "1.5");
#else
        setenv("DES_RES", "", 1); setenv("DES_RES_SCALE", "", 1); setenv("LD_RES_SCALE", "1.5", 1);
#endif
        CHECK(rsx_res_scale_from_env() == 1.5f);                 /* LD_RES_SCALE fallback */
#ifdef _WIN32
        _putenv_s("LD_RES_SCALE", "");
#else
        setenv("LD_RES_SCALE", "", 1);
#endif
        CHECK(rsx_res_scale_from_env() == 1.0f);                 /* nothing set: 1.0x (bit-identical) */
    }

    printf("res_scale_harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
