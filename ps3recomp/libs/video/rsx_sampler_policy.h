/* Sampler filter plan for the D3D12 backend (rsx_sampler_desc), as pure functions so
 * tests/vp_index/test_sampler_aniso.c can check them on the host (no D3D12 dependency).
 *
 * RSX TEXTURE_FILTER min field (bits 18:16), RPCS3 enum order:
 *   1 NEAREST, 2 LINEAR, 3 NEAREST_NEAREST, 4 LINEAR_NEAREST, 5 NEAREST_LINEAR,
 *   6 LINEAR_LINEAR, 7 CONVOLUTION_MIN.
 * Codes 3..7 carry a mip chain. Codes 1 and 2 do not.
 *
 * DES_ANISO (des.ini) overrides the guest's TEXTURE_CONTROL0 anisotropy ONLY on mipmapped
 * samplers. Anisotropic filtering on a single-level (2D UI, logo, sprite) sampler samples
 * neighbouring texels across the quad border and draws 1-px seams, so those samplers keep
 * the guest's own request (usually 1x = plain bilinear). */
#ifndef PS3RECOMP_RSX_SAMPLER_POLICY_H
#define PS3RECOMP_RSX_SAMPLER_POLICY_H

typedef struct {
    int use_aniso;     /* 1: D3D12_FILTER_ANISOTROPIC with max_aniso */
    unsigned max_aniso;
    int min_lin, mag_lin, mip_lin;   /* D3D12_FILTER bit encoding when use_aniso == 0 */
} RsxSamplerPlan;

/* True when the min filter selects a mip chain (RPCS3 codes 3..7). */
static inline int rsx_sampler_min_has_mip(unsigned minf) { return minf >= 3u && minf <= 7u; }

/* filter: TEXTURE_FILTER word; ctrl0: TEXTURE_CONTROL0; des_aniso: DES_ANISO (0 = auto). */
static inline RsxSamplerPlan rsx_sampler_plan(unsigned filter, unsigned ctrl0, unsigned des_aniso)
{
    static const unsigned char aniso_tab[8] = { 1, 2, 4, 6, 8, 10, 12, 16 };
    const unsigned minf = (filter >> 16) & 7u, magf = (filter >> 24) & 7u;
    RsxSamplerPlan p;
    p.min_lin = minf == 2u || minf == 4u || minf == 6u || minf == 7u;
    p.mip_lin = minf == 5u || minf == 6u || minf == 7u;
    p.mag_lin = magf == 2u || magf == 4u;
    unsigned want = aniso_tab[(ctrl0 >> 4) & 7u];
    if (des_aniso && rsx_sampler_min_has_mip(minf)) want = des_aniso;
    p.use_aniso = want > 1u && p.min_lin && p.mag_lin;
    p.max_aniso = p.use_aniso ? want : 1u;
    return p;
}

/* Sampler key bit (rsx_d3d12_backend.c vp_sampler): WRAP on U and V becomes CLAMP in rsx_sampler_desc.
 * Outside the mask of the address bits (0x000F0F0F), so it never collides with a guest address. */
#define RSX_SAMPLER_KEY_CLAMP2D 0x80000000u

/* Key bit for a 2D sprite sampler (rsx_sprite2d_draw): the DES_ANISO override is not applied to it.
 * Outside the address-bit mask 0x000F0F0F, and distinct from RSX_SAMPLER_KEY_CLAMP2D. */
#define RSX_SAMPLER_KEY_SPRITE2D 0x40000000u

/* DES_ANISO value a sampler gets. 2D sprite samplers (logo, HUD, UI) get 0 (no override): the guest's
 * own TEXTURE_CONTROL0 request still applies, as on any single-level sampler. */
static inline unsigned rsx_sampler_des_aniso_for(unsigned key0, unsigned des_aniso)
{
    return (key0 & RSX_SAMPLER_KEY_SPRITE2D) ? 0u : des_aniso;
}

/* 2D sprite sampler that needs CLAMP, not WRAP: the draw is a 2D sprite (rsx_sprite2d_draw), the
 * texture is 2D (not cube, not 3D), and the internal resolution is above 1x. Bilinear filtering at a
 * magnified sprite's border then samples the texel on the far side of the texture when the address
 * mode is WRAP: that is the 1-px line at the border. Mip chains do not exempt a sprite. 3D and cube
 * samplers are never changed, and at 1x nothing changes. */
static inline int rsx_sampler_quad2d_clamp(unsigned spr2d, unsigned dim, int cube, float scale)
{
    return spr2d && !cube && dim == 2u && scale > 1.0f;
}

/* 2D screen-space draw, as seen by the sampler: an explicit quad (RSX_PRIM_QUADS), or a small draw
 * (at most 6 vertices: a 4-vertex strip quad or a 6-vertex tri pair) with no depth test (zs_key bit 0
 * clear) that writes a single colour target (multi_rt: any MRT target set, or no colour target at
 * all). The render-target offset does not matter: the startup logo draws into an offscreen surface
 * at 0x7A0000 as well as the backbuffer. Depth-tested geometry, MRT, and bigger draws never match. */
static inline unsigned rsx_sprite2d_draw(unsigned quad2d, unsigned vertex_count,
                                         unsigned long long zs_key, unsigned multi_rt)
{
    return quad2d || (!multi_rt && vertex_count <= 6u && !(zs_key & 1ull));
}
#endif
