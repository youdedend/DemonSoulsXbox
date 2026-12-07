#version 450
// depth_as_color (rsx_vulkan_backend.c, vk_eng_depth_as_color): a depth target's
// texels as the bytes eng_zdepth_to_guest would store, the Metal backend's
// eng_depth_argb_fs / eng_depth_d16_fs. The value is round(d * (2^bits - 1))
// taken exactly, as the engine's double-precision store takes it: d = m * 2^-s
// with a 24-bit m, so d * (2^bits - 1) = (m * 2^bits - m) * 2^-s, rounded by
// adding half and shifting -- in 64 bits, carried here as two 32-bit words
// (Vulkan 1.0 does not promise shaderInt64).
//   mode 0: Z24S8 read as A8R8G8B8, into RGBA8: R = depth bits 15..8,
//           G = bits 7..0, B = 0 (the stencil byte), A = bits 23..16
//   mode 1: Z16 read as DEPTH16, into R16 unorm
layout(set = 0, binding = 0) uniform texture2D depth_tex;
layout(set = 0, binding = 1) uniform sampler point_smp;
layout(push_constant) uniform PC { uint mode; } pc;
layout(location = 0) out vec4 o_col;

uint depth_round(float d, uint bits)
{
    if (d >= 1.0) return (1u << bits) - 1u;
    if (!(d > 0.0)) return 0u;
    uint b = floatBitsToUint(d);
    uint e = (b >> 23) & 0xFFu;
    uint m = (b & 0x7FFFFFu) | (e != 0u ? 0x800000u : 0u);
    uint s = 150u - max(e, 1u);
    if (s >= 64u) return 0u;
    uint lo = m << bits, hi = m >> (32u - bits), c;   // (m << bits) - m
    lo = usubBorrow(lo, m, c); hi -= c;
    uint sh = s - 1u;                                  // + half
    lo = uaddCarry(lo, sh < 32u ? (1u << sh) : 0u, c);
    hi += c + (sh >= 32u ? (1u << (sh - 32u)) : 0u);
    if (s >= 32u) return hi >> (s - 32u);              // >> s
    return (lo >> s) | (hi << (32u - s));
}

void main()
{
    float d = texelFetch(sampler2D(depth_tex, point_smp), ivec2(gl_FragCoord.xy), 0).r;
    if (pc.mode == 0u) {
        uint v = depth_round(d, 24u);
        o_col = vec4(float((v >> 8) & 0xFFu), float(v & 0xFFu), 0.0, float(v >> 16)) / 255.0;
    } else {
        o_col = vec4(float(depth_round(d, 16u)) / 65535.0, 0.0, 0.0, 1.0);
    }
}
