/* PS3 disc image (ISO) reader: header-only, pure C11 / C++17, no runtime dependencies.
 *
 * Reads Demon's Souls style images: plain .iso, makeps3iso output, and Redump sets whose data sectors are
 * AES-128-CBC encrypted outside the plain regions listed in sector 0 (IV = 12 zero bytes + big-endian LBA).
 * The file tree comes from UDF 2.50 (metadata partition) when present, else Joliet, else ISO9660. The rules
 * mirror tools/udf_rename.py, tools/iso_extract.py and the sector-0 table of tools/iso_extract.py.
 *
 * Usage:
 *   ppu_iso iso;
 *   int st = ppu_iso_open_file(&iso, "game.iso", NULL);   // or ppu_iso_open_stream() with a custom reader
 *   // st == PPU_ISO_ERR_NEED_KEY: the disc is encrypted and no .dkey was found (the tree is still listable)
 *   const ppu_iso_entry* e = ppu_iso_find(&iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
 *   int64_t n = ppu_iso_read(&iso, e, offset, buf, len);
 *   ppu_iso_close(&iso);   // always call close after an open, even when the open failed
 *
 * Thread safety: after a successful open the structure is read-only. ppu_iso_read, ppu_iso_find and
 * ppu_iso_list_dir may run concurrently from several threads. Reads use only stack buffers.
 *
 * No keys are embedded here. The AES code is checked against FIPS-197 Appendix B and C.1 on every open
 * that uses a key, and refuses to decrypt if that check fails.
 *
 * Platform notes: UWP (PS3RECOMP_UWP) files open with CreateFile2FromAppW and serialise SetFilePointerEx +
 * ReadFile under a CRITICAL_SECTION. Desktop Windows opens with the wide desktop open call the same way. POSIX uses pread(), which
 * is lock-free and 64-bit. */
#ifndef PS3RECOMP_PPU_ISO_H
#define PS3RECOMP_PPU_ISO_H

/* Must come before the first system header so pread() and lseek() are declared in strict C11 builds. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  if defined(PS3RECOMP_UWP)
#    include <fileapifromapp.h>
#  endif
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <unistd.h>
#  include <sys/types.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PPU_ISO_SECTOR_SIZE 2048u
#define PPU_ISO_MAX_REGIONS 255u          /* sector 0 holds n < 256 plain regions */
#define PPU_ISO_MAX_ENTRIES (1u << 20)    /* files + directories in one image */
#define PPU_ISO_MAX_EXTENTS (1u << 16)    /* extents per file */
#define PPU_ISO_MAX_DIR_BYTES (64u << 20) /* one directory's table of contents */
#define PPU_ISO_MAX_DEPTH 32              /* directory nesting */
#define PPU_ISO_BULK_SECTORS 32u          /* plain sectors read per pread: 64 KiB */
#define PPU_ISO_PATH_MAX 1024             /* longest normalized path accepted by find / list */

/* Status codes. Functions that return a count (ppu_iso_read) return these negated when they fail. */
#define PPU_ISO_OK 0
#define PPU_ISO_ERR_IO (-1)
#define PPU_ISO_ERR_FORMAT (-2)
#define PPU_ISO_ERR_NEED_KEY (-3)
#define PPU_ISO_ERR_BAD_KEY (-4)
#define PPU_ISO_ERR_NOT_FOUND (-5)
#define PPU_ISO_ERR_OOM (-6)

/* What the EBOOT is once the open has finished. */
#define PPU_ISO_EBOOT_NONE 0
#define PPU_ISO_EBOOT_ELF 1        /* 7F 45 4C 46 */
#define PPU_ISO_EBOOT_SELF 2       /* 53 43 45 00 */
#define PPU_ISO_EBOOT_ENCRYPTED 3  /* encrypted: needs a .dkey (NEED_KEY) or the key is wrong (BAD_KEY) */

/* Reads `len` bytes at absolute byte `offset`. Returns the bytes read, or -1 on error. Must read exactly
 * `len` bytes or fail: short reads are errors. `offset` is 64-bit, so images over 4 GiB work. */
typedef int64_t (*ppu_iso_pread_fn)(void* user, uint64_t offset, void* buf, size_t len);

typedef struct ppu_iso_extent {
    uint64_t lba;    /* first disc sector (2048-byte units, absolute on the disc) */
    uint64_t bytes;  /* length of this run of the file */
} ppu_iso_extent;

typedef struct ppu_iso_entry {
    char* path;                 /* normalized: "/" + components joined by '/', no trailing slash */
    uint64_t size;              /* file size in bytes (directories: the table size) */
    int is_dir;
    ppu_iso_extent* extents;    /* data runs in file order (NULL for directories and inline data) */
    size_t n_extents;
    size_t cap_extents;
    uint8_t* inline_data;       /* UDF "immediate" file data (AD type 3), copied from the file entry */
    uint32_t inline_len;
} ppu_iso_entry;

/* AES-128 state: round keys plus the S-boxes and GF(2^8) multiply tables. Computed at run time, so the
 * code carries no constant tables that could be mistyped. */
typedef struct ppu_iso_aes {
    uint8_t rk[176];
    uint8_t sbox[256];
    uint8_t inv_sbox[256];
    uint8_t m2[256], m3[256], m9[256], m11[256], m13[256], m14[256];
} ppu_iso_aes;

typedef struct ppu_iso {
    /* byte source */
    ppu_iso_pread_fn pread_fn;
    void* user;
    uint64_t total_size;
    /* encryption */
    int has_key;             /* a key was supplied and passed the AES self-test */
    int encrypted;           /* EBOOT probe showed the data sectors are encrypted and the key decrypts them */
    int need_key;            /* the disc is encrypted and no key was supplied */
    int eboot_kind;          /* PPU_ISO_EBOOT_* */
    int open_status;         /* result of the last open; reads return it when it is not PPU_ISO_OK */
    uint32_t n_regions;      /* plain regions from sector 0 (0 when the table is invalid) */
    uint32_t reg_start[PPU_ISO_MAX_REGIONS];
    uint32_t reg_end[PPU_ISO_MAX_REGIONS];
    ppu_iso_aes aes;
    /* file tree */
    ppu_iso_entry* entries;
    size_t n_entries;
    size_t cap_entries;
    uint32_t* htab;          /* open-addressed table of (entry index + 1); NULL when there are no entries */
    size_t htab_mask;        /* htab capacity - 1 */
    /* owned handle (ppu_iso_open_file only) */
    int owns_handle;
#if defined(_WIN32)
    HANDLE fh;
    CRITICAL_SECTION cs;
    int cs_ready;
#else
    int fd;
#endif
} ppu_iso;

/* ------------------------------------------------------------------ byte order and small helpers */

static inline uint16_t ppu_iso_le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static inline uint32_t ppu_iso_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t ppu_iso_le64(const uint8_t* p) {
    return (uint64_t)ppu_iso_le32(p) | ((uint64_t)ppu_iso_le32(p + 4) << 32);
}

static inline uint32_t ppu_iso_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline int ppu_iso_lc(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* ASCII case-insensitive equality of two NUL-terminated strings. */
static inline int ppu_iso_icase_eq(const char* a, const char* b) {
    while (*a && *b) {
        if (ppu_iso_lc((unsigned char)*a) != ppu_iso_lc((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

/* Case-insensitive equality of the first n bytes of a with the n-byte string b. */
static inline int ppu_iso_icase_eqn(const char* a, const char* b, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i] == '\0') return 0;
        if (ppu_iso_lc((unsigned char)a[i]) != ppu_iso_lc((unsigned char)b[i])) return 0;
    }
    return 1;
}

static inline uint64_t ppu_iso_hash_icase(const char* s) {
    uint64_t h = 1469598103934665603ull;   /* FNV-1a, 64-bit */
    for (; *s; s++) {
        h ^= (uint64_t)(uint8_t)ppu_iso_lc((unsigned char)*s);
        h *= 1099511628211ull;
    }
    return h;
}

static inline char* ppu_iso_strndup(const uint8_t* s, size_t n) {
    char* r = (char*)malloc(n + 1);
    if (!r) return NULL;
    if (n) memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

static inline char* ppu_iso_join(const char* parent, const char* name) {
    size_t pl = strlen(parent), nl = strlen(name);
    char* r = (char*)malloc(pl + nl + 2);
    if (!r) return NULL;
    memcpy(r, parent, pl);
    r[pl] = '/';
    memcpy(r + pl + 1, name, nl);
    r[pl + nl + 1] = '\0';
    return r;
}

/* Appends one code point as UTF-8 to out at position *o. The buffer must hold 4 more bytes. */
static inline void ppu_iso_put_utf8(char* out, size_t* o, uint32_t cp) {
    if (cp < 0x80) {
        out[(*o)++] = (char)cp;
    } else if (cp < 0x800) {
        out[(*o)++] = (char)(0xC0 | (cp >> 6));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[(*o)++] = (char)(0xE0 | (cp >> 12));
        out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[(*o)++] = (char)(0xF0 | (cp >> 18));
        out[(*o)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*o)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*o)++] = (char)(0x80 | (cp & 0x3F));
    }
}

/* ISO9660 / UDF 8-bit names (latin-1) to UTF-8. Stops at the first ';' when stop_semi is set. */
static inline char* ppu_iso_name_latin1(const uint8_t* s, size_t n, int stop_semi) {
    char* out = (char*)malloc(2 * n + 1);
    size_t i, o = 0;
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        if (stop_semi && s[i] == ';') break;
        ppu_iso_put_utf8(out, &o, s[i]);
    }
    out[o] = '\0';
    return out;
}

/* Joliet / UDF 16-bit names (big-endian UTF-16) to UTF-8. Lone surrogates become U+FFFD. */
static inline char* ppu_iso_name_utf16be(const uint8_t* s, size_t n, int stop_semi) {
    char* out = (char*)malloc(2 * n + 1);
    size_t i = 0, o = 0;
    if (!out) return NULL;
    while (i + 2 <= n) {
        uint32_t u = ((uint32_t)s[i] << 8) | s[i + 1];
        i += 2;
        if (stop_semi && u == ';') break;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 2 <= n) {
                uint32_t lo = ((uint32_t)s[i] << 8) | s[i + 1];
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    i += 2;
                    ppu_iso_put_utf8(out, &o, 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                    continue;
                }
            }
            ppu_iso_put_utf8(out, &o, 0xFFFD);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            ppu_iso_put_utf8(out, &o, 0xFFFD);
        } else {
            ppu_iso_put_utf8(out, &o, u);
        }
    }
    out[o] = '\0';
    return out;
}

/* UDF dstring: CS0 byte 8 means latin-1, 16 means UTF-16BE (as udf_rename.py reads it). */
static inline char* ppu_iso_udf_dstring(const uint8_t* s, size_t n) {
    if (n == 0) return ppu_iso_strndup(s, 0);
    if (s[0] == 8) return ppu_iso_name_latin1(s + 1, n - 1, 0);
    return ppu_iso_name_utf16be(s + 1, n - 1, 0);
}

/* ------------------------------------------------------------------ AES-128 (FIPS-197) */

static inline uint8_t ppu_iso_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }

static inline uint8_t ppu_iso_gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    while (b) {
        if (b & 1) p ^= a;
        a = ppu_iso_xtime(a);
        b >>= 1;
    }
    return p;
}

/* Multiplicative inverse in GF(2^8): a^254, with 0 mapped to 0. */
static inline uint8_t ppu_iso_ginv(uint8_t a) {
    uint8_t r = 1, b = a;
    int e = 254;
    if (!a) return 0;
    while (e) {
        if (e & 1) r = ppu_iso_gmul(r, b);
        b = ppu_iso_gmul(b, b);
        e >>= 1;
    }
    return r;
}

static inline uint8_t ppu_iso_rotl8(uint8_t x, int n) { return (uint8_t)((x << n) | (x >> (8 - n))); }

static inline void ppu_iso_aes_tables(ppu_iso_aes* a) {
    int i;
    for (i = 0; i < 256; i++) {
        uint8_t b = ppu_iso_ginv((uint8_t)i);
        uint8_t s = (uint8_t)(b ^ ppu_iso_rotl8(b, 1) ^ ppu_iso_rotl8(b, 2) ^ ppu_iso_rotl8(b, 3) ^
                              ppu_iso_rotl8(b, 4) ^ 0x63);
        a->sbox[i] = s;
        a->inv_sbox[s] = (uint8_t)i;
        a->m2[i] = ppu_iso_gmul((uint8_t)i, 2);
        a->m3[i] = ppu_iso_gmul((uint8_t)i, 3);
        a->m9[i] = ppu_iso_gmul((uint8_t)i, 9);
        a->m11[i] = ppu_iso_gmul((uint8_t)i, 11);
        a->m13[i] = ppu_iso_gmul((uint8_t)i, 13);
        a->m14[i] = ppu_iso_gmul((uint8_t)i, 14);
    }
}

static inline void ppu_iso_aes_expand(ppu_iso_aes* a, const uint8_t key[16]) {
    uint8_t rcon = 1;
    int i, j;
    memcpy(a->rk, key, 16);
    for (i = 16; i < 176; i += 4) {
        uint8_t t[4];
        t[0] = a->rk[i - 4];
        t[1] = a->rk[i - 3];
        t[2] = a->rk[i - 2];
        t[3] = a->rk[i - 1];
        if (i % 16 == 0) {
            uint8_t t0 = t[0];
            t[0] = (uint8_t)(a->sbox[t[1]] ^ rcon);
            t[1] = a->sbox[t[2]];
            t[2] = a->sbox[t[3]];
            t[3] = a->sbox[t0];
            rcon = ppu_iso_xtime(rcon);
        }
        for (j = 0; j < 4; j++) a->rk[i + j] = (uint8_t)(a->rk[i - 16 + j] ^ t[j]);
    }
}

/* State byte index is row + 4 * column, the FIPS-197 input order. */
static inline void ppu_iso_aes_encrypt_block(const ppu_iso_aes* a, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16], t[16];
    int round, i, c, rw;
    for (i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ a->rk[i]);
    for (round = 1; round <= 10; round++) {
        for (i = 0; i < 16; i++) s[i] = a->sbox[s[i]];
        for (c = 0; c < 4; c++)
            for (rw = 0; rw < 4; rw++) t[rw + 4 * c] = s[rw + 4 * ((c + rw) & 3)];
        memcpy(s, t, 16);
        if (round != 10) {
            for (c = 0; c < 4; c++) {
                uint8_t* x = s + 4 * c;
                uint8_t a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
                x[0] = (uint8_t)(a->m2[a0] ^ a->m3[a1] ^ a2 ^ a3);
                x[1] = (uint8_t)(a0 ^ a->m2[a1] ^ a->m3[a2] ^ a3);
                x[2] = (uint8_t)(a0 ^ a1 ^ a->m2[a2] ^ a->m3[a3]);
                x[3] = (uint8_t)(a->m3[a0] ^ a1 ^ a2 ^ a->m2[a3]);
            }
        }
        for (i = 0; i < 16; i++) s[i] = (uint8_t)(s[i] ^ a->rk[16 * round + i]);
    }
    memcpy(out, s, 16);
}

static inline void ppu_iso_aes_decrypt_block(const ppu_iso_aes* a, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16], t[16];
    int round, i, c, rw;
    for (i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ a->rk[160 + i]);
    for (round = 9; round >= 0; round--) {
        for (c = 0; c < 4; c++)
            for (rw = 0; rw < 4; rw++) t[rw + 4 * c] = s[rw + 4 * ((c + 4 - rw) & 3)];
        memcpy(s, t, 16);
        for (i = 0; i < 16; i++) s[i] = a->inv_sbox[s[i]];
        for (i = 0; i < 16; i++) s[i] = (uint8_t)(s[i] ^ a->rk[16 * round + i]);
        if (round > 0) {
            for (c = 0; c < 4; c++) {
                uint8_t* x = s + 4 * c;
                uint8_t a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];
                x[0] = (uint8_t)(a->m14[a0] ^ a->m11[a1] ^ a->m13[a2] ^ a->m9[a3]);
                x[1] = (uint8_t)(a->m9[a0] ^ a->m14[a1] ^ a->m11[a2] ^ a->m13[a3]);
                x[2] = (uint8_t)(a->m13[a0] ^ a->m9[a1] ^ a->m14[a2] ^ a->m11[a3]);
                x[3] = (uint8_t)(a->m11[a0] ^ a->m13[a1] ^ a->m9[a2] ^ a->m14[a3]);
            }
        }
    }
    memcpy(out, s, 16);
}

/* Builds the tables, runs the FIPS-197 known-answer tests (Appendix C.1 and B), then expands `key`.
 * Returns 1 on success. Returns 0 and leaves the state unusable when a test fails. */
static inline int ppu_iso_aes_setup(ppu_iso_aes* a, const uint8_t key[16]) {
    static const uint8_t k1[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                    0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F };
    static const uint8_t p1[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                    0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF };
    static const uint8_t c1[16] = { 0x69, 0xC4, 0xE0, 0xD8, 0x6A, 0x7B, 0x04, 0x30,
                                    0xD8, 0xCD, 0xB7, 0x80, 0x70, 0xB4, 0xC5, 0x5A };
    static const uint8_t k2[16] = { 0x2B, 0x7E, 0x15, 0x16, 0x28, 0xAE, 0xD2, 0xA6,
                                    0xAB, 0xF7, 0x15, 0x88, 0x09, 0xCF, 0x4F, 0x3C };
    static const uint8_t p2[16] = { 0x32, 0x43, 0xF6, 0xA8, 0x88, 0x5A, 0x30, 0x8D,
                                    0x31, 0x31, 0x98, 0xA2, 0xE0, 0x37, 0x07, 0x34 };
    static const uint8_t c2[16] = { 0x39, 0x25, 0x84, 0x1D, 0x02, 0xDC, 0x09, 0xFB,
                                    0xDC, 0x11, 0x85, 0x97, 0x19, 0x6A, 0x0B, 0x32 };
    uint8_t out[16];
    if (!a || !key) return 0;
    ppu_iso_aes_tables(a);
    ppu_iso_aes_expand(a, k1);
    ppu_iso_aes_encrypt_block(a, p1, out);
    if (memcmp(out, c1, 16) != 0) return 0;
    ppu_iso_aes_decrypt_block(a, c1, out);
    if (memcmp(out, p1, 16) != 0) return 0;
    ppu_iso_aes_expand(a, k2);
    ppu_iso_aes_encrypt_block(a, p2, out);
    if (memcmp(out, c2, 16) != 0) return 0;
    ppu_iso_aes_decrypt_block(a, c2, out);
    if (memcmp(out, p2, 16) != 0) return 0;
    ppu_iso_aes_expand(a, key);
    return 1;
}

/* CBC over whole 16-byte blocks. in and out may be the same buffer. */
static inline void ppu_iso_aes_cbc_decrypt(const ppu_iso_aes* a, const uint8_t iv[16], const uint8_t* in,
                                           uint8_t* out, size_t len) {
    uint8_t prev[16], cur[16], dec[16];
    size_t i, j;
    memcpy(prev, iv, 16);
    for (i = 0; i + 16 <= len; i += 16) {
        memcpy(cur, in + i, 16);
        ppu_iso_aes_decrypt_block(a, cur, dec);
        for (j = 0; j < 16; j++) out[i + j] = (uint8_t)(dec[j] ^ prev[j]);
        memcpy(prev, cur, 16);
    }
}

static inline void ppu_iso_aes_cbc_encrypt(const ppu_iso_aes* a, const uint8_t iv[16], const uint8_t* in,
                                           uint8_t* out, size_t len) {
    uint8_t prev[16], x[16];
    size_t i, j;
    memcpy(prev, iv, 16);
    for (i = 0; i + 16 <= len; i += 16) {
        for (j = 0; j < 16; j++) x[j] = (uint8_t)(in[i + j] ^ prev[j]);
        ppu_iso_aes_encrypt_block(a, x, out + i);
        memcpy(prev, out + i, 16);
    }
}

/* Disc sectors: IV = 12 zero bytes followed by the big-endian sector number (its low 32 bits). */
static inline void ppu_iso_sector_iv(uint64_t lba, uint8_t iv[16]) {
    uint32_t l = (uint32_t)lba;
    memset(iv, 0, 12);
    iv[12] = (uint8_t)(l >> 24);
    iv[13] = (uint8_t)(l >> 16);
    iv[14] = (uint8_t)(l >> 8);
    iv[15] = (uint8_t)l;
}

static inline void ppu_iso_decrypt_sector(const ppu_iso_aes* a, uint64_t lba, const uint8_t* in, uint8_t* out) {
    uint8_t iv[16];
    ppu_iso_sector_iv(lba, iv);
    ppu_iso_aes_cbc_decrypt(a, iv, in, out, PPU_ISO_SECTOR_SIZE);
}

static inline void ppu_iso_encrypt_sector(const ppu_iso_aes* a, uint64_t lba, const uint8_t* in, uint8_t* out) {
    uint8_t iv[16];
    ppu_iso_sector_iv(lba, iv);
    ppu_iso_aes_cbc_encrypt(a, iv, in, out, PPU_ISO_SECTOR_SIZE);
}

/* ------------------------------------------------------------------ .dkey parsing and loading */

/* Raw 16-byte key, or 32 hex digits with any other bytes (whitespace, newlines) ignored. Same rule as
 * tools/iso_extract.py parse_key. */
static inline int ppu_iso_parse_dkey(const uint8_t* data, size_t len, uint8_t out_key[16]) {
    uint8_t tmp[16];
    size_t i, count = 0;
    if (!data || !out_key) return PPU_ISO_ERR_FORMAT;
    if (len == 16) {
        memcpy(out_key, data, 16);
        return PPU_ISO_OK;
    }
    for (i = 0; i < len; i++) {
        int c = data[i], v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else continue;
        if (count >= 32) return PPU_ISO_ERR_FORMAT;
        if ((count & 1) == 0) tmp[count / 2] = (uint8_t)(v << 4);
        else tmp[count / 2] = (uint8_t)(tmp[count / 2] | v);
        count++;
    }
    if (count != 32) return PPU_ISO_ERR_FORMAT;
    memcpy(out_key, tmp, 16);
    return PPU_ISO_OK;
}

/* ------------------------------------------------------------------ host file access */

#if defined(_WIN32)

static inline int ppu_iso_os_open(const char* path, HANDLE* out) {
    wchar_t w[PPU_ISO_PATH_MAX];
    HANDLE h;
    if (!path || !out) return 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, (int)(sizeof w / sizeof w[0]))) return 0;
#if defined(PS3RECOMP_UWP)
    {
        CREATEFILE2_EXTENDED_PARAMETERS ep;
        memset(&ep, 0, sizeof ep);
        ep.dwSize = sizeof ep;
        ep.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        h = CreateFile2FromAppW(w, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &ep);
    }
#else
    h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
#endif
    if (h == INVALID_HANDLE_VALUE) return 0;
    *out = h;
    return 1;
}

static inline int64_t ppu_iso_os_size(HANDLE h) {
    LARGE_INTEGER s;
    if (!GetFileSizeEx(h, &s)) return -1;
    return (int64_t)s.QuadPart;
}

/* Positioned read: seek and read under the handle's critical section. Reads in 1 MiB steps. */
static inline int64_t ppu_iso_file_pread(void* user, uint64_t offset, void* buf, size_t len) {
    ppu_iso* iso = (ppu_iso*)user;
    uint8_t* dst = (uint8_t*)buf;
    size_t done = 0;
    int ok = 1;
    LARGE_INTEGER li;
    EnterCriticalSection(&iso->cs);
    li.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(iso->fh, li, NULL, FILE_BEGIN)) ok = 0;
    while (ok && done < len) {
        DWORD want = (len - done > (size_t)(1u << 20)) ? (1u << 20) : (DWORD)(len - done);
        DWORD got = 0;
        if (!ReadFile(iso->fh, dst + done, want, &got, NULL) || got == 0) break;
        done += got;
    }
    LeaveCriticalSection(&iso->cs);
    return (ok && done == len) ? (int64_t)done : -1;
}

/* Reads a whole small file (a key file). NOT_FOUND when it cannot be opened, FORMAT when it is larger than cap. */
static inline int ppu_iso_read_small_file(const char* path, uint8_t* buf, size_t cap, size_t* len) {
    HANDLE h;
    size_t n = 0;
    if (!ppu_iso_os_open(path, &h)) return PPU_ISO_ERR_NOT_FOUND;
    for (;;) {
        DWORD got = 0;
        if (n == cap) {
            CloseHandle(h);
            return PPU_ISO_ERR_FORMAT;
        }
        if (!ReadFile(h, buf + n, (DWORD)(cap - n), &got, NULL)) {
            CloseHandle(h);
            return PPU_ISO_ERR_IO;
        }
        if (got == 0) break;
        n += got;
    }
    CloseHandle(h);
    *len = n;
    return PPU_ISO_OK;
}

#else  /* POSIX */

static inline int64_t ppu_iso_file_pread(void* user, uint64_t offset, void* buf, size_t len) {
    ppu_iso* iso = (ppu_iso*)user;
    uint8_t* dst = (uint8_t*)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(iso->fd, dst + done, len - done, (off_t)(offset + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        done += (size_t)r;
    }
    return (done == len) ? (int64_t)done : -1;
}

static inline int ppu_iso_read_small_file(const char* path, uint8_t* buf, size_t cap, size_t* len) {
    int fd;
    size_t n = 0;
    if (!path) return PPU_ISO_ERR_NOT_FOUND;
    fd = open(path, O_RDONLY);
    if (fd < 0) return PPU_ISO_ERR_NOT_FOUND;
    for (;;) {
        ssize_t r;
        if (n == cap) {
            close(fd);
            return PPU_ISO_ERR_FORMAT;
        }
        r = read(fd, buf + n, cap - n);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return PPU_ISO_ERR_IO;
        }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    *len = n;
    return PPU_ISO_OK;
}

#endif

/* Reads a .dkey file. NOT_FOUND when missing, BAD_KEY when present but not a key. */
static inline int ppu_iso_load_key_file(const char* path, uint8_t out_key[16]) {
    uint8_t buf[4096];
    size_t n = 0;
    int st = ppu_iso_read_small_file(path, buf, sizeof buf, &n);
    if (st == PPU_ISO_ERR_NOT_FOUND) return PPU_ISO_ERR_NOT_FOUND;
    if (st != PPU_ISO_OK) return PPU_ISO_ERR_IO;
    return ppu_iso_parse_dkey(buf, n, out_key) == PPU_ISO_OK ? PPU_ISO_OK : PPU_ISO_ERR_BAD_KEY;
}

/* ------------------------------------------------------------------ state, entries, teardown */

static inline void ppu_iso_reset_state(ppu_iso* iso) {
    iso->pread_fn = NULL;
    iso->user = NULL;
    iso->total_size = 0;
    iso->has_key = 0;
    iso->encrypted = 0;
    iso->need_key = 0;
    iso->eboot_kind = PPU_ISO_EBOOT_NONE;
    iso->open_status = PPU_ISO_OK;
    iso->n_regions = 0;
    iso->entries = NULL;
    iso->n_entries = 0;
    iso->cap_entries = 0;
    iso->htab = NULL;
    iso->htab_mask = 0;
}

static inline int ppu_iso_add_entry(ppu_iso* iso, const char* path, int is_dir, uint64_t size, size_t* idx_out) {
    ppu_iso_entry* e;
    if (iso->n_entries >= PPU_ISO_MAX_ENTRIES) return PPU_ISO_ERR_FORMAT;
    if (iso->n_entries == iso->cap_entries) {
        size_t ncap = iso->cap_entries ? iso->cap_entries * 2 : 64;
        ppu_iso_entry* ne;
        if (ncap > PPU_ISO_MAX_ENTRIES) ncap = PPU_ISO_MAX_ENTRIES;
        ne = (ppu_iso_entry*)realloc(iso->entries, ncap * sizeof(ppu_iso_entry));
        if (!ne) return PPU_ISO_ERR_OOM;
        iso->entries = ne;
        iso->cap_entries = ncap;
    }
    e = &iso->entries[iso->n_entries];
    memset(e, 0, sizeof *e);
    e->path = ppu_iso_strndup((const uint8_t*)path, strlen(path));
    if (!e->path) return PPU_ISO_ERR_OOM;
    e->size = size;
    e->is_dir = is_dir;
    *idx_out = iso->n_entries++;
    return PPU_ISO_OK;
}

static inline int ppu_iso_add_extent(ppu_iso* iso, size_t idx, uint64_t lba, uint64_t bytes) {
    ppu_iso_entry* e = &iso->entries[idx];
    if (bytes == 0) return PPU_ISO_OK;
    if (e->n_extents == e->cap_extents) {
        size_t ncap = e->cap_extents ? e->cap_extents * 2 : 1;
        ppu_iso_extent* ne;
        if (ncap > PPU_ISO_MAX_EXTENTS) return PPU_ISO_ERR_FORMAT;
        ne = (ppu_iso_extent*)realloc(e->extents, ncap * sizeof(ppu_iso_extent));
        if (!ne) return PPU_ISO_ERR_OOM;
        e->extents = ne;
        e->cap_extents = ncap;
    }
    e->extents[e->n_extents].lba = lba;
    e->extents[e->n_extents].bytes = bytes;
    e->n_extents++;
    return PPU_ISO_OK;
}

/* Frees everything the open allocated. Safe on a zeroed or partly opened structure. */
static inline void ppu_iso_close(ppu_iso* iso) {
    size_t i;
    if (!iso) return;
    for (i = 0; i < iso->n_entries; i++) {
        free(iso->entries[i].path);
        free(iso->entries[i].extents);
        free(iso->entries[i].inline_data);
    }
    free(iso->entries);
    free(iso->htab);
#if defined(_WIN32)
    if (iso->owns_handle && iso->fh != INVALID_HANDLE_VALUE) CloseHandle(iso->fh);
    if (iso->cs_ready) DeleteCriticalSection(&iso->cs);
    memset(iso, 0, sizeof *iso);
    iso->fh = INVALID_HANDLE_VALUE;
#else
    if (iso->owns_handle && iso->fd >= 0) close(iso->fd);
    memset(iso, 0, sizeof *iso);
    iso->fd = -1;
#endif
}

/* ------------------------------------------------------------------ sector reads */

/* 1 when the sector is readable without decryption: the image is plain, or the sector is in a plain region. */
static inline int ppu_iso_in_region(const ppu_iso* iso, uint64_t lba) {
    uint32_t i;
    for (i = 0; i < iso->n_regions; i++)
        if (lba >= iso->reg_start[i] && lba <= iso->reg_end[i]) return 1;
    return 0;
}

static inline int ppu_iso_sector_is_plain(const ppu_iso* iso, uint64_t lba) {
    return !iso->encrypted || ppu_iso_in_region(iso, lba);
}

/* Reads `len` bytes starting `byte_in` bytes after the start of sector `lba`, decrypting encrypted sectors.
 * Plain runs are read in one pread of up to 64 KiB. Every access is bounds-checked against total_size. */
static inline int ppu_iso_disc_read(const ppu_iso* iso, uint64_t lba, uint64_t byte_in, void* dst, size_t len) {
    uint8_t* out = (uint8_t*)dst;
    uint8_t bounce[PPU_ISO_SECTOR_SIZE];
    uint64_t start, base;
    if (len == 0) return PPU_ISO_OK;
    if (!iso || !dst || !iso->pread_fn) return PPU_ISO_ERR_FORMAT;
    if (lba > (UINT64_MAX >> 11)) return PPU_ISO_ERR_FORMAT;
    base = lba << 11;
    if (byte_in > UINT64_MAX - base) return PPU_ISO_ERR_FORMAT;
    start = base + byte_in;
    if ((uint64_t)len > iso->total_size || start > iso->total_size - (uint64_t)len) return PPU_ISO_ERR_FORMAT;
    while (len > 0) {
        uint64_t cur = start >> 11;
        size_t off = (size_t)(start & 2047u);
        if (ppu_iso_sector_is_plain(iso, cur)) {
            uint64_t run = 1, avail;
            size_t n;
            int64_t r;
            while (run < PPU_ISO_BULK_SECTORS && ppu_iso_sector_is_plain(iso, cur + run)) run++;
            avail = run * PPU_ISO_SECTOR_SIZE - off;
            n = (len < avail) ? len : (size_t)avail;
            r = iso->pread_fn(iso->user, start, out, n);
            if (r != (int64_t)n) return PPU_ISO_ERR_IO;
            out += n;
            start += n;
            len -= n;
        } else {
            size_t n;
            int64_t r;
            if (!iso->has_key) return PPU_ISO_ERR_NEED_KEY;
            r = iso->pread_fn(iso->user, cur << 11, bounce, PPU_ISO_SECTOR_SIZE);
            if (r != (int64_t)PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_IO;
            ppu_iso_decrypt_sector(&iso->aes, cur, bounce, bounce);
            n = PPU_ISO_SECTOR_SIZE - off;
            if (n > len) n = len;
            memcpy(out, bounce + off, n);
            out += n;
            start += n;
            len -= n;
        }
    }
    return PPU_ISO_OK;
}

/* ------------------------------------------------------------------ ISO9660 / Joliet walk */

static inline int ppu_iso_walk_iso(ppu_iso* iso, uint64_t lba, uint64_t size, const char* parent, int joliet,
                                   int depth) {
    uint8_t* buf;
    size_t i = 0, n;
    int64_t cont = -1;  /* entry index of a multi-extent file still being collected */
    int st = PPU_ISO_OK;
    if (depth > PPU_ISO_MAX_DEPTH) return PPU_ISO_ERR_FORMAT;
    if (size > PPU_ISO_MAX_DIR_BYTES) return PPU_ISO_ERR_FORMAT;
    n = (size_t)size;
    if (n == 0) return PPU_ISO_OK;
    buf = (uint8_t*)malloc(n);
    if (!buf) return PPU_ISO_ERR_OOM;
    st = ppu_iso_disc_read(iso, lba, 0, buf, n);
    if (st != PPU_ISO_OK) {
        free(buf);
        return st;
    }
    while (i < n) {
        const uint8_t* r = buf + i;
        size_t L = r[0];
        size_t in_sec = i % PPU_ISO_SECTOR_SIZE;
        uint64_t ext, sz;
        uint8_t flags;
        size_t nl;
        char* name;
        if (L == 0) {  /* padding: records never cross a sector, so skip to the next one */
            i = (i / PPU_ISO_SECTOR_SIZE + 1) * PPU_ISO_SECTOR_SIZE;
            cont = -1;
            continue;
        }
        if (L < 34 || in_sec + L > PPU_ISO_SECTOR_SIZE || i + L > n) {
            st = PPU_ISO_ERR_FORMAT;
            break;
        }
        ext = ppu_iso_le32(r + 2);
        sz = ppu_iso_le32(r + 10);
        flags = r[25];
        nl = r[32];
        if (33 + nl > L) {
            st = PPU_ISO_ERR_FORMAT;
            break;
        }
        if (!(nl == 1 && (r[33] == 0 || r[33] == 1))) {  /* skip "." and ".." */
            name = joliet ? ppu_iso_name_utf16be(r + 33, nl, 1) : ppu_iso_name_latin1(r + 33, nl, 1);
            if (!name) {
                st = PPU_ISO_ERR_OOM;
                break;
            }
            if (name[0] != '\0') {
                char* path = ppu_iso_join(parent, name);
                if (!path) {
                    free(name);
                    st = PPU_ISO_ERR_OOM;
                    break;
                }
                if (flags & 2) {  /* directory */
                    size_t idx = 0;
                    st = ppu_iso_add_entry(iso, path, 1, sz, &idx);
                    cont = -1;
                    if (st == PPU_ISO_OK) st = ppu_iso_walk_iso(iso, ext, sz, path, joliet, depth + 1);
                } else {
                    size_t idx = 0;
                    if (cont >= 0 && strcmp(iso->entries[(size_t)cont].path, path) == 0) {
                        idx = (size_t)cont;
                        iso->entries[idx].size += sz;
                        st = ppu_iso_add_extent(iso, idx, ext, sz);
                    } else {
                        st = ppu_iso_add_entry(iso, path, 0, sz, &idx);
                        if (st == PPU_ISO_OK) st = ppu_iso_add_extent(iso, idx, ext, sz);
                    }
                    cont = (flags & 0x80) ? (int64_t)idx : -1;
                }
                free(path);
                free(name);
                if (st != PPU_ISO_OK) break;
            } else {
                free(name);
            }
        }
        i += L;
    }
    free(buf);
    return st;
}

/* ------------------------------------------------------------------ UDF 2.50 (metadata partition) */

typedef struct ppu_iso_udf_ctx {
    ppu_iso* iso;
    uint32_t part_start;
    uint32_t nmaps;
    int map_meta[16];       /* 1 = metadata partition map, 0 = physical */
    uint32_t meta_loc[16];  /* physical lbn of the metadata file entry */
    uint32_t* meta_pos;     /* metadata file extents: physical lbn of each run */
    uint32_t* meta_len;     /* ... and its length in sectors */
    size_t n_meta;
} ppu_iso_udf_ctx;

typedef struct ppu_iso_udf_fe {
    uint64_t size;
    int adtype;             /* 0 short, 1 long, 3 inline */
    uint8_t* ads;           /* copy of the allocation descriptors (or the inline data) */
    uint32_t ads_len;
} ppu_iso_udf_fe;

static inline void ppu_iso_udf_fe_free(ppu_iso_udf_fe* fe) {
    free(fe->ads);
    fe->ads = NULL;
    fe->ads_len = 0;
}

/* Parses a file entry (tag 261 or 266) held in one sector. */
static inline int ppu_iso_udf_fe_parse(const uint8_t* s, ppu_iso_udf_fe* fe) {
    uint16_t t = ppu_iso_le16(s);
    uint32_t l_ea, l_ad, base;
    if (t == 261) {
        l_ea = ppu_iso_le32(s + 168);
        l_ad = ppu_iso_le32(s + 172);
        base = 176;
    } else if (t == 266) {
        l_ea = ppu_iso_le32(s + 208);
        l_ad = ppu_iso_le32(s + 212);
        base = 216;
    } else {
        return PPU_ISO_ERR_FORMAT;
    }
    if ((uint64_t)base + l_ea + l_ad > PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_FORMAT;
    fe->size = ppu_iso_le64(s + 56);
    fe->adtype = ppu_iso_le16(s + 34) & 7;
    fe->ads = NULL;
    fe->ads_len = l_ad;
    if (l_ad) {
        fe->ads = (uint8_t*)malloc(l_ad);
        if (!fe->ads) return PPU_ISO_ERR_OOM;
        memcpy(fe->ads, s + base + l_ea, l_ad);
    }
    return PPU_ISO_OK;
}

/* Maps (partition-relative lbn, partition map index) to a disc sector. */
static inline int ppu_iso_udf_resolve(const ppu_iso_udf_ctx* u, uint32_t lbn, uint32_t pref, uint64_t* lba) {
    size_t k;
    if (pref >= u->nmaps) return PPU_ISO_ERR_FORMAT;
    if (!u->map_meta[pref]) {
        *lba = (uint64_t)u->part_start + lbn;
        return PPU_ISO_OK;
    }
    for (k = 0; k < u->n_meta; k++) {
        if (lbn < u->meta_len[k]) {
            *lba = (uint64_t)u->part_start + u->meta_pos[k] + lbn;
            return PPU_ISO_OK;
        }
        lbn -= u->meta_len[k];
    }
    return PPU_ISO_ERR_FORMAT;
}

static inline int ppu_iso_udf_fe_at(const ppu_iso* iso, uint64_t lba, ppu_iso_udf_fe* fe) {
    uint8_t s[PPU_ISO_SECTOR_SIZE];
    int st = ppu_iso_disc_read(iso, lba, 0, s, sizeof s);
    if (st != PPU_ISO_OK) return st;
    return ppu_iso_udf_fe_parse(s, fe);
}

static inline int ppu_iso_udf_fe_read(const ppu_iso_udf_ctx* u, uint32_t lbn, uint32_t pref, ppu_iso_udf_fe* fe) {
    uint64_t lba;
    int st = ppu_iso_udf_resolve(u, lbn, pref, &lba);
    if (st != PPU_ISO_OK) return st;
    return ppu_iso_udf_fe_at(u->iso, lba, fe);
}

/* Reads the whole logical data of a directory (inline, short or long descriptors). */
static inline int ppu_iso_udf_fe_data(const ppu_iso_udf_ctx* u, const ppu_iso_udf_fe* fe, uint32_t icb_pref,
                                      uint8_t** out, size_t* outlen) {
    size_t want, got = 0, p, step;
    uint8_t* buf;
    if (fe->size > PPU_ISO_MAX_DIR_BYTES) return PPU_ISO_ERR_FORMAT;
    want = (size_t)fe->size;
    buf = (uint8_t*)malloc(want ? want : 1);
    if (!buf) return PPU_ISO_ERR_OOM;
    if (fe->adtype == 3) {
        got = want < fe->ads_len ? want : fe->ads_len;
        if (got) memcpy(buf, fe->ads, got);
    } else if (fe->adtype == 0 || fe->adtype == 1) {
        step = fe->adtype == 0 ? 8 : 16;
        for (p = 0; p + step <= fe->ads_len && got < want; p += step) {
            uint32_t ln = ppu_iso_le32(fe->ads + p) & 0x3FFFFFFFu;
            uint32_t pos = ppu_iso_le32(fe->ads + p + 4);
            uint32_t pref = fe->adtype == 0 ? icb_pref : ppu_iso_le16(fe->ads + p + 8);
            size_t take = ln < want - got ? (size_t)ln : want - got;
            uint64_t lba;
            int st;
            if (take == 0) continue;
            st = ppu_iso_udf_resolve(u, pos, pref, &lba);
            if (st == PPU_ISO_OK) st = ppu_iso_disc_read(u->iso, lba, 0, buf + got, take);
            if (st != PPU_ISO_OK) {
                free(buf);
                return st;
            }
            got += take;
        }
    } else {
        free(buf);
        return PPU_ISO_ERR_FORMAT;
    }
    *out = buf;
    *outlen = got;
    return PPU_ISO_OK;
}

/* Records a file's data runs (or its inline bytes) on entry idx. */
static inline int ppu_iso_udf_file_extents(ppu_iso* iso, const ppu_iso_udf_ctx* u, size_t idx,
                                           const ppu_iso_udf_fe* fe, uint32_t icb_pref) {
    ppu_iso_entry* e = &iso->entries[idx];
    uint64_t left = fe->size;
    size_t p, step;
    if (fe->adtype == 3) {
        uint32_t n = (uint32_t)(fe->size < fe->ads_len ? fe->size : fe->ads_len);
        if (n) {
            e->inline_data = (uint8_t*)malloc(n);
            if (!e->inline_data) return PPU_ISO_ERR_OOM;
            memcpy(e->inline_data, fe->ads, n);
            e->inline_len = n;
        }
        return PPU_ISO_OK;
    }
    if (fe->adtype != 0 && fe->adtype != 1) return PPU_ISO_ERR_FORMAT;
    step = fe->adtype == 0 ? 8 : 16;
    for (p = 0; p + step <= fe->ads_len && left > 0; p += step) {
        uint32_t ln = ppu_iso_le32(fe->ads + p) & 0x3FFFFFFFu;
        uint32_t pos = ppu_iso_le32(fe->ads + p + 4);
        uint32_t pref = fe->adtype == 0 ? icb_pref : ppu_iso_le16(fe->ads + p + 8);
        uint64_t take = ln < left ? ln : left;
        uint64_t lba;
        int st;
        if (take == 0) continue;
        st = ppu_iso_udf_resolve(u, pos, pref, &lba);
        if (st != PPU_ISO_OK) return st;
        st = ppu_iso_add_extent(iso, idx, lba, take);
        if (st != PPU_ISO_OK) return st;
        left -= take;
    }
    return PPU_ISO_OK;
}

static inline int ppu_iso_udf_walk(ppu_iso* iso, const ppu_iso_udf_ctx* u, uint32_t icb_lbn, uint32_t icb_pref,
                                   const char* parent, int depth) {
    ppu_iso_udf_fe fe;
    uint8_t* data = NULL;
    size_t dlen = 0, p = 0;
    int st;
    if (depth > PPU_ISO_MAX_DEPTH) return PPU_ISO_ERR_FORMAT;
    st = ppu_iso_udf_fe_read(u, icb_lbn, icb_pref, &fe);
    if (st != PPU_ISO_OK) return st;
    st = ppu_iso_udf_fe_data(u, &fe, icb_pref, &data, &dlen);
    ppu_iso_udf_fe_free(&fe);
    if (st != PPU_ISO_OK) return st;
    while (p + 38 <= dlen) {
        const uint8_t* f = data + p;
        uint8_t chars, lfi;
        uint32_t lbn;
        uint16_t pref, liu;
        size_t need, rec;
        if (ppu_iso_le16(f) != 257) break;
        chars = f[18];
        lfi = f[19];
        lbn = ppu_iso_le32(f + 24);
        pref = ppu_iso_le16(f + 28);
        liu = ppu_iso_le16(f + 36);
        need = 38 + (size_t)liu + lfi;
        rec = (need + 3) & ~(size_t)3;
        if (need > dlen - p) {
            st = PPU_ISO_ERR_FORMAT;
            break;
        }
        /* parent entries (bit 8) and deleted entries (bit 4) are not files on the disc */
        if (!(chars & 8) && !(chars & 4)) {
            char* name = ppu_iso_udf_dstring(f + 38 + liu, lfi);
            if (!name) {
                st = PPU_ISO_ERR_OOM;
                break;
            }
            if (name[0] != '\0') {
                char* path = ppu_iso_join(parent, name);
                if (!path) {
                    free(name);
                    st = PPU_ISO_ERR_OOM;
                    break;
                }
                if (chars & 2) {
                    ppu_iso_udf_fe cfe;
                    size_t idx = 0;
                    st = ppu_iso_udf_fe_read(u, lbn, pref, &cfe);
                    if (st == PPU_ISO_OK) {
                        st = ppu_iso_add_entry(iso, path, 1, cfe.size, &idx);
                        ppu_iso_udf_fe_free(&cfe);
                    }
                    if (st == PPU_ISO_OK) st = ppu_iso_udf_walk(iso, u, lbn, pref, path, depth + 1);
                } else {
                    ppu_iso_udf_fe cfe;
                    size_t idx = 0;
                    st = ppu_iso_udf_fe_read(u, lbn, pref, &cfe);
                    if (st == PPU_ISO_OK) {
                        st = ppu_iso_add_entry(iso, path, 0, cfe.size, &idx);
                        if (st == PPU_ISO_OK) st = ppu_iso_udf_file_extents(iso, u, idx, &cfe, pref);
                        ppu_iso_udf_fe_free(&cfe);
                    }
                }
                free(path);
                if (st != PPU_ISO_OK) {
                    free(name);
                    break;
                }
            }
            free(name);
        }
        p += rec;
    }
    free(data);
    return st;
}

static inline int ppu_iso_build_udf(ppu_iso* iso) {
    uint8_t s[PPU_ISO_SECTOR_SIZE];
    uint8_t lvd[PPU_ISO_SECTOR_SIZE];
    ppu_iso_udf_ctx u;
    uint32_t vds_len, vds_loc, fsd_lbn, fsd_pref, nmaps, o;
    uint32_t i, k, nsec;
    int have_pd = 0, have_lvd = 0, st;
    uint64_t fsd_lba;
    ppu_iso_udf_fe mfe;
    memset(&u, 0, sizeof u);
    u.iso = iso;
    st = ppu_iso_disc_read(iso, 256, 0, s, sizeof s);
    if (st != PPU_ISO_OK) return st;
    vds_len = ppu_iso_le32(s + 16);
    vds_loc = ppu_iso_le32(s + 20);
    nsec = vds_len / PPU_ISO_SECTOR_SIZE;
    if (nsec > 256) nsec = 256;
    for (i = 0; i < nsec; i++) {
        uint8_t d[PPU_ISO_SECTOR_SIZE];
        uint16_t t;
        st = ppu_iso_disc_read(iso, (uint64_t)vds_loc + i, 0, d, sizeof d);
        if (st != PPU_ISO_OK) return st;
        t = ppu_iso_le16(d);
        if (t == 5) {
            u.part_start = ppu_iso_le32(d + 188);
            have_pd = 1;
        } else if (t == 6) {
            memcpy(lvd, d, sizeof lvd);
            have_lvd = 1;
        } else if (t == 8) {
            break;
        }
    }
    if (!have_pd || !have_lvd) return PPU_ISO_ERR_FORMAT;
    fsd_lbn = ppu_iso_le32(lvd + 252);
    fsd_pref = ppu_iso_le16(lvd + 256);
    nmaps = ppu_iso_le32(lvd + 268);
    if (nmaps == 0 || nmaps > 16) return PPU_ISO_ERR_FORMAT;
    u.nmaps = nmaps;
    o = 440;
    for (k = 0; k < nmaps; k++) {
        uint32_t ln;
        if (o + 2 > PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_FORMAT;
        ln = lvd[o + 1];
        if (ln < 2 || o + ln > PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_FORMAT;
        if (lvd[o] == 1) {
            u.map_meta[k] = 0;
        } else {
            /* the identifier must name a metadata partition (udf_rename.py asserts this) */
            const uint8_t* ident = lvd + o + 5;
            size_t j;
            int found = 0;
            if (o + 40 + 4 > PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_FORMAT;
            for (j = 0; j + 8 <= 23; j++)
                if (memcmp(ident + j, "Metadata", 8) == 0) found = 1;
            if (!found) return PPU_ISO_ERR_FORMAT;
            u.map_meta[k] = 1;
            u.meta_loc[k] = ppu_iso_le32(lvd + o + 40);
        }
        o += ln;
    }
    /* the metadata file's extents (short descriptors) locate the metadata partition in the physical one */
    for (k = 0; k < nmaps; k++) {
        size_t p;
        if (!u.map_meta[k]) continue;
        fsd_lba = (uint64_t)u.part_start + u.meta_loc[k];
        st = ppu_iso_udf_fe_at(iso, fsd_lba, &mfe);
        if (st != PPU_ISO_OK) return st;
        for (p = 0; p + 8 <= mfe.ads_len; p += 8) {
            uint32_t ln = ppu_iso_le32(mfe.ads + p) & 0x3FFFFFFFu;
            uint32_t pos = ppu_iso_le32(mfe.ads + p + 4);
            uint32_t* np;
            uint32_t* nl;
            size_t ncap = u.n_meta + 1;
            np = (uint32_t*)realloc(u.meta_pos, ncap * sizeof(uint32_t));
            if (!np) { ppu_iso_udf_fe_free(&mfe); return PPU_ISO_ERR_OOM; }
            u.meta_pos = np;
            nl = (uint32_t*)realloc(u.meta_len, ncap * sizeof(uint32_t));
            if (!nl) { ppu_iso_udf_fe_free(&mfe); return PPU_ISO_ERR_OOM; }
            u.meta_len = nl;
            u.meta_pos[u.n_meta] = pos;
            u.meta_len[u.n_meta] = ln / PPU_ISO_SECTOR_SIZE;
            u.n_meta++;
        }
        ppu_iso_udf_fe_free(&mfe);
        break;
    }
    st = ppu_iso_udf_resolve(&u, fsd_lbn, fsd_pref, &fsd_lba);
    if (st == PPU_ISO_OK) st = ppu_iso_disc_read(iso, fsd_lba, 0, s, sizeof s);
    if (st == PPU_ISO_OK && ppu_iso_le16(s) != 256) st = PPU_ISO_ERR_FORMAT;
    if (st == PPU_ISO_OK) st = ppu_iso_udf_walk(iso, &u, ppu_iso_le32(s + 404), ppu_iso_le16(s + 408), "", 0);
    free(u.meta_pos);
    free(u.meta_len);
    return st;
}

/* ------------------------------------------------------------------ tree selection, lookup */

/* UDF 2.50 when sector 256 holds an AVDP (tag 2); else Joliet; else the ISO9660 primary descriptor. */
static inline int ppu_iso_build_tree(ppu_iso* iso) {
    uint8_t s[PPU_ISO_SECTOR_SIZE];
    uint32_t n;
    if (ppu_iso_disc_read(iso, 256, 0, s, sizeof s) == PPU_ISO_OK && ppu_iso_le16(s) == 2)
        return ppu_iso_build_udf(iso);
    for (n = 17; n < 32; n++) {
        if (ppu_iso_disc_read(iso, n, 0, s, sizeof s) != PPU_ISO_OK) break;
        if (s[0] == 255 || memcmp(s + 1, "CD001", 5) != 0) break;
        if (s[0] == 2 && (memcmp(s + 88, "%/@", 3) == 0 || memcmp(s + 88, "%/C", 3) == 0 ||
                          memcmp(s + 88, "%/E", 3) == 0))
            return ppu_iso_walk_iso(iso, ppu_iso_le32(s + 158), ppu_iso_le32(s + 166), "", 1, 0);
    }
    if (ppu_iso_disc_read(iso, 16, 0, s, sizeof s) != PPU_ISO_OK) return PPU_ISO_ERR_FORMAT;
    if (s[0] != 1 || memcmp(s + 1, "CD001", 5) != 0) return PPU_ISO_ERR_FORMAT;
    return ppu_iso_walk_iso(iso, ppu_iso_le32(s + 158), ppu_iso_le32(s + 166), "", 0, 0);
}

static inline int ppu_iso_build_hash(ppu_iso* iso) {
    size_t cap = 2, i;
    if (iso->n_entries == 0) return PPU_ISO_OK;
    while (cap < iso->n_entries * 2 + 2) cap <<= 1;
    iso->htab = (uint32_t*)calloc(cap, sizeof(uint32_t));
    if (!iso->htab) return PPU_ISO_ERR_OOM;
    iso->htab_mask = cap - 1;
    for (i = 0; i < iso->n_entries; i++) {
        size_t j = (size_t)(ppu_iso_hash_icase(iso->entries[i].path) & iso->htab_mask);
        while (iso->htab[j]) j = (j + 1) & iso->htab_mask;
        iso->htab[j] = (uint32_t)(i + 1);
    }
    return PPU_ISO_OK;
}

/* Turns a guest path into "/A/B" form: '\\' becomes '/', repeated and trailing separators go, "." is dropped,
 * ".." is refused, and a leading "dev_bdvd" component is removed. The root becomes "/". */
static inline int ppu_iso_normalize(const char* in, char* out, size_t cap) {
    const char* p = in;
    size_t o = 0, ncomp = 0;
    if (!in || cap < 2) return 0;
    out[0] = '\0';
    for (;;) {
        const char* s;
        size_t n;
        while (*p == '/' || *p == '\\') p++;
        if (*p == '\0') break;
        s = p;
        while (*p && *p != '/' && *p != '\\') p++;
        n = (size_t)(p - s);
        if (n == 1 && s[0] == '.') continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') return 0;
        ncomp++;
        if (ncomp == 1 && n == 8 && ppu_iso_icase_eqn(s, "dev_bdvd", 8)) continue;
        if (o + 1 + n + 1 > cap) return 0;
        out[o++] = '/';
        memcpy(out + o, s, n);
        o += n;
        out[o] = '\0';
    }
    if (o == 0) {
        out[0] = '/';
        out[1] = '\0';
    }
    return 1;
}

/* Case-insensitive lookup of a disc path such as "/PS3_GAME/USRDIR/EBOOT.BIN" or "PS3_GAME/USRDIR/EBOOT.BIN".
 * Returns NULL when the path is absent or the root. */
static inline const ppu_iso_entry* ppu_iso_find(const ppu_iso* iso, const char* path) {
    char norm[PPU_ISO_PATH_MAX];
    size_t j;
    if (!iso || !iso->htab || !path) return NULL;
    if (!ppu_iso_normalize(path, norm, sizeof norm)) return NULL;
    if (norm[1] == '\0') return NULL;
    j = (size_t)(ppu_iso_hash_icase(norm) & iso->htab_mask);
    for (;;) {
        uint32_t slot = iso->htab[j];
        const ppu_iso_entry* e;
        if (!slot) return NULL;
        e = &iso->entries[slot - 1];
        if (ppu_iso_icase_eq(e->path, norm)) return e;
        j = (j + 1) & iso->htab_mask;
    }
}

/* Direct children of dir_path (case-insensitive). Returns the total count and fills out[0..min(total, cap)).
 * out may be NULL when only the count is wanted. The returned pointers stay valid until ppu_iso_close. */
static inline size_t ppu_iso_list_dir(const ppu_iso* iso, const char* dir_path, const ppu_iso_entry** out,
                                      size_t cap) {
    char norm[PPU_ISO_PATH_MAX];
    const char* want;
    size_t want_len, total = 0, i;
    if (!iso || !dir_path) return 0;
    if (!ppu_iso_normalize(dir_path, norm, sizeof norm)) return 0;
    want = (norm[1] == '\0') ? "" : norm;
    want_len = strlen(want);
    for (i = 0; i < iso->n_entries; i++) {
        const ppu_iso_entry* e = &iso->entries[i];
        const char* slash = strrchr(e->path, '/');
        size_t parent_len = slash ? (size_t)(slash - e->path) : 0;
        if (parent_len != want_len) continue;
        if (!ppu_iso_icase_eqn(e->path, want, want_len)) continue;
        if (out && total < cap) out[total] = e;
        total++;
    }
    return total;
}

/* ------------------------------------------------------------------ reads */

/* Reads from a file, clamped to its size. Thread-safe: uses only the caller's buffer and stack bounce space.
 * Returns the number of bytes copied (0 at or past EOF) or a negative PPU_ISO_ERR_* code. */
static inline int64_t ppu_iso_read(const ppu_iso* iso, const ppu_iso_entry* e, uint64_t offset, void* dst,
                                   size_t len) {
    uint64_t avail = 0, limit, cum = 0;
    size_t done = 0, k;
    uint8_t* out = (uint8_t*)dst;
    if (!iso || !e) return PPU_ISO_ERR_NOT_FOUND;
    if (iso->open_status != PPU_ISO_OK) return iso->open_status;
    if (e->is_dir) return PPU_ISO_ERR_NOT_FOUND;
    if (len == 0) return 0;
    if (!dst) return PPU_ISO_ERR_FORMAT;
    if (e->inline_data) {
        avail = e->inline_len;
    } else {
        for (k = 0; k < e->n_extents; k++) avail += e->extents[k].bytes;
    }
    limit = e->size < avail ? e->size : avail;
    if (offset >= limit) return 0;
    if ((uint64_t)len > limit - offset) len = (size_t)(limit - offset);
    if (e->inline_data) {
        memcpy(out, e->inline_data + offset, len);
        return (int64_t)len;
    }
    for (k = 0; k < e->n_extents && done < len; k++) {
        const ppu_iso_extent* x = &e->extents[k];
        uint64_t ext_start = cum, pos;
        int st;
        cum += x->bytes;
        pos = offset + done;
        if (pos >= cum) continue;
        {
            uint64_t within = pos - ext_start;
            uint64_t room = cum - pos;
            size_t n = (len - done) < room ? (len - done) : (size_t)room;
            st = ppu_iso_disc_read(iso, x->lba, within, out + done, n);
            if (st != PPU_ISO_OK) return st;
            done += n;
        }
    }
    return (int64_t)done;
}

/* ------------------------------------------------------------------ EBOOT probe, open */

static inline int ppu_iso_classify_magic(const uint8_t* p) {
    if (p[0] == 0x7F && p[1] == 0x45 && p[2] == 0x4C && p[3] == 0x46) return PPU_ISO_EBOOT_ELF;
    if (p[0] == 0x53 && p[1] == 0x43 && p[2] == 0x45 && p[3] == 0x00) return PPU_ISO_EBOOT_SELF;
    return PPU_ISO_EBOOT_NONE;
}

static inline int ppu_iso_probe_eboot(ppu_iso* iso) {
    const ppu_iso_entry* e = ppu_iso_find(iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
    uint8_t sec[PPU_ISO_SECTOR_SIZE], dec[PPU_ISO_SECTOR_SIZE];
    uint64_t lba;
    int kind, st;
    if (!e) e = ppu_iso_find(iso, "/PS3_GAME/USRDIR/EBOOT.elf");
    if (!e || e->is_dir) return PPU_ISO_ERR_NOT_FOUND;
    if (e->size < 4) return PPU_ISO_ERR_FORMAT;
    if (e->inline_data) {
        if (e->inline_len < 4) return PPU_ISO_ERR_FORMAT;
        kind = ppu_iso_classify_magic(e->inline_data);
        if (!kind) return PPU_ISO_ERR_FORMAT;
        iso->eboot_kind = kind;
        return PPU_ISO_OK;
    }
    if (e->n_extents == 0) return PPU_ISO_ERR_FORMAT;
    lba = e->extents[0].lba;
    st = ppu_iso_disc_read(iso, lba, 0, sec, sizeof sec);
    if (st != PPU_ISO_OK) return st;
    kind = ppu_iso_classify_magic(sec);
    if (kind != PPU_ISO_EBOOT_NONE) {          /* readable as an executable: keep the current mode.
                                                * In encrypted mode this sector is already decrypted, so the mode
                                                * must not be cleared here (that would make every later read plain). */
        iso->eboot_kind = kind;
        return PPU_ISO_OK;
    }
    if (!iso->has_key) {
        iso->eboot_kind = PPU_ISO_EBOOT_ENCRYPTED;
        iso->need_key = 1;
        return PPU_ISO_ERR_NEED_KEY;
    }
    if (ppu_iso_in_region(iso, lba)) return PPU_ISO_ERR_FORMAT;  /* plain region but not an executable */
    ppu_iso_decrypt_sector(&iso->aes, lba, sec, dec);
    kind = ppu_iso_classify_magic(dec);
    if (kind == PPU_ISO_EBOOT_NONE) {
        iso->eboot_kind = PPU_ISO_EBOOT_ENCRYPTED;
        return PPU_ISO_ERR_BAD_KEY;
    }
    iso->eboot_kind = kind;
    iso->encrypted = 1;
    iso->need_key = 0;
    return PPU_ISO_OK;
}

/* Frees the file tree (entries, extents, inline data, hash) and leaves the byte source and key state alone. */
static inline void ppu_iso_tree_clear(ppu_iso* iso) {
    size_t i;
    for (i = 0; i < iso->n_entries; i++) {
        free(iso->entries[i].path);
        free(iso->entries[i].extents);
        free(iso->entries[i].inline_data);
    }
    free(iso->entries);
    free(iso->htab);
    iso->entries = NULL;
    iso->n_entries = 0;
    iso->cap_entries = 0;
    iso->htab = NULL;
    iso->htab_mask = 0;
}

/* Builds the tree and hash in the current mode (iso->encrypted). Sector reads depend on that mode. */
static inline int ppu_iso_build_all(ppu_iso* iso) {
    int st = ppu_iso_build_tree(iso);
    if (st != PPU_ISO_OK) return st;
    return ppu_iso_build_hash(iso);
}

static inline int ppu_iso_open_stream_impl(ppu_iso* out, ppu_iso_pread_fn pread_fn, void* user,
                                           uint64_t total_size, const uint8_t* opt_key16) {
    uint8_t s0[PPU_ISO_SECTOR_SIZE];
    uint32_t n, i;
    int st;
    if (!out || !pread_fn) return PPU_ISO_ERR_FORMAT;
    ppu_iso_reset_state(out);
    out->pread_fn = pread_fn;
    out->user = user;
    out->total_size = total_size;
    if (total_size < 17ull * PPU_ISO_SECTOR_SIZE) return PPU_ISO_ERR_FORMAT;
    if (opt_key16) {
        if (!ppu_iso_aes_setup(&out->aes, opt_key16)) return PPU_ISO_ERR_FORMAT;
        out->has_key = 1;
    }
    st = ppu_iso_disc_read(out, 0, 0, s0, sizeof s0);
    if (st != PPU_ISO_OK) return st;
    n = ppu_iso_be32(s0);
    if (n > 0 && n < 256) {
        out->n_regions = n;
        for (i = 0; i < n; i++) {
            out->reg_start[i] = ppu_iso_be32(s0 + 8 + i * 8);
            out->reg_end[i] = ppu_iso_be32(s0 + 12 + i * 8);
        }
    }
    /* The tree is read in plain mode first (correct for makeps3iso images and for plain regions). If that
     * fails and a key is present, retry with decryption on. The EBOOT probe then decides the mode. If it finds
     * encryption while the tree was built in plain mode, the tree is rebuilt in encrypted mode. */
    st = ppu_iso_build_all(out);
    if (st != PPU_ISO_OK) {
        /* No key and sector 0 lists plain regions: the file system is probably in encrypted sectors. */
        if (!out->has_key) return out->n_regions > 0 ? PPU_ISO_ERR_NEED_KEY : st;
        ppu_iso_tree_clear(out);
        out->encrypted = 1;
        st = ppu_iso_build_all(out);
        if (st != PPU_ISO_OK) return PPU_ISO_ERR_BAD_KEY;  /* the key does not decrypt the file system */
    }
    {
        int tree_enc = out->encrypted;
        st = ppu_iso_probe_eboot(out);
        if (st == PPU_ISO_OK && out->encrypted && !tree_enc) {
            ppu_iso_tree_clear(out);
            st = ppu_iso_build_all(out);
        }
    }
    return st;
}

/* Opens an image read through pread_fn (any 64-bit byte source). opt_key16 is the 16-byte disc key or NULL.
 * Returns PPU_ISO_OK, or the reason. On NEED_KEY the tree is still usable for listing. Call ppu_iso_close. */
/* Opens through pread_fn and keeps any file handle the caller already set up (ppu_iso_open_file). */
static inline int ppu_iso_open_stream_owned(ppu_iso* out, ppu_iso_pread_fn pread_fn, void* user, uint64_t total_size,
                                            const uint8_t* opt_key16) {
    int st = ppu_iso_open_stream_impl(out, pread_fn, user, total_size, opt_key16);
    if (out) {
        out->open_status = st;
        out->need_key = (st == PPU_ISO_ERR_NEED_KEY);
    }
    return st;
}

/* Public stream open. It marks the struct as not owning a file first, so an uninitialised struct is safe to pass
 * and close() never touches a garbage descriptor. Do not pass a struct that holds an open file from ppu_iso_open_file. */
static inline int ppu_iso_open_stream(ppu_iso* out, ppu_iso_pread_fn pread_fn, void* user, uint64_t total_size,
                                      const uint8_t* opt_key16) {
    if (out) {
        out->owns_handle = 0;
#if defined(_WIN32)
        out->fh = INVALID_HANDLE_VALUE;
        out->cs_ready = 0;
#else
        out->fd = -1;
#endif
    }
    return ppu_iso_open_stream_owned(out, pread_fn, user, total_size, opt_key16);
}

/* Loads a .dkey for the image, when given. With dkey_path NULL, tries "<iso minus extension>.dkey" and then
 * "<iso>.dkey". A key file that is present but not a key returns BAD_KEY. */
static inline int ppu_iso_key_for_file(const char* iso_path, const char* opt_dkey_path, uint8_t key[16],
                                       int* have_key) {
    char cand[PPU_ISO_PATH_MAX];
    size_t len = strlen(iso_path), dot = 0, sep = 0, i;
    int st;
    *have_key = 0;
    if (opt_dkey_path) {
        st = ppu_iso_load_key_file(opt_dkey_path, key);
        if (st == PPU_ISO_OK) *have_key = 1;
        return st;
    }
    for (i = 0; i < len; i++) {
        if (iso_path[i] == '/' || iso_path[i] == '\\') sep = i + 1;
        if (iso_path[i] == '.') dot = i + 1;
    }
    if (dot > sep + 1 && dot - 1 + 6 <= sizeof cand) {  /* "<base>.dkey" */
        memcpy(cand, iso_path, dot - 1);
        memcpy(cand + dot - 1, ".dkey", 6);
        st = ppu_iso_load_key_file(cand, key);
        if (st == PPU_ISO_OK) { *have_key = 1; return PPU_ISO_OK; }
        if (st == PPU_ISO_ERR_BAD_KEY) return st;
    }
    if (len + 6 <= sizeof cand) {  /* "<iso>.dkey" */
        memcpy(cand, iso_path, len);
        memcpy(cand + len, ".dkey", 6);
        st = ppu_iso_load_key_file(cand, key);
        if (st == PPU_ISO_OK) { *have_key = 1; return PPU_ISO_OK; }
        if (st == PPU_ISO_ERR_BAD_KEY) return st;
    }
    return PPU_ISO_OK;
}

/* Opens a disc image file. Uses CreateFile2FromAppW on UWP, the wide desktop open call on desktop Windows, and open() with
 * pread() on POSIX. A key comes from opt_dkey_path, or from a .dkey beside the image. */
static inline int ppu_iso_open_file(ppu_iso* out, const char* iso_path, const char* opt_dkey_path) {
    uint8_t key[16];
    int have_key = 0, st;
    int64_t size;
    if (!out || !iso_path) return PPU_ISO_ERR_FORMAT;
    memset(out, 0, sizeof *out);
#if defined(_WIN32)
    out->fh = INVALID_HANDLE_VALUE;
    if (!ppu_iso_os_open(iso_path, &out->fh)) return PPU_ISO_ERR_IO;
    out->owns_handle = 1;
    InitializeCriticalSection(&out->cs);
    out->cs_ready = 1;
    size = ppu_iso_os_size(out->fh);
#else
    out->fd = open(iso_path, O_RDONLY);
    if (out->fd < 0) {
        out->fd = -1;
        return PPU_ISO_ERR_IO;
    }
    out->owns_handle = 1;
    {
        off_t e = lseek(out->fd, 0, SEEK_END);
        size = e < 0 ? -1 : (int64_t)e;
    }
#endif
    if (size < 0) return PPU_ISO_ERR_IO;
    st = ppu_iso_key_for_file(iso_path, opt_dkey_path, key, &have_key);
    if (st != PPU_ISO_OK) {
        if (opt_dkey_path && st == PPU_ISO_ERR_NOT_FOUND) return PPU_ISO_ERR_IO;
        return st;
    }
    return ppu_iso_open_stream_owned(out, ppu_iso_file_pread, out, (uint64_t)size, have_key ? key : NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_PPU_ISO_H */
