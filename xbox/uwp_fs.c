/*
 * xbox/uwp_fs.c -- UWP POSIX filesystem shim implementation.
 *
 * Under PS3RECOMP_UWP the filesystem sources (cellFs.c, ppu_fs.cpp,
 * cellFsUtility.c, cellGame.c, cellSaveData.c, sceNpTrophy.c) take their POSIX
 * branch, which calls a small set of POSIX-named functions that MSVC's UCRT
 * does not provide:
 *
 *   - fseeko / ftello : the UCRT has only _fseeki64 / _ftelli64
 *   - truncate        : the UCRT has no path-based truncate
 *   - ftruncate       : the UCRT has only _chsize_s, which takes a CRT fd
 *   - mkdir(path, mode)
 *                     : <direct.h> declares mkdir() with ONE argument (the
 *                       POSIX name of _mkdir), so a POSIX call is a compile
 *                       error; xbox/uwp_include/unistd.h macro-maps the name
 *                       to uwp_mkdir() here so the mode is honoured
 *   - opendir / readdir / rewinddir / closedir + DIR / struct dirent
 *                       : not in the UCRT at all
 *   - usleep / setenv / unsetenv
 *
 * WHICH WINDOWS APIS ARE LEGAL HERE, and why this file got it wrong once.
 *
 * An AppContainer process (Dev Mode, WINAPI_FAMILY_APP) may import only what
 * the SDK declares inside WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_APP ...).
 * Checked against the real SDK headers (winnt.h, libloaderapi.h, fileapi.h,
 * profilapi.h, fileapifromapp.h):
 *
 *   APP family, import directly:  FindFirstFileW, FindNextFileW, FindClose,
 *     CreateDirectoryW, GetFileAttributesExW, CreateFile2FromAppW,
 *     GetFileAttributesExFromAppW, DeleteFileW, QueryPerformanceCounter,
 *     GetModuleFileNameA/W, RtlCaptureStackBackTrace.
 *
 *   NOT available at all:         FindFirstFileFromAppW / FindNextFileFromAppW.
 *     There is no such pair. The APP-family directory-scan form is
 *     FindFirstFileExFromAppW, and the ordinary FindFirstFileW is already
 *     APP-family -- so the scan below uses the ordinary one, which is the
 *     same code the desktop build runs.
 *
 *   DESKTOP family (not importable): LoadLibrary*, GetProcAddress, FreeLibrary,
 *     MoveFileW/A, SetThreadExecutionState, GetModuleHandle*,
 *     GetSystemDirectoryA, GetWindowsDirectoryA.
 *
 * File paths are the app-local paths the shell sets PS3_VFS_ROOT to, or USB
 * paths reached through the ...FromApp APIs.
 *
 * The directory scan yields "." and ".." as the first two entries, matching
 * POSIX readdir, which is what FindFirstFileW does.
 */
#include <windows.h>
#include <fileapi.h>         /* FindFirstFileW / FindNextFileW / FindClose /
                              * CreateDirectoryW / GetFileAttributesExW */
#include <fileapifromapp.h>  /* CreateFile2FromAppW / GetFileAttributesExFromAppW */
#include <wchar.h>           /* WideCharToMultiByte / MultiByteToWideChar */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <io.h>              /* _open_osfhandle, _close */
#include <fcntl.h>           /* _O_RDONLY etc. */

#include "uwp_include/dirent.h"
#include "uwp_include/unistd.h"
#include "ps3emu/boot_log.h"
#include <stdint.h>   /* int64_t: not something <stdio.h> is obliged to bring in */

/* ------------------------------------------------------------------ fseeko */

int fseeko(FILE* stream, off_t offset, int whence)
{
    return _fseeki64(stream, (int64_t)offset, whence);
}

off_t ftello(FILE* stream)
{
    return (off_t)_ftelli64(stream);
}

int truncate(const char* path, off_t length)
{
    int fd = _open(path, _O_RDWR);
    if (fd < 0)
        return -1;
    errno_t rc = _chsize_s(fd, (int64_t)length);
    _close(fd);
    if (rc != 0) {
        /* _chsize_s returns the errno it would have set; make the POSIX
         * contract hold so callers reading errno see the reason. */
        errno = (int)rc;
        return -1;
    }
    return 0;
}

/*
 * ftruncate(fd, length) over _chsize_s. cellFs.c reaches this with
 * fileno(FILE*) -- the shim's <unistd.h> maps fileno to _fileno -- and
 * _chsize_s wants exactly that CRT descriptor, so no translation is needed.
 * The FILE* is flushed by the caller (cellFsFtruncate) before the size change,
 * which is what makes the truncation visible to any later buffered write.
 */
int ftruncate(int fd, off_t length)
{
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    errno_t rc = _chsize_s(fd, (int64_t)length);
    if (rc != 0) {
        errno = (int)rc;
        return -1;
    }
    return 0;
}

/*
 * mkdir(path, mode): the two-argument POSIX form (see the header -- the name
 * is macro-mapped here because <direct.h>'s mkdir() is the one-argument
 * UCRT spelling of _mkdir).
 *
 * POSIX mkdir(2) semantics the callers in cellFs.c / cellFsUtility.c /
 * ppu_fs.cpp / cellGame.c / sceNpTrophy.c rely on:
 *   - 0 on success, -1 on failure with errno set;
 *   - EEXIST when the directory is already there (cellFsMkdir maps that to
 *     CELL_FS_S_EEXIST; ensure_parent_dirs/host_mkdir_p call it on every
 *     component and only care that it exists afterwards);
 *   - ENOENT when a parent is missing (host_mkdir_p then treats the stat
 *     failure as "not a directory").
 *
 * The mode itself is not meaningful on NTFS through the CRT; the directory is
 * created. CreateDirectoryW is APP-family, so it is legal here and covers the
 * app's own local/virtualised storage; a USB destination the container cannot
 * reach with it falls back to CreateFile2FromAppW with
 * FILE_FLAG_BACKUP_SEMANTICS, which is the AppContainer-legal directory
 * creation path outside the container.
 */
int uwp_mkdir(const char* path, int mode)
{
    (void)mode;   /* no POSIX permission bits on this host */

    if (!path || !*path) {
        errno = EINVAL;
        return -1;
    }

    /* A trailing separator (cellFs passes "…/dev_hdd0/" through in places)
     * makes the Win32 calls report ERROR_INVALID_NAME. Strip it. */
    char clean[4096];
    size_t n = strlen(path);
    if (n >= sizeof clean) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(clean, path, n + 1);
    while (n > 3 && (clean[n - 1] == '\\' || clean[n - 1] == '/'))
        clean[--n] = '\0';   /* keep "X:\" intact */

    int wlen = MultiByteToWideChar(CP_ACP, 0, clean, -1, NULL, 0);
    if (wlen <= 0) {
        errno = EINVAL;
        return -1;
    }
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath) {
        errno = ENOMEM;
        return -1;
    }
    MultiByteToWideChar(CP_ACP, 0, clean, -1, wpath, wlen);

    DWORD err;

    /* App-local (no capability needed): the ordinary APP-family call. */
    if (CreateDirectoryW(wpath, NULL)) {
        free(wpath);
        return 0;
    }
    err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        free(wpath);
        errno = EEXIST;
        return -1;
    }

    /* Everything the container cannot reach that way -- the USB drive the shell
     * probes for -- is only creatable through the ...FromApp form.
     * CreateDirectoryFromAppW is the AppContainer-legal CreateDirectoryW
     * (fileapifromapp.h, WINAPI_PARTITION_APP). */
    if (CreateDirectoryFromAppW(wpath, NULL)) {
        free(wpath);
        return 0;
    }
    err = GetLastError();
    free(wpath);

    /* Map the Win32 reason onto the errno the callers distinguish. */
    switch (err) {
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        errno = EEXIST;
        break;
    case ERROR_PATH_NOT_FOUND:
    case ERROR_FILE_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
        errno = ENOENT;
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_WRITE_PROTECT:
        errno = EACCES;
        break;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        errno = ENOSPC;
        break;
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_BUFFER_OVERFLOW:
        errno = ENAMETOOLONG;
        break;
    case ERROR_DIRECTORY:
        errno = ENOTDIR;
        break;
    default:
        errno = EIO;
        break;
    }
    return -1;
}

/* ------------------------------------------------------------------- dirent */

struct DIR
{
    HANDLE          find_handle;   /* FindFirstFileW handle; INVALID when exhausted */
    WIN32_FIND_DATAW fd;           /* current entry from FindFirstFileW / FindNextFileW */
    int             pending;       /* 1 if FindFirstFile produced an entry not yet returned */
    char            pattern[4096]; /* search pattern (dir + "\\*") for rewinddir */
    struct dirent   ent;           /* the entry readdir returns (per-DIR, thread-safe) */
};

/* Convert a WIN32_FIND_DATAW file name to a narrow name in dest. */
static void wide_to_name(const WCHAR* w, char* dest, size_t cap)
{
    if (!w) { dest[0] = '\0'; return; }
    int n = WideCharToMultiByte(CP_ACP, 0, w, -1, dest, (int)cap, NULL, NULL);
    if (n <= 0 || (size_t)n >= cap) {
        if (cap) dest[cap - 1] = '\0';
    }
}

/* Widen a narrow path into wbuf; 1 on success. */
static int widen(const char* narrow, WCHAR* wbuf, size_t wcap)
{
    int wlen = MultiByteToWideChar(CP_ACP, 0, narrow, -1, wbuf, (int)wcap);
    return (wlen > 0 && (size_t)wlen < wcap) ? 1 : 0;
}

DIR* opendir(const char* path)
{
    if (!path)
        return NULL;

    DIR* d = (DIR*)calloc(1, sizeof(DIR));
    if (!d)
        return NULL;

    snprintf(d->pattern, sizeof d->pattern, "%s\\*", path);

    WCHAR wpat[4200];
    if (!widen(d->pattern, wpat, sizeof wpat / sizeof wpat[0])) {
        free(d);
        return NULL;
    }

    d->find_handle = FindFirstFileW(wpat, &d->fd);
    if (d->find_handle == INVALID_HANDLE_VALUE) {
        free(d);
        return NULL;
    }
    d->pending = 1;
    return d;
}

struct dirent* readdir(DIR* dirp)
{
    if (!dirp)
        return NULL;

    if (dirp->pending) {
        dirp->pending = 0;
        wide_to_name(dirp->fd.cFileName, dirp->ent.d_name, sizeof dirp->ent.d_name);
    } else {
        if (!FindNextFileW(dirp->find_handle, &dirp->fd))
            return NULL;
        wide_to_name(dirp->fd.cFileName, dirp->ent.d_name, sizeof dirp->ent.d_name);
    }

    dirp->ent.d_ino = 0;
    dirp->ent.d_type = (unsigned char)
        ((dirp->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 4 /* DT_DIR */ : 8 /* DT_REG */);
    return &dirp->ent;
}

void rewinddir(DIR* dirp)
{
    if (!dirp)
        return;
    if (dirp->find_handle != INVALID_HANDLE_VALUE) {
        FindClose(dirp->find_handle);
        dirp->find_handle = INVALID_HANDLE_VALUE;
    }
    /* Re-widen the pattern stored at opendir (already "dir\*"); do NOT append
     * another "\*" here. */
    WCHAR wpat[4200];
    if (!widen(dirp->pattern, wpat, sizeof wpat / sizeof wpat[0]))
        return;
    dirp->find_handle = FindFirstFileW(wpat, &dirp->fd);
    if (dirp->find_handle != INVALID_HANDLE_VALUE)
        dirp->pending = 1;
}

int closedir(DIR* dirp)
{
    if (!dirp)
        return -1;
    if (dirp->find_handle != INVALID_HANDLE_VALUE)
        FindClose(dirp->find_handle);
    free(dirp);
    return 0;
}

/* ====================================================================
 * USB root probing + ...FromApp file opening
 * ====================================================================
 * Under UWP the app-local folder is always accessible, but the game's disc
 * (EBOOT.elf) and saves may live on a USB drive mounted by the Xbox Dev Mode
 * host. The AppContainer token does NOT grant the UCRT's fopen/open access
 * to USB drives, so those fail on a USB path. CreateFile2FromAppW is the
 * AppContainer-compatible open that CAN reach USB -- it returns a HANDLE that
 * _open_osfhandle wraps into an fd, which _fdopen turns into a FILE*.
 *
 * The shell calls uwp_fs_probe_usb() during setup to find a USB drive with
 * the game's folder; if found, PS3_VFS_ROOT / PS3_HDD0_ROOT point there,
 * with the LocalFolder as fallback. The filesystem sources then open via
 * uwp_fopen / uwp_open, which try CreateFile2FromAppW first (works for both
 * app-local and USB) and fall back to the standard CRT.
 */

/* Check whether a path is reachable from the AppContainer token -- app-local
 * or a mounted USB drive. GetFileAttributesExFromAppW is the query form of
 * the same reachability. */
static int path_reachable_from_app(const char* narrow_path)
{
    if (!narrow_path)
        return 0;
    int wlen = MultiByteToWideChar(CP_ACP, 0, narrow_path, -1, NULL, 0);
    if (wlen <= 0)
        return 0;
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath)
        return 0;
    MultiByteToWideChar(CP_ACP, 0, narrow_path, -1, wpath, wlen);

    WIN32_FILE_ATTRIBUTE_DATA fdata;
    const BOOL ok = GetFileAttributesExFromAppW(wpath, GetFileExInfoStandard, &fdata);
    free(wpath);
    return ok && (fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* Probe USB drives (E:, F:, G:, ...) for a subfolder (e.g. "DemonsSouls").
 * Returns the full path (e.g. "E:\\DemonsSouls") in out_buf, or "" if none
 * found. The caller provides the fallback (LocalFolder) separately. */
void uwp_fs_probe_usb(const char* subdir, char* out_buf, size_t cap)
{
    if (!out_buf || cap == 0)
        return;
    out_buf[0] = '\0';

    if (!subdir || !*subdir)
        return;

    /* Try drive letters E through Z (USB drives on Xbox Dev Mode are typically
     * E: or later; C:/D: are system/optical). */
    for (WCHAR drive = L'E'; drive <= L'Z'; drive++) {
        char probe[512];
        snprintf(probe, sizeof probe, "%c:\\%s", (char)drive, subdir);

        if (!path_reachable_from_app(probe))
            continue;

        snprintf(out_buf, cap, "%c:\\%s", (char)drive, subdir);
        return;
    }
}

/* fopen that works for both app-local and USB paths. Tries CreateFile2FromAppW
 * first (AppContainer-compatible, reaches USB), wraps the HANDLE into a FILE*
 * via _open_osfhandle + _fdopen. Falls back to the standard CRT fopen (which
 * works for app-local paths and is the normal path for most files). */
/* The FromApp path is required for D:\DevelopmentFiles as well as USB.
 * Never classify reachability by drive letter or silently retry desktop CRT. */
static HANDLE uwp_file_handle(const char* path, DWORD access, DWORD creation)
{
    WCHAR wide[4096];
    if (!path || !MultiByteToWideChar(CP_ACP, 0, path, -1, wide, 4096)) {
        errno = EINVAL;
        ds_boot_log_c("[fs] ERROR invalid/oversized file path");
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFile2FromAppW(wide, access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, creation, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        errno = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? ENOENT :
                err == ERROR_ACCESS_DENIED ? EACCES : EIO;
        static LONG failures;
        if (InterlockedIncrement(&failures) <= 32)
            ds_boot_log_c("[fs] CreateFile2FromAppW path=%s access=0x%lX creation=%lu win32=%lu errno=%d",
                          path, access, creation, err, errno);
    }
    return h;
}

FILE* uwp_fopen(const char* path, const char* mode)
{
    if (!path || !mode || !*mode) { errno = EINVAL; return NULL; }
    DWORD access;
    DWORD creation;
    int oflags;
    switch (*mode) {
    case 'r': access = GENERIC_READ; creation = OPEN_EXISTING; oflags = _O_RDONLY; break;
    case 'w': access = GENERIC_WRITE; creation = CREATE_ALWAYS; oflags = _O_WRONLY; break;
    case 'a': access = FILE_APPEND_DATA; creation = OPEN_ALWAYS; oflags = _O_WRONLY | _O_APPEND; break;
    default: errno = EINVAL; return NULL;
    }
    if (strchr(mode, '+')) {
        access |= GENERIC_READ | GENERIC_WRITE;
        oflags = (oflags & ~_O_WRONLY) | _O_RDWR;
    }
    oflags |= strchr(mode, 'b') ? _O_BINARY : _O_TEXT;
    HANDLE h = uwp_file_handle(path, access, creation);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, oflags);
    if (fd < 0) {
        int err = errno; CloseHandle(h); errno = err;
        ds_boot_log_c("[fs] ERROR _open_osfhandle path=%s errno=%d", path, err);
        return NULL;
    }
    FILE* result = _fdopen(fd, mode);
    if (!result) {
        int err = errno; _close(fd); errno = err;
        ds_boot_log_c("[fs] ERROR _fdopen path=%s mode=%s errno=%d", path, mode, err);
    }
    return result;
}

int uwp_open(const char* path, int flags, int mode)
{
    (void)mode;
    if (!path) { errno = EINVAL; return -1; }
    DWORD access = (flags & _O_RDWR) ? GENERIC_READ | GENERIC_WRITE :
                   (flags & _O_WRONLY) ? GENERIC_WRITE : GENERIC_READ;
    DWORD creation = (flags & _O_CREAT) ? ((flags & _O_EXCL) ? CREATE_NEW :
                     (flags & _O_TRUNC) ? CREATE_ALWAYS : OPEN_ALWAYS) :
                     (flags & _O_TRUNC) ? TRUNCATE_EXISTING : OPEN_EXISTING;
    HANDLE h = uwp_file_handle(path, access, creation);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!(flags & (_O_TEXT | _O_BINARY))) flags |= _O_BINARY; /* POSIX default */
    int result = _open_osfhandle((intptr_t)h, flags);
    if (result < 0) {
        int err = errno; CloseHandle(h); errno = err;
        ds_boot_log_c("[fs] ERROR _open_osfhandle path=%s errno=%d", path, err);
    }
    return result;
}

/* Quiet existence probe for a regular file (the mods override check). Same route as uwp_open, but a miss is not
 * logged: the override asks for many paths that do not exist, and those misses are expected. Returns 1 when the
 * file opens for reading (a directory does not open without backup semantics), else 0. */
int uwp_probe_file(const char* path)
{
    WCHAR wide[4096];
    if (!path || !MultiByteToWideChar(CP_ACP, 0, path, -1, wide, 4096)) return 0;
    HANDLE h = CreateFile2FromAppW(wide, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

/* --------------------------------------------------------------- POSIX time */

/*
 * usleep(3) over Sleep(2). A handful of runtime sources take their POSIX
 * branch under UWP (libs/system/cellSysutil.c's quit-wait loop,
 * libs/codec/cellVdec.c's idle-drain thread, libs/spurs/cellSpurs.c's join
 * spin) and those spell their pause usleep(); the UCRT has no such function
 * and <unistd.h> is this port's own. Sleep's granularity is the timer tick
 * (and on Xbox Dev Mode about a millisecond), which is what every one of
 * those call sites asks for: they are all "give the other thread a chance"
 * pauses of a millisecond or more, not sub-tick delays.
 */
int usleep(unsigned int usec)
{
    Sleep((DWORD)((usec + 999u) / 1000u));
    return 0;
}

/* ------------------------------------------------------------------- environ
 *
 * setenv / unsetenv are not in the UCRT; np_psnr.c takes the POSIX branch
 * under UWP and calls setenv. These are thin wrappers over the UCRT's
 * _putenv_s / _wputenv_s ecosystem, with the POSIX contract (overwrite must
 * be honoured -- this port only ever passes overwrite non-zero).
 */
int setenv(const char* name, const char* value, int overwrite)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    if (!overwrite && getenv(name))
        return 0;
    return _putenv_s(name, value ? value : "") == 0 ? 0 : -1;
}

int unsetenv(const char* name)
{
    if (!name || !*name || strchr(name, '=')) {
        errno = EINVAL;
        return -1;
    }
    return _putenv_s(name, "") == 0 ? 0 : -1;
}
