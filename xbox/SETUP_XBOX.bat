@echo off
REM xbox/SETUP_XBOX.bat -- Build the Demon's Souls Recomp UWP / Xbox Dev Mode port.
REM
REM Usage (from a developer command prompt with the Visual Studio toolchain on
REM PATH, e.g. "VS 2022 Developer Command Prompt" or "x64 Native Tools"):
REM
REM   xbox\SETUP_XBOX.bat [lifted_ppu_dir] [lifted_spu_dir]
REM
REM Defaults:
REM   lifted PPU  -> ..\project\recompiled   (ppu_recomp.h + lifted *.c/*.cpp)
REM   lifted SPU  -> ..\project\spu          (per-unit spu_recomp.c)
REM
REM The lifter (tools/ppu_lifter.py, tools/spu_lifter.py in the SDK) writes
REM those directories. Run it for Demon's Souls first; without the lifted
REM sources the build stops at CMake's "no ppu_recomp.h" check.
REM
REM The game itself (EBOOT.elf, hdd0/, hdd1/, ...) is NOT placed by this script.
REM Copy your game into the app's local folder after building; see README.

setlocal

set "SCRIPT_DIR=%~dp0"
set "ROOT=%SCRIPT_DIR%.."

set "PS3RECOMP_DIR=%ROOT%\ps3recomp"
if "%~1"=="" ( set "RECOMP_DIR=%ROOT%\project\recompiled" ) else ( set "RECOMP_DIR=%~1" )
if "%~2"=="" ( set "SPU_DIR=%ROOT%\project\spu" )     else ( set "SPU_DIR=%~2" )

set "BUILD_DIR=%SCRIPT_DIR%build"

REM C++/WinRT (header-only). cppwinrt.exe generates winrt/*.h from the SDK
REM winmd files, and project/CMakeLists.txt requires it under PS3RECOMP_UWP.
REM Use %CPPWINRT_ROOT% if it is already set, else an unpacked copy in
REM xbox\deps\cppwinrt, else fetch the NuGet package once into that folder.
if not "%CPPWINRT_ROOT%"=="" goto :cppwinrt_ready

set "CPPWINRT_LOCAL=%SCRIPT_DIR%deps\cppwinrt"
if exist "%CPPWINRT_LOCAL%\build\native\cppwinrt.exe" (
    set "CPPWINRT_ROOT=%CPPWINRT_LOCAL%"
    goto :cppwinrt_ready
)

echo Fetching Microsoft.Windows.CppWinRT 2.0.240111.5...
powershell -NoProfile -ExecutionPolicy Bypass -Command ^
  "$ErrorActionPreference='Stop';" ^
  "$v='2.0.240111.5';" ^
  "$d='%CPPWINRT_LOCAL%';" ^
  "New-Item -ItemType Directory -Force -Path $d | Out-Null;" ^
  "Invoke-WebRequest -UseBasicParsing -Uri (\"https://www.nuget.org/api/v2/package/Microsoft.Windows.CppWinRT/$v\") -OutFile (Join-Path $d 'pkg.nupkg');" ^
  "Expand-Archive -Path (Join-Path $d 'pkg.nupkg') -DestinationPath $d -Force"
if errorlevel 1 (
    echo ERROR: could not fetch C++/WinRT. Download the nupkg from
    echo        https://www.nuget.org/packages/Microsoft.Windows.CppWinRT/
    echo        unpack it as %CPPWINRT_LOCAL%, or set CPPWINRT_ROOT to an
    echo        unpacked copy, then re-run.
    exit /b 1
)
set "CPPWINRT_ROOT=%CPPWINRT_LOCAL%"

:cppwinrt_ready

echo ==============================================================
echo  Demon's Souls Recomp -- UWP / Xbox Dev Mode build
echo ==============================================================
echo   SDK:         %PS3RECOMP_DIR%
echo   Lifted PPU:  %RECOMP_DIR%
echo   Lifted SPU:  %SPU_DIR%
echo   Build dir:   %BUILD_DIR%
echo   C++/WinRT:   %CPPWINRT_ROOT%
echo.

REM Locate Visual Studio. CMake's "Visual Studio 17 2022" generator needs the
REM VS installation; the toolchain is selected by the generator, not PATH.
where cmake >nul 2>nul
if errorlevel 1 (
    echo ERROR: cmake not found on PATH. Install CMake 3.20+ or run from a
    echo        developer command prompt that has it.
    exit /b 1
)

REM Configure (x64, Visual Studio 2022 generator). PS3RECOMP_UWP is forced ON
REM by xbox/CMakeLists.txt; the UWP POSIX shim include dir is set there too.
cmake -S "%SCRIPT_DIR%" -B "%BUILD_DIR%" -G "Visual Studio 17 2022" -A x64 ^
      -DPS3RECOMP_DIR="%PS3RECOMP_DIR%" ^
      -DRECOMP_DIR="%RECOMP_DIR%" ^
      -DSPU_DIR="%SPU_DIR%" ^
      -DCPPWINRT_ROOT="%CPPWINRT_ROOT%"
if errorlevel 1 (
    echo.
    echo ERROR: CMake configure failed. Check the paths above.
    exit /b 1
)

REM Build. The UWP executable (DemonsSoulsRecomp.exe) and the runtime DLLs land in
REM %BUILD_DIR%\project\<Config>\ (Release by default).
cmake --build "%BUILD_DIR%" --config Release
if errorlevel 1 (
    echo.
    echo ERROR: build failed. Inspect the compiler output above.
    exit /b 1
)

echo.
echo ==============================================================
echo  Build complete.
echo ==============================================================
echo  Executable: %BUILD_DIR%\project\Release\DemonsSoulsRecomp.exe
echo.
echo  Next steps (Dev Mode):
echo   1. Enable Xbox Dev Mode on the console and pair your PC.
echo   2. Copy the game into the app's local folder. From a Dev Mode power
echo      shell, or via the file explorer for the package, place:
echo         game\PS3_GAME\USRDIR\EBOOT.elf
echo         hdd0, hdd1, no_flash, gamedata   (created on first run)
echo   3. Deploy the exe + its DLLs to the Dev Mode app folder, then launch.
echo      Crash logs and stdout/stderr land in the local folder's logs\.
echo.
endlocal
