/*
 * UWP shim for <dirent.h>
 *
 * MSVC's UCRT does not ship <dirent.h>, and the filesystem sources
 * (cellFs.c, ppu_fs.cpp, cellSaveData.c) use DIR / struct dirent / opendir /
 * readdir / rewinddir / closedir in their POSIX (non-Windows) branch. Under
 * PS3RECOMP_UWP that branch is the one taken, so this shim supplies it.
 *
 * The directory scan is implemented in xbox/uwp_fs.c on FindFirstFileW /
 * FindNextFileW / FindClose -- the ordinary Win32 file-search APIs, which the
 * SDK declares inside WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_APP |
 * WINAPI_PARTITION_SYSTEM) (fileapi.h), so an AppContainer process imports
 * them directly. There is no FindFirstFileFromAppW: the ...FromApp pair that
 * exists is FindFirstFileExFromAppW, and it is not needed, because the
 * ordinary scan is already APP-family.
 *
 * Like the desktop _WIN32 branch's FindFirstFileA scan, FindFirstFileW yields
 * "." and ".." as the first two entries, matching the POSIX readdir behaviour
 * the callers expect.
 *
 * d_name is what the callers read. d_type is filled in as a convenience from
 * the find data (the desktop branch stats instead); the callers in this tree
 * stat() to classify, so the value is informational.
 */
#pragma once

#include <sys/types.h>

/* The DT_* constants, which the UCRT does not define. Only used to fill
 * d_type; the values are the POSIX ones. */
#ifndef DT_UNKNOWN
#  define DT_UNKNOWN 0
#endif
#ifndef DT_FIFO
#  define DT_FIFO 1
#endif
#ifndef DT_CHR
#  define DT_CHR  2
#endif
#ifndef DT_DIR
#  define DT_DIR  4
#endif
#ifndef DT_BLK
#  define DT_BLK  6
#endif
#ifndef DT_REG
#  define DT_REG  8
#endif
#ifndef DT_LNK
#  define DT_LNK 10
#endif
#ifndef DT_SOCK
#  define DT_SOCK 12
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DIR DIR;

struct dirent
{
    long           d_ino;       /* inode (not populated by the UWP shim) */
    unsigned char  d_type;      /* DT_REG / DT_DIR from the find data */
    char           d_name[256]; /* file name (the field callers read) */
};

DIR*           opendir(const char* path);
struct dirent* readdir(DIR* dirp);
void           rewinddir(DIR* dirp);
int            closedir(DIR* dirp);

#ifdef __cplusplus
}
#endif
