/* rsx_dds.h -- zero-dependency DDS parser for the HD texture pack loader (DES_TEXPACK).
 *
 * Parses a DDS file already in memory. Accepts:
 *   - legacy FourCC DXT1 / DXT3 / DXT5          -> BC1 / BC2 / BC3 (UNORM)
 *   - DX10 header (DXGI_FORMAT) BC1/BC2/BC3     -> BC1 / BC2 / BC3 (UNORM)
 *   - DX10 BC7_UNORM and BC7_UNORM_SRGB         -> BC7 (sRGB flag reported, not applied)
 *   - DX10 R8G8B8A8_UNORM and B8G8R8A8_UNORM    -> RGBA8 / BGRA8
 *   - legacy uncompressed 32-bit RGBA / BGRA masks
 * Every size is validated before use: magic, DDS_HEADER size 124, DX10 header size 20 (and only
 * when the FourCC says DX10), 1..8192 in each dimension, a mip count that fits the dimensions,
 * a 2D (non-array) texture, and a file long enough for the whole mip chain. Overflow is checked
 * in 64 bits. Nothing here allocates or does I/O, so it runs the same on the host harness and
 * on the Xbox render thread.
 *
 * Layout (all little-endian), offsets from the start of the file:
 *    0  "DDS "            4  dwSize (=124)       8  dwFlags      12  dwHeight
 *   16  dwWidth          20  pitchOrLinearSize  24  dwDepth      28  dwMipMapCount
 *   76  DDS_PIXELFORMAT (dwSize=32 @76, dwFlags @80, dwFourCC @84, dwRGBBitCount @88,
 *                        masks R/G/B/A @92/96/100/104)
 *  108  dwCaps          128  DX10 header (20 bytes, only when FourCC == "DX10")
 *  data starts at 128, or 148 after a DX10 header.
 */
#ifndef RSX_DDS_H
#define RSX_DDS_H

#include <stddef.h>
#include <stdint.h>

#define RSX_DDS_MAX_DIM 8192u

typedef enum {
    RSX_DDS_FMT_NONE = 0,
    RSX_DDS_FMT_BC1,
    RSX_DDS_FMT_BC2,
    RSX_DDS_FMT_BC3,
    RSX_DDS_FMT_BC7,
    RSX_DDS_FMT_RGBA8,
    RSX_DDS_FMT_BGRA8
} rsx_dds_format;

/* Error codes (negative). 0 = OK. */
#define RSX_DDS_OK            0
#define RSX_DDS_E_ARGS       -1   /* NULL buffer or output */
#define RSX_DDS_E_SHORT      -2   /* file shorter than its headers */
#define RSX_DDS_E_MAGIC      -3   /* not "DDS " */
#define RSX_DDS_E_HEADER     -4   /* DDS_HEADER size != 124 */
#define RSX_DDS_E_DIMS       -5   /* zero or > 8192 in a dimension */
#define RSX_DDS_E_MIPS       -6   /* mip count does not fit the dimensions */
#define RSX_DDS_E_FORMAT     -7   /* format not supported */
#define RSX_DDS_E_DIMENSION  -8   /* DX10 resource is not a 2D texture, or is an array */
#define RSX_DDS_E_TRUNCATED  -9   /* mip chain runs past the end of the file */
#define RSX_DDS_E_OVERFLOW  -10   /* size arithmetic overflowed */

typedef struct {
    rsx_dds_format format;
    uint32_t width, height;
    uint32_t mips;             /* >= 1 */
    int      srgb;             /* BC7_UNORM_SRGB declared (not applied by the loader) */
    size_t   data_offset;      /* first byte of mip 0 */
    uint32_t bytes_per_block;  /* 8 (BC1) or 16 (BC2/BC3/BC7); 0 for uncompressed */
    uint32_t bytes_per_texel;  /* 4 for RGBA8/BGRA8; 0 for compressed */
    uint32_t row_pitch0;       /* bytes per row of mip 0 (block row for BC) */
    uint32_t rows0;            /* rows of mip 0 (block rows for BC) */
    uint64_t data_bytes;       /* total bytes of the whole mip chain */
} rsx_dds_info;

static inline uint32_t rsx_dds_u32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Row pitch and row count of one mip level of a validated DDS. Returns 0 on success. */
static inline int rsx_dds_level(const rsx_dds_info* in, uint32_t level,
                                uint32_t* row_pitch, uint32_t* rows, uint64_t* bytes)
{
    uint32_t w = in->width, h = in->height;
    for (uint32_t i = 0; i < level; i++) {
        if (w > 1) w >>= 1;
        if (h > 1) h >>= 1;
    }
    uint32_t rp, rw;
    if (in->bytes_per_block) {
        rw = (w + 3u) / 4u;
        rp = rw * in->bytes_per_block;
        *rows = (h + 3u) / 4u;
    } else {
        rp = w * in->bytes_per_texel;
        *rows = h;
    }
    *row_pitch = rp;
    *bytes = (uint64_t)rp * (*rows);
    return 0;
}

/* Parse and validate. On success fills *out; on failure *out is zeroed. */
static inline int rsx_dds_parse(const uint8_t* buf, size_t len, rsx_dds_info* out)
{
    if (!out) return RSX_DDS_E_ARGS;
    out->format = RSX_DDS_FMT_NONE;
    out->width = out->height = out->mips = 0;
    out->srgb = 0; out->data_offset = 0; out->bytes_per_block = 0;
    out->bytes_per_texel = 0; out->row_pitch0 = 0; out->rows0 = 0; out->data_bytes = 0;
    if (!buf) return RSX_DDS_E_ARGS;
    if (len < 128) return RSX_DDS_E_SHORT;
    if (buf[0] != 'D' || buf[1] != 'D' || buf[2] != 'S' || buf[3] != ' ') return RSX_DDS_E_MAGIC;
    if (rsx_dds_u32(buf + 4) != 124u) return RSX_DDS_E_HEADER;
    const uint32_t flags = rsx_dds_u32(buf + 8);
    const uint32_t height = rsx_dds_u32(buf + 12);
    const uint32_t width  = rsx_dds_u32(buf + 16);
    uint32_t mips = rsx_dds_u32(buf + 28);
    if (rsx_dds_u32(buf + 76) != 32u) return RSX_DDS_E_HEADER;          /* DDS_PIXELFORMAT.dwSize */
    const uint32_t pfflags = rsx_dds_u32(buf + 80);
    const uint32_t fourcc  = rsx_dds_u32(buf + 84);
    const uint32_t rgbbits = rsx_dds_u32(buf + 88);
    const uint32_t mR = rsx_dds_u32(buf + 92), mG = rsx_dds_u32(buf + 96);
    const uint32_t mB = rsx_dds_u32(buf + 100), mA = rsx_dds_u32(buf + 104);
    (void)flags;

    if (width == 0 || height == 0 || width > RSX_DDS_MAX_DIM || height > RSX_DDS_MAX_DIM)
        return RSX_DDS_E_DIMS;
    /* Mip count: 0 or 1 both mean "base level only" (the flag is optional). Otherwise it must
     * not exceed the chain length for the larger dimension. */
    uint32_t maxdim = width > height ? width : height;
    uint32_t chain = 1;
    while ((maxdim >> chain) != 0) chain++;             /* floor(log2(maxdim)) + 1 */
    if (mips == 0) mips = 1;
    if (mips > chain) return RSX_DDS_E_MIPS;

    size_t data = 128;
    rsx_dds_format fmt = RSX_DDS_FMT_NONE;
    int srgb = 0;
    uint32_t bpb = 0, bpt = 0;
    if (pfflags & 0x4u) {                                /* DDPF_FOURCC */
        if (fourcc == 0x30315844u) {                     /* "DX10" */
            if (len < 148) return RSX_DDS_E_SHORT;
            const uint32_t dxgi = rsx_dds_u32(buf + 128);
            const uint32_t dim  = rsx_dds_u32(buf + 132);
            const uint32_t arr  = rsx_dds_u32(buf + 140);
            if (dim != 3u || arr != 1u) return RSX_DDS_E_DIMENSION;   /* 3 = TEXTURE2D, one element */
            data = 148;
            switch (dxgi) {
            case 71: fmt = RSX_DDS_FMT_BC1; bpb = 8;  break;    /* BC1_UNORM */
            case 74: fmt = RSX_DDS_FMT_BC2; bpb = 16; break;    /* BC2_UNORM */
            case 77: fmt = RSX_DDS_FMT_BC3; bpb = 16; break;    /* BC3_UNORM */
            case 98: fmt = RSX_DDS_FMT_BC7; bpb = 16; break;    /* BC7_UNORM */
            case 99: fmt = RSX_DDS_FMT_BC7; bpb = 16; srgb = 1; break;   /* BC7_UNORM_SRGB */
            case 28: fmt = RSX_DDS_FMT_RGBA8; bpt = 4; break;   /* R8G8B8A8_UNORM */
            case 87: fmt = RSX_DDS_FMT_BGRA8; bpt = 4; break;   /* B8G8R8A8_UNORM */
            default: return RSX_DDS_E_FORMAT;
            }
        } else if (fourcc == 0x31545844u) {              /* "DXT1" */
            fmt = RSX_DDS_FMT_BC1; bpb = 8;
        } else if (fourcc == 0x33545844u) {              /* "DXT3" */
            fmt = RSX_DDS_FMT_BC2; bpb = 16;
        } else if (fourcc == 0x35545844u) {              /* "DXT5" */
            fmt = RSX_DDS_FMT_BC3; bpb = 16;
        } else {
            return RSX_DDS_E_FORMAT;
        }
    } else if ((pfflags & 0x40u) && rgbbits == 32u) {    /* DDPF_RGB, 32-bit */
        if (mR == 0x000000FFu && mG == 0x0000FF00u && mB == 0x00FF0000u) { fmt = RSX_DDS_FMT_RGBA8; bpt = 4; }
        else if (mB == 0x000000FFu && mG == 0x0000FF00u && mR == 0x00FF0000u) { fmt = RSX_DDS_FMT_BGRA8; bpt = 4; }
        else return RSX_DDS_E_FORMAT;
        (void)mA;
    } else {
        return RSX_DDS_E_FORMAT;
    }

    out->format = fmt;
    out->width = width; out->height = height; out->mips = mips; out->srgb = srgb;
    out->bytes_per_block = bpb; out->bytes_per_texel = bpt;
    out->data_offset = data;

    /* Whole mip chain must fit in the file. */
    uint64_t total = 0;
    for (uint32_t l = 0; l < mips; l++) {
        uint32_t rp, rows; uint64_t bytes;
        rsx_dds_level(out, l, &rp, &rows, &bytes);
        if (total > UINT64_MAX - bytes) return RSX_DDS_E_OVERFLOW;
        total += bytes;
    }
    if ((uint64_t)len < (uint64_t)data || (uint64_t)len - data < total) {
        *out = (rsx_dds_info){0};
        return RSX_DDS_E_TRUNCATED;
    }
    out->data_bytes = total;
    {
        uint32_t rp, rows; uint64_t bytes;
        rsx_dds_level(out, 0, &rp, &rows, &bytes);
        out->row_pitch0 = rp; out->rows0 = rows;
    }
    return RSX_DDS_OK;
}

#endif /* RSX_DDS_H */
