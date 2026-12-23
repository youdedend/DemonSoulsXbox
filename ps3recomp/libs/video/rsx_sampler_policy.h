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

#endif
