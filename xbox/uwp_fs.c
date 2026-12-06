/*
 * xbox/uwp_fs.c -- UWP POSIX filesystem shim implementation.
 *
 * Under PS3RECOMP_UWP the filesystem sources (cellFs.c, ppu_fs.cpp) take their
 * POSIX branch, which calls a small set of POSIX-named functions that MSVC's
 * UCRT does not provide:
 *
 *   - fseeko / ftello : the UCRT has only _fseeki64 / _ftelli64
 *   - truncate        : the UCRT has no path-based truncate
 *   - opendir / readdir / rewinddir / closedir + DIR / struct dirent
 *                       : not in the UCRT at all
 *
 * The first three are thin wrappers over the UCRT. The directory scan is
 * implemented on FindFirstFileFromAppW / FindNextFileFromAppW / FindClose
 * (the AppContainer form of the file-search APIs, WindowsApp.lib), mirroring
 * the desktop _WIN32 branch's FindFirstFileA scan: FindFirstFileFromAppW
 * yields "." and ".." as the first two entries, matching POSIX readdir.
 *
 * File paths are the app-local paths the shell sets PS3_VFS_ROOT to; every
 * API used here (the _open family, _chsize_s, FindFirstFileFromAppW,
 * WideCharToMultiByte) is UWP-available.
 */
#include <windows.h>
#include <fileapi.h>      /* FindFirstFileW / FindNextFileW base types */
#include <fileapifromapp.h>  /* FindFirstFileFromAppW / FindNextFileFromAppW / CreateFile2FromAppW / GetFileAttributesExFromAppW */
#include <wchar.h>        /* WideCharToMultiByte / MultiByteToWideChar */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <io.h>            /* _open_osfhandle, _close, _fdclose */
#include <fcntl.h>         /* _O_RDONLY etc. */

#include "uwp_include/dirent.h"
#include "uwp_include/unistd.h"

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
    return (rc == 0) ? 0 : -1;
}

/* ------------------------------------------------------------------- dirent */

struct DIR
{
    HANDLE          find_handle;   /* FindFirstFileFromAppW handle; INVALID when exhausted */
    WIN32_FIND_DATAW fd;           /* current entry from FindFirstFile/FindNextFile */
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

/* Build the FindFirstFile pattern (dir + "\*") and widen it. */
static BOOL make_pattern(const char* dir, WCHAR* wbuf, size_t wcap)
{
    char pat[4096];
    int n = snprintf(pat, sizeof pat, "%s\\*", dir);
    if (n < 0 || (size_t)n >= sizeof pat)
        return FALSE;
    int wlen = MultiByteToWideChar(CP_ACP, 0, pat, -1, wbuf, (int)wcap);
    return (wlen > 0 && (size_t)wlen < wcap) ? TRUE : FALSE;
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
    if (!make_pattern(path, wpat, sizeof wpat / sizeof wpat[0])) {
        free(d);
        return NULL;
    }

    d->find_handle = FindFirstFileFromAppW(wpat, &d->fd);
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
        if (!FindNextFileFromAppW(dirp->find_handle, &dirp->fd))
            return NULL;
        wide_to_name(dirp->fd.cFileName, dirp->ent.d_name, sizeof dirp->ent.d_name);
    }

    dirp->ent.d_ino = 0;
    dirp->ent.d_type = 0;   /* callers stat() to classify; not populated */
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
    /* Re-widen the pattern stored at opendir (already "dir\*"); do NOT call
     * make_pattern here -- it would append another "\*". */
    WCHAR wpat[4200];
    int wlen = MultiByteToWideChar(CP_ACP, 0, dirp->pattern, -1, wpat, (int)(sizeof wpat / sizeof wpat[0]));
    if (wlen <= 0)
        return;
    dirp->find_handle = FindFirstFileFromAppW(wpat, &dirp->fd);
    if (dirp->find_handle != INVALID_HANDLE_VALUE) {
        dirp->pending = 1;
    }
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

/* Check whether a path is accessible via CreateFile2FromAppW (i.e. reachable
 * from the AppContainer token -- app-local OR a mounted USB drive). */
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

    HANDLE h = CreateFile2FromAppW(wpath, GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   NULL, OPEN_EXISTING, 0, NULL);
    free(wpath);
    return (h != INVALID_HANDLE_VALUE);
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

        /* Confirm it's a directory, not a file. */
        int wlen = MultiByteToWideChar(CP_ACP, 0, probe, -1, NULL, 0);
        if (wlen <= 0)
            continue;
        WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
        if (!wpath)
            continue;
        MultiByteToWideChar(CP_ACP, 0, probe, -1, wpath, wlen);

        /* Confirm it's a directory, not a file. GetFileAttributesExFromAppW
         * is the AppContainer-compatible attribute query. */
        WIN32_FILE_ATTRIBUTE_DATA fdata;
        BOOL ok = GetFileAttributesExFromAppW(wpath, GetFileExInfoStandard, &fdata);
        free(wpath);
        if (ok && (fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(out_buf, cap, "%c:\\%s", (char)drive, subdir);
            return;
        }
    }
}

/* fopen that works for both app-local and USB paths. Tries CreateFile2FromAppW
 * first (AppContainer-compatible, reaches USB), wraps the HANDLE into a FILE*
 * via _open_osfhandle + _fdopen. Falls back to the standard CRT fopen (which
 * works for app-local paths and is the normal path for most files). */
FILE* uwp_fopen(const char* path, const char* mode)
{
    if (!path || !mode)
        return NULL;

    /* Only the ...FromApp path is needed when the standard fopen would fail
     * (USB). For app-local paths, standard fopen is faster and well-tested.
     * Try standard fopen first; if it fails AND the path looks like a USB
     * drive path, try CreateFile2FromAppW. */
    FILE* fp = fopen(path, mode);
    if (fp)
        return fp;

    /* Determine if this is a USB/external path (drive letter E-Z). */
    int is_external = (path[0] >= 'E' && path[0] <= 'Z' && path[1] == ':') ||
                      (path[0] >= 'e' && path[0] <= 'z' && path[1] == ':');
    if (!is_external)
        return NULL;

    /* Convert mode string to access + share flags for CreateFile2FromAppW. */
    DWORD access = 0, share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    DWORD creation = OPEN_EXISTING;
    int oflags = _O_RDONLY;

    if (strchr(mode, 'w') || strchr(mode, 'a')) {
        access = GENERIC_WRITE;
        oflags = _O_WRONLY;
        if (strchr(mode, 'a'))
            creation = OPEN_ALWAYS;
        else
            creation = CREATE_ALWAYS;
    }
    if (strchr(mode, '+')) {
        access = GENERIC_READ | GENERIC_WRITE;
        oflags = _O_RDWR;
    }
    if (!strchr(mode, 'b'))
        oflags |= _O_TEXT;

    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
    if (wlen <= 0)
        return NULL;
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath)
        return NULL;
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, wlen);

    HANDLE h = CreateFile2FromAppW(wpath, access, share, NULL, creation, 0, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;

    int fd = _open_osfhandle((intptr_t)h, oflags);
    if (fd < 0) {
        CloseHandle(h);
        return NULL;
    }

    /* Convert the fd to a FILE* with the requested mode. _fdopen does not
     * create or truncate -- that was already decided by CreateFile2FromAppW. */
    FILE* result = _fdopen(fd, mode);
    if (!result) {
        _close(fd);
        return NULL;
    }
    return result;
}

/* open() that works for USB paths via CreateFile2FromAppW. Falls back to the
 * standard CRT open() (works for app-local paths). Returns a fd or -1. */
int uwp_open(const char* path, int flags, int mode)
{
    if (!path)
        return -1;

    /* Standard open works for app-local paths. */
    int fd = open(path, flags, mode);
    if (fd >= 0)
        return fd;

    /* USB/external path (drive letter E-Z): use CreateFile2FromAppW. */
    int is_external = (path[0] >= 'E' && path[0] <= 'Z' && path[1] == ':') ||
                      (path[0] >= 'e' && path[0] <= 'z' && path[1] == ':');
    if (!is_external)
        return -1;

    DWORD access = GENERIC_READ;
    DWORD creation = OPEN_EXISTING;
    int oflags = _O_RDONLY;

    if (flags & _O_WRONLY) {
        access = GENERIC_WRITE;
        oflags = _O_WRONLY;
    }
    if (flags & _O_RDWR) {
        access = GENERIC_READ | GENERIC_WRITE;
        oflags = _O_RDWR;
    }
    if (flags & _O_CREAT) {
        creation = (flags & _O_EXCL) ? CREATE_NEW : CREATE_ALWAYS;
    }
    if (flags & _O_TRUNC)
        creation = CREATE_ALWAYS;
    if (flags & _O_TEXT)
        oflags |= _O_TEXT;
    if (flags & _O_BINARY)
        oflags |= _O_BINARY;

    int wlen = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
    if (wlen <= 0)
        return -1;
    WCHAR* wpath = (WCHAR*)malloc((size_t)wlen * sizeof(WCHAR));
    if (!wpath)
        return -1;
    MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, wlen);

    HANDLE h = CreateFile2FromAppW(wpath, access,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   NULL, creation, 0, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE)
        return -1;

    int result = _open_osfhandle((intptr_t)h, oflags);
    return result;
}
