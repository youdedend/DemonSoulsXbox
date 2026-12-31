/* Host test for the PS3 ISO reader (ppu_iso.h). No guest, no game data: every image is built in memory from
 * synthetic bytes, and the only keys are FIPS-197 / SP 800-38A vectors or a synthetic test key.
 * Build: cc -std=c11 -Wall -Wextra -Werror -I ps3recomp/runtime/ppu -fsanitize=address,undefined \
 *          ps3recomp/runtime/ppu/tests/test_ppu_iso.c -o test_ppu_iso
 * Also compiles as C++17 (include smoke): c++ -std=c++17 -Wall -Wextra -Werror -x c++ ... */
/* ppu_iso.h first: it defines _POSIX_C_SOURCE before any system header, which pread() needs in strict C11. */
#include "ppu_iso.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
static int passes = 0;
#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (cond) {                                                       \
            printf("PASS %s\n", msg);                                     \
            passes++;                                                     \
        } else {                                                          \
            printf("FAIL %s (line %d)\n", msg, __LINE__);                 \
            fails++;                                                      \
        }                                                                 \
    } while (0)

#define SEC 2048u

/* ---------------------------------------------------------------- little-endian writers */
static void t_le16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void t_le32(uint8_t* p, uint32_t v) {
    int i;
    for (i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void t_be32(uint8_t* p, uint32_t v) {
    int i;
    for (i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * (3 - i)));
}
static void t_le64(uint8_t* p, uint64_t v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* ---------------------------------------------------------------- AES and key handling */
static void hex_to_bytes(const char* hex, uint8_t* out, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static void test_aes(void) {
    static const char* kC1_key = "000102030405060708090a0b0c0d0e0f";
    static const char* kC1_pt = "00112233445566778899aabbccddeeff";
    static const char* kC1_ct = "69c4e0d86a7b0430d8cdb78070b4c55a";
    static const char* kB_key = "2b7e151628aed2a6abf7158809cf4f3c";
    static const char* kB_pt = "3243f6a8885a308d313198a2e0370734";
    static const char* kB_ct = "3925841d02dc09fbdc118597196a0b32";
    uint8_t key[16], pt[16], want[16], got[16], back[16], iv[16];
    ppu_iso_aes a;
    uint8_t blk[64], cbc_mid[64], cbc_back[64];
    size_t i;

    hex_to_bytes(kC1_key, key, 16);
    hex_to_bytes(kC1_pt, pt, 16);
    hex_to_bytes(kC1_ct, want, 16);
    CHECK(ppu_iso_aes_setup(&a, key) != 0, "aes: setup passes the FIPS self-test (C.1 key)");
    ppu_iso_aes_encrypt_block(&a, pt, got);
    CHECK(memcmp(got, want, 16) == 0, "aes: FIPS-197 C.1 AES-128 encrypt");
    ppu_iso_aes_decrypt_block(&a, want, back);
    CHECK(memcmp(back, pt, 16) == 0, "aes: FIPS-197 C.1 AES-128 decrypt");

    hex_to_bytes(kB_key, key, 16);
    hex_to_bytes(kB_pt, pt, 16);
    hex_to_bytes(kB_ct, want, 16);
    CHECK(ppu_iso_aes_setup(&a, key) != 0, "aes: setup passes the FIPS self-test (B key)");
    ppu_iso_aes_encrypt_block(&a, pt, got);
    CHECK(memcmp(got, want, 16) == 0, "aes: FIPS-197 Appendix B encrypt");

    /* SP 800-38A F.2.1 CBC-AES128, first block */
    hex_to_bytes("000102030405060708090a0b0c0d0e0f", iv, 16);
    hex_to_bytes("6bc1bee22e409f96e93d7e117393172a", pt, 16);
    hex_to_bytes("7649abac8119b246cee98e9b12e9197d", want, 16);
    ppu_iso_aes_cbc_encrypt(&a, iv, pt, got, 16);
    CHECK(memcmp(got, want, 16) == 0, "aes: SP 800-38A F.2.1 CBC encrypt (first block)");

    /* synthetic key round trip over a whole sector */
    for (i = 0; i < 16; i++) key[i] = (uint8_t)(0xA0 + i * 7);
    CHECK(ppu_iso_aes_setup(&a, key) != 0, "aes: setup passes with synthetic key");
    for (i = 0; i < 64; i++) blk[i] = (uint8_t)(i * 3 + 1);
    memset(iv, 0x42, 16);
    ppu_iso_aes_cbc_encrypt(&a, iv, blk, cbc_mid, 64);
    ppu_iso_aes_cbc_decrypt(&a, iv, cbc_mid, cbc_back, 64);
    CHECK(memcmp(cbc_back, blk, 64) == 0, "aes: CBC round trip, 64 bytes");

    /* sector IV = 12 zero bytes + BE32(lba). LBA 0x00220000 sits above 4 GiB in byte terms. */
    ppu_iso_sector_iv(0x00220000ull, iv);
    CHECK(iv[12] == 0x00 && iv[13] == 0x22 && iv[14] == 0x00 && iv[15] == 0x00 && memcmp(iv, "\0\0\0\0\0\0\0\0\0\0\0\0", 12) == 0,
          "aes: sector IV for LBA 0x00220000");
}

static void test_dkey(void) {
    uint8_t key[16], want[16], out[16];
    char hex[128];
    size_t i;
    for (i = 0; i < 16; i++) want[i] = (uint8_t)(0xA0 + i * 7);
    CHECK(ppu_iso_parse_dkey(want, 16, out) == PPU_ISO_OK && memcmp(out, want, 16) == 0, "dkey: 16 raw bytes");
    hex[0] = 0;
    for (i = 0; i < 16; i++) {
        char tmp[8];
        sprintf(tmp, "%02x%s", want[i], (i % 4 == 3) ? "\r\n" : " ");
        strcat(hex, tmp);
    }
    CHECK(ppu_iso_parse_dkey((const uint8_t*)hex, strlen(hex), key) == PPU_ISO_OK && memcmp(key, want, 16) == 0,
          "dkey: 32 hex digits with spaces and CRLF");
    CHECK(ppu_iso_parse_dkey((const uint8_t*)"0011223344556677889900aabbccddee0", 33, key) != PPU_ISO_OK,
          "dkey: 33 hex digits rejected");
    CHECK(ppu_iso_parse_dkey((const uint8_t*)"0011", 4, key) != PPU_ISO_OK, "dkey: short input rejected");
    CHECK(ppu_iso_parse_dkey(NULL, 0, key) != PPU_ISO_OK, "dkey: NULL input rejected");
}

/* ---------------------------------------------------------------- memory byte source */
typedef struct {
    uint8_t* buf;        /* first buf_size bytes of the disc */
    uint64_t buf_size;
    uint64_t virt_base;  /* bytes at or above this offset come from the synthetic pattern (virt mode) */
    uint64_t total;
    int virt;
    uint64_t max_off;    /* highest offset served, for the >4 GiB check */
} mem_src;

static const uint8_t kElfMagic_g[4] = {0x7f, 'E', 'L', 'F'};

static uint8_t virt_pattern(uint64_t off) { return (uint8_t)((off * 131u) ^ (off >> 8) ^ 0x5au); }

static int64_t mem_pread(void* user, uint64_t off, void* dst, size_t len) {
    mem_src* m = (mem_src*)user;
    uint8_t* d = (uint8_t*)dst;
    size_t i;
    if (len == 0) return 0;
    if (off > m->total || (uint64_t)len > m->total - off) return -1;
    if (off + len > m->max_off) m->max_off = off + len;
    for (i = 0; i < len; i++) {
        uint64_t o = off + i;
        if (o < m->buf_size) d[i] = m->buf[o];
        else if (m->virt && o >= m->virt_base) d[i] = (o - m->virt_base < 4) ? kElfMagic_g[o - m->virt_base] : virt_pattern(o);
        else d[i] = 0;
    }
    return (int64_t)len;
}

/* ---------------------------------------------------------------- ISO9660 / Joliet image */
static void t_iso_name(const char* ascii, int joliet, uint8_t* out, size_t* nlen) {
    size_t n = strlen(ascii), i;
    if (!joliet) {
        memcpy(out, ascii, n);
        *nlen = n;
        return;
    }
    for (i = 0; i < n; i++) {
        out[2 * i] = 0;
        out[2 * i + 1] = (uint8_t)ascii[i];
    }
    *nlen = 2 * n;
}

static size_t t_iso_rec(uint8_t* p, uint32_t lba, uint32_t size, int isdir, const uint8_t* name, size_t nlen) {
    size_t len = 33 + nlen;
    if (nlen % 2 == 0) len++;
    memset(p, 0, len);
    p[0] = (uint8_t)len;
    t_le32(p + 2, lba);
    t_be32(p + 6, lba);
    t_le32(p + 10, size);
    t_be32(p + 14, size);
    p[25] = isdir ? 2 : 0;
    t_le16(p + 28, 1);
    p[30] = 0;
    p[31] = 1;
    p[32] = (uint8_t)nlen;
    memcpy(p + 33, name, nlen);
    return len;
}

typedef struct {
    const char* name;
    uint32_t lba;
    uint32_t size;
    int isdir;
} t_ient;

static void t_iso_dir(uint8_t* sec, int joliet, uint32_t self_lba, uint32_t parent_lba, const t_ient* ents, int n) {
    uint8_t dot[1] = {0}, dotdot[1] = {1};
    size_t off = 0, nlen, i;
    uint8_t nb[256];
    off += t_iso_rec(sec + off, self_lba, SEC, 1, dot, 1);
    off += t_iso_rec(sec + off, parent_lba, SEC, 1, dotdot, 1);
    for (i = 0; i < (size_t)n; i++) {
        t_iso_name(ents[i].name, joliet, nb, &nlen);
        off += t_iso_rec(sec + off, ents[i].lba, ents[i].size, ents[i].isdir, nb, nlen);
    }
}

static void t_iso_root_rec(uint8_t* s, uint32_t root_lba) {
    uint8_t zero[1] = {0};
    t_iso_rec(s + 156, root_lba, SEC, 1, zero, 1);
}

/* Layout: 16 PVD (or SVD for Joliet at 17), 17 terminator, 18 root, 19 PS3_GAME, 20 USRDIR, 21 EBOOT, 22 HELLO. */
static uint8_t* build_iso(int joliet, size_t* out_len) {
    size_t total = 32 * SEC;
    uint8_t* img = (uint8_t*)calloc(1, total);
    uint8_t* s;
    uint32_t i;
    static const char kHello[] = "hello world";
    t_ient root[] = {{"PS3_GAME", 19, SEC, 1}, {"HELLO.TXT;1", 22, 11, 0}};
    t_ient game[] = {{"USRDIR", 20, SEC, 1}};
    t_ient usr[] = {{"EBOOT.BIN;1", 21, SEC, 0}};
    if (!img) return NULL;
    /* PVD */
    s = img + 16 * SEC;
    s[0] = 1;
    memcpy(s + 1, "CD001", 5);
    s[6] = 1;
    t_iso_root_rec(s, 18);
    if (joliet) {
        s = img + 17 * SEC;
        s[0] = 2;
        memcpy(s + 1, "CD001", 5);
        s[6] = 1;
        memcpy(s + 88, "%/E", 3);
        t_iso_root_rec(s, 18);
    } else {
        s = img + 17 * SEC;
        s[0] = 255;
        memcpy(s + 1, "CD001", 5);
        s[6] = 1;
    }
    t_iso_dir(img + 18 * SEC, joliet, 18, 18, root, 2);
    t_iso_dir(img + 19 * SEC, joliet, 19, 18, game, 1);
    t_iso_dir(img + 20 * SEC, joliet, 20, 19, usr, 1);
    /* EBOOT: ELF magic plus a pattern */
    s = img + 21 * SEC;
    for (i = 0; i < SEC; i++) s[i] = (uint8_t)(i * 5 + 9);
    s[0] = 0x7f;
    s[1] = 'E';
    s[2] = 'L';
    s[3] = 'F';
    memcpy(img + 22 * SEC, kHello, sizeof kHello - 1);
    *out_len = total;
    return img;
}

/* ---------------------------------------------------------------- UDF 2.50 image with a metadata partition */
#define UDF_P 64u          /* partition start (physical sector) */
#define UDF_TOTAL 480u     /* sectors */

/* Metadata-space lbn to physical sector. Extent A: lbn 0..15 at pos 10. Extent B: lbn 16..23 at pos 400. */
static uint32_t udf_mlbn(uint32_t lbn) { return lbn < 16 ? UDF_P + 10 + lbn : UDF_P + 400 + (lbn - 16); }
static uint8_t* udf_sec(uint8_t* img, uint32_t lba) { return img + (size_t)lba * SEC; }

static uint8_t* udf_fe(uint8_t* img, uint32_t lbn, uint32_t ftype, uint32_t adtype, uint64_t size) {
    uint8_t* s = udf_sec(img, udf_mlbn(lbn));
    t_le16(s, 261);
    t_le16(s + 2, 2);
    s[27] = (uint8_t)ftype;
    t_le16(s + 34, adtype);
    t_le64(s + 56, size);
    t_le32(s + 168, 0);
    return s;  /* caller writes L_AD at +172 and the ADs at +176 */
}

/* FID with a CS0 name. cs0 = 8 (one byte per char) or 16 (UTF-16BE). Returns the padded record length. */
static uint32_t udf_fid(uint8_t* p, uint8_t chars, uint32_t icb_lbn, uint16_t icb_pref, int cs0, const char* name) {
    uint8_t nb[256];
    size_t n = name ? strlen(name) : 0, i, lfi;
    uint32_t total;
    memset(p, 0, 80);
    t_le16(p, 257);
    t_le16(p + 2, 2);
    t_le16(p + 16, 1);
    p[18] = chars;
    if (n == 0) {
        lfi = 0;
    } else if (cs0 == 8) {
        nb[0] = 8;
        memcpy(nb + 1, name, n);
        lfi = 1 + n;
    } else {
        nb[0] = 16;
        for (i = 0; i < n; i++) {
            nb[1 + 2 * i] = 0;
            nb[2 + 2 * i] = (uint8_t)name[i];
        }
        lfi = 1 + 2 * n;
    }
    p[19] = (uint8_t)lfi;
    t_le32(p + 20, SEC);      /* ICB long_ad length */
    t_le32(p + 24, icb_lbn);
    t_le16(p + 28, icb_pref);
    t_le16(p + 36, 0);        /* L_IU */
    if (lfi) memcpy(p + 38, nb, lfi);
    total = (uint32_t)((38 + lfi + 3) & ~3u);
    return total;
}

static uint8_t* build_udf(size_t* out_len) {
    size_t total = (size_t)UDF_TOTAL * SEC;
    uint8_t* img = (uint8_t*)calloc(1, total);
    uint8_t* s;
    uint32_t i;
    uint32_t dsz;
    uint8_t* ad;
    if (!img) return NULL;

    /* AVDP at 256: VDS = 2 sectors at 32 */
    s = udf_sec(img, 256);
    t_le16(s, 2);
    t_le32(s + 16, 2 * SEC);
    t_le32(s + 20, 32);
    /* VDS: PD (tag 5) at 32, LVD (tag 6) at 33, terminator (tag 8) at 34 */
    s = udf_sec(img, 32);
    t_le16(s, 5);
    t_le32(s + 188, UDF_P);
    s = udf_sec(img, 33);
    t_le16(s, 6);
    t_le32(s + 252, 0);       /* FSD lbn (metadata space) */
    t_le16(s + 256, 1);       /* FSD partition map index: the metadata map */
    t_le32(s + 268, 2);       /* two partition maps */
    s[440] = 1;               /* type 1: physical */
    s[441] = 6;
    t_le16(s + 442, 0);
    t_le16(s + 444, 1);
    s[446] = 2;               /* type 2: metadata */
    s[447] = 64;
    memcpy(s + 451, "*UDF Metadata Partition", 23);
    t_le32(s + 446 + 40, 1);  /* metadata file ICB, partition-relative */
    s = udf_sec(img, 34);
    t_le16(s, 8);

    /* metadata file entry at UDF_P + 1 (tag 261, short ADs): extent A and extent B */
    s = udf_sec(img, UDF_P + 1);
    t_le16(s, 261);
    t_le16(s + 2, 2);
    s[27] = 250;
    t_le16(s + 34, 0);
    t_le64(s + 56, 24ull * SEC);
    t_le32(s + 168, 0);
    t_le32(s + 172, 16);
    t_le32(s + 176, 16 * SEC);
    t_le32(s + 180, 10);
    t_le32(s + 184, 8 * SEC);
    t_le32(s + 188, 400);

    /* FSD at metadata lbn 0 (tag 256), root ICB at lbn 1 in the metadata map */
    s = udf_sec(img, udf_mlbn(0));
    t_le16(s, 256);
    t_le32(s + 404, 1);
    t_le16(s + 408, 1);

    /* root directory: FE at lbn 1 (short AD), FIDs at lbn 2. Names: 8-bit CS0 */
    {
        uint8_t* data = udf_sec(img, udf_mlbn(2));
        uint32_t p = 0;
        p += udf_fid(data + p, 0x0A, 1, 1, 8, NULL);
        p += udf_fid(data + p, 0x02, 3, 1, 8, "PS3_GAME");
        p += udf_fid(data + p, 0x00, 12, 1, 8, "HELLO.TXT");
        dsz = p;
        s = udf_fe(img, 1, 4, 0, dsz);
        t_le32(s + 172, 8);
        t_le32(s + 176, dsz);
        t_le32(s + 180, 2);
    }

    /* PS3_GAME at lbn 3 (short AD to lbn 4). Child USRDIR uses 16-bit CS0 names */
    {
        uint8_t* data = udf_sec(img, udf_mlbn(4));
        uint32_t p = 0;
        p += udf_fid(data + p, 0x0A, 1, 1, 8, NULL);
        p += udf_fid(data + p, 0x02, 5, 1, 16, "USRDIR");
        dsz = p;
        s = udf_fe(img, 3, 4, 0, dsz);
        t_le32(s + 172, 8);
        t_le32(s + 176, dsz);
        t_le32(s + 180, 4);
    }

    /* USRDIR at lbn 5 (long AD to lbn 6). Children: EBOOT (8-bit), INLINE (8-bit), LONG (16-bit) */
    {
        uint8_t* data = udf_sec(img, udf_mlbn(6));
        uint32_t p = 0;
        p += udf_fid(data + p, 0x0A, 3, 1, 8, NULL);
        p += udf_fid(data + p, 0x00, 7, 1, 8, "EBOOT.BIN");
        p += udf_fid(data + p, 0x00, 9, 1, 8, "INLINE.TXT");
        p += udf_fid(data + p, 0x00, 10, 1, 16, "LONG.DAT");
        dsz = p;
        s = udf_fe(img, 5, 4, 1, dsz);
        t_le32(s + 172, 16);
        ad = s + 176;
        t_le32(ad, dsz);
        t_le32(ad + 4, 6);
        t_le16(ad + 8, 1);
    }

    /* EBOOT at lbn 7, short AD to lbn 16 (physical UDF_P + 400, encrypted in the encrypted variant) */
    s = udf_fe(img, 7, 5, 0, SEC);
    t_le32(s + 172, 8);
    t_le32(s + 176, SEC);
    t_le32(s + 180, 16);
    {
        uint8_t* e = udf_sec(img, udf_mlbn(16));
        for (i = 0; i < SEC; i++) e[i] = (uint8_t)(i * 11 + 3);
        e[0] = 0x7f;
        e[1] = 'E';
        e[2] = 'L';
        e[3] = 'F';
    }

    /* INLINE.TXT at lbn 9, immediate data (AD type 3) */
    s = udf_fe(img, 9, 5, 3, 10);
    t_le32(s + 172, 10);
    memcpy(s + 176, "inline-ok\n", 10);

    /* LONG.DAT at lbn 10, long AD to lbn 11 */
    s = udf_fe(img, 10, 5, 1, SEC);
    t_le32(s + 172, 16);
    ad = s + 176;
    t_le32(ad, SEC);
    t_le32(ad + 4, 11);
    t_le16(ad + 8, 1);
    {
        uint8_t* d = udf_sec(img, udf_mlbn(11));
        for (i = 0; i < SEC; i++) d[i] = (uint8_t)('L' + (i % 7));
    }

    /* HELLO.TXT at lbn 12, short AD to lbn 13 */
    s = udf_fe(img, 12, 5, 0, 11);
    t_le32(s + 172, 8);
    t_le32(s + 176, 11);
    t_le32(s + 180, 13);
    memcpy(udf_sec(img, udf_mlbn(13)), "hello world", 11);

    *out_len = total;
    return img;
}

/* Sets the sector-0 region table: one plain run [0, last]. */
static void set_region(uint8_t* img, uint32_t last) {
    t_be32(img, 1);
    t_be32(img + 8, 0);
    t_be32(img + 12, last);
}

/* ---------------------------------------------------------------- tests */
static void expect_file(const ppu_iso* iso, const char* path, uint64_t size, const char* msg) {
    const ppu_iso_entry* e = ppu_iso_find(iso, path);
    CHECK(e != NULL && !e->is_dir && e->size == size, msg);
}

static void test_iso9660(void) {
    size_t len = 0;
    uint8_t* img = build_iso(0, &len);
    mem_src m;
    ppu_iso iso;
    const ppu_iso_entry* e;
    const ppu_iso_entry* list[8];
    uint8_t buf[16];
    int st;
    size_t n;
    if (!img) { CHECK(0, "iso9660: alloc"); return; }
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, NULL);
    CHECK(st == PPU_ISO_OK, "iso9660: open plain PVD image");
    expect_file(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN", SEC, "iso9660: nested EBOOT.BIN found, ;1 stripped");
    e = ppu_iso_find(&iso, "/ps3_game/usrdir/eboot.bin");
    CHECK(e != NULL, "iso9660: lookup is case-insensitive");
    CHECK(ppu_iso_read(&iso, ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN"), 0, buf, 4) == 4 &&
              buf[0] == 0x7f && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F',
          "iso9660: EBOOT bytes read back");
    expect_file(&iso, "/HELLO.TXT", 11, "iso9660: root file HELLO.TXT");
    e = ppu_iso_find(&iso, "/HELLO.TXT");
    CHECK(e && ppu_iso_read(&iso, e, 0, buf, 11) == 11 && memcmp(buf, "hello world", 11) == 0,
          "iso9660: file contents read back");
    CHECK(ppu_iso_read(&iso, e, 9, buf, 8) == 2, "iso9660: read crossing EOF returns the bytes that exist");
    n = ppu_iso_list_dir(&iso, "/PS3_GAME", list, 8);
    CHECK(n == 1 && list[0] && strcmp(list[0]->path, "/PS3_GAME/USRDIR") == 0, "iso9660: list /PS3_GAME");
    CHECK(ppu_iso_find(&iso, "/NOPE") == NULL, "iso9660: missing path not found");
    CHECK(iso.encrypted == 0 && iso.need_key == 0 && iso.eboot_kind == PPU_ISO_EBOOT_ELF,
          "iso9660: plain image, ELF EBOOT, no key needed");
    ppu_iso_close(&iso);
    free(img);
}

static void test_joliet(void) {
    size_t len = 0;
    uint8_t* img = build_iso(1, &len);
    mem_src m;
    ppu_iso iso;
    int st;
    if (!img) { CHECK(0, "joliet: alloc"); return; }
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, NULL);
    CHECK(st == PPU_ISO_OK, "joliet: open image with a Joliet SVD");
    expect_file(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN", SEC, "joliet: UTF-16BE names decoded, ;1 stripped");
    expect_file(&iso, "/HELLO.TXT", 11, "joliet: root file found");
    ppu_iso_close(&iso);
    free(img);
}

static void test_udf(int want_encrypt_fs) {
    size_t len = 0;
    uint8_t* img = build_udf(&len);
    mem_src m;
    ppu_iso iso;
    const ppu_iso_entry* e;
    const ppu_iso_entry* list[8];
    uint8_t buf[2048];
    int st;
    size_t n;
    (void)want_encrypt_fs;
    if (!img) { CHECK(0, "udf: alloc"); return; }
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, NULL);
    CHECK(st == PPU_ISO_OK, "udf: open metadata-partition image");
    expect_file(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN", SEC, "udf: 8-bit CS0 names, short AD, EBOOT found");
    expect_file(&iso, "/PS3_GAME/USRDIR/LONG.DAT", SEC, "udf: 16-bit CS0 name, long AD");
    e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/INLINE.TXT");
    CHECK(e && e->inline_data && e->inline_len == 10 && memcmp(e->inline_data, "inline-ok\n", 10) == 0,
          "udf: immediate (inline) AD data copied");
    e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/INLINE.TXT");
    CHECK(e && ppu_iso_read(&iso, e, 0, buf, 10) == 10 && memcmp(buf, "inline-ok\n", 10) == 0,
          "udf: inline file reads back");
    e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/LONG.DAT");
    CHECK(e && ppu_iso_read(&iso, e, 0, buf, 7) == 7 && memcmp(buf, "LMNOPQR", 7) == 0,
          "udf: long-AD file reads back");
    expect_file(&iso, "/HELLO.TXT", 11, "udf: root file HELLO.TXT via short AD");
    e = ppu_iso_find(&iso, "/HELLO.TXT");
    CHECK(e && ppu_iso_read(&iso, e, 0, buf, 11) == 11 && memcmp(buf, "hello world", 11) == 0,
          "udf: HELLO.TXT contents");
    n = ppu_iso_list_dir(&iso, "/PS3_GAME/USRDIR", list, 8);
    CHECK(n == 3, "udf: list USRDIR has 3 children (parent FID skipped)");
    e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
    CHECK(e && ppu_iso_read(&iso, e, 0, buf, 4) == 4 && buf[0] == 0x7f && buf[1] == 'E',
          "udf: EBOOT bytes read back via metadata partition");
    CHECK(iso.eboot_kind == PPU_ISO_EBOOT_ELF && iso.encrypted == 0, "udf: plain ELF EBOOT, no key needed");
    ppu_iso_close(&iso);
    free(img);
}

/* Encrypts sector lba in place with the key (same routine the reader uses in reverse). */
static void enc_sector(const ppu_iso_aes* a, uint8_t* img, uint64_t lba) {
    uint8_t tmp[SEC];
    ppu_iso_encrypt_sector(a, lba, img + (size_t)lba * SEC, tmp);
    memcpy(img + (size_t)lba * SEC, tmp, SEC);
}

static void test_encrypted(void) {
    uint8_t key[16], bad[16], want[SEC];
    ppu_iso_aes a;
    size_t len = 0, i;
    uint8_t* base = build_udf(&len);
    uint8_t* img;
    mem_src m;
    ppu_iso iso;
    uint8_t buf[SEC];
    int st;
    if (!base) { CHECK(0, "enc: alloc"); return; }
    for (i = 0; i < 16; i++) key[i] = (uint8_t)(0xA0 + i * 7);
    memcpy(bad, key, 16);
    bad[5] ^= 0x01;
    ppu_iso_aes_setup(&a, key);
    memcpy(want, base + (size_t)(UDF_P + 400) * SEC, SEC);

    /* Variant 1: regions cover the file system; only the EBOOT data sector (lba 464) is encrypted. */
    img = (uint8_t*)malloc(len);
    memcpy(img, base, len);
    set_region(img, UDF_P + 399);
    enc_sector(&a, img, UDF_P + 400);
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, NULL);
    CHECK(st == PPU_ISO_ERR_NEED_KEY && iso.need_key == 1, "enc-regions: no key gives NEED_KEY");
    expect_file(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN", SEC, "enc-regions: tree still listable without a key");
    ppu_iso_close(&iso);

    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, bad);
    CHECK(st == PPU_ISO_ERR_BAD_KEY, "enc-regions: wrong key gives BAD_KEY");
    ppu_iso_close(&iso);

    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, key);
    CHECK(st == PPU_ISO_OK && iso.encrypted == 1, "enc-regions: right key opens encrypted image");
    {
        const ppu_iso_entry* e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
        CHECK(e && ppu_iso_read(&iso, e, 0, buf, SEC) == (int64_t)SEC && memcmp(buf, want, SEC) == 0,
              "enc-regions: EBOOT decrypts to the original bytes");
    }
    ppu_iso_close(&iso);
    free(img);

    /* Variant 2: the file system itself is encrypted (regions cover sector 0 only). With a key, the first
     * plain-mode tree build fails and the reader retries in encrypted mode. */
    img = (uint8_t*)malloc(len);
    memcpy(img, base, len);
    set_region(img, 15);
    for (i = 16; i < UDF_TOTAL; i++) enc_sector(&a, img, (uint64_t)i);
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, NULL);
    CHECK(st == PPU_ISO_ERR_NEED_KEY, "enc-fs: unreadable file system without a key gives NEED_KEY");
    ppu_iso_close(&iso);

    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, bad);
    CHECK(st == PPU_ISO_ERR_BAD_KEY, "enc-fs: wrong key gives BAD_KEY");
    ppu_iso_close(&iso);

    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = len;
    m.total = len;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, len, key);
    CHECK(st == PPU_ISO_OK, "enc-fs: right key opens via encrypted-mode retry");
    expect_file(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN", SEC, "enc-fs: encrypted-mode tree lists EBOOT");
    ppu_iso_close(&iso);
    free(img);
    free(base);
}

static int write_bytes(const char* path, const uint8_t* p, size_t n) {
    FILE* f = fopen(path, "wb");
    size_t w;
    if (!f) return 0;
    w = fwrite(p, 1, n, f);
    fclose(f);
    return w == n;
}

static void test_file_open(void) {
    static const char* kIso = "ppu_iso_selftest_enc.iso";
    static const char* kDkeyRaw = "ppu_iso_selftest_raw.iso";
    static const char* kDkeyHex = "ppu_iso_selftest_hex.iso";
    uint8_t key[16], *base, *img;
    ppu_iso_aes a;
    size_t len = 0, i;
    ppu_iso iso;
    int st;
    char hex[80];
    char tmp[8];
    for (i = 0; i < 16; i++) key[i] = (uint8_t)(0xA0 + i * 7);
    ppu_iso_aes_setup(&a, key);
    base = build_udf(&len);
    if (!base) { CHECK(0, "file: alloc"); return; }
    img = (uint8_t*)malloc(len);
    memcpy(img, base, len);
    set_region(img, UDF_P + 399);
    enc_sector(&a, img, UDF_P + 400);

    /* no .dkey beside the image: NEED_KEY */
    CHECK(write_bytes(kIso, img, len), "file: wrote encrypted image");
    st = ppu_iso_open_file(&iso, kIso, NULL);
    CHECK(st == PPU_ISO_ERR_NEED_KEY, "file: no .dkey gives NEED_KEY");
    ppu_iso_close(&iso);

    /* raw 16-byte .dkey beside the image is probed automatically */
    CHECK(write_bytes("ppu_iso_selftest_enc.dkey", key, 16), "file: wrote raw .dkey");
    st = ppu_iso_open_file(&iso, kIso, NULL);
    CHECK(st == PPU_ISO_OK, "file: auto-probed raw .dkey opens the image");
    ppu_iso_close(&iso);
    remove("ppu_iso_selftest_enc.dkey");

    /* hex .dkey with spaces and CRLF, given explicitly */
    hex[0] = 0;
    for (i = 0; i < 16; i++) {
        sprintf(tmp, "%02x%s", key[i], (i % 4 == 3) ? "\r\n" : " ");
        strcat(hex, tmp);
    }
    CHECK(write_bytes(kDkeyHex, (const uint8_t*)hex, strlen(hex)), "file: wrote hex .dkey");
    st = ppu_iso_open_file(&iso, kIso, kDkeyHex);
    CHECK(st == PPU_ISO_OK, "file: explicit hex .dkey opens the image");
    ppu_iso_close(&iso);
    remove(kDkeyHex);

    /* a .dkey file that is not a key is BAD_KEY */
    CHECK(write_bytes(kDkeyRaw, (const uint8_t*)"not a key", 9), "file: wrote junk .dkey");
    st = ppu_iso_open_file(&iso, kIso, kDkeyRaw);
    CHECK(st == PPU_ISO_ERR_BAD_KEY || st == PPU_ISO_ERR_FORMAT, "file: junk .dkey is refused");
    ppu_iso_close(&iso);
    remove(kDkeyRaw);

    /* missing file */
    st = ppu_iso_open_file(&iso, "ppu_iso_does_not_exist.iso", NULL);
    CHECK(st == PPU_ISO_ERR_IO, "file: missing image gives IO");
    ppu_iso_close(&iso);

    remove(kIso);
    free(img);
    free(base);
}

static void test_virtual_4g(void) {
    /* A disc whose EBOOT.BIN lives at LBA 0x00220000 (byte offset above 4 GiB). Only the first 32 sectors are
     * real bytes; the EBOOT data is served by the pattern, with ELF magic at its first four bytes. */
    const uint64_t kLba = 0x00220000ull;
    size_t n = 32 * SEC, i;
    uint8_t* img = (uint8_t*)calloc(1, n);
    uint8_t* s;
    mem_src m;
    ppu_iso iso;
    int st;
    uint8_t buf[4096];
    t_ient root[] = {{"PS3_GAME", 19, SEC, 1}};
    t_ient game[] = {{"USRDIR", 20, SEC, 1}};
    t_ient usr[] = {{"EBOOT.BIN;1", (uint32_t)kLba, 4096, 0}};
    if (!img) { CHECK(0, "4g: alloc"); return; }
    s = img + 16 * SEC;
    s[0] = 1;
    memcpy(s + 1, "CD001", 5);
    s[6] = 1;
    t_iso_root_rec(s, 18);
    s = img + 17 * SEC;
    s[0] = 255;
    memcpy(s + 1, "CD001", 5);
    s[6] = 1;
    t_iso_dir(img + 18 * SEC, 0, 18, 18, root, 1);
    t_iso_dir(img + 19 * SEC, 0, 19, 18, game, 1);
    t_iso_dir(img + 20 * SEC, 0, 20, 19, usr, 1);
    memset(&m, 0, sizeof m);
    m.buf = img;
    m.buf_size = n;
    m.total = kLba * SEC + 4096 + 65536;
    m.virt = 1;
    m.virt_base = kLba * SEC;
    st = ppu_iso_open_stream(&iso, mem_pread, &m, m.total, NULL);
    CHECK(st == PPU_ISO_OK, "4g: open image whose EBOOT sits above 4 GiB");
    {
        const ppu_iso_entry* e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
        CHECK(e != NULL && e->size == 4096 && e->n_extents == 1 && e->extents[0].lba == kLba,
              "4g: EBOOT at LBA 0x00220000 found");
        CHECK(iso.eboot_kind == PPU_ISO_EBOOT_ELF, "4g: EBOOT probe reads ELF magic above 4 GiB");
        if (e) {
            int64_t r = ppu_iso_read(&iso, e, 0, buf, sizeof buf);
            int ok = (r == (int64_t)sizeof buf);
            for (i = 0; ok && i < sizeof buf; i++) {
                uint8_t want = (i < 4) ? kElfMagic_g[i] : virt_pattern(kLba * SEC + i);
                if (buf[i] != want) ok = 0;
            }
            CHECK(ok, "4g: contents read through the >4 GiB offset");
            CHECK(m.max_off > 0xFFFFFFFFull, "4g: a read was issued above the 32-bit boundary");
        }
    }
    ppu_iso_close(&iso);
    free(img);
}

/* ---------------------------------------------------------------- malformed images */
static uint32_t rng_state = 0x1234567u;
static uint32_t rnd(void) {
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state >> 8;
}

static void test_malformed(void) {
    size_t len = 0;
    uint8_t* base = build_udf(&len);
    uint8_t* work;
    size_t iter, k, j;
    int opened_ok = 0;
    int rejected = 0;
    if (!base) { CHECK(0, "fuzz: alloc"); return; }
    work = (uint8_t*)malloc(len);
    for (iter = 0; iter < 2500; iter++) {
        mem_src m;
        ppu_iso iso;
        size_t flips = 1 + rnd() % 8;
        size_t total = len;
        memcpy(work, base, len);
        if (iter % 5 == 4) total = (size_t)(rnd() % (unsigned)len);  /* truncated image */
        for (k = 0; k < flips; k++) {
            size_t pos = rnd() % (unsigned)(total ? total : 1);
            work[pos] = (uint8_t)rnd();
        }
        memset(&m, 0, sizeof m);
        m.buf = work;
        m.buf_size = total;
        m.total = total;
        if (ppu_iso_open_stream(&iso, mem_pread, &m, total, NULL) == PPU_ISO_OK) {
            const ppu_iso_entry* list[16];
            size_t n, q;
            opened_ok++;
            n = ppu_iso_list_dir(&iso, "/", list, 16);
            for (q = 0; q < n && q < 16; q++) {
                uint8_t small[64];
                if (list[q] && !list[q]->is_dir) (void)ppu_iso_read(&iso, list[q], 0, small, sizeof small);
            }
            (void)ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
        } else {
            rejected++;
        }
        ppu_iso_close(&iso);
    }
    /* Pure random bytes with a valid-looking AVDP and PVD must not crash either */
    for (iter = 0; iter < 300; iter++) {
        mem_src m;
        ppu_iso iso;
        size_t total = 18 * SEC;
        for (j = 0; j < total; j++) work[j] = (uint8_t)rnd();
        t_le16(work + 256 * SEC, 2);
        work[16 * SEC] = 1;
        memcpy(work + 16 * SEC + 1, "CD001", 5);
        memset(&m, 0, sizeof m);
        m.buf = work;
        m.buf_size = total;
        m.total = total;
        (void)ppu_iso_open_stream(&iso, mem_pread, &m, total, NULL);
        ppu_iso_close(&iso);
    }
    /* Too-small images are rejected, never crash */
    {
        mem_src m;
        ppu_iso iso;
        memset(&m, 0, sizeof m);
        m.buf = base;
        m.buf_size = 1000;
        m.total = 1000;
        CHECK(ppu_iso_open_stream(&iso, mem_pread, &m, 1000, NULL) == PPU_ISO_ERR_FORMAT,
              "fuzz: image under 17 sectors rejected");
        ppu_iso_close(&iso);
    }
    printf("INFO fuzz: %d mutated images opened, %d rejected\n", opened_ok, rejected);
    CHECK(1, "fuzz: 2500 mutated images and 300 random images without crash");
    free(work);
    free(base);
}

int main(void) {
    test_aes();
    test_dkey();
    test_iso9660();
    test_joliet();
    test_udf(0);
    test_encrypted();
    test_file_open();
    test_virtual_4g();
    test_malformed();
    printf("\n%d passed, %d failed\n", passes, fails);
    return fails ? 1 : 0;
}
