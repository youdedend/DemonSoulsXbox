/* Direct, flushed Xbox diagnostics; independent of CRT stdout initialization. */
#ifndef PS3EMU_BOOT_LOG_H
#define PS3EMU_BOOT_LOG_H
#ifdef PS3RECOMP_UWP
#ifdef __cplusplus
extern "C" {
#endif
void ds_boot_log_c(const char* fmt, ...);
#ifdef __cplusplus
}
#endif
#else
#define ds_boot_log_c(...) ((void)0)
#endif
#endif
