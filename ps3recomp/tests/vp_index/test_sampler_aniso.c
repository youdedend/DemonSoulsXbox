/* Host ASan/UBSan check for the sampler filter plan (rsx_sampler_policy.h).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o test_sampler_aniso ps3recomp/tests/vp_index/test_sampler_aniso.c && ./test_sampler_aniso
 * Checks:
 *   - DES_ANISO=16 upgrades a mipmapped LINEAR_LINEAR sampler (minf 6) to anisotropic 16x;
 *   - a single-level LINEAR sampler (minf 2, 2D UI / logos) stays plain bilinear, MaxAnisotropy 1;
 *   - the guest's own TEXTURE_CONTROL0 request is kept on single-level samplers;
 *   - DES_ANISO off with no guest request is bit-identical to the pre-change encoding for every
 *     min/mag filter combination. */
#include <stdio.h>
#include "rsx_sampler_policy.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* TEXTURE_FILTER word: min in [18:16], mag in [26:24]. */
static unsigned filt(unsigned minf, unsigned magf) { return (minf << 16) | (magf << 24); }
/* TEXTURE_CONTROL0 aniso field [6:4]. */
static unsigned ctl(unsigned idx) { return idx << 4; }

/* Pre-change encoding (e0522ac rsx_sampler_desc), for the bit-identity sweep. */
static unsigned old_filter_bits(unsigned minf, unsigned magf)
{
    const int min_lin = minf == 2 || minf == 4 || minf == 6 || minf == 7;
    const int mip_lin = minf == 5 || minf == 6 || minf == 7;
    const int mag_lin = magf == 2 || magf == 4;
    return (unsigned)((min_lin << 4) | (mag_lin << 2) | mip_lin);
}

int main(void)
{
    /* Mipmapped sampler: override applies. */
    RsxSamplerPlan p = rsx_sampler_plan(filt(6, 2), ctl(0), 16);
    CHECK(p.use_aniso == 1);
    CHECK(p.max_aniso == 16);

    /* Mipmapped LINEAR_NEAREST (minf 4) also upgraded. */
    p = rsx_sampler_plan(filt(4, 2), ctl(0), 16);
    CHECK(p.use_aniso == 1 && p.max_aniso == 16);

    /* Single-level LINEAR (minf 2): override does NOT apply; plain bilinear. */
    p = rsx_sampler_plan(filt(2, 2), ctl(0), 16);
    CHECK(p.use_aniso == 0);
    CHECK(p.max_aniso == 1);
    CHECK(p.min_lin == 1 && p.mag_lin == 1 && p.mip_lin == 0);

    /* Guest's own request is preserved on a single-level sampler (aniso idx 4 -> 8). */
    p = rsx_sampler_plan(filt(2, 2), ctl(4), 16);
    CHECK(p.use_aniso == 1 && p.max_aniso == 8);

    /* Guest request on a mipmapped sampler is replaced by the override. */
    p = rsx_sampler_plan(filt(6, 2), ctl(4), 16);
    CHECK(p.use_aniso == 1 && p.max_aniso == 16);

    /* Other override values apply to mipmapped samplers. */
    p = rsx_sampler_plan(filt(6, 2), ctl(0), 4);
    CHECK(p.use_aniso == 1 && p.max_aniso == 4);
    p = rsx_sampler_plan(filt(6, 2), ctl(0), 8);
    CHECK(p.use_aniso == 1 && p.max_aniso == 8);

    /* NEAREST min never goes anisotropic, mipmapped or not. */
    p = rsx_sampler_plan(filt(1, 2), ctl(0), 16);
    CHECK(p.use_aniso == 0);
    p = rsx_sampler_plan(filt(3, 2), ctl(0), 16);
    CHECK(p.use_aniso == 0);

    /* Auto (no override, no guest request): plain. */
    p = rsx_sampler_plan(filt(6, 2), ctl(0), 0);
    CHECK(p.use_aniso == 0 && p.max_aniso == 1);

    /* Bit-identity sweep: every min/mag pair with no aniso anywhere gives the old encoding. */
    int identical = 1;
    for (unsigned minf = 0; minf < 8; minf++)
        for (unsigned magf = 0; magf < 8; magf++) {
            RsxSamplerPlan q = rsx_sampler_plan(filt(minf, magf), ctl(0), 0);
            unsigned bits = (unsigned)((q.min_lin << 4) | (q.mag_lin << 2) | q.mip_lin);
            if (q.use_aniso || q.max_aniso != 1 || bits != old_filter_bits(minf, magf)) identical = 0;
        }
    CHECK(identical);

    /* 2D quad CLAMP (Task 3): only a quad, single-level 2D, non-cube, non-mip min filter, above 1x. */
    const unsigned lin = filt(2, 2);                       /* minf LINEAR, no mip */
    CHECK(rsx_sampler_quad2d_clamp(1, 2, 0, 1, lin, 1.5f));
    CHECK(rsx_sampler_quad2d_clamp(1, 2, 0, 1, lin, 2.0f));
    CHECK(rsx_sampler_quad2d_clamp(1, 2, 0, 0, filt(1, 1), 3.0f));   /* mips 0 = single level */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 0, 1, lin, 1.0f));         /* 1x: bit-identical */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 0, 1, lin, 0.5f));
    CHECK(!rsx_sampler_quad2d_clamp(0, 2, 0, 1, lin, 2.0f));         /* not a quad: 3D/tiled keep WRAP */
    CHECK(!rsx_sampler_quad2d_clamp(1, 3, 0, 1, lin, 2.0f));         /* 3D texture */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 1, 1, lin, 2.0f));         /* cube */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 0, 6, lin, 2.0f));         /* mipmapped texture */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 0, 1, filt(6, 2), 2.0f));  /* min filter with a mip chain */
    CHECK(!rsx_sampler_quad2d_clamp(1, 2, 0, 1, filt(5, 2), 2.0f));
    CHECK((RSX_SAMPLER_KEY_CLAMP2D & 0x000F0F0Fu) == 0u);            /* key bit clear of the address bits */

    /* 2D sprite predicate (rsx_sprite2d_draw) feeding the clamp: HUD / logo draws. */
    const unsigned long long ZD = 1ull;   /* zs_key bit 0: depth test on */
    CHECK(rsx_sprite2d_draw(0, 0, 4, 0));          /* 4-vertex strip logo, backbuffer, no depth */
    CHECK(rsx_sprite2d_draw(0, 0, 6, 0));          /* 6-vertex tri pair */
    CHECK(rsx_sprite2d_draw(1, 0, 4, 0));          /* explicit quad */
    CHECK(rsx_sprite2d_draw(0, 0, 3, 0));          /* single tri */
    CHECK(!rsx_sprite2d_draw(0, 0, 4, ZD));        /* depth-tested strip: 3D geometry, keep WRAP */
    CHECK(!rsx_sprite2d_draw(0, 0, 6, ZD));
    CHECK(!rsx_sprite2d_draw(0, 0, 7, 0));         /* 7 vertices: bigger than a tri pair */
    CHECK(!rsx_sprite2d_draw(0, 0, 36, 0));        /* a mesh */
    CHECK(!rsx_sprite2d_draw(0, 5, 4, 0));         /* offscreen RT (rt_off != 0): not screen space */
    CHECK(rsx_sprite2d_draw(1, 5, 4, ZD) == 1u);   /* quad2d keeps its own meaning */
    /* The full chain: a HUD strip clamps at 2x, a depth-tested strip and a mipmapped one do not. */
    CHECK(rsx_sampler_quad2d_clamp(rsx_sprite2d_draw(0, 0, 4, 0), 2, 0, 1, lin, 2.0f));
    CHECK(!rsx_sampler_quad2d_clamp(rsx_sprite2d_draw(0, 0, 4, ZD), 2, 0, 1, lin, 2.0f));
    CHECK(!rsx_sampler_quad2d_clamp(rsx_sprite2d_draw(0, 0, 6, 0), 2, 0, 6, lin, 2.0f));   /* mipmapped */
    CHECK(!rsx_sampler_quad2d_clamp(rsx_sprite2d_draw(0, 0, 6, 0), 2, 0, 1, lin, 1.0f));   /* 1x: unchanged */
    CHECK(!rsx_sampler_quad2d_clamp(rsx_sprite2d_draw(0, 0, 6, 0), 3, 0, 1, lin, 2.0f));   /* 3D texture */

    printf("%s: %d checks, %d failures\n", __FILE__, checks, fails);
    return fails != 0;
}
