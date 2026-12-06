/*
 * UWP shim for <unistd.h>
 *
 * MSVC's UCRT (the CRT under UWP / Xbox Dev Mode) does not ship a POSIX
 * <unistd.h>. The filesystem sources (ps3recomp/libs/filesystem/cellFs.c and
 * runtime/ppu/ppu_fs.cpp) include it under their non-Windows branch; under
 * PS3RECOMP_UWP they take that branch (the build flips the _WIN32 guards so
 * UWP uses the POSIX path). This shim supplies what that branch needs:
 *
 *   - the UCRT file/directory declarations (open, read, write, lseek, close,
 *     stat, fstat, mkdir, unlink, rename, access, chdir, getcwd, ...) by pulling
 *     in the UCRT headers that declare them, and
 *   - the few POSIX-named functions the UCRT does NOT provide: fseeko,
 *     ftello, and truncate. These are implemented in xbox/uwp_fs.c against the
 *     UCRT's _fseeki64 / _ftelli64 / _open + _chsize_s.
 *
 * off_t comes from <sys/types.h> (UCRT). S_IFDIR / S_IFMT come from
 * <sys/stat.h> (UCRT). errno / strerror are C standard (UCRT).
 *
 * This header is only ever found under PS3RECOMP_UWP (the UWP build puts
 * xbox/uwp_include on the include path); desktop builds use the real
 * MinGW/MSVC/clang POSIX headers and never see it.
 */
#pragma once

#include <io.h>          /* _open/_close/_read/_write/_lseek, _chsize_s, _access, _chdir, _getcwd */
#include <fcntl.h>       /* _O_* flags for open() */
#include <sys/stat.h>    /* stat, fstat, _stat64, _fstat64, S_IFDIR, S_IFMT, struct stat */
#include <sys/types.h>   /* off_t, _off_t */
#include <direct.h>      /* _mkdir */
#include <stdio.h>       /* FILE, fseek/ftell/fread/fwrite/fclose, _fseeki64, _ftelli64 */
#include <stdlib.h>      /* remove, getcwd fallback */

/*
 * The UCRT's <sys/stat.h> defines the S_IF* type bits but NOT the S_IS*
 * classifier macros (cellFs.c's POSIX branch uses S_ISDIR / S_ISLNK). Derive
 * them from S_IFMT, as the POSIX headers do.
 */
#ifndef S_ISDIR
#  define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#endif
#ifndef S_ISLNK
#  define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#endif
#ifndef S_ISREG
#  define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#endif
#ifndef S_ISSOCK
#  define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)
#endif
#ifndef S_ISFIFO
#  define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#endif
#ifndef S_ISBLK
#  define S_ISBLK(m)  (((m) & S_IFMT) == S_IFBLK)
#endif
#ifndef S_ISCHR
#  define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * POSIX fseeko / ftello. The UCRT exposes only the _fseeki64 / _ftelli64
 * forms (int64 offsets). Map the POSIX names onto them.
 */
int    fseeko(FILE* stream, off_t offset, int whence);
off_t  ftello(FILE* stream);

/*
 * POSIX truncate(path, length). The UCRT has no path-based truncate; implement
 * it by opening the file (no truncation) and resizing through _chsize_s.
 */
int    truncate(const char* path, off_t length);

#ifdef __cplusplus
}
#endif
