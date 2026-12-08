# Demon's Souls Recomp — UWP / Xbox Series X|S Dev Mode port

> **Rolling release scope:** The current GitHub Actions package uses
> `xbox/ci_stub_recomp` (zero lifted PPU functions). It is a **launcher/runtime
> diagnostic build**, not a playable Demon's Souls build. Selecting Launch now
> explains this on Home and in `LocalState/ds_boot.log` instead of surrendering
> the UI and exiting. A valid EBOOT alone does not supply native lifted code.
> For gameplay, generate/provide the matching PPU sources and build with
> `xbox/SETUP_XBOX.bat <lifted_ppu_dir> <lifted_spu_dir>` / `-DRECOMP_DIR=...`.

## Live Series S guest-start diagnostics

The launcher was confirmed working on Series S at `4ac2cc7`. Guest-start fixes
in this revision still need fresh hardware verification:

- `ds_boot.log`: direct flushed milestones from runner entry, EBOOT/VFS path,
  VM reservation, ELF segment load, PRX/HLE/syscalls, RSX and audio init, PPU
  dispatch, first guest flip and explicit guest/host exit reasons.
- `ds_runtime.log` in LocalState: both stdout and stderr append here, with
  read/write/delete sharing and write-through handles. UWP GUI streams may
  start at `_fileno == -2`; reopen their FILE before `_dup2`, preserve a
  self-duplicated descriptor, and report CRT `errno`/`doserrno` separately from
  Win32 errors. A failed redirect cancels launch while Home is still visible.
- The guest uses an 8 MiB **reserved** native stack plus a 64 KiB overflow
  guarantee. Fatal SEH writes code, exception/access address, RIP, RSP, stack
  bounds and module+offset without scanning stack memory or taking the normal
  boot-log/CRT locks. Background unhandled faults and SIGABRT are logged too.
- The 4 GiB guest arena is an aligned **virtual reservation**, not a 4 GiB
  physical commit. Install the missing demand-commit VEH, only commit reserved
  data pages in 64 KiB units, and explicitly commit ELF segments before writes.
  `vm_commit` rejects overflowing ranges and splits requests into <=64 MiB
  chunks; failures return before memcpy/memset. `sys_memory` retains its 213 MiB
  guest user-pool cap; RSX and host allocations still share the OS's 5,120 MiB
  Game Mode ceiling. No swap-backed/section alias or executable guest RAM was
  added. This is not a claim that total gameplay usage has been measured.
- All EBOOT/cellFs opens now use FromApp, including `D:\DevelopmentFiles`;
  binary mode is explicit. The loader validates file/segment/TLS bounds, caps
  its temporary ELF copy at 512 MiB, and logs open/read/allocation failures.
- `0x8007067D` is `ERROR_CROSS_PARTITION_VIOLATION`, not `D2DERR_WRONG_STATE`. The font-cache
  broker/fallback is a suspected source, not a proven hardware diagnosis.
  DirectWrite now reads packaged fonts through FromApp-backed memory streams,
  with an isolated factory and an empty local-only fallback;
  packaged Cinzel/Source Sans 3 remain unchanged. Text metrics are validated
  before submitting D2D commands; EndDraw includes tab/revision tags and clears
  targets/formats for recovery on that HRESULT or `D2DERR_RECREATE_TARGET`.

Host tests: `python3 xbox/ci_check.py` includes fault-injected executions of the
actual stream-redirect and VM-commit bodies. Also run
`python3 ps3recomp/tools/test_loaded_image_memory.py`,
`python3 ps3recomp/tools/test_user_memory_domain.py`, and
`python3 ps3recomp/tools/test_loader_memory_domain.py` for loader/allocator
regressions. None substitutes for an Xbox boot log from a gameplay-capable build.


This directory is the UWP (Xbox Series X|S **Dev Mode**) port of
`timboat/demons-souls-recomp`, a static recompile of Demon's Souls built on
`sp00nznet/ps3recomp`. It wraps the PC port's boot path in a C++/WinRT
`IFrameworkView` shell and adapts the runtime to an AppContainer process.

## Wrap, don't fork

`project/main.cpp` is compiled with `COMPILE_DEFINITIONS "main=ds_boot_main"`.
The shell (`XboxShell.cpp`) is the only entry point: it calls `ds_boot_main`
on a background thread. The guest, the frame clock, the RSX backends, the
filesystem and the environment are all the PC port's own code — nothing is
forked. The shell supplies only the UWP window, lifecycle and filesystem root.

## Threading

| Thread | Owned by | Job |
| --- | --- | --- |
| UI thread | `IFrameworkView` (`XboxShell`) | pumps the `CoreWindow` dispatcher for input / resize / lifecycle |
| Boot thread | `XboxShell::Load` (`std::thread`) | runs `ds_boot_main`, which blocks in `ppu_run` until the guest exits |
| Frame-clock thread | `CreateThread` inside `ds_boot_main` | ticks vblank/flip, drains the RSX FIFO, presents the swap chain |

The `CoreWindow` is captured on the UI thread in `Initialize` and handed to the
D3D12 backend (`rsx_d3d12_backend_set_core_window`). The backend binds the swap
chain to it with `CreateSwapChainForCoreWindow`; the swap chain is presented
from the frame-clock thread.

## Files

- `XboxShell.h` / `XboxShell.cpp` — the C++/WinRT `IFrameworkViewSource` +
  `IFrameworkView` shell (the **only** C++/WinRT TU in the port). `wWinMain`
  creates the `CoreApplication` and runs the shell.
- `uwp_include/unistd.h`, `uwp_include/dirent.h` — POSIX header shims. MSVC's
  UCRT ships neither, and the filesystem sources (`cellFs.c`, `ppu_fs.cpp`)
  take their POSIX branch under UWP. The shims pull in the UCRT declarations
  and add the few POSIX functions the UCRT lacks (`fseeko`, `ftello`,
  `truncate`, `DIR`/`opendir`/`readdir`/`closedir`).
- `uwp_fs.c` — implements those missing functions: `fseeko`/`ftello` over
  `_fseeki64`/`_ftelli64`, `truncate` over `_open`+`_chsize_s`, and the dirent
  set over `FindFirstFileFromAppW`/`FindNextFileFromAppW`.
- `CMakeLists.txt` — top-level UWP entry point. Forces `PS3RECOMP_UWP`, points
  at the vendored SDK and lifted output, and drops into `project/CMakeLists.txt`
  (which handles the lifted PPU/SPU sources, the HLE NID table and the PC
  port's `DS_SOURCES`).
- `Package.appxmanifest` — UWP manifest. `EntryPoint="Windows.FullTrustApplication"`
  with `rescap:runFullTrust` (a packaged Win32 title; the schema rejects any other
  entry point for a build with no `/ZW` runtime class), plus `internetClient` for
  the co-op network path.
- `SETUP_XBOX.bat` — build script.
- `ci_check.py` — static integrity check, run as its own gate.
- `ci_stub_recomp/` — the stub the CI build links instead of the lifted game
  sources (an empty `function_table` and the lifter's header). Not used by any
  real build; `project/stubs.cpp` and the lifter's output take its place.

## CI

`.github/workflows/uwp-port.yml` on `windows-latest` is the acceptance bar, and
it is a full build rather than a static check: it installs the LLVM release the
MSVC STL requires, configures with `CMAKE_SYSTEM_NAME=WindowsStore` and
clang-cl, compiles and **links** the whole runtime + `project/` + the C++/WinRT
shell (against `ci_stub_recomp/` in place of the lifted sources), packages a
`.msix` with `makeappx`, signs it with a self-signed certificate whose subject
matches `Identity.Publisher`, and audits the PE's imports with `dumpbin` to
prove no desktop-only DLL is reachable from an AppContainer:

    forbidden: user32 gdi32 dbghelp winmm avrt xinput1_4 ntdll

The audit fails closed: if `dumpbin` output cannot be parsed it reports the
audit as inconclusive rather than passing on an empty import list.

Because the run log is not reachable from the tooling used to triage this
build, every failing step installs a `trap{}` that writes its own message to
`makeappx.log` / `sign.log`, and a final job step files a GitHub issue quoting
whichever of those exists.

## Adaptations to the SDK (under `ps3recomp/`, `PS3RECOMP_UWP`-gated)

- **Memory**: `VirtualAlloc`/`VirtualProtect` → `VirtualAllocFromApp`/
  `VirtualProtectFromApp` (`runtime/memory/vm.h`, `project/main.cpp`).
- **D3D12 backend** (`libs/video/rsx_d3d12_backend.c`): `CoreWindow` swap chain
  via `CreateSwapChainForCoreWindow`; `pump_messages` is a no-op (the UI thread
  owns the dispatcher); a `rsx_d3d12_backend_request_quit()` hook lets the
  shell stop the frame-clock thread cleanly before shutdown.
- **Input** (`libs/input/cellPad.c`): XInput via `xinputuap.lib` (direct link,
  no `LoadLibrary`); `ps3_host_pad_is_xbox = 1`.
- **Audio** (`libs/audio/cellAudio.c`): WASAPI COM is AppContainer-legal; the
  `avrt`/MMCSS `AvSetMmThreadCharacteristicsW` block is desktop-only and
  guarded off.
- **Backtrace** (`runtime/platform/win32_backtrace.h`): dbghelp `Sym*` is
  Store-blocked in UWP; a `CaptureStackBackTrace` shim replaces
  `RtlCaptureStackBackTrace`, and `SymFromAddr` returns 0 (no in-app
  symbolization — raw addresses print, matching the POSIX `dladdr`-no-name
  path). `GetModuleHandleA`/`GetModuleHandleExA`/`GetModuleFileNameA` are
  UWP-available and compile unchanged.
- **Filesystem** (`libs/filesystem/cellFs.c`, `runtime/ppu/ppu_fs.cpp`,
  `runtime/platform/win32_dirent.h`): the `_WIN32` guards are flipped so UWP
  takes the POSIX branch, backed by the shim above. Paths resolve inside the
  app's local folder (`PS3_VFS_ROOT`).
- **Diagnostics** (`libs/video/rsx_live_draw.c`, `libs/misc/cellOskDialog.c`):
  the Win32 window/overlay paths are guarded off under UWP (no-op stubs).
- **PC port** (`project/`): `main.cpp` routes `VirtualAlloc`→`FromApp` and
  guards `timeBeginPeriod`; `ds_coop.cpp` guards `GetAsyncKeyState`;
  `ds_upnp.cpp` guards the vestigial `iphlpapi` include.

## Build

From a Visual Studio 2022 developer command prompt (x64):

```
xbox\SETUP_XBOX.bat [lifted_ppu_dir] [lifted_spu_dir]
```

Defaults: lifted PPU → `..\project\recompiled`, lifted SPU → `..\project\spu`
(both written by the SDK's lifter). The executable lands at
`xbox\build\project\Release\DemonsSoulsRecomp.exe`.

Equivalent manual CMake:

```
cmake -S xbox -B xbox\build -G "Visual Studio 17 2022" -A x64 ^
      -DPS3RECOMP_DIR=..\ps3recomp ^
      -DRECOMP_DIR=<lifted ppu_recomp output> ^
      -DSPU_DIR=<lifted SPU output> ^
      -DCPPWINRT_ROOT=<unpacked Microsoft.Windows.CppWinRT nupkg>
cmake --build xbox\build --config Release
```

`CPPWINRT_ROOT` must contain `build\native\cppwinrt.exe` — that tool generates
the `winrt\*.h` projection headers `xbox/XboxShell.cpp` includes. The shell is
header-only C++/WinRT (no `/ZW`, no MIDL). `SETUP_XBOX.bat` fetches the package
into `xbox\deps\cppwinrt` on first run if `CPPWINRT_ROOT` is not already set.

## Deploy (Xbox Dev Mode)

1. Enable **Dev Mode** on the console and pair your PC.
2. Place the game in the app's local folder
   (`...\LocalState\` for the package, or the Dev Mode app folder):
   - `game\PS3_GAME\USRDIR\EBOOT.elf`
   - `hdd0`, `hdd1`, `no_flash`, `gamedata` — created on first run.
3. Deploy `DemonsSoulsRecomp.exe` and its DLLs to the Dev Mode app folder and
   launch. `logs\last_run_out.txt` / `logs\last_run_err.txt` hold stdout/stderr.

### If it does not start

There is no console in Dev Mode, so the shell writes a step-by-step boot log
before it does anything else:

```
<LocalState>\ds_boot.log
```

It is opened as the first statement of `wWinMain` (pre-apartment, CRT-only) and
every line is flushed immediately, so the last line in it is the step that ran
before a hang or crash. Look for the `ds_boot: FATAL ...` line first: an
`hresult 0x...`, a missing `EBOOT.elf` and a failed D3D12 init are all reported
there with their reason. On a Series S this is the only first-launch
diagnostic; see `xbox/XboxShell.cpp`'s `bootlog_*` helpers.

An optional `des.ini` in the local folder overrides the default environment
(`PS3_HDD0_ROOT`, `DES_FPS`, …), as on Android.

## Limitations

- **No in-app symbolization**: dbghelp is unavailable to AppContainer processes,
  so crash backtraces print raw addresses + module (no PDB symbol names).
- **Diagnostic capture paths** (`RSX_CAP_DIR` texture/frame dumps) use the
  non-`FromApp` ANSI file APIs; they compile and work for app-local paths but
  are off by default.
- The frame-clock thread is stopped via the backend's quit hook before shutdown;
  an abnormal process kill relies on the OS reclaiming GPU resources.
