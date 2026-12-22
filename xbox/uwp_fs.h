/*
 * xbox/uwp_fs.h -- UWP filesystem shim declarations (implemented in uwp_fs.c).
 *
 * Under PS3RECOMP_UWP the filesystem sources (cellFs.c, ppu_fs.cpp) take their
 * POSIX branch. For app-local paths the standard CRT fopen/open work fine.
 * For USB-mounted game/save paths (E:\DemonsSouls etc.) the AppContainer
 * token blocks the standard CRT, so uwp_fopen / uwp_open use CreateFile2FromAppW
 * (AppContainer-compatible open) -> _open_osfhandle -> _fdopen.
 *
 * The shell calls uwp_fs_probe_usb() during setup to find a USB drive with the
 * game folder; if found, the PS3_* env vars point there, with LocalFolder as
 * the fallback.
 */
#pragma once

#include <stddef.h>
#include <stdio.h>   /* FILE, for uwp_fopen */

#ifdef __cplusplus
extern "C" {
#endif

/* Probe USB drives (E: through Z:) for a subfolder (e.g. "DemonsSouls").
 * If found, writes the full path (e.g. "E:\\DemonsSouls") to out_buf.
 * Otherwise out_buf is set to "". Never throws. */
void uwp_fs_probe_usb(const char* subdir, char* out_buf, size_t cap);

/* FromApp fopen for all paths, including DevelopmentFiles, USB and LocalState. */
FILE* uwp_fopen(const char* path, const char* mode);

/* FromApp open for all paths; preserves POSIX creation and binary flags. */
int uwp_open(const char* path, int flags, int mode);

/* Quiet regular-file existence probe (no log on a miss); 1 = exists and opens for reading. */
int uwp_probe_file(const char* path);

/* POSIX pauses and environment over the UCRT (xbox/uwp_fs.c). The runtime's
 * POSIX-branch call sites spell these; the UCRT has only Sleep / _putenv_s. */
int usleep(unsigned int usec);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);

#ifdef __cplusplus
}
#endif
