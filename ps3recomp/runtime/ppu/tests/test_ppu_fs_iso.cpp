/*
 * ps3recomp - PS3_ISO_PATH disc mount in ppu_fs.cpp (host test).
 *
 * Builds a plain ISO and an encrypted ISO on disk, then drives the cellFs entry points against them:
 * open, read (multi-chunk and EOF), lseek, fstat/stat, opendir/readdir/getdents/closedir, sdata open,
 * AIO read (threads, no shared-position change), write refusal, the mods override, and the routing rule that
 * keeps /dev_hdd0 and friends away from the disc. The encryption key is a test value made here; no game or
 * Sony key is used. The encrypted case reads its key from PS3_ISO_DKEY.
 *
 *   test_ppu_fs_iso [DIR]     (DIR: where the images go; default TMPDIR or /tmp)
 */
#include <cctype>
#include <chrono>
#include <sys/stat.h>
#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "../ppu_fs.cpp"

/* ---- link stubs: nothing on these paths calls them ---- */
extern "C" {
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 0;
void vm_write32(uint64_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
void vm_write64(uint64_t a, uint64_t v) { uint64_t be = __builtin_bswap64(v); memcpy(vm_base + a, &be, 8); }
void ppu_guest_caller(char* out, size_t n) { if (n) out[0] = 0; }
void ps3_vfs_ps3game_fallback(char* path, size_t cap) { (void)path; (void)cap; }
void ydkj_host_bt(const char* tag) { (void)tag; }
void ps3_hle_register_ctx(uint32_t, const char*, void (*)(ppu_context*)) {}
unsigned long long ps3_qpc_us(void) {
    return (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
void ps3_perf_note(const char* fmt, ...) { (void)fmt; }
}
ps3_guest_caller_fn g_ps3_guest_caller = nullptr;
const char* edat_resolve(const char* host_path, char* buf, size_t cap) { (void)buf; (void)cap; return host_path; }

/* ---- guest memory helpers (big-endian, as the guest sees it) ---- */
static void wr32(uint32_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
static void wr64(uint32_t a, uint64_t v) { wr32(a, (uint32_t)(v >> 32)); wr32(a + 4, (uint32_t)v); }
static uint32_t rd32(uint32_t a) { uint32_t be; memcpy(&be, vm_base + a, 4); return __builtin_bswap32(be); }
static uint64_t rd64(uint32_t a) { return ((uint64_t)rd32(a) << 32) | rd32(a + 4); }
static void put_str(uint32_t a, const char* s) { memcpy(vm_base + a, s, strlen(s) + 1); }

static int fails = 0;
/* The condition is evaluated once: several checks call the cellFs helpers, which have side effects. */
#define CHECK(c, ...) do { const bool ck_ok_ = (c); printf(ck_ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ck_ok_) fails++; } while (0)

/* Guest scratch layout: strings at 0x1000, scalars at 0x2000, data buffers from 0x10000. */
static const uint32_t P_PATH = 0x1000, P_PATH2 = 0x1400, P_FD = 0x2000, P_NREAD = 0x2008, P_POS = 0x2010,
                      P_SB = 0x2100, P_DIRENT = 0x2200, P_AIO = 0x2400, P_IDPTR = 0x2440, P_CNT = 0x2448;
static const uint32_t BUF = 0x10000;

static uint8_t pat(uint64_t o) { return (uint8_t)((o * 131u) ^ (o >> 8) ^ 0x5au); }

/* ---- cellFs wrappers: return the CELL result (sign-extended) ---- */
static int64_t do_open(const char* path, uint32_t flags, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = flags; c.gpr[5] = P_FD;
    cellFsOpen(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_sdata_open(const char* path, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = 0; c.gpr[5] = P_FD;
    cellFsSdataOpen(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_read(uint32_t fd, uint32_t buf, uint64_t n, uint64_t* nread) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = buf; c.gpr[5] = n; c.gpr[6] = P_NREAD;
    cellFsRead(&c);
    if (nread) *nread = rd64(P_NREAD);
    return (int64_t)c.gpr[3];
}
static int64_t do_lseek(uint32_t fd, int64_t off, uint32_t whence, uint64_t* pos) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = (uint64_t)off; c.gpr[5] = whence; c.gpr[6] = P_POS;
    cellFsLseek(&c);
    if (pos) *pos = rd64(P_POS);
    return (int64_t)c.gpr[3];
}
static int64_t do_stat(const char* path, uint32_t mode_out_sb) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = mode_out_sb;
    cellFsStat(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_fstat(uint32_t fd, uint32_t sb) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = sb;
    cellFsFstat(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_close(uint32_t fd) {
    ppu_context c{}; c.gpr[3] = fd;
    cellFsClose(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_opendir(const char* path, uint32_t* fd_out) {
    put_str(P_PATH, path);
    ppu_context c{}; c.gpr[3] = P_PATH; c.gpr[4] = P_FD;
    cellFsOpendir(&c);
    if (fd_out) *fd_out = rd32(P_FD);
    return (int64_t)c.gpr[3];
}
static int64_t do_readdir(uint32_t fd, uint32_t dirent, uint64_t* nread) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = dirent; c.gpr[5] = P_NREAD;
    cellFsReaddir(&c);
    if (nread) *nread = rd64(P_NREAD);
    return (int64_t)c.gpr[3];
}
static int64_t do_getdents(uint32_t fd, uint32_t entries, uint32_t bytes, uint32_t* count) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = entries; c.gpr[5] = bytes; c.gpr[6] = P_CNT;
    cellFsGetDirectoryEntries(&c);
    if (count) *count = rd32(P_CNT);
    return (int64_t)c.gpr[3];
}
static int64_t do_closedir(uint32_t fd) {
    ppu_context c{}; c.gpr[3] = fd;
    cellFsClosedir(&c);
    return (int64_t)c.gpr[3];
}
static int64_t do_write(uint32_t fd, uint32_t buf, uint64_t n) {
    ppu_context c{}; c.gpr[3] = fd; c.gpr[4] = buf; c.gpr[5] = n; c.gpr[6] = P_NREAD;
    cellFsWrite(&c);
    return (int64_t)c.gpr[3];
}
/* One AIO read of len bytes at off into guest buf, through a CellFsAio at guest aio. */
static void aio_read(uint32_t aio, uint32_t fd, uint64_t off, uint32_t buf, uint64_t len) {
    wr32(aio + 0x00, fd); wr64(aio + 0x08, off); wr32(aio + 0x10, buf); wr64(aio + 0x18, len);
    ppu_context c{}; c.gpr[3] = aio; c.gpr[4] = P_IDPTR; c.gpr[5] = 0;
    cellFsAioRead(&c);
}

/* ---- synthetic image builder (ISO9660, data sectors at fixed LBAs) ---- */
#define SEC 2048u
static void be32p(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static void le32p(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void le16p(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

struct ient { const char* name; uint32_t lba; uint32_t size; int isdir; };

static size_t rec(uint8_t* p, uint32_t lba, uint32_t size, int isdir, const char* name) {
    /* dot and dotdot are one byte each (0x00 and 0x01); every other name is a C string */
    const size_t nlen = (name[1] == 0 && name[0] <= 1) ? 1 : strlen(name);
    size_t len = 33 + nlen;
    if (nlen % 2 == 0) len++;
    memset(p, 0, len);
    p[0] = (uint8_t)len;
    le32p(p + 2, lba); be32p(p + 6, lba);
    le32p(p + 10, size); be32p(p + 14, size);
    p[25] = isdir ? 2 : 0;
    le16p(p + 28, 1);
    p[32] = (uint8_t)nlen;
    memcpy(p + 33, name, nlen);
    return len;
}
static void dir_sector(uint8_t* sec, uint32_t self, uint32_t parent, const ient* ents, int n) {
    size_t off = 0;
    static const char dot[2] = {0, 0}, dotdot[2] = {1, 0};
    off += rec(sec + off, self, SEC, 1, dot);
    off += rec(sec + off, parent, SEC, 1, dotdot);
    for (int i = 0; i < n; i++) off += rec(sec + off, ents[i].lba, ents[i].size, ents[i].isdir, ents[i].name);
}

/* Layout: 16 PVD, 17 terminator, 18 root, 19 PS3_GAME, 20 USRDIR, 21-22 EBOOT.elf (4096 B), 23 DATA.BIN (2048 B),
 * 24-170 BIG.BIN (300000 B, multi-chunk), 171 SDATA.SDAT (100 B), 172 PARAM.SFO (64 B); 176 sectors total. */
static const uint32_t TOTAL_SECTORS = 176, BIG_SIZE = 300000, EBOOT_SIZE = 4096, DATA_SIZE = 2048,
                      SDATA_SIZE = 62, SFO_SIZE = 64;
static const char SDATA_TEXT[] = "plain sdata container for the disc test: not NPD, served as is";
static_assert(sizeof SDATA_TEXT - 1 == SDATA_SIZE, "SDATA_SIZE must match SDATA_TEXT");

static uint8_t* build_image(size_t* out_len) {
    const size_t total = (size_t)TOTAL_SECTORS * SEC;
    uint8_t* img = (uint8_t*)calloc(1, total);
    if (!img) return nullptr;
    uint8_t* s = img + 16 * SEC;
    s[0] = 1; memcpy(s + 1, "CD001", 5); s[6] = 1;
    {
        static const char zero[2] = {0, 0};
        rec(s + 156, 18, SEC, 1, zero);
    }
    s = img + 17 * SEC; s[0] = 255; memcpy(s + 1, "CD001", 5); s[6] = 1;
    static const ient root[] = { {"PS3_GAME", 19, SEC, 1}, {"PARAM.SFO;1", 172, SFO_SIZE, 0} };
    static const ient game[] = { {"USRDIR", 20, SEC, 1} };
    static const ient usr[] = { {"EBOOT.ELF;1", 21, EBOOT_SIZE, 0}, {"DATA.BIN;1", 23, DATA_SIZE, 0},
                                {"BIG.BIN;1", 24, BIG_SIZE, 0}, {"SDATA.SDAT;1", 171, SDATA_SIZE, 0} };
    dir_sector(img + 18 * SEC, 18, 18, root, 2);
    dir_sector(img + 19 * SEC, 19, 18, game, 1);
    dir_sector(img + 20 * SEC, 20, 19, usr, 4);
    /* EBOOT: ELF64 big-endian, e_machine 21 (PPC64), then a pattern. */
    uint8_t* e = img + 21 * SEC;
    for (uint32_t i = 0; i < EBOOT_SIZE; i++) e[i] = (uint8_t)(i * 5 + 9);
    e[0] = 0x7f; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 2; e[5] = 2;
    e[18] = 0; e[19] = 21;
    memcpy(img + 23 * SEC, "MODTEST-ISO-DATA", 16);
    for (uint64_t i = 0; i < BIG_SIZE; i++) img[(size_t)24 * SEC + i] = pat(i);
    memcpy(img + 171 * SEC, SDATA_TEXT, sizeof SDATA_TEXT - 1);
    memcpy(img + 172 * SEC, "PSF\0sfo-stub", 12);
    *out_len = total;
    return img;
}

/* sector-0 region table: one plain region [0, last]; later sectors are AES-encrypted by the caller */
static void set_region(uint8_t* img, uint32_t last) {
    be32p(img, 1); be32p(img + 8, 0); be32p(img + 12, last);
}

static bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    return ok;
}

static bool make_plain(const std::string& path) {
    size_t len = 0;
    uint8_t* img = build_image(&len);
    if (!img) return false;
    bool ok = write_file(path, img, len);
    free(img);
    return ok;
}

/* Encrypted image: plain region covers sectors 0..17 (sector 0 table, PVD, terminator), every later sector is
 * encrypted with the given key. Without the key the tree cannot be parsed, so the mount reports NEED_KEY. */
static const uint8_t KEY[16] = {0x13, 0x37, 0xC0, 0xDE, 0x5A, 0x6B, 0x7C, 0x8D, 0x9E, 0xAF, 0xB0, 0xC1, 0xD2, 0xE3, 0xF4, 0x05};
static bool make_encrypted(const std::string& path) {
    size_t len = 0;
    uint8_t* img = build_image(&len);
    if (!img) return false;
    ppu_iso_aes a;
    ppu_iso_aes_setup(&a, KEY);
    set_region(img, 17);
    for (uint32_t lba = 18; lba < TOTAL_SECTORS; lba++) {
        uint8_t tmp[SEC];
        ppu_iso_encrypt_sector(&a, lba, img + (size_t)lba * SEC, tmp);
        memcpy(img + (size_t)lba * SEC, tmp, SEC);
    }
    bool ok = write_file(path, img, len);
    free(img);
    return ok;
}

static std::string hex_key_text() {
    static const char hx[] = "0123456789abcdef";
    std::string s;
    for (int i = 0; i < 16; i++) { s += hx[KEY[i] >> 4]; s += hx[KEY[i] & 15]; }
    return s + "\n";
}

static void set_env(const char* k, const char* v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

/* Lists the names in a directory through readdir; the names are the visible child names without ";1". */
static std::set<std::string> list_names(const char* path, int* calls) {
    std::set<std::string> names;
    uint32_t fd = 0;
    int64_t rc = do_opendir(path, &fd);
    if (rc != 0) return names;
    for (;;) {
        uint64_t nread = 0;
        do_readdir(fd, BUF + 0x3000, &nread);
        if (calls) (*calls)++;
        if (nread == 0) break;
        std::string nm((const char*)vm_base + BUF + 0x3000 + 2, vm_base[BUF + 0x3000 + 1]);
        names.insert(nm);
    }
    do_closedir(fd);
    return names;
}

static bool has_name(const std::set<std::string>& names, const char* base) {
    for (auto const& n : names) {
        std::string u = n;
        for (char& c : u) c = (char)toupper((unsigned char)c);
        if (u.compare(0, strlen(base), base) == 0) return true;
    }
    return false;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static uint8_t mem[4u << 20];
    vm_base = mem;
    ppu_vm_size = sizeof mem;

    const std::string dir = argc > 1 ? argv[1] : (getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    const std::string plainPath = dir + "/iso_test_plain.iso";
    const std::string encPath = dir + "/iso_test_enc.iso";
    /* The key sits in its own folder: ppu_iso_open_file loads a .dkey beside the image on its own, which would
     * hide the keyless case. */
    const std::string keyDir = dir + "/iso_test_keys";
    const std::string dkeyPath = keyDir + "/iso_test_enc.dkey";
    const std::string modsDir = dir + "/iso_test_mods";

    /* The mods root and the dkey are read when first used, so set them before any cellFs call. */
#ifdef _WIN32
    _mkdir(keyDir.c_str());
#else
    mkdir(keyDir.c_str(), 0777);
#endif
    if (!make_plain(plainPath) || !make_encrypted(encPath) || !write_file(dkeyPath, hex_key_text().data(), 33)) {
        printf("[FAIL] could not write the test images under %s\n", dir.c_str());
        return 1;
    }
    /* Language overlay (DES_LANG_DIR), with the same layout as USRDIR: BIG.BIN, DATA.BIN and MENU/menu.drb.
     * /dev_hdd1 maps to its own host folder, which holds a stale cache copy of USRDIR/BIG.BIN. PS3_HDD1_ROOT is read
     * once, at the first guest path, so it is set here. */
    const std::string langDir = dir + "/iso_test_lang";
    const std::string hdd1Dir = dir + "/iso_test_hdd1";
    const std::string cacheCopy = hdd1Dir + "/cache/copy.bin";
#ifdef _WIN32
    _mkdir(langDir.c_str()); _mkdir((langDir + "/MENU").c_str());
    _mkdir(hdd1Dir.c_str()); _mkdir((hdd1Dir + "/cache").c_str());
#else
    mkdir(langDir.c_str(), 0777); mkdir((langDir + "/MENU").c_str(), 0777);
    mkdir(hdd1Dir.c_str(), 0777); mkdir((hdd1Dir + "/cache").c_str(), 0777);
#endif
    const char kLangBig[] = "ARABIC-BIG-FILE";
    const char kLangData[] = "ARABIC-DATA";
    const char kLangMenu[] = "ARABIC-MENU-DRB";
    const char kCacheCopy[] = "STALE-ENGLISH-CACHE";
    write_file(langDir + "/BIG.BIN", kLangBig, sizeof kLangBig - 1);
    write_file(langDir + "/DATA.BIN", kLangData, sizeof kLangData - 1);
    write_file(langDir + "/MENU/menu.drb", kLangMenu, sizeof kLangMenu - 1);
    write_file(cacheCopy, kCacheCopy, sizeof kCacheCopy - 1);
    set_env("PS3_HDD1_ROOT", hdd1Dir.c_str());

    /* Mods: DES_MODS_DIR/DATA.BIN replaces the disc's USRDIR/DATA.BIN for read-only opens and stats. */
#ifdef _WIN32
    _mkdir(modsDir.c_str());
#else
    mkdir(modsDir.c_str(), 0777);
#endif
    const char kMod[] = "MODDED-DATA";
    write_file(modsDir + "/DATA.BIN", kMod, sizeof kMod - 1);
    set_env("DES_MODS_DIR", modsDir.c_str());
    set_env("PS3_ISO_PATH", plainPath.c_str());
    set_env("PS3_ISO_DKEY", nullptr);

    const char* EB = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf";
    const char* BIG = "/dev_bdvd/PS3_GAME/USRDIR/BIG.BIN";
    const char* DATA = "/dev_bdvd/PS3_GAME/USRDIR/DATA.BIN";

    /* ---- A: plain image ---- */
    printf("-- plain image\n");
    uint32_t fd = 0;
    int64_t rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && fd >= 3, "open EBOOT.elf on the disc returns a virtual fd (%u)", fd);
    uint64_t n = 0;
    CHECK(do_read(fd, BUF, 4, &n) == 0 && n == 4 && vm_base[BUF] == 0x7f && vm_base[BUF + 1] == 'E' &&
          vm_base[BUF + 2] == 'L' && vm_base[BUF + 3] == 'F', "read returns the ELF magic");
    uint64_t pos = 0;
    CHECK(do_lseek(fd, 18, CELL_FS_SEEK_SET, &pos) == 0 && pos == 18, "lseek SET to 18");
    CHECK(do_read(fd, BUF, 2, &n) == 0 && n == 2 && vm_base[BUF] == 0x00 && vm_base[BUF + 1] == 21,
          "read after seek gives e_machine 21");
    CHECK(do_lseek(fd, 0, CELL_FS_SEEK_END, &pos) == 0 && pos == EBOOT_SIZE, "lseek END reports the entry size");
    CHECK(do_lseek(fd, -4, CELL_FS_SEEK_CUR, &pos) == 0 && pos == EBOOT_SIZE - 4, "lseek CUR -4 from the end");
    CHECK(do_lseek(fd, -100, CELL_FS_SEEK_SET, &pos) == 0 && pos == 0, "lseek to a negative offset clamps to 0");
    /* read exactly to EOF, then one more read: 0 bytes and CELL_OK */
    CHECK(do_lseek(fd, 0, CELL_FS_SEEK_SET, nullptr) == 0, "rewind");
    CHECK(do_read(fd, BUF, EBOOT_SIZE + 512, &n) == 0 && n == EBOOT_SIZE, "read past EOF returns only the remaining bytes");
    CHECK(do_read(fd, BUF, 64, &n) == 0 && n == 0, "read at EOF returns 0 bytes with CELL_OK");
    CHECK(do_fstat(fd, P_SB) == 0 && rd64(P_SB + 0x24) == EBOOT_SIZE, "fstat of the open disc fd reports the size");
    CHECK(do_close(fd) == 0, "close the disc fd");
    CHECK(do_read(fd, BUF, 4, &n) != 0, "a closed disc fd no longer reads");

    /* multi-chunk read of BIG.BIN in 64 KiB pieces, verified byte by byte */
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "open BIG.BIN");
    uint64_t total = 0; bool good = true;
    for (;;) {
        uint64_t got = 0;
        if (do_read(fd, BUF, 0x10000, &got) != 0) { good = false; break; }
        if (got == 0) break;
        for (uint64_t i = 0; i < got; i++) if (vm_base[BUF + i] != pat(total + i)) { good = false; break; }
        total += got;
        if (!good) break;
    }
    CHECK(good && total == BIG_SIZE, "BIG.BIN reads in 64 KiB chunks: %llu bytes, all match", (unsigned long long)total);
    do_close(fd);

    CHECK(do_stat(BIG, P_SB) == 0 && rd64(P_SB + 0x24) == BIG_SIZE && !(rd32(P_SB) & CELL_FS_S_IFDIR),
          "stat BIG.BIN: a file of %u bytes", BIG_SIZE);
    CHECK(do_stat("/dev_bdvd", P_SB) == 0 && (rd32(P_SB) & CELL_FS_S_IFDIR) && rd64(P_SB + 0x24) == 0,
          "stat /dev_bdvd: a directory with size 0");
    CHECK(do_stat("/app_home", P_SB) == 0 && (rd32(P_SB) & CELL_FS_S_IFDIR),
          "stat /app_home: a directory (the disc root)");
    CHECK((int64_t)do_open("/dev_bdvd", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_EISDIR,
          "open /dev_bdvd returns EISDIR");
    CHECK((int64_t)do_open("/app_home", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_EISDIR,
          "open /app_home returns EISDIR");

    /* directory listing: readdir, then getdents */
    int calls = 0;
    std::set<std::string> names = list_names("/dev_bdvd/PS3_GAME/USRDIR", &calls);
    CHECK(names.size() == 4 && has_name(names, "EBOOT.ELF") && has_name(names, "DATA.BIN") &&
          has_name(names, "BIG.BIN") && has_name(names, "SDATA.SDAT"),
          "readdir lists the four USRDIR files (%zu names)", names.size());
    uint32_t dfd = 0;
    do_opendir("/dev_bdvd/PS3_GAME/USRDIR", &dfd);
    uint32_t count = 0;
    CHECK(do_getdents(dfd, BUF + 0x4000, 312 * 8, &count) == 0 && count == 4,
          "getdents returns all four entries in one batch (count %u)", count);
    CHECK(vm_base[BUF + 0x4000 + 52] == CELL_FS_TYPE_REG && rd32(BUF + 0x4000) == (CELL_FS_S_IFREG | 0x1B6),
          "getdents entry carries the file type and mode");
    CHECK(do_getdents(dfd, BUF + 0x4000, 312 * 8, &count) == 0 && count == 0, "getdents at the end returns 0");
    do_closedir(dfd);
    names = list_names("/dev_bdvd/PS3_GAME", nullptr);
    CHECK(names.size() == 1 && has_name(names, "USRDIR"), "readdir of PS3_GAME lists USRDIR");
    CHECK((int64_t)do_opendir("/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf", nullptr) == (int64_t)CELL_FS_ENOENT,
          "opendir on a file returns ENOENT");

    /* writes on the disc are refused */
    rc = do_open("/dev_bdvd/PS3_GAME/NEW.TXT", CELL_FS_O_WRONLY | CELL_FS_O_CREAT, nullptr);
    CHECK(rc == (int64_t)CELL_FS_EIO, "create on the disc returns EIO");
    rc = do_open(BIG, CELL_FS_O_RDWR, nullptr);
    CHECK(rc == (int64_t)CELL_FS_EIO, "read-write open of a disc file returns EIO");
    rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_write(fd, BUF, 4) == (int64_t)CELL_FS_EIO, "write to a disc fd returns EIO");
    do_close(fd);

    /* the disc is only for /dev_bdvd, /app_home and PS3_GAME: hdd and flash paths never reach it */
    rc = do_open("/dev_hdd0/PS3_GAME/USRDIR/BIG.BIN", CELL_FS_O_RDONLY, nullptr);
    CHECK(rc != 0, "/dev_hdd0 is not routed to the disc");
    rc = do_stat("/dev_flash/PS3_GAME/USRDIR/BIG.BIN", P_SB);
    CHECK(rc != 0, "/dev_flash is not routed to the disc");

    /* app_home maps to the disc root */
    rc = do_open("/app_home/PS3_GAME/USRDIR/EBOOT.elf", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && fd >= 3, "/app_home/... opens the disc file");
    do_close(fd);

    /* a relative PS3_GAME/... path is the disc too */
    rc = do_open("PS3_GAME/USRDIR/BIG.BIN", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "relative PS3_GAME/... opens the disc file");
    if (rc == 0) do_close(fd);

    /* sdata: a plain container is served as is */
    rc = do_sdata_open("/dev_bdvd/PS3_GAME/USRDIR/SDATA.SDAT", &fd);
    CHECK(rc == 0 && fd >= 3, "sdata open of a plain container");
    CHECK(do_read(fd, BUF, 200, &n) == 0 && n == SDATA_SIZE &&
          memcmp(vm_base + BUF, SDATA_TEXT, SDATA_SIZE) == 0, "sdata read returns the container bytes");
    do_close(fd);

    /* mods: a DES_MODS_DIR file wins over the disc for reads and stats; other files still come from the disc */
    rc = do_open(DATA, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kMod - 1 &&
          memcmp(vm_base + BUF, kMod, sizeof kMod - 1) == 0, "DES_MODS_DIR file overrides the disc on open");
    do_close(fd);
    CHECK(do_stat(DATA, P_SB) == 0 && rd64(P_SB + 0x24) == sizeof kMod - 1, "stat sees the mod file's size");
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 16, &n) == 0 && vm_base[BUF] == pat(0), "a file with no mod still reads from the disc");
    do_close(fd);

    /* AIO: several threads, absolute offsets, the fd's sequential position untouched */
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "open BIG.BIN for AIO");
    do_lseek(fd, 1234, CELL_FS_SEEK_SET, nullptr);
    const uint32_t aio_fd = fd;
    aio_read(P_AIO, aio_fd, 5000, BUF + 0x20000, 16);
    bool aio_ok = true;
    for (uint32_t i = 0; i < 16; i++) if (vm_base[BUF + 0x20000 + i] != pat(5000 + i)) aio_ok = false;
    CHECK(aio_ok, "AIO read at offset 5000 returns that data");
    uint64_t seqn = 0;
    CHECK(do_read(aio_fd, BUF, 4, &seqn) == 0 && seqn == 4 && vm_base[BUF] == pat(1234) &&
          vm_base[BUF + 3] == pat(1237), "a sequential read after AIO continues at the fd's own position (1234)");

    std::atomic<int> bad{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; t++) {
        th.emplace_back([&, t]() {
            const uint32_t aio_t = 0x3000 + t * 0x40;
            const uint32_t buf_t = 0x40000 + t * 0x4000;
            uint32_t seed = 0x9e3779b9u * (t + 1);
            for (int k = 0; k < 150; k++) {
                seed = seed * 1664525u + 1013904223u;
                uint64_t off = seed % (BIG_SIZE - 512);
                uint32_t len = 1 + (seed >> 8) % 500;
                aio_read(aio_t, aio_fd, off, buf_t, len);
                for (uint32_t i = 0; i < len; i++)
                    if (vm_base[buf_t + i] != pat(off + i)) { bad++; break; }
            }
        });
    }
    for (auto& x : th) x.join();
    CHECK(bad.load() == 0, "600 AIO reads from 4 threads on one disc fd: no wrong bytes");
    do_close(aio_fd);

    /* ---- B: encrypted image, no key: the mount fails, so disc paths fall back to the host tree ---- */
    printf("-- encrypted image, no key\n");
    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", encPath.c_str());
    set_env("PS3_ISO_DKEY", nullptr);
    rc = do_open(BIG, CELL_FS_O_RDONLY, nullptr);
    CHECK(rc != 0, "encrypted image without a key is not served (host fallback)");

    /* ---- C: encrypted image with its key ---- */
    printf("-- encrypted image, dkey\n");
    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", encPath.c_str());
    set_env("PS3_ISO_DKEY", dkeyPath.c_str());
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "encrypted image opens with PS3_ISO_DKEY");
    good = true; total = 0;
    for (;;) {
        uint64_t got = 0;
        if (do_read(fd, BUF, 0x10000, &got) != 0) { good = false; break; }
        if (got == 0) break;
        for (uint64_t i = 0; i < got; i++) if (vm_base[BUF + i] != pat(total + i)) { good = false; break; }
        total += got;
        if (!good) break;
    }
    CHECK(good && total == BIG_SIZE, "encrypted BIG.BIN decrypts to the plain content (%llu bytes)", (unsigned long long)total);
    do_close(fd);
    rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 4, &n) == 0 && vm_base[BUF] == 0x7f, "encrypted EBOOT.elf reads its magic");
    do_close(fd);

    /* ---- D: PS3_ISO_PATH empty counts as unset: nothing is mounted ---- */
    printf("-- PS3_ISO_PATH empty\n");
    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", "");
    set_env("PS3_ISO_DKEY", nullptr);
    rc = do_open(BIG, CELL_FS_O_RDONLY, nullptr);
    CHECK(rc != 0, "empty PS3_ISO_PATH serves no disc content");
    rc = do_open(DATA, CELL_FS_O_RDONLY, nullptr);
    CHECK(rc == 0, "with no disc mounted, the mods folder still serves USRDIR/DATA.BIN from the host tree");

    /* ---- E: DES_LANG_DIR overlay (LocalState\\lang_ar): it beats the .iso; DES_MODS_DIR beats it; cache copies refused ---- */
    printf("-- DES_LANG_DIR overlay over the mounted image\n");
    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_DIR", "");
    set_env("DES_LANG_DIR", langDir.c_str());
    set_env("PS3_ISO_PATH", plainPath.c_str());
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kLangBig - 1 &&
          memcmp(vm_base + BUF, kLangBig, sizeof kLangBig - 1) == 0,
          "DES_LANG_DIR file overrides a file inside the mounted .iso (cellFsOpen + cellFsRead)");
    do_close(fd);
    CHECK(do_stat(BIG, P_SB) == 0 && rd64(P_SB + 0x24) == sizeof kLangBig - 1 && !(rd32(P_SB) & CELL_FS_S_IFDIR),
          "cellFsStat reports the overlay file's size, not the disc's");
    rc = do_open(EB, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 4, &n) == 0 && vm_base[BUF] == 0x7f,
          "a file with no overlay still comes from the .iso (EBOOT.elf)");
    do_close(fd);
    rc = do_open("/dev_bdvd/PS3_GAME/USRDIR/MENU/menu.drb", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kLangMenu - 1 &&
          memcmp(vm_base + BUF, kLangMenu, sizeof kLangMenu - 1) == 0,
          "a DES_LANG_DIR file in a subfolder (MENU/menu.drb) overrides the disc");
    do_close(fd);

    printf("-- DES_MODS_DIR over DES_LANG_DIR\n");
    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_DIR", modsDir.c_str());
    set_env("DES_LANG_DIR", langDir.c_str());
    set_env("PS3_ISO_PATH", plainPath.c_str());
    rc = do_open(DATA, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kMod - 1 &&
          memcmp(vm_base + BUF, kMod, sizeof kMod - 1) == 0,
          "DES_MODS_DIR wins over DES_LANG_DIR when both hold USRDIR/DATA.BIN");
    do_close(fd);
    CHECK(do_stat(DATA, P_SB) == 0 && rd64(P_SB + 0x24) == sizeof kMod - 1,
          "stat follows the same order: the mod's size, not the overlay's");
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kLangBig - 1 &&
          memcmp(vm_base + BUF, kLangBig, sizeof kLangBig - 1) == 0,
          "where no mod exists, the overlay still beats the .iso");
    do_close(fd);

    printf("-- /dev_hdd1/cache copies with DES_LANG_DIR\n");
    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_DIR", "");
    set_env("DES_LANG_DIR", "");
    rc = do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kCacheCopy - 1,
          "control: with no overlay set, the cache copy is served");
    do_close(fd);
    ppu_fs_iso_reset_for_test();
    set_env("DES_LANG_DIR", langDir.c_str());
    CHECK((int64_t)do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT,
          "with DES_LANG_DIR holding files, a /dev_hdd1/cache copy is refused (ENOENT)");
    CHECK((int64_t)do_stat("/dev_hdd1/cache/copy.bin", P_SB) == (int64_t)CELL_FS_ENOENT,
          "the same refusal applies to cellFsStat");

    printf("-- DES_LANG_DIR cleared (switch back to English)\n");
    ppu_fs_iso_reset_for_test();
    set_env("DES_LANG_DIR", "");
    rc = do_open(BIG, CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 16, &n) == 0 && vm_base[BUF] == pat(0),
          "cleared DES_LANG_DIR: BIG.BIN comes from the .iso again");
    do_close(fd);
    rc = do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "cleared DES_LANG_DIR: the cache copy is served again");
    do_close(fd);

    /* ---- F: DES_MODS_CACHE_SYNCED (Round 75): XboxShell sets "1" only when /dev_hdd1/cache matches the overlays ---- */
    printf("-- DES_MODS_CACHE_SYNCED gate (overlay set, /dev_hdd1/cache copy)\n");
    set_env("DES_MODS_DIR", "");
    set_env("DES_LANG_DIR", langDir.c_str());
    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", "1");
    rc = do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0 && do_read(fd, BUF, 64, &n) == 0 && n == sizeof kCacheCopy - 1,
          "DES_MODS_CACHE_SYNCED=1 with an overlay: the synced cache copy is served");
    do_close(fd);
    CHECK((int64_t)do_stat("/dev_hdd1/cache/copy.bin", P_SB) == 0,
          "DES_MODS_CACHE_SYNCED=1: cellFsStat also serves the synced copy");

    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", "0");
    CHECK((int64_t)do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT,
          "DES_MODS_CACHE_SYNCED=0: the cache copy is still refused (ENOENT)");

    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", nullptr);
    CHECK((int64_t)do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT,
          "DES_MODS_CACHE_SYNCED unset: the cache copy is still refused (ENOENT)");

    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", "yes");
    CHECK((int64_t)do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT,
          "DES_MODS_CACHE_SYNCED=yes (not exactly \"1\"): still refused");

    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", "10");
    CHECK((int64_t)do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, nullptr) == (int64_t)CELL_FS_ENOENT,
          "DES_MODS_CACHE_SYNCED=10 (starts with 1, not exactly \"1\"): still refused");

    /* the gate is read once per probe: a later change without a reset has no effect */
    ppu_fs_iso_reset_for_test();
    set_env("DES_MODS_CACHE_SYNCED", "1");
    rc = do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, &fd);
    do_close(fd);
    set_env("DES_MODS_CACHE_SYNCED", "0");
    rc = do_open("/dev_hdd1/cache/copy.bin", CELL_FS_O_RDONLY, &fd);
    CHECK(rc == 0, "the synced gate is latched by the probe: a later \"0\" without a reset does not re-block");
    do_close(fd);
    set_env("DES_MODS_CACHE_SYNCED", nullptr);
    set_env("DES_LANG_DIR", "");

    /* leave the process clean for other tests */
    ppu_fs_iso_reset_for_test();
    set_env("PS3_ISO_PATH", nullptr);

    printf("\nResults: %s (%d failure(s))\n", fails ? "FAIL" : "OK", fails);
    return fails ? 1 : 0;
}
