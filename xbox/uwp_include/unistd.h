/*
 * UWP shim for <unistd.h>
 *
 * MSVC's UCRT ships no POSIX <unistd.h>, and the filesystem sources
 * (ps3recomp/libs/filesystem/cellFs.c, libs/filesystem/cellFsUtility.c,
 * libs/system/cellGame.c, libs/network/sceNpTrophy.c,
 * ps3recomp/runtime/ppu/ppu_fs.cpp) take their POSIX branch under
 * PS3RECOMP_UWP. This shim supplies exactly what those branches use.
 *
 * What the UCRT already provides, and is therefore pulled in rather than
 * reimplemented:
 *
 *   open / read / write / lseek / close / eof / access / chdir / getcwd
 *       <io.h>  (the _open family, declared under their POSIX names)
 *   O_RDONLY / O_WRONLY / O_RDWR / O_CREAT / O_TRUNC / O_APPEND / O_EXCL /
 *   O_BINARY
 *       <fcntl.h>
 *   struct stat / stat / fstat / _stat64 / S_IFDIR / S_IFREG / S_IFMT
 *       <sys/stat.h>
 *   off_t, _off_t, ino_t
 *       <sys/types.h>
 *   _mkdir
 *       <direct.h>
 *   FILE / remove / rename / fdopen
 *       <stdio.h>
 *
 * What the UCRT does NOT provide, and this port does (xbox/uwp_fs.c):
 *
 *   fseeko / ftello       _fseeki64 / _ftelli64 wrappers
 *   truncate              path-based; _open + _chsize_s
 *   ftruncate             fd-based;   _chsize_s on _fileno(stream)
 *   mkdir(path, mode)     see the note below -- the one case where a name the
 *                         UCRT *does* declare has to be taken over
 *   fileno                <stdio.h> declares it only when the non-ANSI names
 *                         are on; declared here so nothing depends on that
 *
 * The mkdir() problem, and why it is solved with a macro rather than a
 * declaration: <direct.h> declares
 *
 *     int __cdecl mkdir(char const* _Path);        // ONE argument
 *
 * because that is the UCRT's non-ANSI spelling of _mkdir. The POSIX callers
 * here spell it with the mode (cellFs.c's HOST_MKDIR(p) is mkdir(p, 0755),
 * cellFsUtility.c's mkdir_p(path, mode), ppu_fs.cpp's mkdir((p), 0777),
 * cellGame.c and sceNpTrophy.c likewise), and a second declaration with a
 * different prototype is ill-formed C. So the UCRT's name is moved aside
 * (uwp_mkdir_1arg) before this header declares the two-argument shim, and
 * every mkdir( ... ) in a translation unit that includes this header reaches
 * xbox/uwp_fs.c's uwp_mkdir(path, mode), which honours the mode and reports
 * POSIX errno. Nothing in this port used the one-argument form; the alias
 * exists so a future call site can ask for it explicitly.
 *
 * The S_IS* classifiers: the UCRT's <sys/stat.h> defines the S_IF* type bits
 * but not the S_IS* macros the POSIX callers use, and it has no S_IFLNK at all
 * (NTFS links are not reported by _stat). They are supplied here.
 *
 * This header is only ever found under PS3RECOMP_UWP (the UWP build puts
 * xbox/uwp_include on the include path); desktop builds use the real
 * MinGW/MSVC/clang POSIX headers and never see it.
 */
#pragma once

#include <sys/types.h>   /* off_t, _off_t (long: 32-bit on Windows) */
#include <sys/stat.h>    /* struct stat, stat, fstat, _stat64, S_IFMT/S_IFDIR/S_IFREG */
#include <stdio.h>       /* FILE, fclose, remove, rename, fdopen; fileno below */
#include <io.h>          /* _open/_read/_write/_lseek/_close, _chsize_s, _access, _chdir, _getcwd */
#include <fcntl.h>       /* _O_* and the POSIX O_* names */
#include <process.h>     /* _getpid */
#include <direct.h>      /* _mkdir, and the UCRT's one-argument mkdir() */

/*
 * Move the UCRT's one-argument mkdir() aside, then let `mkdir` be the
 * two-argument POSIX shim. The token in the UCRT's own declaration is a macro
 * now, but that declaration has already been parsed by <direct.h> above, so
 * the object file still calls _mkdir for it; nothing here redeclares it.
 */
#ifndef UWP_MKDIR_IS_SHIM
#  define UWP_MKDIR_IS_SHIM 1
#  ifndef uwp_mkdir_1arg
#    define uwp_mkdir_1arg _mkdir
#  endif
#  define mkdir uwp_mkdir
#endif

/*
 * S_IFLNK is absent from the UCRT (it has S_IFDIR/S_IFCHR/S_IFIFO/S_IFREG
 * only). Define it so the POSIX-mode classifier code compiles; _stat never
 * reports it, so the branch is unreachable on this host, which is the correct
 * behaviour: an AppContainer process cannot create a symlink either.
 */
#ifndef S_IFLNK
#  define S_IFLNK 0xA000
#endif

#ifndef S_IFMT
#  define S_IFMT _S_IFMT
#endif
#ifndef S_IFDIR
#  define S_IFDIR _S_IFDIR
#endif
#ifndef S_IFREG
#  define S_IFREG _S_IFREG
#endif
#ifndef S_IFCHR
#  define S_IFCHR _S_IFCHR
#endif
#ifndef S_IFIFO
#  define S_IFIFO _S_IFIFO
#endif
#ifndef S_IFBLK
#  define S_IFBLK 0x6000
#endif
#ifndef S_IFSOCK
#  define S_IFSOCK 0xC000
#endif

/*
 * POSIX permission bits. The UCRT has the _S_IREAD/_S_IWRITE/_S_IEXEC subset
 * only; cellFs.c classifies the host mode with the full POSIX set
 * (owner/group/other), so build that set here. The values are the POSIX ones
 * so the classification means what it says on every other host.
 */
#ifndef S_IRUSR
#  define S_IRUSR 0x0100   /* read, owner */
#endif
#ifndef S_IWUSR
#  define S_IWUSR 0x0080   /* write, owner */
#endif
#ifndef S_IXUSR
#  define S_IXUSR 0x0040   /* execute/search, owner */
#endif
#ifndef S_IRGRP
#  define S_IRGRP (S_IRUSR >> 3)
#endif
#ifndef S_IWGRP
#  define S_IWGRP (S_IWUSR >> 3)
#endif
#ifndef S_IXGRP
#  define S_IXGRP (S_IXUSR >> 3)
#endif
#ifndef S_IROTH
#  define S_IROTH (S_IRGRP >> 3)
#endif
#ifndef S_IWOTH
#  define S_IWOTH (S_IWGRP >> 3)
#endif
#ifndef S_IXOTH
#  define S_IXOTH (S_IXGRP >> 3)
#endif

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
 * POSIX fseeko / ftello over the UCRT's _fseeki64 / _ftelli64 (int64
 * offsets). off_t itself is 32-bit on this platform; callers that need the
 * full 64 bits use the *_fseeki64 form directly (ppu_fs.cpp does).
 */
int    fseeko(FILE* stream, off_t offset, int whence);
off_t  ftello(FILE* stream);

/*
 * POSIX truncate(path, length) and ftruncate(fd, length), over _chsize_s.
 * Implemented in xbox/uwp_fs.c.
 */
int    truncate(const char* path, off_t length);
int    ftruncate(int fd, off_t length);

/*
 * The two-argument POSIX mkdir (the name is macro-mapped to uwp_mkdir above).
 * Spells the definition in xbox/uwp_fs.c, where the mode is turned into a
 * directory and the AppContainer-compatible creation path is taken.
 */
int    uwp_mkdir(const char* path, int mode);

/*
 * fileno: <stdio.h> declares it only under the non-ANSI names, and the shim's
 * ftruncate needs it. Declared here so the shape is fixed once. It is a macro
 * in the shim, not a function: _fileno is what <stdio.h> actually declares
 * outside <io.h>, and re-declaring the same signature in a second header is
 * how the mkdir conflict above happened.
 */
#define fileno _fileno

#ifdef __cplusplus
}
#endif

/* getpid: the UCRT spells it _getpid (<process.h>). */
#ifndef getpid
#  define getpid _getpid
#endif

/*
 * These three are DEFINED in a C file (xbox/uwp_fs.c) and also declared in
 * uwp_fs.h inside that header's own extern "C" block. Declaring them here at
 * C++ linkage made them "a different language linkage" to that C definition,
 * so a C++ TU that sees both headers (ppu_fs.cpp) would not compile.
 */
#ifdef __cplusplus
extern "C" {
#endif

/*
 * usleep(3). Declared, not macro'd: xbox/uwp_fs.c defines it (rounding up to
 * whole milliseconds, which is what every call site in this tree wants -- they
 * are all "yield to the other thread for a tick" pauses). A macro here would
 * both shadow that definition inside uwp_fs.c and stop working the moment a
 * caller takes its address.
 */
#ifndef UWP_USLEEP_DECLARED
#  define UWP_USLEEP_DECLARED 1
int usleep(unsigned int usec);
#endif

/* setenv/unsetenv: implemented in xbox/uwp_fs.c over _putenv_s; np_psnr.c
 * takes the POSIX branch under UWP and calls them. */
#ifndef UWP_SETENV_DECLARED
#  define UWP_SETENV_DECLARED 1
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
#endif

#ifdef __cplusplus
}
#endif
