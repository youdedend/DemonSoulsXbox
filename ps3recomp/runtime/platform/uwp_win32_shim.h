/*
 * ps3recomp/runtime/platform/uwp_win32_shim.h
 *
 * FORCE-INCLUDED (-include) into every UWP translation unit.
 *
 * Why a force-include rather than an #include in each file?
 *
 * The runtime's diagnostics are written against GetModuleHandleA(NULL) and
 * GetModuleHandleExA(FROM_ADDRESS, ...) to turn a host program counter into an
 * RVA, and a handful of files ask for a system DLL through
 * GetModuleHandleW(L"ntdll.dll") + GetProcAddress. Those names are
 * DESKTOP-family in the SDK (libloaderapi.h): an AppContainer build gets no
 * declaration for them at all, so the call is either an implicit-declaration
 * error (C99) or, worse, an implicit int return that truncates the pointer.
 *
 * The files that use them (runtime/spu/spu_channels.c, spu_coherency.c,
 * runtime/syscalls/sys_event.c, sys_fs.c, sys_timer.c) predate this port and
 * some do not even include <windows.h>. Editing each of them to include a shim
 * header is six more places to forget, and any new diagnostic added upstream
 * reintroduces the bug. One -include makes the whole runtime consistent, so
 * the names are simply available everywhere.
 *
 * Nothing is faked that would change behaviour:
 *
 *   GetModuleHandleA/W      the only argument any call site passes is NULL,
 *                           meaning "this image". __ImageBase is exactly that
 *                           (the linker defines it as this image's load base)
 *                           and it is what GetModuleHandle(NULL) returns.
 *                           A named lookup is not reachable in this build --
 *                           no AppContainer process can load a system DLL --
 *                           so a non-NULL name still answers with the image
 *                           base rather than failing, keeping the RVA
 *                           arithmetic the callers do valid.
 *   GetModuleHandleExA/W    the call sites pass GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
 *                           with an address of this image's own code, and ask
 *                           which module contains it: __ImageBase.
 *   GetProcAddress          there is no module to search. Returning NULL is
 *                           the truthful answer, and every call site already
 *                           handles it (they run under "if (!fn) { no delay
 *                           routine }"), so the code path taken is the one a
 *                           desktop build takes when the optional export is
 *                           missing -- which for the Wine/NtDelayExecution
 *                           probes in sys_timer.c is the normal case on
 *                           Windows anyway.
 *   LoadLibrary*            return NULL, the desktop "DLL not found" answer.
 *   FreeLibrary             succeed; there was nothing to release.
 *
 * Everything else the runtime uses -- SetThreadPriority, GetThreadPriority,
 * RaiseException, SetUnhandledExceptionFilter, IsProcessorFeaturePresent,
 * OutputDebugStringA, QueryPerformanceCounter, GetLastError, GetModuleFileNameA,
 * VirtualAlloc/VirtualProtect, CreateThread, Sleep -- is WINAPI_PARTITION_APP
 * in the SDK and needs no shim. AddVectoredExceptionHandler is the one
 * exception (DESKTOP-only); the UWP runner uses bounded explicit MEM_COMMIT,
 * not a fault handler. This stub means unavailable, never successful paging:
 * no UWP initialization or allocator may depend on its return value.
 */
#ifndef PS3RECOMP_UWP_WIN32_SHIM_H
#define PS3RECOMP_UWP_WIN32_SHIM_H

#if defined(_WIN32) && defined(PS3RECOMP_UWP)

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif

/*
 * windows.h defines min() and max() as function-like macros, which corrupts
 * every call written std::min/std::max (ds_boss_rush.cpp is full of them:
 * "expected unqualified-id" at the argument). MSVC's and clang-cl's own STL
 * both tell you to define this instead; the desktop build of this project sets
 * it too (project/launcher/launcher.cpp).
 */
#ifndef NOMINMAX
#  define NOMINMAX
#endif

/*
 * The codebase calls getenv / strcpy / sscanf throughout; MSVC marks every one
 * of them deprecated in favour of the _s forms. They are used exactly as C
 * intends, the desktop MSVC build has the same warnings switched off, and
 * leaving them on produces ~13,000 lines per run -- which is how a single real
 * error gets lost. Defined before any CRT header is reached, which is the only
 * place it can be set.
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#  define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _CRT_SECURE_NO_DEPRECATE
#  define _CRT_SECURE_NO_DEPRECATE
#endif

#include <windows.h>

/* winbase.h aliases this to RtlCaptureStackBackTrace; repeating the flag
 * values here keeps a TU that only gets <windows.h> through this header
 * compiling. */
#ifndef GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT
#  define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT 0x00000002
#endif
#ifndef GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
#  define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS       0x00000004
#endif

#ifdef __cplusplus
extern "C" {
#endif
extern IMAGE_DOS_HEADER __ImageBase;   /* the linker's marker for this image */
#ifdef __cplusplus
}
#endif

#define PS3_UWP_SHIM_IMAGE_BASE() ((HMODULE)(void*)&__ImageBase)

/*
 * These are functions in the SDK but not declared for APP, so a definition in
 * file scope cannot collide with a prototype. (They are NOT macros there, which
 * is why only the function form needs replacing.)
 */
static inline HMODULE GetModuleHandleA(LPCSTR name)  { (void)name; return PS3_UWP_SHIM_IMAGE_BASE(); }
static inline HMODULE GetModuleHandleW(LPCWSTR name) { (void)name; return PS3_UWP_SHIM_IMAGE_BASE(); }

static inline BOOL GetModuleHandleExA(DWORD flags, LPCSTR addr, HMODULE* out)
{
    (void)flags; (void)addr;
    if (!out) return 0;
    *out = PS3_UWP_SHIM_IMAGE_BASE();
    return *out != NULL;
}
static inline BOOL GetModuleHandleExW(DWORD flags, LPCWSTR addr, HMODULE* out)
{
    (void)flags; (void)addr;
    if (!out) return 0;
    *out = PS3_UWP_SHIM_IMAGE_BASE();
    return *out != NULL;
}

/* No module can be loaded, so nothing can be resolved out of one. */
static inline FARPROC GetProcAddress(HMODULE mod, LPCSTR name)
{
    (void)mod; (void)name;
    return NULL;
}

static inline HMODULE LoadLibraryA(LPCSTR name)   { (void)name; return NULL; }
static inline HMODULE LoadLibraryW(LPCWSTR name)  { (void)name; return NULL; }
static inline HMODULE LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags)
{ (void)name; (void)file; (void)flags; return NULL; }
static inline HMODULE LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{ (void)name; (void)file; (void)flags; return NULL; }

static inline BOOL FreeLibrary(HMODULE mod) { (void)mod; return 1; }

/*
 * MAKEFOURCC is wingdi.h's, and that header is DESKTOP-family (and excluded by
 * WIN32_LEAN_AND_MEAN as well), so an AppContainer build has no such macro.
 * Two codec/video files pack a FOURCC into a DWORD with it, so it is supplied
 * here once rather than redefined per file: the definition is the standard
 * one, byte-for-byte.
 */
#ifndef MAKEFOURCC
#  define MAKEFOURCC(ch0, ch1, ch2, ch3)                  \
     ((DWORD)(BYTE)(ch0) | ((DWORD)(BYTE)(ch1) << 8) |    \
      ((DWORD)(BYTE)(ch2) << 16) | ((DWORD)(BYTE)(ch3) << 24))
#endif

/* DESKTOP-family; the caller's handler would never fire under an AppContainer
 * anyway, so report "not installed" rather than pretending. */
static inline PVOID AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER handler)
{
    (void)first; (void)handler;
    return NULL;
}
static inline ULONG RemoveVectoredExceptionHandler(PVOID handle) { (void)handle; return 0; }

#endif /* _WIN32 && PS3RECOMP_UWP */
#endif /* PS3RECOMP_UWP_WIN32_SHIM_H */
