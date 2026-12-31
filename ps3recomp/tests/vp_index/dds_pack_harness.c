/* Host ASan/UBSan check for the HD texture pack rules (rsx_dds.h, rsx_texpack.h).
 * Build & run (not part of CMake):
 *   gcc -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -Ips3recomp/libs/video -o dds_pack_harness ps3recomp/tests/vp_index/dds_pack_harness.c && ./dds_pack_harness
 * Checks: valid BC1 / BC3 / DX10 BC7 (linear and sRGB) / DX10 RGBA8 / DX10 BGRA8 / legacy RGBA and
 * BGRA masks; mip chains and row pitches (including 5x3 and 1x1 edges); the 8192 limit (accepted at
 * the limit, refused one past it); corrupt magic, header size, dimensions, mip count, unsupported
 * formats, non-2D and array DX10 resources, truncated files; a 20,000-round mutation fuzz (must never
 * crash, must always return a known code); the <hash16>.dds name rule; index sort/dedupe/lookup;
 * the VRAM budget (fit, exact fit, overflow) and DES_TEXPACK_MB parsing. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "rsx_dds.h"
#include "rsx_texpack.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void put32(uint8_t* p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }

/* Build a DDS in `buf` (capacity cap) with a FourCC or DX10 header; returns total size.
 * fourcc == 0 with masks != 0 builds a legacy 32-bit RGB file. */
static size_t build_dds(uint8_t* buf, size_t cap, uint32_t w, uint32_t h, uint32_t mips,
                        uint32_t fourcc, int dx10, uint32_t dxgi, uint32_t arr,
                        const uint32_t masks[4], size_t payload_extra)
{
    memset(buf, 0, cap);
    memcpy(buf, "DDS ", 4);
    put32(buf + 4, 124);
    put32(buf + 8, 0x1007);
    put32(buf + 12, h); put32(buf + 16, w);
    put32(buf + 28, mips);
    put32(buf + 76, 32);
    if (masks) {
        put32(buf + 80, 0x41);      /* DDPF_RGB | ALPHAPIXELS */
        put32(buf + 88, 32);
        put32(buf + 92, masks[0]); put32(buf + 96, masks[1]);
        put32(buf + 100, masks[2]); put32(buf + 104, masks[3]);
    } else {
        put32(buf + 80, 0x4);       /* DDPF_FOURCC */
        put32(buf + 84, fourcc);
    }
    put32(buf + 108, 0x1000);
    size_t off = 128;
    if (dx10) {
        put32(buf + 128, dxgi); put32(buf + 132, 3); put32(buf + 136, 0);
        put32(buf + 140, arr); put32(buf + 144, 0);
        off = 148;
    }
    /* whole chain */
    uint64_t total = 0;
    for (uint32_t l = 0; l < (mips ? mips : 1); l++) {
        uint32_t ww = w, hh = h;
        for (uint32_t i = 0; i < l; i++) { if (ww > 1) ww >>= 1; if (hh > 1) hh >>= 1; }
        total += (uint64_t)((ww + 3) / 4) * ((hh + 3) / 4) * 16u;
    }
    (void)total;
    return off + payload_extra;
}

/* fill a buffer with a deterministic pattern */
static void pattern(uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(i * 37u + 11u); }

/* exact byte count of a whole chain for a given format (independent of rsx_dds_level) */
static uint64_t chain_bytes(uint32_t w, uint32_t h, uint32_t mips, uint32_t block_bytes, uint32_t texel)
{
    uint64_t t = 0;
    for (uint32_t l = 0; l < mips; l++) {
        uint32_t ww = w, hh = h;
        for (uint32_t i = 0; i < l; i++) { if (ww > 1) ww >>= 1; if (hh > 1) hh >>= 1; }
        if (block_bytes) t += (uint64_t)((ww + 3) / 4) * ((hh + 3) / 4) * block_bytes;
        else t += (uint64_t)ww * hh * texel;
    }
    return t;
}

#define CAP (9u * 1024u * 1024u)
static uint8_t* g_buf;

static int parse_built(size_t total, rsx_dds_info* info, size_t dataLen)
{
    return rsx_dds_parse(g_buf, total + dataLen, info);
}

int main(void)
{
    g_buf = (uint8_t*)malloc(CAP);
    if (!g_buf) return 2;
    rsx_dds_info in;

    /* valid BC1 64x64, single mip: 16x16 blocks * 8 bytes = 2048 */
    {
        uint64_t need = chain_bytes(64, 64, 1, 8, 0);
        size_t tot = build_dds(g_buf, CAP, 64, 64, 1, 0x31545844u, 0, 0, 0, NULL, (size_t)need);
        pattern(g_buf + 128, (size_t)need);
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_OK);
        CHECK(in.format == RSX_DDS_FMT_BC1 && in.width == 64 && in.height == 64 && in.mips == 1);
        CHECK(in.bytes_per_block == 8 && in.row_pitch0 == 128 && in.rows0 == 16);
        CHECK(in.data_bytes == need && in.data_offset == 128);
        CHECK(!in.srgb);
    }
    /* valid BC3 (DXT5) 128x64 with a full mip chain 128x64 -> 1x1 (8 levels) */
    {
        uint64_t need = chain_bytes(128, 64, 8, 16, 0);
        size_t tot = build_dds(g_buf, CAP, 128, 64, 8, 0x35545844u, 0, 0, 0, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK);
        CHECK(in.format == RSX_DDS_FMT_BC3 && in.mips == 8 && in.data_bytes == need);
        CHECK(in.row_pitch0 == 32 * 16 && in.rows0 == 16);
    }
    /* DXT3 (BC2) */
    {
        uint64_t need = chain_bytes(16, 16, 1, 16, 0);
        size_t tot = build_dds(g_buf, CAP, 16, 16, 1, 0x33545844u, 0, 0, 0, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK && in.format == RSX_DDS_FMT_BC2);
    }
    /* DX10 BC7_UNORM 256x256, 9 mips (256 -> 1) */
    {
        uint64_t need = chain_bytes(256, 256, 9, 16, 0);
        size_t tot = build_dds(g_buf, CAP, 256, 256, 9, 0x30315844u, 1, 98, 1, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK);
        CHECK(in.format == RSX_DDS_FMT_BC7 && in.srgb == 0 && in.mips == 9 && in.data_bytes == need);
        CHECK(in.data_offset == 148);
    }
    /* DX10 BC7_UNORM_SRGB, same geometry: flag reported */
    {
        uint64_t need = chain_bytes(64, 64, 1, 16, 0);
        size_t tot = build_dds(g_buf, CAP, 64, 64, 1, 0x30315844u, 1, 99, 1, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK && in.format == RSX_DDS_FMT_BC7 && in.srgb == 1);
    }
    /* DX10 R8G8B8A8_UNORM 100x50 (not multiple of 4): row pitch 400, rows 50 */
    {
        uint64_t need = chain_bytes(100, 50, 1, 0, 4);
        size_t tot = build_dds(g_buf, CAP, 100, 50, 1, 0x30315844u, 1, 28, 1, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK);
        CHECK(in.format == RSX_DDS_FMT_RGBA8 && in.bytes_per_texel == 4 && in.row_pitch0 == 400 && in.rows0 == 50);
    }
    /* DX10 B8G8R8A8_UNORM 2x2 with 2 mips */
    {
        uint64_t need = chain_bytes(2, 2, 2, 0, 4);
        size_t tot = build_dds(g_buf, CAP, 2, 2, 2, 0x30315844u, 1, 87, 1, NULL, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK && in.format == RSX_DDS_FMT_BGRA8 && in.data_bytes == 20);
    }
    /* legacy 32-bit masks: RGBA and BGRA */
    {
        const uint32_t rgba[4] = {0x000000FFu, 0x0000FF00u, 0x00FF0000u, 0xFF000000u};
        const uint32_t bgra[4] = {0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u};
        uint64_t need = chain_bytes(8, 8, 1, 0, 4);
        size_t tot = build_dds(g_buf, CAP, 8, 8, 1, 0, 0, 0, 0, rgba, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK && in.format == RSX_DDS_FMT_RGBA8);
        tot = build_dds(g_buf, CAP, 8, 8, 1, 0, 0, 0, 0, bgra, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_OK && in.format == RSX_DDS_FMT_BGRA8);
        const uint32_t odd[4] = {0xFF00u, 0xFFu, 0xFF0000u, 0xFF000000u};   /* R/G swapped: not RGBA or BGRA */
        tot = build_dds(g_buf, CAP, 8, 8, 1, 0, 0, 0, 0, odd, (size_t)need);
        CHECK(parse_built(tot, &in, (size_t)need) == RSX_DDS_E_FORMAT);
    }
    /* mip sizes at the edges: 5x3 and 1x1 */
    {
        rsx_dds_info t = {0};
        t.format = RSX_DDS_FMT_RGBA8; t.width = 5; t.height = 3; t.mips = 3; t.bytes_per_texel = 4;
        uint32_t rp, rows; uint64_t by;
        rsx_dds_level(&t, 0, &rp, &rows, &by); CHECK(rp == 20 && rows == 3 && by == 60);
        rsx_dds_level(&t, 1, &rp, &rows, &by); CHECK(rp == 8 && rows == 1 && by == 8);     /* 2x1 */
        rsx_dds_level(&t, 2, &rp, &rows, &by); CHECK(rp == 4 && rows == 1 && by == 4);     /* 1x1 */
        rsx_dds_info b = {0};
        b.format = RSX_DDS_FMT_BC1; b.width = 1; b.height = 1; b.mips = 1; b.bytes_per_block = 8;
        rsx_dds_level(&b, 0, &rp, &rows, &by); CHECK(rp == 8 && rows == 1 && by == 8);     /* one block */
    }
    /* 8192 is the limit: accepted at the limit, refused one past it */
    {
        uint64_t need = chain_bytes(8192, 8192, 1, 8, 0);   /* 32 MiB: exceeds CAP, so build a header only */
        (void)need;
        /* header-only probe: a file that is too short must be TRUNCATED, not DIMS */
        uint8_t hdr[148];
        memset(hdr, 0, sizeof hdr);
        memcpy(hdr, "DDS ", 4); put32(hdr + 4, 124); put32(hdr + 12, 8192); put32(hdr + 16, 8192);
        put32(hdr + 28, 1); put32(hdr + 76, 32); put32(hdr + 80, 4); put32(hdr + 84, 0x31545844u);
        CHECK(rsx_dds_parse(hdr, sizeof hdr, &in) == RSX_DDS_E_TRUNCATED);
        put32(hdr + 12, 8193);
        CHECK(rsx_dds_parse(hdr, sizeof hdr, &in) == RSX_DDS_E_DIMS);
        put32(hdr + 12, 8192); put32(hdr + 16, 8193);
        CHECK(rsx_dds_parse(hdr, sizeof hdr, &in) == RSX_DDS_E_DIMS);
        put32(hdr + 16, 0);
        CHECK(rsx_dds_parse(hdr, sizeof hdr, &in) == RSX_DDS_E_DIMS);
    }
    /* a real 8192x8192 BC1 (32 MiB, one mip) parses at the limit */
    {
        size_t big = (size_t)(8192u / 4u) * (8192u / 4u) * 8u;     /* 33554432 */
        uint8_t* b = (uint8_t*)malloc(128 + big);
        if (b) {
            memset(b, 0, 128);
            memcpy(b, "DDS ", 4); put32(b + 4, 124); put32(b + 12, 8192); put32(b + 16, 8192);
            put32(b + 28, 1); put32(b + 76, 32); put32(b + 80, 4); put32(b + 84, 0x31545844u);
            memset(b + 128, 0, big);
            CHECK(rsx_dds_parse(b, 128 + big, &in) == RSX_DDS_OK && in.width == 8192 && in.height == 8192);
            CHECK(rsx_dds_parse(b, 128 + big - 1, &in) == RSX_DDS_E_TRUNCATED);   /* one byte short */
            free(b);
        }
    }
    /* corrupt headers */
    {
        uint64_t need = chain_bytes(64, 64, 1, 8, 0);
        size_t tot = build_dds(g_buf, CAP, 64, 64, 1, 0x31545844u, 0, 0, 0, NULL, (size_t)need);
        pattern(g_buf + 128, (size_t)need);
        uint8_t save[4];
        memcpy(save, g_buf, 4);
        g_buf[0] = 'X';
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_MAGIC);
        memcpy(g_buf, save, 4);
        put32(g_buf + 4, 123);
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_HEADER);
        put32(g_buf + 4, 124);
        put32(g_buf + 76, 31);
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_HEADER);
        put32(g_buf + 76, 32);
        put32(g_buf + 16, 0);
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_DIMS);
        put32(g_buf + 16, 64);
        put32(g_buf + 28, 9);                /* 64x64 holds 7 levels: 9 does not fit */
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_MIPS);
        put32(g_buf + 28, 1);
        put32(g_buf + 84, 0x41424344u);     /* unknown FourCC */
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_E_FORMAT);
        put32(g_buf + 84, 0x31545844u);
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_OK);
        /* truncated: one byte short of the chain */
        CHECK(parse_built(tot, &in, 0) == RSX_DDS_OK);
        CHECK(rsx_dds_parse(g_buf, 128 + need - 1, &in) == RSX_DDS_E_TRUNCATED);
        CHECK(rsx_dds_parse(g_buf, 127, &in) == RSX_DDS_E_SHORT);
        CHECK(rsx_dds_parse(g_buf, 0, &in) == RSX_DDS_E_SHORT);
        CHECK(rsx_dds_parse(NULL, 200, &in) == RSX_DDS_E_ARGS);
        CHECK(rsx_dds_parse(g_buf, 200, NULL) == RSX_DDS_E_ARGS);
        /* DX10 header that is cut short */
        size_t t2 = build_dds(g_buf, CAP, 4, 4, 1, 0x30315844u, 1, 71, 1, NULL, 8);
        CHECK(rsx_dds_parse(g_buf, 140, &in) == RSX_DDS_E_SHORT);
        CHECK(parse_built(t2, &in, 8) == RSX_DDS_OK);
        /* DX10 non-2D and array resources */
        size_t t3 = build_dds(g_buf, CAP, 4, 4, 1, 0x30315844u, 1, 71, 1, NULL, 8);
        put32(g_buf + 132, 2);
        CHECK(parse_built(t3, &in, 8) == RSX_DDS_E_DIMENSION);
        put32(g_buf + 132, 3); put32(g_buf + 140, 2);
        CHECK(parse_built(t3, &in, 8) == RSX_DDS_E_DIMENSION);
        put32(g_buf + 140, 0);
        CHECK(parse_built(t3, &in, 8) == RSX_DDS_E_DIMENSION);
        /* DX10 unsupported DXGI format */
        size_t t4 = build_dds(g_buf, CAP, 4, 4, 1, 0x30315844u, 1, 10, 1, NULL, 8);
        CHECK(parse_built(t4, &in, 8) == RSX_DDS_E_FORMAT);
    }
    /* mutation fuzz: random bytes over a valid BC3 header and payload; never crash, always a known code */
    {
        uint64_t need = chain_bytes(32, 32, 6, 16, 0);
        size_t tot = build_dds(g_buf, CAP, 32, 32, 6, 0x35545844u, 0, 0, 0, NULL, (size_t)need);
        pattern(g_buf + 128, (size_t)need);
        uint8_t* base = (uint8_t*)malloc(tot + (size_t)need);
        if (base) {
            memcpy(base, g_buf, tot + (size_t)need);
            srand(12345);
            int bad = 0;
            for (int it = 0; it < 20000; it++) {
                memcpy(g_buf, base, tot + (size_t)need);
                int nm = 1 + rand() % 6;
                for (int m = 0; m < nm; m++) {
                    size_t pos = (size_t)rand() % (tot + (size_t)need);
                    g_buf[pos] = (uint8_t)rand();
                }
                size_t len = (size_t)rand() % (tot + (size_t)need + 16);
                if (len > tot + (size_t)need) len = tot + (size_t)need;
                rsx_dds_info fi;
                int rc = rsx_dds_parse(g_buf, len, &fi);
                if (!(rc == RSX_DDS_OK || (rc <= RSX_DDS_E_ARGS && rc >= RSX_DDS_E_OVERFLOW))) bad++;
                if (rc == RSX_DDS_OK && (fi.width == 0 || fi.width > RSX_DDS_MAX_DIM)) bad++;
            }
            CHECK(bad == 0);
            free(base);
        }
    }
    /* name rule: <16 hex>.dds, any ext case */
    {
        uint64_t h = 0;
        CHECK(rsx_texpack_name_hash("0123456789abcdef.dds", &h) && h == 0x0123456789abcdefull);
        CHECK(rsx_texpack_name_hash("FEDCBA9876543210.DDS", &h) && h == 0xFEDCBA9876543210ull);
        CHECK(!rsx_texpack_name_hash("0123456789abcdef.png", &h));
        CHECK(!rsx_texpack_name_hash("0123456789abcdeg.dds", &h));
        CHECK(!rsx_texpack_name_hash("0123456789abcde.dds", &h));
        CHECK(!rsx_texpack_name_hash("0123456789abcdef.dd", &h));
        CHECK(!rsx_texpack_name_hash(NULL, &h));
    }
    /* hash: deterministic; changes with bytes, dims and format; empty input is defined */
    {
        uint8_t a[64], b[64];
        for (int i = 0; i < 64; i++) { a[i] = (uint8_t)i; b[i] = (uint8_t)i; }
        uint64_t h1 = rsx_texpack_hash(a, 64, 4, 4, 1);
        CHECK(h1 == rsx_texpack_hash(b, 64, 4, 4, 1));
        b[63] ^= 1;
        CHECK(h1 != rsx_texpack_hash(b, 64, 4, 4, 1));
        b[63] ^= 1;
        CHECK(h1 != rsx_texpack_hash(a, 64, 8, 2, 1));
        CHECK(h1 != rsx_texpack_hash(a, 64, 4, 4, 2));
        CHECK(h1 != rsx_texpack_hash(a, 63, 4, 4, 1));
        (void)rsx_texpack_hash(a, 0, 0, 0, 0);
        CHECK(rsx_texpack_hash(a + 1, 7, 1, 1, 1) == rsx_texpack_hash(a + 1, 7, 1, 1, 1));  /* unaligned tail */
    }
    /* index: add, sort, dedupe, find */
    {
        rsx_texpack_index ix = {0};
        CHECK(rsx_texpack_index_add(&ix, 30) && rsx_texpack_index_add(&ix, 10) && rsx_texpack_index_add(&ix, 20));
        CHECK(rsx_texpack_index_add(&ix, 10));
        for (uint64_t k = 0; k < 1000; k++) CHECK(rsx_texpack_index_add(&ix, 1000 + k * 3));
        rsx_texpack_index_sort(&ix);
        CHECK(ix.n == 1003);
        CHECK(rsx_texpack_index_find(&ix, 10) && rsx_texpack_index_find(&ix, 20) && rsx_texpack_index_find(&ix, 30));
        CHECK(!rsx_texpack_index_find(&ix, 11) && !rsx_texpack_index_find(&ix, 0) && !rsx_texpack_index_find(&ix, ~0ull));
        CHECK(rsx_texpack_index_find(&ix, 1000 + 999 * 3) && !rsx_texpack_index_find(&ix, 1000 + 999 * 3 + 1));
        rsx_texpack_index_free(&ix);
        CHECK(ix.h == NULL && ix.n == 0);
        rsx_texpack_index empty = {0};
        rsx_texpack_index_sort(&empty);
        CHECK(!rsx_texpack_index_find(&empty, 5));
        rsx_texpack_index_free(&empty);
    }
    /* VRAM budget: exact fit, one over, overflow */
    {
        const uint64_t cap = 100;
        CHECK(rsx_texpack_budget_fits(0, 100, cap));
        CHECK(rsx_texpack_budget_fits(60, 40, cap));
        CHECK(!rsx_texpack_budget_fits(60, 41, cap));
        CHECK(!rsx_texpack_budget_fits(0, 101, cap));
        CHECK(!rsx_texpack_budget_fits(~0ull, 1, cap));
        CHECK(!rsx_texpack_budget_fits(1, ~0ull, cap));
        CHECK(!rsx_texpack_budget_fits(0, 1, 0));
    }
    /* DES_TEXPACK_MB parsing */
    {
        CHECK(rsx_texpack_cap_bytes(NULL) == 1024ull * 1048576ull);
        CHECK(rsx_texpack_cap_bytes("") == 1024ull * 1048576ull);
        CHECK(rsx_texpack_cap_bytes("abc") == 1024ull * 1048576ull);
        CHECK(rsx_texpack_cap_bytes("12x") == 1024ull * 1048576ull);
        CHECK(rsx_texpack_cap_bytes("512") == 512ull * 1048576ull);
        CHECK(rsx_texpack_cap_bytes("0") == 0);
        CHECK(rsx_texpack_cap_bytes("99999999999999999999") == (uint64_t)RSX_TEXPACK_MB_MAX * 1048576ull);
    }

    free(g_buf);
    printf("dds_pack_harness: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
