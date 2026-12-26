# xbox/CMakeLists.txt -- UWP / Xbox Series X|S Dev Mode build for Demon's Souls
# Recomp (ps3recomp).
#
# This is the top-level entry for the UWP port. It points at the vendored SDK
# and the lifted game output, turns on PS3RECOMP_UWP (so the SDK builds
# AppContainer-flavoured and the project builds the IFrameworkView-wrapped
# executable), and drops into the project's own source collection
# (project/CMakeLists.txt) -- which handles the lifted PPU/SPU sources, the HLE
# NID table and the PC port's DS_SOURCES.
#
#   cmake -B build -G "Visual Studio 17 2022" -A x64 ^
#         -DPS3RECOMP_DIR=../ps3recomp ^
#         -DRECOMP_DIR=<path/to/lifted ppu_recomp output> ^
#         -DSPU_DIR=<path/to/lifted SPU output>
#   cmake --build build --config Release
#
# The UWP POSIX shim (xbox/uwp_include + xbox/uwp_fs.c) supplies the
# opendir/readdir/fseeko/truncate/DIR that MSVC's UCRT lacks, so the filesystem
# sources take their POSIX branch under PS3RECOMP_UWP.
cmake_minimum_required(VERSION 3.20)
project(DemonSoulsXbox
    VERSION 0.1.0
    LANGUAGES C CXX
    DESCRIPTION "Demon's Souls Recomp -- UWP / Xbox Series X|S Dev Mode port"
)

# C++/WinRT (header-only C++17) on the shell TU; C17 for the runtime/lifted C.
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

# --------------------------------------------------------------------------
# Paths the project/CMakeLists.txt expects.
# --------------------------------------------------------------------------
set(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ps3recomp" CACHE PATH
    "ps3recomp SDK checkout (include/, runtime/, libs/)")
get_filename_component(PS3RECOMP_DIR "${PS3RECOMP_DIR}" ABSOLUTE)

set(RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project/recompiled" CACHE PATH
    "Directory holding the lifter's output: ppu_recomp.h and the lifted sources")
get_filename_component(RECOMP_DIR "${RECOMP_DIR}" ABSOLUTE)

set(SPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project/spu" CACHE PATH
    "Directory holding the lifted SPU sources (spu_recomp.c per unit)")
get_filename_component(SPU_DIR "${SPU_DIR}" ABSOLUTE)

# --------------------------------------------------------------------------
# UWP. Forced on for this entry point; the project/SDK read it from the cache.
# --------------------------------------------------------------------------
set(PS3RECOMP_UWP ON CACHE BOOL "Build for UWP / Xbox Dev Mode (AppContainer)" FORCE)
if(NOT PS3RECOMP_UWP_INCLUDE_DIR)
    set(PS3RECOMP_UWP_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
        CACHE PATH "UWP POSIX shim headers (unistd.h, dirent.h)" FORCE)
endif()

message(STATUS "DemonSoulsXbox -- UWP / Xbox Dev Mode")
message(STATUS "  SDK:            ${PS3RECOMP_DIR}")
message(STATUS "  Lifted PPU:     ${RECOMP_DIR}")
message(STATUS "  Lifted SPU:     ${SPU_DIR}")
message(STATUS "  UWP shim:       ${PS3RECOMP_UWP_INCLUDE_DIR}")

# The project CMakeLists collects the lifted sources, the HLE NID table, the
# PC port's DS_SOURCES, and -- under PS3RECOMP_UWP -- adds the shell + shim and
# builds the WIN32-subsystem executable. Its source dir is a sibling of xbox/.
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../project"
                 "${CMAKE_CURRENT_BINARY_DIR}/project")

# Round 37: the UWP Release link. The CI passes /DEBUG (PDBs for .dmp symbolication), and /DEBUG turns
# /OPT:REF and /OPT:ICF off unless they are given again. Pass them explicitly on the target so dead code is
# stripped and identical functions folded in every Release link. The genex keeps Debug/RelWithDebInfo as they are.
if(PS3RECOMP_UWP AND MSVC AND TARGET DemonsSoulsRecomp)
    target_link_options(DemonsSoulsRecomp PRIVATE
        "$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()
