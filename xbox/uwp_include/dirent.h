/*
 * UWP shim for <dirent.h>
 *
 * MSVC's UCRT does not ship <dirent.h>, and the filesystem sources
 * (cellFs.c, ppu_fs.cpp) use DIR / struct dirent / opendir / readdir /
 * rewinddir / closedir in their POSIX (non-Windows) branch. Under
 * PS3RECOMP_UWP that branch is the one taken, so this shim supplies it.
 *
 * The directory scan is implemented in xbox/uwp_fs.c on top of
 * FindFirstFileFromAppW / FindNextFileFromAppW (the AppContainer form of the
 * file-search APIs, WindowsApp.lib). Like the desktop FindFirstFile path the
 * SDK's _WIN32 branch uses, FindFirstFileFromAppW yields "." and ".." as the
 * first two entries, matching POSIX readdir behavior the callers expect.
 *
 * Only d_name is read by the callers (cellFs.c, ppu_fs.cpp); the other fields
 * are declared for layout completeness. DIR is opaque to callers and defined
 * in uwp_fs.c.
 */
#pragma once

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DIR DIR;

struct dirent
{
    long          d_ino;      /* inode (not populated by the UWP shim) */
    unsigned char  d_type;     /* DT_REG / DT_DIR (not populated; callers stat()) */
    char           d_name[256]; /* file name (the field callers read) */
};

DIR*           opendir(const char* path);
struct dirent*  readdir(DIR* dirp);
void           rewinddir(DIR* dirp);
int            closedir(DIR* dirp);

#ifdef __cplusplus
}
#endif
