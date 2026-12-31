/*
 * ps3recomp - cellFs VFS (sys_fs HLE)
 *
 * Backs the game's file I/O with the real host filesystem so it can load its
 * data/config/assets. Guest PS3 paths (/dev_bdvd/..., /app_home/..., /dev_hdd0,
 * etc.) are translated to a host root (the game directory that contains
 * PS3_GAME), set by the boot harness from the EBOOT path (or $PS3_VFS_ROOT).
 *
 * Only the calls the boot actually imports are implemented:
 *   cellFsOpen/Close/Read/Write/Lseek/Stat/Fstat/Opendir/Readdir/Closedir/
 *   Mkdir/Rmdir/Unlink/Fsync.
 *
 * Context-aware HLE: guest pointers (path, buffers, out params) are read/written
 * through vm_base in big-endian.
 */
#define PPU_NO_INLINE_STORES   /* declares its own out-of-line vm_write32/64 below */
#include "ppu_recomp.h"      /* ppu_context */
#include "../../libs/filesystem/edat.h"
#include "des_verbose_log.h"   /* DES_VLOG: per-event logs, opt-in */
#include "ps3emu/nid.h"      /* ps3_compute_nid */
#include "ps3emu/guest_call.h" /* ps3_invoke_guest: AIO completion is a guest OPD */
#include "sdata_decrypt.h"   /* SDATA/EDAT (NPD) decryption for cellFsSdataOpen */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>       /* [ioprof] */
extern "C" void ioprof_note(int is_write, unsigned long long bytes);  /* defined below, used by the read path above; extern "C" because cellFs.c (C) links it */
#include <mutex>
#include <atomic>
#include <sys/stat.h>
#include "../platform/win32_dirent.h"   /* <dirent.h>, or a Win32 stand-in */
#include "ppu_iso.h"          /* PS3 disc image reader: PS3_ISO_PATH mounts a read-only disc */

/* Guest-resolving host backtrace (ppu_loader.cpp). Must be declared at file scope:
 * `extern "C"` inside a function body is ill-formed in C++. */
extern "C" void ydkj_host_bt(const char* tag);
#include <fcntl.h>
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#include <io.h>          /* open/close on MinGW */
#elif defined(PS3RECOMP_UWP)
/* UWP POSIX branch. <unistd.h> here is xbox/uwp_include/unistd.h: it brings
 * the UCRT's open family and supplies the POSIX two-argument mkdir the
 * HOST_MKDIR below spells, fseeko/ftello, ftruncate and the S_IS* / S_IFLNK
 * classifiers. uwp_fs.h adds uwp_open (CreateFile2FromAppW for USB paths) and
 * usleep/setenv. */
#include <unistd.h>
#include "uwp_fs.h"
#  define ppurcfs_open uwp_open
#else
#include <unistd.h>
#  define ppurcfs_open open
#endif
#ifndef O_BINARY
#define O_BINARY 0       /* POSIX has no text/binary distinction */
#endif

/* 64-bit file offsets and sizes. Windows is LLP64: `long` is 32 bits, so
 * fseek(long)/ftell and `struct stat` (st_size is a 32-bit _off_t on MinGW, and
 * stat() is stat64i32) cannot express a file past 2 GiB. Disc archives are
 * routinely bigger: Lseek truncated the offset, Fstat's size came from ftell's
 * overflow result and Stat's from the 32-bit wrapper, and what those return
 * differs between CRTs: MinGW-w64's own stat() wrapper (msvcrt builds) fails
 * with EOVERFLOW, UCRT's _stat64i32 (llvm-mingw) returns the size truncated, so
 * the same title took different paths depending on the toolchain. POSIX LP64
 * is unaffected. */
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#  define FS_SEEK64(f, o, w) _fseeki64((f), (int64_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)_ftelli64(f))
typedef struct _stat64 fs_stat64_t;
/* _stat64 rejects a trailing slash (MinGW's stat wrapper stripped it). */
static int FS_STAT64(const char* p, fs_stat64_t* s)
{
    char t[1100]; size_t n = strlen(p);
    if (n >= sizeof t) return _stat64(p, s);
    memcpy(t, p, n + 1);
    while (n > 1 && (t[n - 1] == '/' || t[n - 1] == '\\') && t[n - 2] != ':') t[--n] = 0;
    return _stat64(t, s);
}
#else
#  define FS_SEEK64(f, o, w) fseeko((f), (off_t)(o), (w))
#  define FS_TELL64(f)       ((int64_t)ftello(f))
#  define FS_STAT64(p, s)    stat((p), (s))
typedef struct stat fs_stat64_t;
#endif

extern "C" uint8_t* vm_base;
extern "C" void ppu_guest_caller(char* out, size_t n);
extern "C" uint32_t ppu_vm_size;
extern "C" void     ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
extern "C" void     vm_write32(uint64_t a, uint32_t v);
extern "C" void     vm_write64(uint64_t a, uint64_t v);
#include "../platform/win32_backtrace.h"   /* RtlCaptureStackBackTrace / GetModuleHandleA on POSIX */
#include "ps3emu/log_first.h"

/* Host root that the PS3 mount points map into (dir containing PS3_GAME). */
extern "C" const char* ppu_vfs_root = ".";

/* CELL_FS return / mode / flag constants. */
#define CELL_OK              0
#define CELL_FS_ENOENT       (-2147418106)   /* 0x80010006 -- was -2147418090, which is 0x80010016 = CELL_ENOTCONN, not ENOENT */
#define CELL_FS_EISDIR       (-2147418094)   /* 0x80010012 */
#define CELL_FS_EIO          (-2147418111)
#define CELL_FS_ENOSYS       (-2147418109)   /* 0x80010003 */
#define CELL_FS_S_IFDIR      0x4000u
#define CELL_FS_S_IFREG      0x8000u
#define CELL_FS_O_RDONLY     0
#define CELL_FS_O_WRONLY     1
#define CELL_FS_O_RDWR       2
/* Open flags: the PS3 SDK values (octal), byte for byte the set
 * libs/filesystem/cellFs.h declares. The hex guesses that used to be here
 * (O_CREAT 0x0200, O_TRUNC 0x0400, O_APPEND 0x0100) put the right numbers on
 * the wrong names -- 0x200 and 0x400 are TRUNC and APPEND, not CREAT and
 * TRUNC -- so a title opening a file with O_RDWR|O_CREAT (flags 0x42 =
 * 000002 | 000100) hit an unnamed bit and got a plain read-only open; the file
 * was never created. */
#define CELL_FS_O_CREAT      0x0040   /* 000100 */
#define CELL_FS_O_TRUNC      0x0200   /* 001000 */
#define CELL_FS_O_APPEND     0x0400   /* 002000 */
#define CELL_FS_O_EXCL       0x0080   /* 000200 */
#define CELL_FS_SEEK_SET     0
#define CELL_FS_SEEK_CUR     1
#define CELL_FS_SEEK_END     2
#define CELL_FS_TYPE_DIR     1
#define CELL_FS_TYPE_REG     2

/* ---- guest memory string helpers ---- */
static void guest_strcpy(char* dst, uint32_t gaddr, size_t cap)
{
    size_t i = 0;
    for (; i < cap - 1; i++) {
        if (ppu_vm_size && gaddr + i >= ppu_vm_size) break;
        char c = (char)vm_base[gaddr + i];
        if (!c) break;
        dst[i] = c;
    }
    dst[i] = 0;
}

/* Defined in runtime/syscalls/sys_fs.c -- shared by all three path
 * translators. (extern "C" is ill-formed at block scope.) */
extern "C" void ps3_vfs_ps3game_fallback(char* path, size_t cap);

/* Translate a guest path to a host path under ppu_vfs_root. Known PS3 mount
 * prefixes are stripped; the rest is appended to the root. */
static void host_path(char* out, size_t cap, const char* guest)
{
    const char* rel = guest;
    /* /dev_hdd0 overlays the installed game-update dir (a disc title patched to
     * e.g. v1.30 runs the update's EBOOT and reads its patchN.farc from
     * /dev_hdd0/game/<title>/), mirroring the PS3/RPCS3 layout: base data on
     * /dev_bdvd (disc), update data on /dev_hdd0. Set PS3_HDD0_ROOT to the host
     * dir that /dev_hdd0 maps into (the one containing game/<title>/). */
    static const char* hdd0_root = nullptr; static int hdd0_init = 0;
    if (!hdd0_init) { hdd0_root = getenv("PS3_HDD0_ROOT"); hdd0_init = 1; }
    if (hdd0_root && strncmp(guest, "/dev_hdd0/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd0_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_hdd1 is the CACHE partition (cellSysCacheMount mounts it), and it
     * must be WRITABLE and separate from the disc mount: without its own root
     * the mount table below resolves /dev_hdd1 to <ppu_vfs_root>/cache/..., i.e.
     * into the read-only disc tree, so a title's first cache open fails and it
     * never creates its media threads. PS3_HDD1_ROOT selects the host dir, the
     * same convention as PS3_HDD0_ROOT. */
    static const char* hdd1_root = nullptr; static int hdd1_init = 0;
    if (!hdd1_init) { hdd1_root = getenv("PS3_HDD1_ROOT"); hdd1_init = 1; }
    if (hdd1_root && *hdd1_root && strncmp(guest, "/dev_hdd1/", 10) == 0) {
        snprintf(out, cap, "%s/%s", hdd1_root, guest + 10);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    /* /dev_flash is FIRMWARE, not game data — mapping it into the game root (the
     * old behaviour) makes every firmware lookup miss. YDKJ's FMOD asks for
     * /dev_flash/sys/external/flashMP3.pic and, on a miss, prints "mp3 failed to
     * load MP3 codec (are you using the correct flash?)" and then crashes.
     * Serve it from a real dev_flash tree instead ($PS3_DEV_FLASH, else RPCS3's). */
    if (strncmp(guest, "/dev_flash/", 11) == 0) {
        const char* fw = getenv("PS3_DEV_FLASH");
        if (!fw || !*fw) fw = "D:/recomp/tools/rpcs3/dev_flash";
        snprintf(out, cap, "%s/%s", fw, guest + 11);
        for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
        return;
    }

    static const char* mounts[] = {
        "/dev_bdvd/", "/app_home/", "/dev_hdd0/", "/dev_hdd1/",
        "/dev_flash/", "/host_root/", "/dev_usb000/", "/dev_usb/"
    };
    for (size_t i = 0; i < sizeof(mounts)/sizeof(mounts[0]); i++) {
        size_t n = strlen(mounts[i]);
        if (strncmp(guest, mounts[i], n) == 0) { rel = guest + n; break; }
        /* Every mount above ends in '/', so a BARE device root never matched
         * its own mount: "/dev_bdvd" is not a prefix-match for "/dev_bdvd/".
         * It fell through to the strip-leading-slash case and resolved to
         * <root>/dev_bdvd, which does not exist -- so a title that opendirs or
         * stats the device to check the medium is present reads it as "no
         * disc". YDKJ does exactly that, 27 times a boot, and consequently
         * loaded none of its Scaleform UI or FMOD banks: no logos, no legal
         * screen, just a clear colour.
         *
         * libs/filesystem/cellFs.c already carries this fix (Tokyo Jungle hit
         * the same wall and retried forever); ppu_fs is the other half of the
         * split filesystem and never got it. Map the bare root to the mount
         * directory itself. */
        if (n > 1 && strncmp(guest, mounts[i], n - 1) == 0 && guest[n - 1] == '\0') {
            rel = guest + n - 1;   /* points at the NUL -> <root>/ */
            break;
        }
    }
    if (rel == guest && guest[0] == '/') rel = guest + 1;   /* strip leading '/' */
    snprintf(out, cap, "%s/%s", ppu_vfs_root, rel);
    for (char* p = out; *p; p++) if (*p == '\\') *p = '/';
    ps3_vfs_ps3game_fallback(out, cap);
}

/* ---- fd / dir handle tables ---- */
#define FS_MAX 256
static FILE* g_files[FS_MAX];
static uint8_t g_fd_usm[FS_MAX];
static char    g_fd_path[FS_MAX][192];   /* guest path per fd (diagnostics) */   /* 1 if this fd is an open .usm movie (read tracker) */
static DIR*  g_dirs[FS_MAX];
/* Last transfer direction on each fd's stream: 0 none, 1 read, 2 write.
 *
 * C allows a read after a write on one stream only once it has been flushed or
 * repositioned, and a write after a read only once it has been repositioned;
 * otherwise the result is undefined. cellFs has no such rule, so a title may
 * write and then read on one fd with nothing in between. FIOS does exactly
 * that with its HDD cache: it writes a 512-byte header into a new cache.idx
 * and reads on. On the MSVC CRT that read returned 3584 bytes of stale buffer
 * and the header never reached the file (size still 0), so the index never
 * validated and FIOS rebuilt it for good -- ICO stayed on a black screen.
 * fs_set_dir() repositions in place (SEEK_CUR 0) when the direction changes. */
static uint8_t g_fd_dir[FS_MAX];
static void fs_set_dir(int fd, FILE* f, uint8_t dir)
{
    if (g_fd_dir[fd] && g_fd_dir[fd] != dir) FS_SEEK64(f, 0, SEEK_CUR);
    g_fd_dir[fd] = dir;
}
static char  g_dir_path[FS_MAX][1024];   /* host path per open dir (for readdir stat) */

/* Guest threads open, read and close concurrently (FIOS media threads, audio
 * streamers). Allocation and release take this lock, so two opens can no longer
 * claim the same slot, and every handler reads its slot once (fd_file/fd_dir)
 * rather than re-reading a pointer another thread's close may have cleared. */
static std::mutex g_fd_lock;

/* ---- disc image (PS3_ISO_PATH) virtual fds ----
 * ISO fds share the 3..FS_MAX-1 space with host fds, so one number is never both. A file slot holds the entry
 * and the sequential position (guarded by g_iso_pos_lock[fd]). A dir slot holds the listing taken at opendir
 * (guarded by g_fd_lock). Both are claimed and released under g_fd_lock. */
struct iso_file_slot { const ppu_iso_entry* entry; uint64_t pos; };
struct iso_dir_slot  { const ppu_iso_entry** items; size_t count; size_t idx; int used; };
static iso_file_slot g_iso_files[FS_MAX];
static iso_dir_slot  g_iso_dirs[FS_MAX];
static std::mutex    g_iso_pos_lock[FS_MAX];
static inline int iso_slot_busy(int i)
{
    return __atomic_load_n(&g_iso_files[i].entry, __ATOMIC_ACQUIRE) != nullptr || g_iso_dirs[i].used;
}
static inline const ppu_iso_entry* iso_fd_entry(int fd)
{
    return (fd >= 3 && fd < FS_MAX) ? __atomic_load_n(&g_iso_files[fd].entry, __ATOMIC_ACQUIRE) : nullptr;
}
static int iso_fd_is_dir(int fd)
{
    if (fd < 3 || fd >= FS_MAX) return 0;
    std::lock_guard<std::mutex> hold(g_fd_lock);
    return g_iso_dirs[fd].used;
}
static int fd_alloc_file(FILE* f)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_fd_dir[i] = 0;
            __atomic_store_n(&g_files[i], f, __ATOMIC_RELEASE);
            return i;
        }
    return -1;
}
static int fd_alloc_dir(DIR* d)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) { __atomic_store_n(&g_dirs[i], d, __ATOMIC_RELEASE); return i; }
    return -1;
}
static FILE* fd_file(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_files[fd], __ATOMIC_ACQUIRE) : nullptr;
}
static DIR* fd_dir(int fd)
{
    return fd >= 0 && fd < FS_MAX ? __atomic_load_n(&g_dirs[fd], __ATOMIC_ACQUIRE) : nullptr;
}

/* ---- disc image mount (PS3_ISO_PATH) ----
 * Mounted once, on the first disc-path access, so a run without PS3_ISO_PATH never touches it. The key comes
 * from PS3_ISO_DKEY, else a .dkey beside the image (ppu_iso_open_file). The mount lasts for the process, unless
 * a test calls ppu_fs_iso_reset_for_test(). The disc is read-only: write, create and truncate on a disc path
 * return CELL_FS_EIO. The DES_MODS_DIR override is checked before the disc, so mods still win. */
static std::mutex g_iso_mount_lock;
static std::atomic<int> g_iso_state{0};   /* 0 not tried, 1 mounted, 2 no disc or mount failed */
static ppu_iso g_iso;

static const ppu_iso* iso_mount_slow(void)
{
    std::lock_guard<std::mutex> hold(g_iso_mount_lock);
    int s = g_iso_state.load(std::memory_order_acquire);
    if (s != 0) return s == 1 ? &g_iso : nullptr;
    const char* path = getenv("PS3_ISO_PATH");
    if (!path || !*path) {
        g_iso_state.store(2, std::memory_order_release);
        return nullptr;
    }
    const char* dkey = getenv("PS3_ISO_DKEY");
    int st = ppu_iso_open_file(&g_iso, path, (dkey && *dkey) ? dkey : nullptr);
    if (st != PPU_ISO_OK) {
        fprintf(stderr, "[fs] ISO mount FAILED '%s' (status %d)\n", path, st);
        ppu_iso_close(&g_iso);
        g_iso_state.store(2, std::memory_order_release);
        return nullptr;
    }
    size_t files = 0;
    for (size_t i = 0; i < g_iso.n_entries; i++) if (!g_iso.entries[i].is_dir) files++;
    fprintf(stderr, "[fs] ISO mounted %s files=%zu encrypted=%d\n", path, files, g_iso.encrypted);
    g_iso_state.store(1, std::memory_order_release);
    return &g_iso;
}

/* The mounted disc, or NULL when PS3_ISO_PATH is unset or the mount failed. After the first call this is one
 * atomic load. */
static inline const ppu_iso* iso_get(void)
{
    int s = g_iso_state.load(std::memory_order_acquire);
    if (s == 1) return &g_iso;
    if (s == 2) return nullptr;
    return iso_mount_slow();
}

/* Test hook defined with the overlay state below: forgets the DES_MODS_DIR / DES_LANG_DIR probe. */
static void mods_reset_probe_for_test(void);

/* Test hook: unmounts the disc and forgets the DES_MODS_DIR / DES_LANG_DIR probe, so the next file access reads
 * both variables again. Production never calls it. */
extern "C" void ppu_fs_iso_reset_for_test(void)
{
    std::lock_guard<std::mutex> hold(g_iso_mount_lock);
    if (g_iso_state.load(std::memory_order_acquire) == 1) ppu_iso_close(&g_iso);
    g_iso_state.store(0, std::memory_order_release);
    mods_reset_probe_for_test();
}

/* A disc path is /dev_bdvd[/...], /app_home[/...] or PS3_GAME/... . The result is the normalised "/..." path
 * ("/" for the root). Other devices (/dev_hdd0, /dev_hdd1, /dev_flash, /dev_ms, /dev_usb) are never disc paths. */
static int iso_disc_path(const char* gpath, char* out, size_t cap)
{
    const char* rel = nullptr;
    if (strncmp(gpath, "/dev_bdvd", 9) == 0 && (gpath[9] == '\0' || gpath[9] == '/')) rel = gpath + 9;
    else if (strncmp(gpath, "/app_home", 9) == 0 && (gpath[9] == '\0' || gpath[9] == '/')) rel = gpath + 9;
    else if (strncmp(gpath, "PS3_GAME", 8) == 0 && (gpath[8] == '\0' || gpath[8] == '/')) rel = gpath;
    else return 0;
    return ppu_iso_normalize(rel, out, cap);
}

/* Resolves a guest path against the mounted disc.
 * Returns 0: not a disc path, or no disc is mounted (the host tree decides).
 * Returns 1: found. *is_dir is set. *e is the entry, or NULL for the root.
 * Returns -1: a disc path that is absent from the disc (the host tree may still hold it).
 * norm, when given, receives the normalised disc path. */
static int iso_resolve(const char* gpath, const ppu_iso_entry** e, int* is_dir, char* norm, size_t cap)
{
    char tmp[1024];
    if (!iso_disc_path(gpath, tmp, sizeof tmp)) return 0;
    const ppu_iso* iso = iso_get();
    if (!iso) return 0;
    if (norm && cap) snprintf(norm, cap, "%s", tmp);
    *e = nullptr;
    if (tmp[1] == '\0') { *is_dir = 1; return 1; }
    const ppu_iso_entry* f = ppu_iso_find(iso, tmp);
    if (!f) return -1;
    *e = f;
    *is_dir = f->is_dir ? 1 : 0;
    return 1;
}

/* Claim a file or dir slot in 3..FS_MAX-1 under g_fd_lock. -1 when none is free. */
static int fd_alloc_iso_file(const ppu_iso_entry* e)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_iso_files[i].pos = 0;
            __atomic_store_n(&g_iso_files[i].entry, e, __ATOMIC_RELEASE);
            return i;
        }
    return -1;
}

/* Lists a disc directory into a fresh array and claims a dir slot for it. */
static int fd_alloc_iso_dir(const char* norm)
{
    const size_t cap = g_iso.n_entries ? g_iso.n_entries : 1;
    const ppu_iso_entry** items = (const ppu_iso_entry**)malloc(cap * sizeof *items);
    if (!items) return -1;
    size_t count = ppu_iso_list_dir(&g_iso, norm, items, cap);
    if (count > cap) count = cap;
    std::lock_guard<std::mutex> hold(g_fd_lock);
    for (int i = 3; i < FS_MAX; i++)
        if (!g_files[i] && !g_dirs[i] && !iso_slot_busy(i)) {
            g_iso_dirs[i].items = items;
            g_iso_dirs[i].count = count;
            g_iso_dirs[i].idx = 0;
            g_iso_dirs[i].used = 1;
            return i;
        }
    free(items);
    return -1;
}

/* Frees a dir slot. g_fd_lock must be held. */
static void iso_dir_release_locked(int fd)
{
    if (fd < 3 || fd >= FS_MAX || !g_iso_dirs[fd].used) return;
    free((void*)g_iso_dirs[fd].items);
    g_iso_dirs[fd] = iso_dir_slot{nullptr, 0, 0, 0};
}

/* Frees a file slot. g_fd_lock must be held. */
static void iso_file_release_locked(int fd)
{
    if (fd < 3 || fd >= FS_MAX) return;
    __atomic_store_n(&g_iso_files[fd].entry, (const ppu_iso_entry*)nullptr, __ATOMIC_RELEASE);
    g_iso_files[fd].pos = 0;
}

/* Reads a disc file's first bytes and, for an NPD container, decrypts it whole into a tmpfile, as the host
 * path does. Any other file is served as a virtual disc fd. */
static void iso_sdata_open(ppu_context* ctx, const char* gpath, const ppu_iso_entry* ie, uint32_t fd_ptr)
{
    uint8_t magic[4] = {0, 0, 0, 0};
    int64_t got = ppu_iso_read(&g_iso, ie, 0, magic, 4);
    if (got == 4 && magic[0] == 'N' && magic[1] == 'P' && magic[2] == 'D') {
        uint8_t* enc = (uint8_t*)malloc((size_t)ie->size);
        if (!enc) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        int64_t rd = ppu_iso_read(&g_iso, ie, 0, enc, (size_t)ie->size);
        size_t dec_sz = 0;
        uint8_t* dec = (rd == (int64_t)ie->size) ? sdata_decrypt(enc, (size_t)rd, &dec_sz) : nullptr;
        free(enc);
        if (!dec) {
            fprintf(stderr, "[fs] SdataOpen '%s' (disc) NPD decrypt FAILED; returning success without a handle\n", gpath);
            ctx->gpr[3] = CELL_OK; return;
        }
        FILE* tf = tmpfile();
        if (!tf || fwrite(dec, 1, dec_sz, tf) != dec_sz) {
            if (tf) fclose(tf);
            free(dec);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
        }
        free(dec);
        rewind(tf);
        int fd = fd_alloc_file(tf);
        if (fd < 0) { fclose(tf); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    int fd = fd_alloc_iso_file(ie);
    if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    snprintf(g_fd_path[fd], sizeof g_fd_path[fd], "%s", gpath);
    ctx->gpr[3] = CELL_OK;
}

/* The disc route of an open (cellFsOpen, or cellFsSdataOpen when sdata). Runs after the mods override, so a
 * mod file has already replaced the path. Returns 1 when it answered the call, 0 to fall through to the host. */
static int iso_open_route(ppu_context* ctx, const char* gpath, uint32_t flags, uint32_t fd_ptr, int sdata)
{
    const int write_intent = (flags & 0x3) != CELL_FS_O_RDONLY || (flags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_APPEND));
    const ppu_iso_entry* ie = nullptr;
    int isdir = 0;
    int r = iso_resolve(gpath, &ie, &isdir, nullptr, 0);
    if (r == 0) return 0;
    if (write_intent) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return 1; }   /* read-only medium */
    if (r < 0) return 0;
    if (isdir) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR; return 1; }
    if (sdata) { iso_sdata_open(ctx, gpath, ie, fd_ptr); return 1; }
    int fd = fd_alloc_iso_file(ie);
    if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return 1; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    snprintf(g_fd_path[fd], sizeof g_fd_path[fd], "%s", gpath);
    ctx->gpr[3] = CELL_OK;
    return 1;
}

/* ---- handlers ---- */
/* [BGM] (diagnostic): open/close of the .mowb sound banks, with the fd and the
 * QPC time in ms, so a second open of a track can be matched against the
 * stage clock. Bounded to 200 lines. */
extern "C" unsigned long long ps3_qpc_us(void);
static int s_bgm_lines = 0;
static void bgm_note(const char* what, int fd, const char* path)
{
    if (s_bgm_lines++ >= 200) return;
    fprintf(stderr, "[BGM] %s fd=%d t=%.1f ms %s\n", what, fd,
            (double)ps3_qpc_us() / 1000.0, path ? path : "?");
}
/* ---- USB mods override (DES_MODS_DIR) and built-in Arabic overlay (DES_LANG_DIR) ----
 * A read-only open or stat of <...>/USRDIR/<rel> is answered from one overlay folder, in this order:
 *   1. DES_MODS_DIR  (the player's own mods, highest priority)
 *   2. DES_LANG_DIR  (the built-in Arabic overlay, LocalState\lang_ar)
 *   3. the mounted .iso (PS3_ISO_PATH) or the loose disc (PS3_VFS_ROOT), which the caller falls back to.
 * Nothing is ever written under the mods folder, the language folder or the game folder.
 * Both variables are read once, on the first file access. When both are unset the hot path is one branch. */
#include "ppu_mods_path.h"

static const char* s_mods_root = nullptr;
static const char* s_lang_root = nullptr;     /* DES_LANG_DIR: the built-in Arabic overlay */
static int         s_mods_probed = 0;
static int         s_cache_synced = 0;      /* Round 75: DES_MODS_CACHE_SYNCED == "1" (see mods_cache_block) */
static unsigned    s_mods_total = 0;
static unsigned    s_lang_total = 0;
/* One "has files" cache per overlay root, so DES_MODS_DIR and DES_LANG_DIR never share an answer. -1 = not scanned. */
static std::atomic<int> s_mods_has{-1};
static std::atomic<int> s_lang_has{-1};

static int mods_is_file(const char* p, void*)
{
#if defined(PS3RECOMP_UWP)
    /* The AppContainer blocks CRT stat on USB paths; uwp_open (CreateFile2FromAppW) reaches them. */
    return uwp_probe_file(p);   /* quiet: a miss is expected and is not logged */
#else
    fs_stat64_t st;
    return FS_STAT64(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
#endif
}

/* The overlay root holds at least one file: the root or one level below it. Scanned once per root, bounded, and
 * cached in `cache`. */
static int overlay_tree_has_files(const char* root, std::atomic<int>& cache)
{
    int known = cache.load();
    if (known >= 0) return known;
    int found = 0;
    DIR* d = opendir(root);
    unsigned seen = 0;
    char child[1100], sub[1100];
    while (d && !found && seen++ < 512) {
        struct dirent* e = readdir(d);
        if (!e) break;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(child, sizeof child, "%s/%s", root, e->d_name);
        if (mods_is_file(child, nullptr)) { found = 1; break; }
        DIR* sd = opendir(child);
        unsigned n2 = 0;
        while (sd && !found && n2++ < 512) {
            struct dirent* f = readdir(sd);
            if (!f) break;
            if (!strcmp(f->d_name, ".") || !strcmp(f->d_name, "..")) continue;
            snprintf(sub, sizeof sub, "%s/%s", child, f->d_name);
            if (mods_is_file(sub, nullptr)) found = 1;
        }
        if (sd) closedir(sd);
    }
    if (d) closedir(d);
    cache.store(found);
    return found;
}

static int mods_root_has_files(const char* root, void*) { return overlay_tree_has_files(root, s_mods_has); }
static int lang_root_has_files(const char* root, void*) { return overlay_tree_has_files(root, s_lang_has); }

static void mods_probe(void)
{
    s_mods_probed = 1;
    const char* e = getenv("DES_MODS_DIR");
    if (e && *e) s_mods_root = e;
    const char* l = getenv("DES_LANG_DIR");
    if (l && *l) s_lang_root = l;
    /* Round 75: XboxShell sets this to "1" only after it has checked that /dev_hdd1/cache matches the current
     * language overlay and mods (hdd1_cache_stamp.h). Any other value keeps the refusal below. */
    const char* sync = getenv("DES_MODS_CACHE_SYNCED");
    s_cache_synced = sync && sync[0] == '1' && sync[1] == 0;
}

static void mods_reset_probe_for_test(void)
{
    s_mods_probed = 0;
    s_cache_synced = 0;
    s_mods_root = nullptr;
    s_lang_root = nullptr;
    s_mods_has.store(-1);
    s_lang_has.store(-1);
}

static unsigned s_mods_cache_refused;

/* 1 when a read-only open/stat of a /dev_hdd1/cache copy must fail with ENOENT (see ppu_mods_path.h). The same rule
 * applies to DES_MODS_DIR and to DES_LANG_DIR, so a stale English cache copy never shadows an override. */
static inline int mods_cache_block(const char* gpath)
{
    if (!s_mods_probed) mods_probe();
    if (!s_mods_root && !s_lang_root) return 0;       /* both unset: one branch, nothing else */
    if (s_cache_synced) return 0;                     /* Round 75: the cache was checked against these overlays */
    int refused = 0;
    if (s_mods_root) refused = mods_cache_refused(s_mods_root, gpath, mods_root_has_files, nullptr);
    if (!refused && s_lang_root) refused = mods_cache_refused(s_lang_root, gpath, lang_root_has_files, nullptr);
    if (!refused) return 0;
    s_mods_cache_refused++;
    if (s_mods_cache_refused <= 4)
        fprintf(stderr, "[MODS] cache copy refused (rebuilds from USRDIR): %s\n", gpath);
    return 1;
}

/* Resolves gpath under one overlay root. Returns 1 and writes the host path to hpath when that root holds the file. */
static int overlay_apply_from(const char* root, const char* tag, unsigned& total, char* hpath, size_t cap,
                              const char* gpath)
{
    char rel[512], cand[1100];
    if (!mods_resolve(root, gpath, cand, sizeof cand, rel, sizeof rel, mods_is_file, nullptr)) return 0;
    if (cap == 0 || strlen(cand) >= cap) return 0;
    total++;
    if (total <= 16)
        fprintf(stderr, "[%s] override: %s\n", tag, rel);
    else if (total == 17)
        fprintf(stderr, "[%s] further overrides are served but not logged\n", tag);
    snprintf(hpath, cap, "%s", cand);
    return 1;
}

/* Returns 1 when hpath now names an existing host overlay file (DES_MODS_DIR first, then DES_LANG_DIR), else 0. The
 * caller then falls back to the mounted disc or the loose game folder. */
static inline int mods_apply(char* hpath, size_t cap, const char* gpath)
{
    if (!s_mods_probed) mods_probe();
    if (!s_mods_root && !s_lang_root) return 0;
    if (s_mods_root && overlay_apply_from(s_mods_root, "MODS", s_mods_total, hpath, cap, gpath)) return 1;
    if (s_lang_root && overlay_apply_from(s_lang_root, "LANG", s_lang_total, hpath, cap, gpath)) return 1;
    return 0;
}

static void cellFsOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t flags  = (uint32_t)ctx->gpr[4];
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    host_path(hpath, sizeof hpath, gpath);
    /* Read-only opens only: a write, create or truncate never goes to the mods folder. */
    int mod_hit = 0;
    if ((flags & 0x3) == CELL_FS_O_RDONLY && !(flags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC))) {
        if (mods_cache_block(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
        mod_hit = mods_apply(hpath, sizeof hpath, gpath);
    }
    /* A DES_MODS_DIR file wins; otherwise a disc path is answered from the mounted disc (PS3_ISO_PATH). */
    if (!mod_hit && iso_open_route(ctx, gpath, flags, fd_ptr, 0)) return;

    /* NPDRM: see the note in sys_fs.c -- an EDAT is decrypted once into a cache
     * file and that is opened in its place. */
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }

    /* fopen() mode strings can't express the PS3/POSIX open semantics (e.g.
     * O_WRONLY without create+truncate, or O_CREAT without O_TRUNC), so build
     * real open() flags from the access mode (low 2 bits) + the modifiers, then
     * wrap the fd in a FILE* with fdopen() (which neither creates nor truncates
     * -- that was already decided by open()). */
    int acc = flags & 0x3;
    int oflags = (acc == CELL_FS_O_RDWR)   ? O_RDWR
               : (acc == CELL_FS_O_WRONLY) ? O_WRONLY : O_RDONLY;
    if (flags & CELL_FS_O_CREAT)  oflags |= O_CREAT;
    if (flags & CELL_FS_O_TRUNC)  oflags |= O_TRUNC;
    if (flags & CELL_FS_O_APPEND) oflags |= O_APPEND;

    /* A bare device root ("/dev_bdvd") resolves to a DIRECTORY, and open() on a
     * directory fails on Windows. Real cellFsOpen answers EISDIR there, and a
     * title reads that as "the medium is mounted" -- YDKJ probes the disc this
     * way before loading its Scaleform UI and FMOD banks, so the ENOENT it got
     * instead read as "no disc" and it drew nothing but a clear colour.
     * S_IFMT/S_IFDIR rather than S_ISDIR: MSVC's CRT does not define the macro. */
    {
        struct stat _dst;
        if (stat(hpath, &_dst) == 0 && (_dst.st_mode & S_IFMT) == S_IFDIR) {
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EISDIR;
            return;
        }
    }
    int hfd = ppurcfs_open(hpath, oflags | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] open FAIL '%s' -> '%s' (flags=0x%X)\n", gpath, hpath, flags);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    const char* fmode = (acc == CELL_FS_O_RDWR)
                        ? ((flags & CELL_FS_O_APPEND) ? "ab+" : "rb+")
                        : (acc == CELL_FS_O_WRONLY)
                          ? ((flags & CELL_FS_O_APPEND) ? "ab" : "wb")
                          : "rb";
    FILE* f = fdopen(hfd, fmode);
    if (!f) {
        close(hfd);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    g_fd_usm[fd] = (strstr(gpath, ".usm") != nullptr) ? 1 : 0;
    if (strstr(gpath, ".mowb")) bgm_note("open", fd, gpath);
    /* FS_CALLER=1: name the guest function that opened each file. A title whose
     * streaming layer opens a file and never reads it (You Don't Know Jack's
     * movies) is diagnosed from the opener: its sibling read path is the one
     * that is not running. */
    if (fd >= 0 && fd < FS_MAX) { strncpy(g_fd_path[fd], gpath, sizeof g_fd_path[fd]-1); g_fd_path[fd][sizeof g_fd_path[fd]-1]=0; }
    { char who[64] = "?";
      if (getenv("FS_CALLER")) { ppu_guest_caller(who, sizeof who);
          DES_VLOG( "[fs] open '%s' -> fd %d  (opened by %s)\n", gpath, fd, who);
          /* FS_STACK=<substr>: every open funnels through one guest wrapper, so
           * one caller level says nothing about WHICH subsystem wanted the file.
           * Dump the guest call chain for the opens that matter. */
          { const char* want = getenv("FS_STACK");
            if (want && *want && strstr(gpath, want)) ydkj_host_bt("fs-open");
          } }
      else DES_VLOG( "[fs] open '%s' -> fd %d\n", gpath, fd); }
    if (getenv("PS3_FSLOG_BT") && strstr(gpath, ".usm")) {
        /* Resolve to GUEST functions (raw host RVAs are useless here): this tells us
         * which criMv/criFs function opened the movie, so the reader-attach path
         * (stream+0x10, never wired => movie opened but never read) can be found. */
        fprintf(stderr,"[USMBT] open '%s' -> fd %d\n", gpath, fd); fflush(stderr);
        ydkj_host_bt("usm-open");
    }
    ctx->gpr[3] = CELL_OK;
}

/* cellFsSdataOpen(path, flags, fd*, arg*, size): opens a PS3 SDATA/EDAT
 * encrypted-data file and returns an fd whose reads yield the DECRYPTED
 * plaintext. LBP 1.30 stores its SPU job code modules inside patch.sdat (an
 * FSHb container, zlib-compressed C0DEC0DE modules) and opens it via this call;
 * leaving it faked (default CELL_OK, no handle) meant the container was never
 * read -> zero job modules loaded -> every SPU physics job dispatched into an
 * empty code buffer -> the loading freeze.
 *
 * Our run env's PS3_HDD0_ROOT (RPCS3 dev_hdd0) already holds patch.sdat in
 * DECRYPTED form (magic "FSHb", not "NPD"), so we just open it read-only --
 * no EDAT decryption needed. (A title supplying a still-encrypted NPD .sdat
 * would need the SDATA block cipher; not required here.) The license `arg`
 * (gpr[6]) and its size (gpr[7]) are ignored. */
static void cellFsSdataOpen(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t sflags = (uint32_t)ctx->gpr[4];
    uint32_t fd_ptr = (uint32_t)ctx->gpr[5];
    host_path(hpath, sizeof hpath, gpath);
    /* Read-only only, as cellFsOpen: the mods override and the cache refusal apply here too. */
    int mod_hit = 0;
    if ((sflags & 0x3) == CELL_FS_O_RDONLY && !(sflags & (CELL_FS_O_CREAT | CELL_FS_O_TRUNC))) {
        if (mods_cache_block(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
        mod_hit = mods_apply(hpath, sizeof hpath, gpath);
    }
    if (!mod_hit && iso_open_route(ctx, gpath, sflags, fd_ptr, 1)) return;

    /* Same NPDRM step cellFsOpen does: an encrypted container is decrypted once
     * into a cache file and that is opened in its place. This used to be a
     * second, weaker decryptor local to this function (sdata_decrypt below),
     * which handled the self-keyed SDATA form only and refused every real EDAT
     * -- so a title whose data file was EDAT rather than SDATA got "success
     * without a handle" here while the very same file opened fine through
     * cellFsOpen. One decryptor, reached from both doors. */
    { char dec_path[1200];
      const char* use = edat_resolve(hpath, dec_path, sizeof dec_path);
      if (use != hpath) snprintf(hpath, sizeof hpath, "%s", use); }

    int hfd = ppurcfs_open(hpath, O_RDONLY | O_BINARY, 0666);
    if (hfd < 0) {
        fprintf(stderr, "[fs] SdataOpen FAIL '%s' -> '%s'\n", gpath, hpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    FILE* f = fdopen(hfd, "rb");
    if (!f) { close(hfd); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    /* If the file IS still NPD-encrypted, we can't serve it plaintext here --
     * warn loudly rather than hand back ciphertext the title will choke on.
     * Use portable fread/fseek (POSIX read()/ssize_t aren't available under the
     * exe's compiler). */
    unsigned char magic[4] = {0};
    size_t got = fread(magic, 1, 4, f);
    fseek(f, 0, SEEK_SET);
    if (got == 4 && magic[0]=='N' && magic[1]=='P' && magic[2]=='D') {
        /* NPD-encrypted SDATA: decrypt it in full and serve the plaintext from
         * an anonymous tmpfile so the title's reads see the real container. */
        fseek(f, 0, SEEK_END); long enc_sz = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t* enc = (enc_sz > 0) ? (uint8_t*)malloc((size_t)enc_sz) : nullptr;
        size_t rd = enc ? fread(enc, 1, (size_t)enc_sz, f) : 0;
        fclose(f);
        size_t dec_sz = 0;
        uint8_t* dec = (enc && rd == (size_t)enc_sz) ? sdata_decrypt(enc, rd, &dec_sz) : nullptr;
        free(enc);
        if (!dec) {
            fprintf(stderr, "[fs] SdataOpen '%s' NPD decrypt FAILED (unsupported "
                    "EDAT/needs license); returning success without a handle\n", gpath);
            ctx->gpr[3] = CELL_OK; return;   /* don't feed the title ciphertext */
        }
        char dmagic[4] = {0};
        if (dec_sz >= 4) memcpy(dmagic, dec, 4);
        FILE* tf = tmpfile();
        if (!tf || fwrite(dec, 1, dec_sz, tf) != dec_sz) {
            if (tf) fclose(tf); free(dec);
            ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return;
        }
        free(dec);
        rewind(tf);
        int fd = fd_alloc_file(tf);
        if (fd < 0) { fclose(tf); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
        if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
        DES_VLOG( "[fs] SdataOpen '%s' -> fd %d (NPD decrypted, 0x%zX bytes, magic '%c%c%c%c')\n",
                gpath, fd, dec_sz,
                dmagic[0]?dmagic[0]:'?', dmagic[1]?dmagic[1]:'?',
                dmagic[2]?dmagic[2]:'?', dmagic[3]?dmagic[3]:'?');
        ctx->gpr[3] = CELL_OK;
        return;
    }
    int fd = fd_alloc_file(f);
    if (fd < 0) { fclose(f); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    DES_VLOG( "[fs] SdataOpen '%s' -> fd %d (magic %c%c%c%c)\n", gpath, fd,
            magic[0]?magic[0]:'?', magic[1]?magic[1]:'?', magic[2]?magic[2]:'?', magic[3]?magic[3]:'?');
    ctx->gpr[3] = CELL_OK;
}

static void cellFsClose(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        DES_VLOG( "[fs] close fd=%d  (by %s)\n", fd, w); }
    FILE* f = nullptr;
    if (fd >= 0 && fd < FS_MAX && strstr(g_fd_path[fd], ".mowb"))
        bgm_note("close", fd, g_fd_path[fd]);
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        f = g_files[fd];
        if (f) {
            if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] CLOSE usm fd=%d\n", fd);
            __atomic_store_n(&g_files[fd], (FILE*)nullptr, __ATOMIC_RELEASE);
            g_fd_usm[fd] = 0; g_fd_dir[fd] = 0;
        } else {
            iso_file_release_locked(fd);
        }
    }
    if (f) fclose(f);
    ctx->gpr[3] = CELL_OK;
}

/* Pre-fault a guest range so the kernel can write into it.
 *
 * The flat VM is MEM_RESERVEd and each page is committed on FIRST ACCESS by a
 * vectored exception handler. That covers CPU access from lifted code, but
 * fread/fwrite move data through the kernel, and a kernel write to a reserved
 * page does not raise a user-mode exception -- the I/O just fails, returning 0
 * with ferror set. Twisted Metal hit this on every read whose destination the
 * guest had not touched yet: read 1 of a file succeeded, read 2 into a fresh
 * page came back n=0 eof=0 err=1, and the title logged its own
 * "Short read ... Possible reasons include disc eject" and gave up.
 *
 * Touch each page read-then-write so the fault happens here, in user mode,
 * where the handler can commit it. Read-then-write rather than a plain store so
 * nothing already in the buffer is disturbed. */
static inline void fs_prefault(uint32_t buf, uint64_t len)
{
    if (!vm_base || !len) return;
    volatile uint8_t* p = (volatile uint8_t*)(vm_base + buf);
    for (uint64_t o = 0; o < len; o += 0x1000) p[o] = p[o];
    p[len - 1] = p[len - 1];
}

/* Perf log (rsx_live_draw.c, LD_PRESENT_LOG): reads that take 2 ms or more, which stall
 * whichever guest thread asked (the game's main thread when it loads on the spot). */
extern "C" void ps3_perf_note(const char* fmt, ...);
extern "C" unsigned long long ps3_qpc_us(void);
static void fs_perf_read(int fd, uint64_t bytes, unsigned long long t0, const char* how)
{
    const unsigned long long us = ps3_qpc_us() - t0;
    /* [BGM-RD]: per-descriptor read totals for .mowb sound banks, printed at most
     * once every 2 s (diagnostic only). Shows which banks keep being read. */
    if (fd >= 0 && fd < FS_MAX && strstr(g_fd_path[fd], ".mowb")) {
        static unsigned long long rd_n[FS_MAX], rd_b[FS_MAX], rd_last[FS_MAX];
        static unsigned long long last_print = 0;
        static int bgm_rd_lines = 0;
        rd_n[fd]++; rd_b[fd] += bytes;
        const unsigned long long now = ps3_qpc_us();
        if (now - last_print >= 2000000ULL && bgm_rd_lines < 400) {
            last_print = now;
            for (int i = 0; i < FS_MAX; i++) {
                if (!strstr(g_fd_path[i], ".mowb") || rd_n[i] == rd_last[i]) continue;
                fprintf(stderr, "[BGM-RD] t=%.1f fd=%d reads=%llu (+%llu) bytes=%llu %s\n",
                        now / 1000.0, i, rd_n[i], rd_n[i] - rd_last[i], rd_b[i], g_fd_path[i]);
                rd_last[i] = rd_n[i];
                bgm_rd_lines++;
            }
        }
    }
    if (us < 2000) return;
    ps3_perf_note("read %s %.1f %llu %s", how, us / 1000.0, (unsigned long long)bytes,
                  fd >= 0 && fd < FS_MAX ? g_fd_path[fd] : "?");
    /* [STALL]: reads of 20 ms or more are printed (the perf note above is a
     * no-op in this build). Bounded to 200 lines. */
    static int stall_lines = 0;
    if (us >= 20000 && stall_lines++ < 200)
        fprintf(stderr, "[STALL] read %s %.1f ms bytes=%llu fd=%d %s\n", how, us / 1000.0,
                (unsigned long long)bytes, fd, fd >= 0 && fd < FS_MAX ? g_fd_path[fd] : "?");
}

/* Sequential read on a disc fd. The fd's position is held under its lock across the read and advanced by the
 * bytes returned. */
static void iso_read_fd(ppu_context* ctx, int fd, uint32_t buf, uint64_t nbytes, uint32_t nread_ptr)
{
    if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = buf < ppu_vm_size ? ppu_vm_size - buf : 0;
    std::lock_guard<std::mutex> hold(g_iso_pos_lock[fd]);
    const ppu_iso_entry* ie = iso_fd_entry(fd);
    const uint64_t pos = g_iso_files[fd].pos;
    fs_prefault(buf, nbytes);
    const unsigned long long t0 = ps3_qpc_us();
    int64_t r = (ie && nbytes) ? ppu_iso_read(&g_iso, ie, pos, vm_base + buf, (size_t)nbytes) : 0;
    const uint64_t n = r > 0 ? (uint64_t)r : 0;
    g_iso_files[fd].pos = pos + n;
    fs_perf_read(fd, n, t0, "iso");
    ioprof_note(0, n);
    if (nread_ptr) vm_write64(nread_ptr, n);
    ctx->gpr[3] = r < 0 ? (uint64_t)(int64_t)CELL_FS_EIO : CELL_OK;
}

static void cellFsRead(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[6];
    if (iso_fd_entry(fd)) { iso_read_fd(ctx, fd, buf, nbytes, nread_ptr); return; }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    uint64_t raw_nbytes = ctx->gpr[5];
    long fpos_before = ftell(f);
    if (ppu_vm_size && (uint64_t)buf + nbytes > ppu_vm_size) nbytes = ppu_vm_size - buf;
    fs_prefault(buf, nbytes);
    fs_set_dir(fd, f, 1);
    const unsigned long long read_t0 = ps3_qpc_us();
    size_t n = fread(vm_base + buf, 1, (size_t)nbytes, f);   /* raw bytes, no swap */
    fs_perf_read(fd, n, read_t0, "sync");
    /* PS3_FSLOG_EOF=<fd>,<bytes>: report end-of-file past <bytes> on one descriptor.
     * The intro cinematic is 28 seconds and this port renders it at a few frames
     * a second, so it cannot be watched to its end -- truncating the stream makes
     * the demuxer see EOF and the movie finish, which is what advances the title
     * to whatever follows the intro. Deliberately a testing knob, not a fix. */
    { static int efd = -2; static long elim = 0;
      if (efd == -2) { const char* e = getenv("PS3_FSLOG_EOF");
          if (e) { efd = atoi(e); const char* c = strchr(e, 44); elim = c ? atol(c + 1) : 0; }
          else efd = -1; }
      if (efd >= 0 && fd == efd && elim > 0 && fpos_before >= elim) {
          static int once = 0;
          if (!once++) DES_VLOG( "[fs] PS3_FSLOG_EOF: fd=%d truncated at %ld bytes\n", fd, elim);
          n = 0;
      } }
    if (g_fd_usm[fd] && getenv("PS3_FSLOG_READS")) fprintf(stderr, "[USMRD] READ usm fd=%d nbytes=%llu -> %zu magic=%02X%02X%02X%02X pos=%ld lr=0x%08X\n", fd, (unsigned long long)nbytes, n, vm_base[buf], vm_base[buf+1], vm_base[buf+2], vm_base[buf+3], fpos_before, (uint32_t)ctx->lr);
    /* PS3_FSLOG_READS=<fd>: log every read on one descriptor. PS3_FSLOG caps at 20
     * lines and they are all spent before a movie ever opens, so it cannot
     * answer "is the streamer reading the .avi". */
    { static int wfd = -2;
      if (wfd == -2) { const char* e = getenv("PS3_FSLOG_READS"); wfd = e ? atoi(e) : -1; }
      if (wfd >= 0 && fd == wfd)
          fprintf(stderr, "[fsread] fd=%d want=%llu got=%zu pos=%ld\n",
                  fd, (unsigned long long)nbytes, n, fpos_before); }
    if (getenv("PS3_FSLOG")) { static int _fd=0; if(PS3_LOG_FIRST(_fd, 20)) fprintf(stderr,"[FSDBG] fd=%d raw_nbytes=0x%llX clamped=0x%llX buf=0x%08X fpos_before=%ld n=%zu eof=%d err=%d\n", fd,(unsigned long long)raw_nbytes,(unsigned long long)nbytes,buf,fpos_before,n,feof(f),ferror(f)); }
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    if (getenv("PS3_FSLOG") && buf==0 && raw_nbytes>0x10000) { static int _b=0; if(_b++<2){ void* fr[30]; unsigned short nn=RtlCaptureStackBackTrace(0,30,fr,0); uintptr_t mb=(uintptr_t)GetModuleHandleA(0); fprintf(stderr,"[FSBT] null-buf read caller rvas:"); for(unsigned short i=0;i<nn&&i<16;i++) fprintf(stderr," %llX",(unsigned long long)((uintptr_t)fr[i]-mb)); fprintf(stderr,"\n"); } }
#endif
    /* Per-fd totals, not just the first 50 lines. The flat cap made "this file is
     * opened and never read" unfalsifiable: reads on a later-opened fd fall off
     * the end of the log and look identical to reads that never happen.
     * FS_READ_ALL=1 logs every read; otherwise a per-fd first-read line plus a
     * periodic summary is enough to tell the two apart. */
    { static uint64_t tot=0; static int _n=0;
      static uint64_t per_fd[64]; static uint32_t cnt_fd[64];
      tot+=n;
      ioprof_note(0, (unsigned long long)n);
      if (fd>=0 && fd<64) { per_fd[fd]+=n; cnt_fd[fd]++; }
      int first_for_fd = (fd>=0 && fd<64 && cnt_fd[fd]==1);
      if(PS3_LOG_FIRST(_n, 50) || first_for_fd || getenv("FS_READ_ALL"))
        DES_VLOG("[fs] read fd=%d nbytes=%llu -> %zu (magic=%02X%02X%02X%02X, total=%llu)%s\n",
                fd,(unsigned long long)nbytes,n,vm_base[buf],vm_base[buf+1],vm_base[buf+2],vm_base[buf+3],
                (unsigned long long)tot, first_for_fd?"  <= FIRST READ ON THIS FD":"");
      if (getenv("FS_READ_PATH") && fd>=0 && fd<64 && g_fd_path[fd][0])
          fprintf(stderr, "        from %s\n", g_fd_path[fd]);
      if ((_n % 2000)==0) { DES_VLOG("[fs] read summary after %d reads:",_n);
          for (int i=0;i<64;i++) if (cnt_fd[i]) fprintf(stderr," fd%d=%ux/%lluB",i,cnt_fd[i],(unsigned long long)per_fd[i]);
          fprintf(stderr,"\n"); } }
    if (getenv("PS3_FSLOG_TOC") && nbytes >= 50000) {  /* data.toc read -> who parses it? */
        fprintf(stderr, "[TOC] data.toc read into buf=0x%08X n=%zu; lr=0x%08llX; guest-stack RAs:\n", buf, n, (unsigned long long)ctx->lr);
        uint32_t sp = (uint32_t)ctx->gpr[1];
        for (uint32_t i = 0; i < 128 && sp + i*4 + 4 <= ppu_vm_size; i++) {
            uint32_t a = sp + i*4; uint32_t w = (vm_base[a]<<24)|(vm_base[a+1]<<16)|(vm_base[a+2]<<8)|vm_base[a+3];
            if (w >= 0x10000u && w < 0x600000u) fprintf(stderr, "[TOC]   ra 0x%08X (@sp+0x%X)\n", w, i*4);
        }
    }
    if (nread_ptr) vm_write64(nread_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* [ioprof] one line per second for the first 120 s of guest file I/O: read and
 * write op/byte counters, cumulative. Answers where boot time goes: a rising
 * R= line while the guest loads = I/O bound; counters flat while PPU spins =
 * compute bound. Linked from cellFs.c (HLE) too -- extern "C" because that
 * caller is C. */
extern "C" void ioprof_note(int is_write, unsigned long long bytes)
{
    static unsigned long long r_ops, r_bytes, w_ops, w_bytes;
    static long long t0 = -1, last = -1;
    if (t0 < 0) { t0 = (long long)time(NULL); last = t0 - 1; }
    if (is_write) { w_ops++; w_bytes += bytes; }
    else { r_ops++; r_bytes += bytes; }
    long long now = (long long)time(NULL);
    if (now > last && now - t0 <= 120) {
        last = now;
        fprintf(stderr, "[ioprof] +%llds R=%llu/%lluKB W=%llu/%lluKB\n",
                now - t0, r_ops, r_bytes / 1024, w_ops, w_bytes / 1024);
    }
}

static void cellFsWrite(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t buf    = (uint32_t)ctx->gpr[4];
    uint64_t nbytes = ctx->gpr[5];
    uint32_t nwr_ptr = (uint32_t)ctx->gpr[6];
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    fs_prefault(buf, nbytes);   /* kernel READS the buffer; same reserved-page trap */
    fs_set_dir(fd, f, 2);
    size_t n = fwrite(vm_base + buf, 1, (size_t)nbytes, f);
    ioprof_note(1, (unsigned long long)n);
    /* DIAGNOSTIC (PS3_FSLOG_BT=1): dump the guest back-chain when the game logs the
     * render-config failure, to locate setScreenRenderTargetInternal & the config obj. */
    if (getenv("PS3_FSLOG_BT") && buf && nbytes > 0 && nbytes < 4096 && vm_base) {
        char tmp[256]; uint32_t nn = (uint32_t)(nbytes < 255 ? nbytes : 255);
        memcpy(tmp, vm_base + buf, nn); tmp[nn] = 0;
        if (strstr(tmp,"config") || strstr(tmp,"Config") || strstr(tmp,"Mystery") ||
            strstr(tmp,"downsample") || strstr(tmp,"RenderTarget")) {
            uint32_t sp = (uint32_t)ctx->gpr[1];
            fprintf(stderr, "[cfgbt] write \"%.60s\" lr=0x%08X sp=0x%08X\n", tmp, (uint32_t)ctx->lr, sp);
            for (int i = 0; i < 24 && sp && sp < 0x10000000u; i++) {
                uint32_t nsp; memcpy(&nsp, vm_base + sp, 4);
                nsp = ((nsp>>24)&0xFF)|((nsp>>8)&0xFF00)|((nsp<<8)&0xFF0000)|((nsp<<24)&0xFF000000);
                if (nsp <= sp || nsp >= 0x10000000u) break;
                uint32_t lr; memcpy(&lr, vm_base + nsp + 0x10, 4);
                lr = ((lr>>24)&0xFF)|((lr>>8)&0xFF00)|((lr<<8)&0xFF0000)|((lr<<24)&0xFF000000);
                fprintf(stderr, "[cfgbt]   #%d lr=0x%08X\n", i, lr);
                sp = nsp;
            }
            fflush(stderr);
        }
    }
    if (nwr_ptr) vm_write64(nwr_ptr, n);
    ctx->gpr[3] = CELL_OK;
}

/* cellFsFGetBlockSize(int fd, u64* sector_size, u64* block_size)
 * cellFsGetBlockSize(const char* path, u64* sector_size, u64* block_size)
 *
 * Titles ask the filesystem what granularity it wants and then size and ALIGN
 * their reads to the answer. Left unregistered, the call fell through to the
 * unresolved-NID path: the out-params were never written, so the title read
 * whatever was already in them.
 *
 * The Orange Box's chooser does exactly this. With no answer it re-seeks to
 * offset 0 and re-reads the same 64 KB of APP_CHOOSER.GRP forever -- 241,997
 * reads and 15.86 GB of I/O against a 4 MB file in one run -- because the
 * offset arithmetic it derives from the block size collapses to zero.
 *
 * Both out-params are u64 and big-endian, so they go through vm_write64.
 * PS3_FS_BLOCK_SIZE overrides the value for a title that wants a different
 * granularity. */
static void fs_report_block_size(ppu_context* ctx, uint32_t sec_ptr, uint32_t blk_ptr)
{
    static uint64_t bs = 0;
    if (!bs) {
        const char* e = getenv("PS3_FS_BLOCK_SIZE");
        bs = (e && *e) ? (uint64_t)strtoull(e, nullptr, 0) : 4096ull;
        if (!bs) bs = 4096ull;
    }
    if (sec_ptr) vm_write64(sec_ptr, bs);
    if (blk_ptr) vm_write64(blk_ptr, bs);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFGetBlockSize(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (!fd_file(fd)) {
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO;
        return;
    }
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

static void cellFsGetBlockSize(ppu_context* ctx)
{
    /* Path variant: the answer does not depend on the file, only the device,
     * and every mount we serve is backed by the same host filesystem. */
    fs_report_block_size(ctx, (uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5]);
}

/* Seek on a disc fd. SET / CUR / END, against the entry size; a result below zero clamps to 0. */
static void iso_lseek_fd(ppu_context* ctx, int fd, int64_t off, uint32_t wh, uint32_t pos_ptr)
{
    std::lock_guard<std::mutex> hold(g_iso_pos_lock[fd]);
    const ppu_iso_entry* ie = iso_fd_entry(fd);
    const int64_t base = wh == CELL_FS_SEEK_END ? (int64_t)(ie ? ie->size : 0)
                       : wh == CELL_FS_SEEK_CUR ? (int64_t)g_iso_files[fd].pos
                       : 0;
    int64_t np = base + off;
    if (np < 0) np = 0;
    g_iso_files[fd].pos = (uint64_t)np;
    if (pos_ptr) vm_write64(pos_ptr, (uint64_t)np);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsLseek(ppu_context* ctx)
{
    int fd        = (int)(uint32_t)ctx->gpr[3];
    int64_t off   = (int64_t)ctx->gpr[4];
    uint32_t wh   = (uint32_t)ctx->gpr[5];
    uint32_t pos_ptr = (uint32_t)ctx->gpr[6];
    if (iso_fd_entry(fd)) { iso_lseek_fd(ctx, fd, off, wh, pos_ptr); return; }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        DES_VLOG( "[fs] lseek fd=%d off=%lld whence=%u  (by %s)\n", fd, (long long)off, wh, w); }
    int worigin = (wh == CELL_FS_SEEK_END) ? SEEK_END : (wh == CELL_FS_SEEK_CUR) ? SEEK_CUR : SEEK_SET;
    FS_SEEK64(f, off, worigin);
    int64_t p = FS_TELL64(f);
    if (pos_ptr) vm_write64(pos_ptr, (uint64_t)p);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsStat is 0x34 (52) bytes, 4-byte aligned -- the s64/u64 members are
 * be_t<...,4> so there is NO 4-byte pad after gid (verified vs RPCS3:
 * CHECK_SIZE_ALIGN(CellFsStat, 52, 4)). Laying it out 8-byte-aligned (0x38,
 * pad@0x0C) shifts size/blksize +4 and overruns the struct by 4 bytes -- games
 * that embed a CellFsStat inside a larger object (e.g. Dantelion's
 * DLFileDeviceStream, stat@obj+0xD8) then have the trailing blksize clobber the
 * field right after the stat (the fd at obj+0x10c), which later fails lseek.
 * Layout: mode@0 uid@4 gid@8 atime@0x0C mtime@0x14 ctime@0x1C size@0x24 blksize@0x2C. */
static void write_stat(uint32_t sb, uint32_t mode, uint64_t size)
{
    vm_write32(sb + 0x00, mode);
    vm_write32(sb + 0x04, 0);            /* uid */
    vm_write32(sb + 0x08, 0);            /* gid */
    vm_write64(sb + 0x0C, 0);            /* atime */
    vm_write64(sb + 0x14, 0);            /* mtime */
    vm_write64(sb + 0x1C, 0);            /* ctime */
    vm_write64(sb + 0x24, size);         /* size */
    vm_write64(sb + 0x2C, 0x200);        /* blksize */
}

static void cellFsStat(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t sb = (uint32_t)ctx->gpr[4];
    host_path(hpath, sizeof hpath, gpath);
    if (mods_cache_block(gpath)) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    const int mod_hit = mods_apply(hpath, sizeof hpath, gpath);   /* stat is read-only: the mods override applies */
    if (!mod_hit) {
        const ppu_iso_entry* ie = nullptr;
        int isdir = 0;
        if (iso_resolve(gpath, &ie, &isdir, nullptr, 0) > 0) {
            if (sb) write_stat(sb, isdir ? (CELL_FS_S_IFDIR | 0x1FF) : (CELL_FS_S_IFREG | 0x1B6),
                               isdir ? 0 : ie->size);
            ctx->gpr[3] = CELL_OK;
            return;
        }
    }
    fs_stat64_t st;
    if (FS_STAT64(hpath, &st) != 0) {
        if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> ENOENT\n", gpath);
        ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return;
    }
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] stat '%s' -> OK (size=%lld)\n", gpath, (long long)st.st_size);
    uint32_t mode = (st.st_mode & S_IFDIR) ? (CELL_FS_S_IFDIR | 0x1FF)
                                           : (CELL_FS_S_IFREG | 0x1B6);
    if (sb) write_stat(sb, mode, (uint64_t)st.st_size);
    if (getenv("PS3_FSLOG") && strstr(gpath,".toc")) fprintf(stderr,"[FSDBG] cellFsStat('%s') -> size=0x%llX\n",gpath,(unsigned long long)st.st_size);
    ctx->gpr[3] = CELL_OK;
}

static void cellFsFstat(ppu_context* ctx)
{
    int fd      = (int)(uint32_t)ctx->gpr[3];
    uint32_t sb = (uint32_t)ctx->gpr[4];
    if (const ppu_iso_entry* ie = iso_fd_entry(fd)) {
        if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, ie->size);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    FILE* f = fd_file(fd);
    if (!f) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    if (getenv("FS_CALLER")) { char w[64]="?"; ppu_guest_caller(w,sizeof w);
        DES_VLOG( "[fs] fstat fd=%d  (by %s)\n", fd, w); }
    int64_t cur = FS_TELL64(f);
    FS_SEEK64(f, 0, SEEK_END);
    int64_t sz = FS_TELL64(f);
    FS_SEEK64(f, cur, SEEK_SET);
    /* FS_FSTAT_CAP=<bytes>: DIAGNOSTIC. Report a smaller size than the file
     * has. You Don't Know Jack reads a 100 KB archive whole but only probes
     * (open/fstat/close) its 500 KB and 2.4 MB ones; if that branch is driven
     * by the size it just asked for, capping it makes the title take the read
     * path. Answers whether the split is size-based -- nothing more. */
    { const char* cap = getenv("FS_FSTAT_CAP");
      const char* only = getenv("FS_FSTAT_CAP_PATH");
      if (cap && only && *only && !(g_fd_path[fd][0] && strstr(g_fd_path[fd], only))) cap = 0;
      if (cap) { long long c = strtoll(cap, 0, 0);
          if (c > 0 && sz > c) {
              DES_VLOG( "[fs] fstat fd=%d size %lld -> capped %lld (FS_FSTAT_CAP)\n", fd, (long long)sz, c);
              sz = c; } } }
    if (sb) write_stat(sb, CELL_FS_S_IFREG | 0x1B6, (uint64_t)sz);
    if (getenv("PS3_FSLOG")) { static int _n=0; if(PS3_LOG_FIRST(_n, 12)) fprintf(stderr,"[FSDBG] cellFsFstat(fd=%d) -> size=0x%llX\n",fd,(unsigned long long)sz); }
    ctx->gpr[3] = CELL_OK;
}

static void cellFsOpendir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    uint32_t fd_ptr = (uint32_t)ctx->gpr[4];
    host_path(hpath, sizeof hpath, gpath);
    {
        const ppu_iso_entry* ie = nullptr;
        int isdir = 0;
        char norm[1024];
        const int r = iso_resolve(gpath, &ie, &isdir, norm, sizeof norm);
        if (r > 0) {
            if (!isdir) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
            const int fd = fd_alloc_iso_dir(norm);
            if (fd < 0) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
            if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
            ctx->gpr[3] = CELL_OK;
            return;
        }
    }
    DIR* d = opendir(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] opendir '%s' -> %s\n", gpath, d ? "OK" : "ENOENT");
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOENT; return; }
    int fd = fd_alloc_dir(d);
    if (fd < 0) { closedir(d); ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    strncpy(g_dir_path[fd], hpath, sizeof g_dir_path[fd] - 1);
    if (fd_ptr) vm_write32(fd_ptr, (uint32_t)fd);
    ctx->gpr[3] = CELL_OK;
}

/* Writes one CellFsDirent (type, name length, name, NUL) for a disc entry at guest address out. */
static void iso_fill_dirent(uint32_t out, const ppu_iso_entry* e)
{
    if (ppu_vm_size && (uint64_t)out + 0x102 > ppu_vm_size) return;
    const char* name = strrchr(e->path, '/');
    name = name ? name + 1 : e->path;
    size_t nl = strlen(name);
    if (nl > 255) nl = 255;
    vm_base[out + 0] = e->is_dir ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    vm_base[out + 1] = (uint8_t)nl;
    memcpy(vm_base + out + 2, name, nl);
    vm_base[out + 2 + nl] = 0;
}

static void iso_readdir(ppu_context* ctx, int fd, uint32_t dirent, uint32_t nread_ptr)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    iso_dir_slot& s = g_iso_dirs[fd];
    if (!s.used || s.idx >= s.count) {
        if (nread_ptr) vm_write64(nread_ptr, 0);
        ctx->gpr[3] = CELL_OK;
        return;
    }
    iso_fill_dirent(dirent, s.items[s.idx++]);
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
}

/* CellFsDirent: d_type(1) d_namlen(1) d_name[256]; total 0x102. */
static void cellFsReaddir(ppu_context* ctx)
{
    int fd          = (int)(uint32_t)ctx->gpr[3];
    uint32_t dirent = (uint32_t)ctx->gpr[4];
    uint32_t nread_ptr = (uint32_t)ctx->gpr[5];
    if (iso_fd_is_dir(fd)) { iso_readdir(ctx, fd, dirent, nread_ptr); return; }
    DIR* d = fd_dir(fd);
    if (!d) { ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_EIO; return; }
    struct dirent* e = readdir(d);
    if (!e) { if (nread_ptr) vm_write64(nread_ptr, 0); ctx->gpr[3] = CELL_OK; return; }
    char full[1300]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", g_dir_path[fd], e->d_name);
    uint8_t type = (stat(full, &st) == 0 && (st.st_mode & S_IFDIR))
                   ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
    size_t nl = strlen(e->d_name); if (nl > 255) nl = 255;
    vm_base[dirent + 0] = type;
    vm_base[dirent + 1] = (uint8_t)nl;
    for (size_t i = 0; i < nl; i++) vm_base[dirent + 2 + i] = (uint8_t)e->d_name[i];
    vm_base[dirent + 2 + nl] = 0;
    if (nread_ptr) vm_write64(nread_ptr, 0x102);
    ctx->gpr[3] = CELL_OK;
}

/* Batch listing of a disc directory: one 312-byte CellFsDirectoryEntry per remaining child that fits. */
static void iso_getdents(ppu_context* ctx, int fd, uint32_t entries, uint32_t bytes, uint32_t count_ptr)
{
    std::lock_guard<std::mutex> hold(g_fd_lock);
    iso_dir_slot& s = g_iso_dirs[fd];
    uint32_t count = 0;
    ctx->gpr[3] = CELL_OK;
    while (count < bytes / 312 && s.idx < s.count) {
        const ppu_iso_entry* e = s.items[s.idx++];
        const uint32_t out = entries + count * 312;
        memset(vm_base + out, 0, 312);
        write_stat(out, e->is_dir ? (CELL_FS_S_IFDIR | 0x1FF) : (CELL_FS_S_IFREG | 0x1B6),
                   e->is_dir ? 0 : e->size);
        iso_fill_dirent(out + 52, e);
        ++count;
    }
    vm_write32(count_ptr, count);
}

/* CellFsDirectoryEntry is a 52-byte stat followed by a 258-byte dirent,
 * rounded to four-byte alignment: 312 bytes. entries_size is bytes, while
 * data_count is a big-endian u32 count of complete entries. The stream is
 * shared with cellFsReaddir and cellFsClosedir. */
static void cellFsGetDirectoryEntries(ppu_context* ctx)
{
    const uint32_t fd = (uint32_t)ctx->gpr[3];
    const uint32_t entries = (uint32_t)ctx->gpr[4];
    const uint32_t bytes = (uint32_t)ctx->gpr[5];
    const uint32_t count_ptr = (uint32_t)ctx->gpr[6];
    const uint64_t limit = ppu_vm_size ? ppu_vm_size : 0x100000000ull;
    if (!entries || !count_ptr || uint64_t(entries) + bytes > limit ||
        uint64_t(count_ptr) + 4 > limit) {
        ctx->gpr[3] = 0x8001000Du; // CELL_EFAULT
        return;
    }
    if (fd >= 3 && iso_fd_is_dir((int)fd)) { iso_getdents(ctx, (int)fd, entries, bytes, count_ptr); return; }
    DIR* d = fd < 3 ? nullptr : fd_dir(fd);
    if (!d) {
        ctx->gpr[3] = 0x8001002Au; // CELL_EBADF
        return;
    }
    uint32_t count = 0;
    ctx->gpr[3] = CELL_OK;
    for (; count < bytes / 312; ++count) {
        errno = 0;
        struct dirent* entry = readdir(d);
        if (!entry) {
            if (errno) ctx->gpr[3] = 0x8001002Bu; // CELL_EIO
            break;
        }
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", g_dir_path[fd], entry->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            ctx->gpr[3] = 0x8001002Bu; // entry disappeared or cannot be inspected
            break;
        }
        uint32_t out = entries + count * 312;
        memset(vm_base + out, 0, 312);
        bool directory = (st.st_mode & S_IFDIR) != 0;
        write_stat(out, (directory ? CELL_FS_S_IFDIR : CELL_FS_S_IFREG) |
                        (uint32_t(st.st_mode) & 0777), uint64_t(st.st_size));
        vm_write64(out + 0x0C, uint64_t(st.st_atime));
        vm_write64(out + 0x14, uint64_t(st.st_mtime));
        vm_write64(out + 0x1C, uint64_t(st.st_ctime));
        size_t length = strlen(entry->d_name);
        if (length > 255) length = 255;
        vm_base[out + 52] = directory ? CELL_FS_TYPE_DIR : CELL_FS_TYPE_REG;
        vm_base[out + 53] = uint8_t(length);
        memcpy(vm_base + out + 54, entry->d_name, length);
    }
    vm_write32(count_ptr, count);
}

static void cellFsClosedir(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    DIR* d = nullptr;
    if (fd >= 0 && fd < FS_MAX) {
        std::lock_guard<std::mutex> hold(g_fd_lock);
        d = g_dirs[fd];
        __atomic_store_n(&g_dirs[fd], (DIR*)nullptr, __ATOMIC_RELEASE);
        iso_dir_release_locked(fd);
    }
    if (d) closedir(d);
    ctx->gpr[3] = CELL_OK;
}

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#include <direct.h>
#define HOST_MKDIR(p) _mkdir(p)
#else
/* Under UWP the POSIX two-argument form comes from xbox/uwp_include/unistd.h
 * (macro-mapped to uwp_mkdir, which honours the mode and is AppContainer-aware
 * for USB destinations); on a POSIX host it is the system mkdir(2). */
#define HOST_MKDIR(p) mkdir((p), 0777)
#endif

/* Create `path` and any missing parent dirs on the host. Returns 0 on
 * success or if the directory already exists. */
static int host_mkdir_p(const char* path)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len-1] == '/' || tmp[len-1] == '\\')) tmp[--len] = 0;
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') { char c = *p; *p = 0; HOST_MKDIR(tmp); *p = c; }
    }
    int r = HOST_MKDIR(tmp);
    if (r != 0) { struct stat st; if (stat(tmp, &st) == 0 && (st.st_mode & S_IFDIR)) r = 0; }
    return r;
}

/* cellFsMkdir(path, mode): create the guest directory on the host. A no-op stub
 * here silently breaks games that create then poll a dir (e.g. LBP's boot waits
 * for /dev_hdd0/game/<title>/USRDIR to appear). Create parents too. */
static void cellFsMkdir(ppu_context* ctx)
{
    char gpath[1024], hpath[1100];
    guest_strcpy(gpath, (uint32_t)ctx->gpr[3], sizeof gpath);
    host_path(hpath, sizeof hpath, gpath);
    int r = host_mkdir_p(hpath);
    if (getenv("PS3_FSLOG")) fprintf(stderr, "[fs] mkdir '%s' -> '%s' (%s)\n", gpath, hpath, r == 0 ? "OK" : "FAIL");
    ctx->gpr[3] = CELL_OK;   /* existing dir is benign for boot */
}
static void cellFsRmdir(ppu_context* ctx)  { ctx->gpr[3] = CELL_OK; }
static void cellFsUnlink(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
static void cellFsFsync(ppu_context* ctx)
{
    int fd = (int)(uint32_t)ctx->gpr[3];
    if (FILE* f = fd_file(fd)) fflush(f);
    ctx->gpr[3] = CELL_OK;
}
/* File-area preallocation (LBP cache warm-up spams this): host filesystems
 * grow files on write, so accepting is correct -- no preallocation needed. */
static void cellFsAllocateFileAreaWithoutZeroFill(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

/* Free space for (path, u32* block_size, u64* free_block_count). Unregistered,
 * the call took the unresolved-NID path: CELL_OK with both out-params left as
 * unwritten, so a title sizing a cache read whatever was there. Report a
 * 4 KiB block and 32 GiB free: enough for any cache, and the same on every host. */
static void cellFsGetFreeSize(ppu_context* ctx)
{
    uint32_t bs = (uint32_t)ctx->gpr[4], fb = (uint32_t)ctx->gpr[5];
    if (bs) vm_write32(bs, 4096);
    if (fb) vm_write64(fb, (32ULL << 30) / 4096);
    ctx->gpr[3] = CELL_OK;
}
static void cellFsChmod(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* host ignores PS3 mode bits */
static void cellFsUtime(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }   /* timestamps are not modelled */
/* SDATA opened from an already-open fd is not implemented: fail visibly rather
 * than return CELL_OK with *sdata_fd never written. */
static void cellFsSdataOpenByFd(ppu_context* ctx)
{
    static int n;
    if (PS3_LOG_FIRST(n, 4)) fprintf(stderr, "[fs] cellFsSdataOpenByFd(fd=%d) not implemented -> CELL_ENOSYS\n",
                         (int)(uint32_t)ctx->gpr[3]);
    ctx->gpr[3] = (uint64_t)(int64_t)CELL_FS_ENOSYS;
}

/* ---- cellFs AIO -----------------------------------------------------------
 *
 * Scott Pilgrim loads everything through cellFsAioRead: it opens gamedata.fat
 * with cellFsOpen and then never calls cellFsRead again. With the AIO NIDs
 * unresolved, its loader thread submitted requests that nothing ever completed
 * and the whole boot parked -- one open, no reads, and the main thread spinning.
 *
 * CellFsAio, big-endian, 0x28 bytes:
 *   0x00 u32 fd    0x08 u64 offset    0x10 u32 buf    0x18 u64 size    0x20 u64 user_data
 *
 * The completion callback is (CellFsAio* aio, s32 error, s32 id, u64 size).
 *
 * ponytail: the read runs synchronously and the callback fires before the
 * submit call returns. A title that submits, THEN arms the thing the callback
 * signals, would miss it -- move completion to a worker thread if one shows up.
 */
#if defined(_WIN32)
#  define HOST_FSEEK64(f,off) _fseeki64((f), (__int64)(off), SEEK_SET)
#  define HOST_FTELL64(f)     _ftelli64(f)
   /* _lock_file/_unlock_file are _ACRTIMP in the UCRT (stdio.h) and the UCRT is
    * one of the APP-family DLLs, so these work in an AppContainer -- unlike
    * flockfile/funlockfile, which the UCRT does not have at all. UWP used to
    * fall into the POSIX branch below and fail to compile here. */
#  define HOST_LOCKFILE(f)    _lock_file(f)
#  define HOST_UNLOCKFILE(f)  _unlock_file(f)
#else
#  define HOST_FSEEK64(f,off) fseeko((f), (off_t)(off), SEEK_SET)
#  define HOST_FTELL64(f)     ftello(f)
#  define HOST_LOCKFILE(f)    flockfile(f)
#  define HOST_UNLOCKFILE(f)  funlockfile(f)
#endif

static uint32_t guest_be32(uint32_t a)
{
    if (ppu_vm_size && (uint64_t)a + 4 > ppu_vm_size) return 0;
    return ((uint32_t)vm_base[a] << 24) | ((uint32_t)vm_base[a+1] << 16) |
           ((uint32_t)vm_base[a+2] << 8) | (uint32_t)vm_base[a+3];
}
static uint64_t guest_be64(uint32_t a)
{
    return ((uint64_t)guest_be32(a) << 32) | guest_be32(a + 4);
}

static void cellFsAioInit(ppu_context* ctx)   { ctx->gpr[3] = CELL_OK; }
static void cellFsAioFinish(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }
/* Nothing is ever outstanding, so a cancel has nothing to find. Real cellFs
 * answers CELL_FS_ENOENT for an unknown id and callers treat that as "already
 * done", which is exactly true here. */
static void cellFsAioCancel(ppu_context* ctx) { ctx->gpr[3] = CELL_OK; }

static void cellFsAioRead(ppu_context* ctx)
{
    uint32_t aio    = (uint32_t)ctx->gpr[3];
    uint32_t id_ptr = (uint32_t)ctx->gpr[4];
    uint32_t cb_opd = (uint32_t)ctx->gpr[5];

    int      fd     = (int)guest_be32(aio + 0x00);
    uint64_t offset = guest_be64(aio + 0x08);
    uint32_t buf    = guest_be32(aio + 0x10);
    uint64_t size   = guest_be64(aio + 0x18);

    static std::atomic<int32_t> s_next_id{1};
    int32_t id = s_next_id++;
    if (id_ptr) vm_write32(id_ptr, (uint32_t)id);

    size_t n = 0;
    int32_t err = CELL_FS_ENOENT;
    if (iso_fd_entry(fd)) {
        /* Disc fd: an absolute read through the mounted disc. The fd's sequential position is not touched, so this
         * is safe from any thread. */
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = buf < ppu_vm_size ? ppu_vm_size - buf : 0;
        fs_prefault(buf, size);
        const unsigned long long read_t0 = ps3_qpc_us();
        const ppu_iso_entry* ie = iso_fd_entry(fd);
        int64_t r = (ie && size) ? ppu_iso_read(&g_iso, ie, offset, vm_base + buf, (size_t)size) : 0;
        n = r > 0 ? (size_t)r : 0;
        fs_perf_read(fd, n, read_t0, "aio-iso");
        ioprof_note(0, n);
        err = CELL_OK;
    } else if (FILE* f = fd_file(fd)) {
        if (ppu_vm_size && (uint64_t)buf + size > ppu_vm_size) size = ppu_vm_size - buf;
        fs_prefault(buf, size);
        /* AIO reads are absolute: they must not move the fd's own position,
         * and the guest issues them from several threads at once (FIOS media
         * threads, audio streamers) on the same fd as its plain reads. A bare
         * seek + read on the shared FILE* did both: another thread's seek
         * could land between the two, and the next cellFsRead continued from
         * wherever the AIO stopped. Hold the stream lock across seek, read
         * and the seek back (stdio's own calls take the same lock). */
        const unsigned long long read_t0 = ps3_qpc_us();
        HOST_LOCKFILE(f);
        const int64_t pos = (int64_t)HOST_FTELL64(f);
        if (HOST_FSEEK64(f, offset) == 0)
            n = fread(vm_base + buf, 1, (size_t)size, f);
        if (pos >= 0) HOST_FSEEK64(f, pos);
        HOST_UNLOCKFILE(f);
        fs_perf_read(fd, n, read_t0, "aio");
        err = CELL_OK;
    }
    if (getenv("PS3_FSLOG"))
        DES_VLOG( "[fs] aio read id=%d fd=%d off=%llu size=%llu -> %zu\n",
                id, fd, (unsigned long long)offset, (unsigned long long)size, n);

    ctx->gpr[3] = CELL_OK;
    if (cb_opd) ps3_invoke_guest(cb_opd, aio, (uint64_t)(int64_t)err,
                                 (uint64_t)(int64_t)id, (uint64_t)n, 0, 0, 0, 0);
}

extern "C" void ppu_fs_register(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpen"),     "cellFsOpen",     cellFsOpen);
    /* Register by the literal import NID: LBP imports 0xB1840B53 for
     * cellFsSdataOpen, which ps3_compute_nid("cellFsSdataOpen") does NOT match
     * (the real exported symbol name differs from the friendly name). */
    ps3_hle_register_ctx(0xB1840B53u, "cellFsSdataOpen", cellFsSdataOpen);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClose"),    "cellFsClose",    cellFsClose);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRead"),     "cellFsRead",     cellFsRead);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsWrite"),    "cellFsWrite",    cellFsWrite);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsLseek"),    "cellFsLseek",    cellFsLseek);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFGetBlockSize"), "cellFsFGetBlockSize", cellFsFGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetBlockSize"),  "cellFsGetBlockSize",  cellFsGetBlockSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsStat"),     "cellFsStat",     cellFsStat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFstat"),    "cellFsFstat",    cellFsFstat);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsOpendir"),  "cellFsOpendir",  cellFsOpendir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetDirectoryEntries"), "cellFsGetDirectoryEntries", cellFsGetDirectoryEntries);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsReaddir"),  "cellFsReaddir",  cellFsReaddir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsClosedir"), "cellFsClosedir", cellFsClosedir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsMkdir"),    "cellFsMkdir",    cellFsMkdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsRmdir"),    "cellFsRmdir",    cellFsRmdir);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUnlink"),   "cellFsUnlink",   cellFsUnlink);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsFsync"),    "cellFsFsync",    cellFsFsync);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsGetFreeSize"),   "cellFsGetFreeSize",   cellFsGetFreeSize);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsChmod"),         "cellFsChmod",         cellFsChmod);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsUtime"),         "cellFsUtime",         cellFsUtime);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsSdataOpenByFd"), "cellFsSdataOpenByFd", cellFsSdataOpenByFd);
    ps3_hle_register_ctx(ps3_compute_nid("cellFsAllocateFileAreaWithoutZeroFill"),
                         "cellFsAllocateFileAreaWithoutZeroFill", cellFsAllocateFileAreaWithoutZeroFill);
    /* AIO by literal import NID -- ps3_compute_nid() of the friendly name does
     * not match the exported symbols. */
    ps3_hle_register_ctx(0xDB869F20u, "cellFsAioInit",   cellFsAioInit);
    ps3_hle_register_ctx(0x9F951810u, "cellFsAioFinish", cellFsAioFinish);
    ps3_hle_register_ctx(0xC1C507E7u, "cellFsAioRead",   cellFsAioRead);
    ps3_hle_register_ctx(0x7F13FC8Cu, "cellFsAioCancel", cellFsAioCancel);
}

#ifdef PS3RECOMP_UWP
/* Host diagnostic, but executes the same guest-ABI handlers as lifted code.
 * Caller commits a 64 KiB scratch page; no generated function is invoked.
 * The body stays self-contained (no helper or getenv): the host test extracts it verbatim.
 * With PS3_ISO_PATH set, the disc may carry the ELF or the SELF EBOOT: EBOOT.BIN is tried only
 * when the EBOOT.elf open answers ENOENT (0x80010006), so a failing ELF is never masked. */
extern "C" int ppu_fs_hardware_dry_run(uint32_t scratch)
{
    static const char elf_path[] = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf";
    static const char bin_path[] = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN";
    auto probe = [scratch](const char* path, size_t path_len, bool* missing) -> int {
        *missing = false;
        memcpy(vm_base + scratch, path, path_len);
        memset(vm_base + scratch + 256, 0, 64);
        ppu_context ctx{};
        ctx.gpr[3] = scratch; ctx.gpr[4] = 0; ctx.gpr[5] = scratch + 256;
        cellFsOpen(&ctx);
        if (ctx.gpr[3] != 0) { *missing = (uint32_t)ctx.gpr[3] == 0x80010006u; return -1; }
        uint32_t fd = guest_be32(scratch + 256);
        ctx = {}; ctx.gpr[3] = fd; ctx.gpr[4] = scratch + 272;
        ctx.gpr[5] = 20; ctx.gpr[6] = scratch + 264;
        cellFsRead(&ctx);
        const uint8_t* h = vm_base + scratch + 272;
        bool ok = ctx.gpr[3] == 0 && guest_be64(scratch + 264) == 20 &&
            h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F' &&
            h[4] == 2 && h[5] == 2 && h[18] == 0 && h[19] == 21;
        ctx = {}; ctx.gpr[3] = fd; cellFsClose(&ctx);
        return ok && ctx.gpr[3] == 0 ? 0 : -1;
    };
    bool missing = false;
    if (probe(elf_path, sizeof elf_path, &missing) == 0) return 0;
    if (!missing) return -1;
    return probe(bin_path, sizeof bin_path, &missing);
}
#endif
