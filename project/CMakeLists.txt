cmake_minimum_required(VERSION 3.20)
project(DemonsSoulsRecomp
    VERSION 0.1.0
    LANGUAGES C CXX
    DESCRIPTION "Recompiled PS3 game project (ps3recomp)"
)

# ---------------------------------------------------------------------------
# Standards
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Prefer Ninja if available
if(NOT CMAKE_GENERATOR MATCHES "Ninja" AND NOT DEFINED ENV{CMAKE_GENERATOR})
    message(STATUS "Tip: use -G Ninja for faster builds")
endif()

# ---------------------------------------------------------------------------
# The two directories this project is built from
# ---------------------------------------------------------------------------
# PS3RECOMP_DIR is the toolkit checkout: include/, runtime/, libs/, tools/.
# RECOMP_DIR is where the lifter's output for THIS game lives. They are
# separate on purpose -- a port keeps its generated code in its own tree and
# points at whatever toolkit checkout it is building against:
#
#   cmake -B build -G Ninja \
#         -DPS3RECOMP_DIR=/path/to/ps3recomp \
#         -DRECOMP_DIR=/path/to/my_game/recompiled
#
if(NOT DEFINED PS3RECOMP_DIR)
    # Default: this project is still sitting inside ps3recomp/templates/project/
    get_filename_component(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../" ABSOLUTE)
endif()
get_filename_component(PS3RECOMP_DIR "${PS3RECOMP_DIR}" ABSOLUTE)

set(RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/recompiled" CACHE PATH
    "Directory holding the lifter's output: ppu_recomp.h and the lifted sources")
get_filename_component(RECOMP_DIR "${RECOMP_DIR}" ABSOLUTE)

message(STATUS "ps3recomp SDK:   ${PS3RECOMP_DIR}")
message(STATUS "Lifted output:   ${RECOMP_DIR}")

if(NOT EXISTS "${RECOMP_DIR}/ppu_recomp.h")
    message(FATAL_ERROR
        "No ppu_recomp.h in ${RECOMP_DIR}.\n"
        "That header and the lifted sources beside it are what "
        "tools/ppu_lifter.py writes. Run the lifter, drop its output there, "
        "or point -DRECOMP_DIR= at wherever it already is.")
endif()

# The lifted translation units. A game's lift is hundreds of generated files,
# so they are globbed rather than listed; re-run CMake after a fresh lift.
file(GLOB RECOMP_SOURCES CONFIGURE_DEPENDS
    "${RECOMP_DIR}/*.c"
    "${RECOMP_DIR}/*.cpp"
)
if(NOT RECOMP_SOURCES)
    message(FATAL_ERROR
        "${RECOMP_DIR} has a ppu_recomp.h but no .c or .cpp beside it. The "
        "lifted functions and the function table live in those; without them "
        "there is nothing to run.")
endif()
list(LENGTH RECOMP_SOURCES RECOMP_SOURCE_COUNT)
message(STATUS "Lifted sources:  ${RECOMP_SOURCE_COUNT} file(s)")

# No on-demand TLS initialisation guards in C++ (docs/NOTES.md fix 123). clang-cl, like MSVC since
# VS 2019, puts a check of the CRT's __tls_guard -- and a call to __dyn_tls_on_demand_init -- in front
# of every access to an extern thread_local; the lifted code reads g_trampoline_fn after every guest
# call, so the exe carried ~870k of them. The guard is for DLLs loaded after their threads started;
# this is an exe, whose TLS callback initialises every thread when it starts.
if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/Zc:tlsGuards->)
endif()
# 64-byte function and loop alignment (docs/NOTES.md fix 131). Without it the speed of the SPU dispatcher and
# the lifted code moved by several percent with unrelated edits (fixes 129 + 130 together: -4 to -6% at Latria,
# each alone about -1%), from where the linker happened to place hot code. Costs ~3.6 MB of padding.
if(MSVC AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(/clang:-falign-functions=64 /clang:-falign-loops=64)
endif()
# The native Linux build (clang driver) gets the same alignment, and so does Android (the NDK's clang;
# CMAKE_SYSTEM_NAME is "Android" there).
if((CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID) AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(-falign-functions=64 -falign-loops=64)
endif()

# ---------------------------------------------------------------------------
# ps3recomp runtime library
# ---------------------------------------------------------------------------
# Built from source as a subdirectory rather than imported as a prebuilt
# archive. A static library carries none of its own link requirements, so an
# imported one arrives without SDL2, pthreads, the Metal frameworks or the
# Winsock/XInput imports -- the link then fails on every platform for a
# different reason. add_subdirectory hands all of that over with the target.
# Android: the game is a shared library SDLActivity loads, so only SDL_main (android/android_main.cpp)
# is exported; everything else, the runtime library's objects included, stays hidden.
if(ANDROID)
    set(CMAKE_C_VISIBILITY_PRESET hidden)
    set(CMAKE_CXX_VISIBILITY_PRESET hidden)
    set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
endif()

# UWP / Xbox Series X|S Dev Mode (AppContainer). When on, the runtime SDK is
# built with PS3RECOMP_UWP (AppContainer memory/file APIs, POSIX filesystem
# branch backed by the UWP shim in xbox/uwp_include), and this project builds a
# WIN32-subsystem executable wrapped by the C++/WinRT IFrameworkView shell in
# xbox/XboxShell.cpp -- which calls main.cpp's main (renamed ds_boot_main) on a
# background thread. The desktop import libs (dbghelp/user32/gdi32/winmm) are
# dropped; WindowsApp/xinputuap/xaudio2 come in through ps3recomp_runtime.
option(PS3RECOMP_UWP "Build for UWP / Xbox Dev Mode (AppContainer shell)" OFF)
if(PS3RECOMP_UWP)
    set(_ds_net_extras_default OFF)
else()
    set(_ds_net_extras_default ON)
endif()
option(DS_ENABLE_NET_EXTRAS "Include desktop co-op and boss-rush extensions" ${_ds_net_extras_default})
# MSVC Store CRT import libs (VC\Tools\MSVC\<ver>\lib\x64\store). Required for a
# UWP build that must load on Xbox; see the PS3RECOMP_UWP link block below.
set(PS3RECOMP_VC_STORE_LIBDIR "" CACHE PATH "MSVC Store CRT lib dir (lib/x64/store)")
if(PS3RECOMP_UWP)
    if(NOT PS3RECOMP_UWP_INCLUDE_DIR)
        get_filename_component(_xbox_dir "${CMAKE_CURRENT_SOURCE_DIR}/../xbox" ABSOLUTE)
        set(PS3RECOMP_UWP_INCLUDE_DIR "${_xbox_dir}/uwp_include")
    endif()
    set(PS3RECOMP_UWP_INCLUDE_DIR "${PS3RECOMP_UWP_INCLUDE_DIR}" CACHE PATH
        "Directory holding the UWP POSIX shim headers (unistd.h, dirent.h)" FORCE)
endif()
# UWP ISA baseline (clang-cl / MSVC): the x86-64-v3 integer and SSE4.2 set. Passed as
# /clang:-m... because clang-cl forwards the driver flag only in that spelling. The runtime,
# the lifted PPU units and the lifted SPU units all get it. Deliberately NOT -mfma and NOT
# -ffp-contract=fast: Havok numerics must stay bit-exact, and FMA contraction changes
# rounding. Non-UWP builds are unchanged. ps3recomp/CMakeLists.txt reads this variable.
set(DS_UWP_ISA_FLAGS "")
if(PS3RECOMP_UWP AND (MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang"))
    set(DS_UWP_ISA_FLAGS
        /clang:-msse4.2 /clang:-mavx /clang:-mavx2 /clang:-mbmi /clang:-mbmi2
        /clang:-mlzcnt /clang:-mpopcnt /clang:-mmovbe /clang:-mf16c
        /clang:-mtune=znver2)
    message(STATUS "PS3RECOMP_UWP ISA flags (runtime, RECOMP, SPU): ${DS_UWP_ISA_FLAGS}")
endif()

add_subdirectory("${PS3RECOMP_DIR}" "${CMAKE_BINARY_DIR}/ps3recomp_sdk"
                 EXCLUDE_FROM_ALL)

# ---------------------------------------------------------------------------
# The HLE NID table
# ---------------------------------------------------------------------------
# Maps each firmware import NID onto the handler in the runtime that answers
# it. A port may keep a hand-curated one beside its lift; otherwise generate
# the canonical every-module table, which is what the toolkit's own boot
# harness uses.
if(EXISTS "${RECOMP_DIR}/ppu_hle_nids.cpp")
    set(HLE_NID_TABLE "${RECOMP_DIR}/ppu_hle_nids.cpp")
    message(STATUS "HLE NID table:   ${HLE_NID_TABLE}")
else()
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(HLE_NID_TABLE "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
    # The generator discovers handlers from library definitions. Rebuild when
    # an existing module changes, and reconfigure when a new module is added.
    file(GLOB_RECURSE HLE_NID_SOURCES CONFIGURE_DEPENDS
        "${PS3RECOMP_DIR}/libs/*.c")
    # A removed input cannot make the output older than a remaining dependency.
    # Track the list itself so deletions also remove stale handler references.
    set(HLE_NID_SOURCE_LIST "${CMAKE_CURRENT_BINARY_DIR}/hle_nid_sources.txt")
    file(GENERATE OUTPUT "${HLE_NID_SOURCE_LIST}" CONTENT "${HLE_NID_SOURCES}\n")
    add_custom_command(
        OUTPUT "${HLE_NID_TABLE}"
        COMMAND "${Python3_EXECUTABLE}"
                "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                --out "${HLE_NID_TABLE}" --all
        DEPENDS "${PS3RECOMP_DIR}/tools/gen_hle_nids.py"
                "${PS3RECOMP_DIR}/tools/nid_database.py"
                ${HLE_NID_SOURCES} "${HLE_NID_SOURCE_LIST}"
        COMMENT "Generating the HLE NID -> handler table")
    message(STATUS "HLE NID table:   generated (every module)")
endif()

# ---------------------------------------------------------------------------
# The game executable
# ---------------------------------------------------------------------------
# The PPU boot scaffold is compiled here rather than taken from the runtime
# library: every one of these files #includes the lifter's per-game
# ppu_recomp.h, so they can only be built against a particular lift.
set(PS3RECOMP_SCAFFOLD
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_loader.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_hle.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_fs.cpp"
    "${PS3RECOMP_DIR}/runtime/ppu/ppu_sysprx.cpp"
)

# ---------------------------------------------------------------------------
# Lifted SPU images (optional)
# ---------------------------------------------------------------------------
# A title that runs SPU work gets its images lifted into <SPU_DIR>/<image>/ by
# tools/spu_lifter.py, with a registration TU generated by
# tools/build_spu_workloads.py. cellSpurs dispatches them by content
# fingerprint, so the generated table is keyed to the images THIS build ships:
# a table generated from another release registers signatures that can never
# match, which is worse than shipping none. Both the table and the job-module
# registry self-register from constructors and are therefore optional -- a tree
# that has not lifted its SPU images yet configures and links without them.
set(SPU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/spu" CACHE PATH
    "Directory holding the lifted SPU images (<SPU_DIR>/<image>/spu_recomp.c)")
option(PORT_ENABLE_SPU "Compile and register the title's lifted SPU images" ON)

set(PORT_SPU_INPUTS "" CACHE STRING
    "Input files to scan for all embedded SPU ELF programs (semicolon-separated decrypted ELF/PRX/data paths)")
set(SPU_SOURCES "")
if(PORT_ENABLE_SPU AND PORT_SPU_INPUTS)
    include("${PS3RECOMP_DIR}/cmake/PS3RecompSPU.cmake")
    ps3recomp_generate_spu("${CMAKE_CURRENT_BINARY_DIR}/generated_spu" ${PORT_SPU_INPUTS})
    list(APPEND SPU_SOURCES ${SPU_GENERATED_SOURCES}
         "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
elseif(PORT_ENABLE_SPU)
    file(GLOB SPU_LIFTED CONFIGURE_DEPENDS "${SPU_DIR}/*/spu_recomp.c")
    if(SPU_LIFTED)
        list(LENGTH SPU_LIFTED SPU_IMAGE_COUNT)
        message(STATUS "Lifted SPU:      ${SPU_IMAGE_COUNT} image(s)")
        # Which lifted TU is synth2. Log lines carry counts and a method name
        # only, never a file, directory or symbol name. The first stage that
        # matches anything wins:
        #   dir      -- the directory name (synth2, or a known image id, any case)
        #   workloads-- spu_workloads.c lines carrying a synth2 key, and the TU's
        #               directory name on that same line
        #   header   -- a synth2 key within the first 64 lines of the TU or its
        #               sibling spu_recomp.h
        # Keys: image id 336828688 (0x14139910), fp 0x7185893D626B4EFE.
        set(SYNTH2_DIR_RE "^(0010|0011|7185893d626b4efe|7185893d|14139910|336828688|01828080)$")
        set(SYNTH2_KEY_RE "(^|[^0-9a-f])(7185893d626b4efe|336828688|14139910)([^0-9a-f]|$)")
        set(SYNTH2_SEL_TUS "")
        set(SYNTH2_MATCH_METHOD none)
        list(LENGTH SPU_LIFTED SPU_TOTAL_TUS)
        foreach(_spu_tu IN LISTS SPU_LIFTED)
            get_filename_component(_spu_dir "${_spu_tu}" DIRECTORY)
            get_filename_component(_spu_dname "${_spu_dir}" NAME)
            string(TOLOWER "${_spu_dname}" _spu_dl)
            if(_spu_dl MATCHES "synth2" OR _spu_dl MATCHES "${SYNTH2_DIR_RE}")
                list(APPEND SYNTH2_SEL_TUS "${_spu_tu}")
            endif()
        endforeach()
        if(SYNTH2_SEL_TUS)
            set(SYNTH2_MATCH_METHOD dir)
        endif()
        if(NOT SYNTH2_SEL_TUS AND EXISTS "${SPU_DIR}/spu_workloads.c")
            # Whole file with ';' spaced out, so each matched line is one list item.
            file(READ "${SPU_DIR}/spu_workloads.c" _wl_all)
            string(REPLACE ";" " " _wl_all "${_wl_all}")
            string(TOLOWER "${_wl_all}" _wl_all)
            string(REGEX MATCHALL "[^\n]*${SYNTH2_KEY_RE}[^\n]*" _wl_hits "${_wl_all}")
            foreach(_spu_tu IN LISTS SPU_LIFTED)
                get_filename_component(_spu_dir "${_spu_tu}" DIRECTORY)
                get_filename_component(_spu_dname "${_spu_dir}" NAME)
                string(TOLOWER "${_spu_dname}" _spu_dl)
                if(_spu_dl STREQUAL "")
                    continue()
                endif()
                # The generator writes the image name as a quoted literal:
                #   spu_workload_register_img(0x<fp>ULL, <prefix>spu_func_<entry>, <id>, "<name>")
                # (and "<name>.text"). Require the quotes, so a short name cannot match inside a number.
                foreach(_hit IN LISTS _wl_hits)
                    string(FIND "${_hit}" "\"${_spu_dl}\"" _hit_pos)
                    string(FIND "${_hit}" "\"${_spu_dl}.text\"" _hit_pos2)
                    if(NOT _hit_pos EQUAL -1 OR NOT _hit_pos2 EQUAL -1)
                        list(APPEND SYNTH2_SEL_TUS "${_spu_tu}")
                        break()
                    endif()
                endforeach()
            endforeach()
            if(SYNTH2_SEL_TUS)
                set(SYNTH2_MATCH_METHOD workloads)
            endif()
        endif()
        if(NOT SYNTH2_SEL_TUS)
            foreach(_spu_tu IN LISTS SPU_LIFTED)
                get_filename_component(_spu_dir "${_spu_tu}" DIRECTORY)
                set(_hdr_hit OFF)
                foreach(_hf IN ITEMS "${_spu_tu}" "${_spu_dir}/spu_recomp.h")
                    if(EXISTS "${_hf}")
                        file(STRINGS "${_hf}" _hf_lines LIMIT_COUNT 64)
                        foreach(_hl IN LISTS _hf_lines)
                            string(TOLOWER "${_hl}" _hl)
                            if(_hl MATCHES "${SYNTH2_KEY_RE}")
                                set(_hdr_hit ON)
                            endif()
                        endforeach()
                    endif()
                endforeach()
                if(_hdr_hit)
                    list(APPEND SYNTH2_SEL_TUS "${_spu_tu}")
                endif()
            endforeach()
            if(SYNTH2_SEL_TUS)
                set(SYNTH2_MATCH_METHOD header)
            endif()
        endif()
        list(LENGTH SYNTH2_SEL_TUS SYNTH2_TU_MATCHED)
        message(STATUS "synth2_tu_matched=${SYNTH2_TU_MATCHED}")
        message(STATUS "synth2_match_method=${SYNTH2_MATCH_METHOD}")
        message(STATUS "spu_total_tus=${SPU_TOTAL_TUS}")
        # The musttail indirect-branch fast path. Excluded from the runtime
        # library on purpose (see the SDK root CMakeLists): it must be built
        # here, by clang, or the tail call degrades to a plain call and a guest
        # loop that branches indirectly walks the thread stack off its guard
        # page a few thousand iterations in.
        list(APPEND SPU_SOURCES ${SPU_LIFTED}
             "${PS3RECOMP_DIR}/runtime/spu/spu_dispatch_mt.c")
        # Generated beside the lift; each is present only once its generator
        # has been run, so each is included only if it is actually here.
        foreach(gen IN ITEMS spu_workloads.c jobmods_register.c taskset_policy_bytes.c)
            if(EXISTS "${SPU_DIR}/${gen}")
                list(APPEND SPU_SOURCES "${SPU_DIR}/${gen}")
            else()
                message(STATUS "  (no ${gen} -- not registered)")
            endif()
        endforeach()
    else()
        message(STATUS "Lifted SPU:      none found in ${SPU_DIR}")
    endif()
endif()

# The toolkit's fully-instrumented runner (hang watchdog that dumps every
# thread's stack at 8s/15s -- WATCHDOG_AT="a,b" moves them -- crash filter,
# PS3_GUEST_PROF sampler) instead of the template's lean main.cpp.
option(DS_BOOT_HARNESS "Build with runtime/ppu/tests/boot_main.cpp" OFF)
option(DS_AVX2 "Build the lifted SPU code for AVX2 (setup/build.py turns it off on CPUs without it)" ON)
if(DS_BOOT_HARNESS)
    set(DS_RUNNER "${PS3RECOMP_DIR}/runtime/ppu/tests/boot_main.cpp")
else()
    # Absolute on purpose: set_source_files_properties() below is scoped to the
    # directory the path was resolved in, so a bare "main.cpp" silently fails to
    # apply the main=ds_boot_main rename and the UWP link then wants the symbol
    # that was never defined.
    set(DS_RUNNER "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp")
endif()

# Android: a shared library (libmain.so, the name SDLActivity loads) instead of an executable, entered
# through SDL_main in android/android_main.cpp, which sets up the environment play.sh would and calls the
# runner's main -- renamed ds_boot_main there so SDL_main is the only entry point.
set(DS_SOURCES
    ${DS_RUNNER}
    stubs.cpp
    ds_guest_setjmp.cpp   # fix 101: guest setjmp/longjmp through host setjmp/longjmp
    ${PS3RECOMP_SCAFFOLD}
    ${HLE_NID_TABLE}
    ${RECOMP_SOURCES}
    ${SPU_SOURCES}
)
if(DS_ENABLE_NET_EXTRAS)
    list(APPEND DS_SOURCES ds_boss_rush.cpp ds_coop.cpp ds_coop_server.cpp ds_upnp.cpp ds_joincode.cpp)
else()
    # Some externally supplied PC lifts contain calls to these optional hooks.
    list(APPEND DS_SOURCES ds_net_extras_stubs.cpp)
endif()
if(ANDROID)
    add_library(${PROJECT_NAME} SHARED "${CMAKE_CURRENT_SOURCE_DIR}/../android/android_main.cpp" ${DS_SOURCES})
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME main)
    set_source_files_properties(${DS_RUNNER} PROPERTIES COMPILE_DEFINITIONS "main=ds_boot_main")
elseif(PS3RECOMP_UWP)
    # UWP / Xbox Dev Mode: a WIN32-subsystem executable wrapped by the C++/WinRT
    # IFrameworkView shell (xbox/XboxShell.cpp), which calls main.cpp's main
    # (renamed ds_boot_main) on a background thread. The UWP POSIX filesystem
    # shim (xbox/uwp_fs.c) supplies opendir/readdir/fseeko/... that MSVC's UCRT
    # lacks. main.cpp is renamed ds_boot_main so the shell is the only entry.
    list(APPEND DS_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/../xbox/XboxShell.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../xbox/uwp_fs.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/../xbox/ui/ui_d3d12.cpp"
        # In-game mod menu (DES_MODMENU, default 0). Every entry point returns at once unless the variable is 1;
        # the lazy overlay arbiter (ds_overlay.cpp) allocates nothing until something posts a picture.
        ds_overlay.cpp
        ds_modmenu.cpp          # settings, menu state machine, CPU overlay
        ds_modmenu_ui.cpp       # UI toolkit: TrueType text (stb_truetype) + panel drawing, pure CPU
        ds_modmenu_world.cpp    # Teleport page: guest calls, safe-to-act, queue
        ds_modmenu_items.cpp    # Items page: give via AddInventoryItem, inventory read-back
        ds_modmenu_spawnpage.cpp   # Spawn page: clone a placed enemy part with the game's creators
        ds_modmenu_spawn.cpp    # spawn research spike (DES_MODMENU_TEST_SPAWN only)
    )
    # the mod menu's text uses stb_truetype.h (public domain), which lives with the font library
    set_source_files_properties(ds_modmenu_ui.cpp PROPERTIES INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/libs/font")
    add_executable(${PROJECT_NAME} ${DS_SOURCES})
    set_target_properties(${PROJECT_NAME} PROPERTIES WIN32_EXECUTABLE TRUE)
    set_source_files_properties(${DS_RUNNER} PROPERTIES COMPILE_DEFINITIONS "main=ds_boot_main")
    target_compile_definitions(${PROJECT_NAME} PRIVATE PS3RECOMP_UWP)
    target_include_directories(${PROJECT_NAME} PRIVATE "${PS3RECOMP_UWP_INCLUDE_DIR}")
    # uwp_fs.h (in xbox/, parent of uwp_include/) for ppu_fs.cpp's USB-path opens.
    get_filename_component(_uwp_parent "${PS3RECOMP_UWP_INCLUDE_DIR}/.." ABSOLUTE)
    target_include_directories(${PROJECT_NAME} PRIVATE "${_uwp_parent}")

    # Force-include the AppContainer names the runtime's diagnostics use
    # (GetModuleHandle*, LoadLibrary*, GetProcAddress and
    # AddVectoredExceptionHandler are DESKTOP-family, so APP gets no
    # declaration at all). /FI, not -include: this is clang-cl, where the GNU
    # spelling is ignored and the path then reads as a second input file.
    # ps3recomp_runtime already carries this PUBLIC; repeating it here keeps
    # the game target correct on its own.
    target_compile_options(${PROJECT_NAME} PRIVATE
        "/FI${PS3RECOMP_DIR}/runtime/platform/uwp_win32_shim.h"
        # see ps3recomp/CMakeLists.txt: -Wall enables it, and it buries errors
        -Wno-unsafe-buffer-usage)

    # ------------------------------------------------------------------
    # C++/WinRT projection (xbox/XboxShell.cpp only -- the one C++/WinRT TU).
    #
    # cppwinrt.exe turns the SDK's winmd metadata into the winrt/*.h headers
    # the shell includes. Consuming WinRT is header-only C++17: no /ZW, no
    # Midl, no runtime .dll. The package is unpacked at a prefix
    # (CPPWINRT_ROOT, set by CI from the Microsoft.Windows.CppWinRT .nupkg);
    # cppwinrt.exe is under build/native/.
    # ------------------------------------------------------------------
    if(CPPWINRT_ROOT)
        set(_cppwinrt_exe "${CPPWINRT_ROOT}/build/native/cppwinrt.exe")
        if(NOT EXISTS "${_cppwinrt_exe}")
            message(FATAL_ERROR "CPPWINRT_ROOT is set but cppwinrt.exe is not at ${_cppwinrt_exe}")
        endif()

        # The SDK's winmd set.
        #
        # CMAKE_SYSTEM_VERSION is the obvious source, but it is not trusted on
        # its own: a caller can hand through an unexpanded token (that is how
        # the first CI run asked for UnionMetadata/$env:SDK_VERSION), and a
        # WindowsStore toolchain version does not always have the metadata
        # directory of the same name. So: take the requested version only if
        # its Windows.winmd is actually there, otherwise walk the installed
        # SDKs newest-first and use the first one that has it.
        set(_sdk_root "$ENV{WindowsSdkDir}")
        if(NOT _sdk_root OR NOT EXISTS "${_sdk_root}/UnionMetadata")
            set(_sdk_root "C:/Program Files (x86)/Windows Kits/10")
        endif()

        set(_sdk_ver "")
        if(CMAKE_SYSTEM_VERSION AND
           EXISTS "${_sdk_root}/UnionMetadata/${CMAKE_SYSTEM_VERSION}/Windows.winmd")
            set(_sdk_ver "${CMAKE_SYSTEM_VERSION}")
        else()
            file(GLOB _sdk_versions RELATIVE "${_sdk_root}/UnionMetadata"
                 "${_sdk_root}/UnionMetadata/10.*")
            list(SORT _sdk_versions COMPARE NATURAL ORDER DESCENDING)
            foreach(_v IN LISTS _sdk_versions)
                if(EXISTS "${_sdk_root}/UnionMetadata/${_v}/Windows.winmd")
                    set(_sdk_ver "${_v}")
                    break()
                endif()
            endforeach()
        endif()
        if(NOT _sdk_ver)
            message(FATAL_ERROR
                "No Windows SDK with UnionMetadata/<ver>/Windows.winmd under ${_sdk_root}. "
                "Install the Windows 10 SDK, or pass -DCMAKE_SYSTEM_VERSION=<ver> "
                "matching an SDK that is installed.")
        endif()
        message(STATUS "  C++/WinRT SDK:  ${_sdk_root} (${_sdk_ver})")

        set(_sdk_union_winmd "${_sdk_root}/UnionMetadata/${_sdk_ver}/Windows.winmd")

        # The per-version References tree holds the split winmds (Windows.Foundation
        # .winmd and friends). cppwinrt fails on a -ref path that does not exist,
        # and older/newer SDKs do not always lay it out the same way, so only
        # pass it when it is really there -- the union Windows.winmd above
        # carries every namespace on its own anyway.
        set(_sdk_winmd_dir "${_sdk_root}/References/${_sdk_ver}")
        set(_sdk_ref_args "")
        if(EXISTS "${_sdk_winmd_dir}")
            list(APPEND _sdk_ref_args -ref "${_sdk_winmd_dir}")
        endif()

        set(_cppwinrt_out "${CMAKE_CURRENT_BINARY_DIR}/cppwinrt_headers")
        file(MAKE_DIRECTORY "${_cppwinrt_out}")
        # cppwinrt.exe unpacks its own dependencies into %TEMP%; point it at the
        # build tree so a locked-down TEMP cannot break generation.
        set(_cppwinrt_tmp "${CMAKE_CURRENT_BINARY_DIR}/cppwinrt_tmp")
        file(MAKE_DIRECTORY "${_cppwinrt_tmp}")

        add_custom_command(
            OUTPUT "${_cppwinrt_out}/winrt/Windows.ApplicationModel.Core.h"
            COMMAND "${CMAKE_COMMAND}" -E env "TMP=${_cppwinrt_tmp}" "TEMP=${_cppwinrt_tmp}"
                    "${_cppwinrt_exe}"
                    # -base: no SDK Root dependency in generated code
                    -base
                    -out "${_cppwinrt_out}"
                    -ref "${_sdk_union_winmd}"
                    ${_sdk_ref_args}
            DEPENDS "${_sdk_union_winmd}"
            COMMENT "cppwinrt: generating winrt/*.h projection headers"
            VERBATIM)

        add_custom_target(cppwinrt_headers DEPENDS
            "${_cppwinrt_out}/winrt/Windows.ApplicationModel.Core.h")
        add_dependencies(${PROJECT_NAME} cppwinrt_headers)

        # The projection needs the SDK's winrt headers too (basis types).
        target_include_directories(${PROJECT_NAME} PRIVATE
            "${_cppwinrt_out}"
            "${_sdk_root}/Include/${_sdk_ver}/cppwinrt"
            "${_sdk_root}/Include/${_sdk_ver}/winrt")
    else()
        message(FATAL_ERROR
            "PS3RECOMP_UWP needs C++/WinRT. Set CPPWINRT_ROOT to an unpacked "
            "Microsoft.Windows.CppWinRT NuGet package (it must contain "
            "build/native/cppwinrt.exe); CI fetches it in the "
            "\"Fetch C++/WinRT\" step.")
    endif()
else()
    add_executable(${PROJECT_NAME} ${DS_SOURCES})
endif()

# The lifted SPU sources use bare #include "spu_context.h". Scope that include
# directory (and their flags) to those TUs alone: adding it to the whole target
# changes the compile command of every lifted PPU TU, and those are large enough
# that the needless rebuild is measured in tens of minutes.
#   SPU_USE_DISPATCH_MT -- route SPU_IB_DISPATCH through the musttail path.
#   -O2                 -- the target-wide -O1 exists for the huge PPU TUs; the
#                          SPU sources are small and decode-hot, so they get
#                          full optimization. The last -O on the line wins.
if(SPU_SOURCES)
    set_source_files_properties(${SPU_SOURCES} PROPERTIES
        INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
        COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT)
    if(NOT MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # /GS-: no stack cookies in the lifted SPU code (355 checks in the
        # command dispatcher alone). -msse4.1: the runtime library is built
        # with it, these sources were not, so every SPU helper with an SSE
        # form (shufb above all) compiled to its byte-loop fallback here.
        # NOTES fix 34. -mavx2 (fix 36): spu_helpers.h's vector paths for the
        # SPU float ops (fa/fm/fma..., estimates, conversions) need __AVX2__;
        # without it every lane went through the exact scalar emulation. No
        # -mfma, so no new multiply-add contraction. DS_AVX2=OFF (build.py picks
        # it on a CPU without AVX2) keeps the exact scalar paths: ~2 fps slower
        # in the heaviest area, otherwise the same. An AVX2 build stops with a
        # message on a CPU without it (PS3_REQUIRE_AVX2 in PLAY.bat).
        # The native macOS / Linux build (clang or gcc driver) spells /GS- as
        # -fno-stack-protector and gets the x86 flags only on an x86 host:
        # on arm64, spu_helpers.h takes its exact scalar paths.
        if(MSVC)
            set(DS_SPU_OPTS "-O2;/GS-;-msse4.1")
        else()
            set(DS_SPU_OPTS "-O2;-fno-stack-protector")
        endif()
        set(DS_SPU_X86 OFF)
        if(MSVC OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
            set(DS_SPU_X86 ON)
        endif()
        if(DS_SPU_X86 AND NOT MSVC)
            list(APPEND DS_SPU_OPTS "-msse4.1")
        endif()
        if(DS_AVX2 AND DS_SPU_X86)
            list(APPEND DS_SPU_OPTS "-mavx2")
        endif()
        # Lifted SPU code too: no errno from libm calls (upstream fix 324). clang-cl only; added once.
        if(MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT "/clang:-fno-math-errno" IN_LIST DS_SPU_OPTS)
            list(APPEND DS_SPU_OPTS "/clang:-fno-math-errno")
        endif()
        set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "${DS_SPU_OPTS}")
        if(DS_UWP_ISA_FLAGS)
            set_source_files_properties(${SPU_SOURCES} PROPERTIES
                COMPILE_OPTIONS "${DS_SPU_OPTS};${DS_UWP_ISA_FLAGS}")
            message(STATUS "SPU_SOURCES ISA flags applied: ${DS_UWP_ISA_FLAGS}")
        endif()
    # WindowsStore only: -O3 for the SPU sources. The last -O on the line wins.
    if(CMAKE_SYSTEM_NAME STREQUAL "WindowsStore" AND SPU_SOURCES)
        set_source_files_properties(${SPU_SOURCES} PROPERTIES COMPILE_OPTIONS "${DS_SPU_OPTS};${DS_UWP_ISA_FLAGS};-O3")
    endif()
    # SPU_FAST_AUDIO_FLOAT: the lifted synth2 TU only (matched by directory name,
    # as above). Kill switch: -DDS_SYNTH2_FAST_FLOAT=OFF. Havok and every other
    # SPU image keep the exact float paths. Counts only in the log.
    option(DS_SYNTH2_FAST_FLOAT "SPU fast float (plain SSE) for the lifted synth2 TU only" ON)
    set(SYNTH2_FAST_TU 0)
    if(DS_SYNTH2_FAST_FLOAT AND SYNTH2_SEL_TUS)
        set_source_files_properties(${SYNTH2_SEL_TUS} PROPERTIES
            COMPILE_DEFINITIONS "SPU_USE_DISPATCH_MT;SPU_FAST_AUDIO_FLOAT")
        list(LENGTH SYNTH2_SEL_TUS SYNTH2_FAST_TU)
    endif()
    message(STATUS "synth2_fast_float_tu=${SYNTH2_FAST_TU}")
    # SYNTH2_MFMA -- OFF. DO NOT ENABLE WITHOUT A DEVICE A/B.
    # Post-mortem (Xbox Series S, build 796ae03): with image 526173636 matched and this option
    # ON (-mfma -ffp-contract=on on the matched TUs), seven 5.0-5.7 s guest stalls hit
    # cnd#0x29 while MOStreamingThread spun at 43-55%, and at block 26,588 (t=297 s) the synth2
    # SPU thread halted for good (cpu=0.0%, recv frozen, push_full climbing, silent=100%).
    # 526173636 is a persistent engine SPURS task, not synth2 audio; and contraction in the
    # real synth2 TU (336828688) risks recursive IIR filter and reverb state divergence while
    # saving no measurable CPU. The option stays so the kill switch and the
    # synth2_mfma_tu=0 line exist; it is off by default and must stay off for shipping.
    option(DS_SYNTH2_MFMA "-mfma with -ffp-contract=on for the matched synth2 TUs (OFF: see post-mortem)" OFF)
    set(SYNTH2_MFMA_TU 0)
    if(DS_SYNTH2_MFMA AND DS_AVX2 AND DS_SPU_X86 AND SYNTH2_SEL_TUS)
        set(_s2_opts ${DS_SPU_OPTS} ${DS_UWP_ISA_FLAGS})
        if(CMAKE_SYSTEM_NAME STREQUAL "WindowsStore")
            list(APPEND _s2_opts "-O3")
        endif()
        if(MSVC)
            list(APPEND _s2_opts "/clang:-mfma" "/clang:-ffp-contract=on")
        else()
            list(APPEND _s2_opts "-mfma" "-ffp-contract=on")
        endif()
        set_source_files_properties(${SYNTH2_SEL_TUS} PROPERTIES COMPILE_OPTIONS "${_s2_opts}")
        list(LENGTH SYNTH2_SEL_TUS SYNTH2_MFMA_TU)
    endif()
    message(STATUS "synth2_mfma_tu=${SYNTH2_MFMA_TU}")
    endif()
endif()

# app.rc carries the icon, the version block and the manifest, and needs a
# resource compiler. Listing it as a source on a host that has none is not a
# link error, it is a "no rule to make" for a file nothing can consume.
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
    target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/app.rc")
endif()

target_include_directories(${PROJECT_NAME} PRIVATE
    "${RECOMP_DIR}"                            # the generated ppu_recomp.h
    "${PS3RECOMP_DIR}/include"
    "${PS3RECOMP_DIR}/runtime/ppu"
    "${PS3RECOMP_DIR}/runtime/spu"
    "${PS3RECOMP_DIR}/runtime/memory"
    "${PS3RECOMP_DIR}/runtime/syscalls"
    "${PS3RECOMP_DIR}/runtime/platform"        # win32_compat.h and friends
    "${PS3RECOMP_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(${PROJECT_NAME} PRIVATE
    ps3recomp_runtime
)

# Android: liblog (__android_log_print) and libandroid; 16 KB pages (Android 15+ devices may run with
# them, and Play requires it); no undefined symbols left for the loader to find at run time.
if(ANDROID)
    find_package(SDL2 REQUIRED)   # android_main.cpp: SDL_AndroidGetExternalStoragePath
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2 android log)
    target_link_options(${PROJECT_NAME} PRIVATE
        -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,--exclude-libs,ALL)
endif()

# The runtime is C++, and on Apple also Objective-C. Letting CMake infer the
# link language from the generated C would leave the C++ standard library out.
set_target_properties(${PROJECT_NAME} PROPERTIES LINKER_LANGUAGE CXX)

# Windows system import libraries. dbghelp symbolizes crash-handler addresses
# against the PDB, user32 and gdi32 are what the backend's window and its GDI
# present are made of, and winmm is timeBeginPeriod. None of the four names
# anything a POSIX linker can find; the D3D12 backend's own imports come in
# through the #pragma comment(lib) in libs/video/rsx_d3d12_backend.c.
# Under UWP all four are desktop-only and are replaced by WindowsApp.lib (the
# AppContainer umbrella: CoreWindow/CoreApplication C++/WinRT, the ...FromApp
# memory/file APIs, COM). dbghelp symbolization is unavailable in-app (see
# win32_backtrace.h); user32/gdi32 windows and winmm timers are not used.
if(WIN32)
    if(PS3RECOMP_UWP)
        target_link_libraries(${PROJECT_NAME} PRIVATE WindowsApp)
        # Store CRT, not desktop CRT. With /MD the linker resolves vcruntime and
        # msvcrt from the library path; the desktop lib dir yields VCRUNTIME140.dll,
        # which an AppContainer cannot load (the title dies before wWinMain with
        # no logs). The MSVC store lib dir is searched first, so /MD binds to
        # VCRUNTIME140_APP.dll / VCRUNTIME140_1_APP.dll instead. The CI sets
        # PS3RECOMP_VC_STORE_LIBDIR and fails if that dir is missing its libs.
        if(PS3RECOMP_VC_STORE_LIBDIR)
            target_link_directories(${PROJECT_NAME} BEFORE PRIVATE "${PS3RECOMP_VC_STORE_LIBDIR}")
        else()
            message(WARNING "PS3RECOMP_UWP: PS3RECOMP_VC_STORE_LIBDIR is unset; the exe will link the desktop CRT and will not load on Xbox.")
        endif()
        # kernel32.lib is the desktop import library. WindowsApp.lib is the UWP
        # umbrella that provides the same API surface, so keep the desktop one out.
        target_link_options(${PROJECT_NAME} PRIVATE "/NODEFAULTLIB:kernel32.lib")
    else()
        target_link_libraries(${PROJECT_NAME} PRIVATE
            dbghelp
            user32
            gdi32
            winmm
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Compiler-specific flags
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${PROJECT_NAME} PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -fno-strict-aliasing
        # The lift spells PPC arithmetic as signed C arithmetic, which must wrap;
        # without this, clang exploits overflow UB (e.g. folds "x*x < 0" to false).
        -fwrapv
        # The target-wide -O1 the SPU note above relies on, for a build whose
        # configuration sets no optimisation level (no CMAKE_BUILD_TYPE, or one
        # CMake has no defaults for). Without it every lifted PPU TU compiled at
        # -O0: each static inline helper (ppc_rlw64, vmx_w, vm_read32_inl) is a
        # real call that spills to the stack, and those calls were most of the
        # PPU thread's profile. -O1 keeps the huge TUs' build time sane. Debug
        # and the optimised configurations keep their own levels.
        $<$<NOT:$<CONFIG:Debug,Release,RelWithDebInfo,MinSizeRel>>:-O1>
    )
elseif(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        /W3 /wd4100 /wd4244 /wd4267
        /Zc:__cplusplus         # report correct __cplusplus value
    )
    # ppu_recomp.h defines PPU_FENCE, the lowering of the guest's
    # sync/lwsync/eieio/isync, and in C that is <stdatomic.h>. The lifter
    # writes C++ by default, but --single-file writes ppu_recomp.c, and a
    # port that took it would not compile without this. clang-cl supports
    # C11 atomics natively (no flag needed); only MSVC needs the flag.
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${PROJECT_NAME} PRIVATE /experimental:c11atomics)
    endif()
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
endif()

# The lifted translation units are machine-generated and can run to hundreds of
# thousands of lines each, so they get their own flags:
#
#   - warnings off. They are about generated code and nobody will act on them,
#     and at this volume they bury the diagnostics that matter.
#   - no floating-point contraction. arm64 fuses a multiply and an add by
#     default; a PPC fmadd is spelt as one where the lifter means one.
#   - /bigobj on MSVC. A single lifted file routinely passes the 65,536-section
#     limit of the default object format.
# clang-cl (docs/NOTES.md fix 66): the lifted PPU code also gets SSE4.1 (and with DS_AVX2, AVX2 +
# FMA), so ppu_vmx.h's fast paths inline instead of being out-of-line target() calls and fma() /
# trunc() / nearbyint() become single instructions (same results) -- and no stack cookies.
# -ffp-contract=off is required with -mfma: clang would otherwise fuse a multiply and an add the
# PPC code does separately (different rounding).
set(DS_PPU_SIMD "")
if(MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(DS_PPU_SIMD ";-msse4.1;/GS-;/clang:-ffp-contract=off")
    if(DS_AVX2)
        set(DS_PPU_SIMD "${DS_PPU_SIMD};-mavx2;-mfma")
    endif()
    # UWP baseline (DS_UWP_ISA_FLAGS, above): RECOMP_SOURCES and the -O2 unit loop
    # both read DS_PPU_SIMD, so this is the one place it reaches every lifted PPU TU.
    set(DS_PPU_SIMD "${DS_PPU_SIMD};${DS_UWP_ISA_FLAGS}")
    # No errno from libm calls in the lifted PPU code (upstream fix 324). Once, never duplicated.
    if(NOT "/clang:-fno-math-errno" IN_LIST DS_PPU_SIMD)
        set(DS_PPU_SIMD "${DS_PPU_SIMD};/clang:-fno-math-errno")
    endif()
endif()
# The native Linux build on x86-64 (clang driver): the same fix 66 flags, spelt for it. Its
# non-MSVC COMPILE_OPTIONS below already carry -ffp-contract=off, which -mfma needs.
if(NOT MSVC AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(DS_PPU_SIMD ";-msse4.1;-fno-stack-protector")
    if(DS_AVX2)
        set(DS_PPU_SIMD "${DS_PPU_SIMD};-mavx2;-mfma")
    endif()
endif()
# Round 37: LLVM and frame-pointer flags for the lifted PPU units (RECOMP_SOURCES only; SPU_SOURCES, the synth2
# TUs and -ffp-contract=off are not touched). capture-tracking-max-uses-to-explore lets LLVM's capture analysis
# look past 20 uses of a pointer, which the huge lifted functions need before they can keep a value in a register.
# -fomit-frame-pointer frees rbp. Clang-cl takes the driver's -mllvm as /clang:-mllvm; the value follows as its own
# argument. Appended here, after the Linux reset above, so every lifted unit gets it (O1 and O2 alike).
set(DS_PPU_LLVM_OPT "")
if(MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    list(APPEND DS_PPU_LLVM_OPT /clang:-mllvm /clang:-capture-tracking-max-uses-to-explore=4096
         /clang:-fomit-frame-pointer)
elseif(NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    list(APPEND DS_PPU_LLVM_OPT -mllvm -capture-tracking-max-uses-to-explore=4096 -fomit-frame-pointer)
elseif(NOT MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    list(APPEND DS_PPU_LLVM_OPT -fomit-frame-pointer)
endif()
if(DS_PPU_LLVM_OPT)
    set(DS_PPU_SIMD "${DS_PPU_SIMD};${DS_PPU_LLVM_OPT}")
endif()
if(MSVC)
    set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "/w;/bigobj${DS_PPU_SIMD}")
else()
    set_source_files_properties(${RECOMP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-w;-ffp-contract=off${DS_PPU_SIMD}")
endif()

# DS_PPU_ALL_O2 (Round 34): every lifted PPU unit at -O2, not only DS_PPU_O2_UNITS. On by default for UWP, where the
# game runs at -O1 otherwise (Series S: only 11 of ~140 units are -O2, and HighGraphics, main, ChrInsManThread,
# ChrProxyThreadMan and Havok stay -O1). Same COMPILE_OPTIONS pattern as the block below. SPU_SOURCES, synth2 and
# DS_UWP_ISA_FLAGS are not touched. OFF keeps the DS_PPU_O2_UNITS behaviour exactly.
# DS_PPU_ALL_O3 (Round 74): every lifted PPU unit at -O3 on UWP, the hot DS_PPU_O2_UNITS included. It supersedes
# DS_PPU_ALL_O2 (the -O2 block is skipped while it is ON). The same COMPILE_OPTIONS pattern, with -ffp-contract=off and
# DS_PPU_SIMD kept. OFF keeps the DS_PPU_ALL_O2 / DS_PPU_O2_UNITS path exactly.
option(DS_PPU_ALL_O3 "Build all lifted PPU units at -O3" ${PS3RECOMP_UWP})
message(STATUS "DS_PPU_ALL_O3=${DS_PPU_ALL_O3}")
option(DS_PPU_ALL_O2 "Build all lifted PPU units at -O2" ${PS3RECOMP_UWP})
message(STATUS "DS_PPU_ALL_O2=${DS_PPU_ALL_O2}")
if(DS_PPU_ALL_O3)
    if(MSVC)
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_OPTIONS "/w;/bigobj${DS_PPU_SIMD};-O3")
    else()
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-ffp-contract=off${DS_PPU_SIMD};-O3")
    endif()
elseif(DS_PPU_ALL_O2)
    if(MSVC)
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_OPTIONS "/w;/bigobj${DS_PPU_SIMD};-O2")
    else()
        set_source_files_properties(${RECOMP_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-ffp-contract=off${DS_PPU_SIMD};-O2")
    endif()
endif()

# The lifted PPU units HighGraphics spends ~90% of its lifted-code time in
# (Boletarian Palace stack samples, NOTES fix 36) get -O2 (the last -O wins);
# the rest stay at the target-wide -O1 so a full build stays affordable. Has to
# come after the block above, which replaces each file's options.
set(DS_PPU_O2_UNITS 013 014 015 016 040 056 061 074 075 116 126 CACHE STRING
    "ppu_recomp_NNN.cpp units built at -O2")
# With DS_PPU_ALL_O3 ON these units stay at -O3 (the loop must not downgrade them to -O2).
if(DS_PPU_ALL_O3)
    set(DS_PPU_UNIT_OPT -O3)
else()
    set(DS_PPU_UNIT_OPT -O2)
endif()
foreach(u IN LISTS DS_PPU_O2_UNITS)
    if(MSVC)
        set_source_files_properties("${RECOMP_DIR}/ppu_recomp_${u}.cpp" PROPERTIES COMPILE_OPTIONS "/w;/bigobj${DS_PPU_SIMD};${DS_PPU_UNIT_OPT}")
    else()
        set_source_files_properties("${RECOMP_DIR}/ppu_recomp_${u}.cpp" PROPERTIES COMPILE_OPTIONS "-w;-ffp-contract=off${DS_PPU_SIMD};${DS_PPU_UNIT_OPT}")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# DemonsSoulsLauncher.exe (launcher/): the settings window, copied next to
# PLAY.bat. Windows hosts only (also with DS_XWIN=1): Linux plays through
# linux/play.sh.
# ---------------------------------------------------------------------------
if(WIN32 AND CMAKE_HOST_WIN32 AND NOT PS3RECOMP_UWP)
    add_subdirectory(launcher)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin LIBRARY DESTINATION lib)

# ---------------------------------------------------------------------------
# The window launcher (macOS)
# ---------------------------------------------------------------------------
# A title that replaces its executable (sys_game_process_exitspawn, done by a
# port as an exec) loses its window with the old process image. The launcher
# holds the window for the whole session instead: it runs the port with
# PS3RECOMP_HOST_SURFACES set, the Metal backend renders into IOSurfaces it
# shares (libs/video/rsx_host_surface.h), and the image an exec brings up
# attaches to the same window again. One Objective-C file and no runtime
# library, so it builds in seconds:
#
#   ./MyGameRecomp_window [--title T] [--size WxH] -- ./MyGameRecomp <args>
if(APPLE)
    enable_language(OBJC)
    add_executable(${PROJECT_NAME}_window "${PS3RECOMP_DIR}/tools/host_window/host_window.m")
    target_include_directories(${PROJECT_NAME}_window PRIVATE "${PS3RECOMP_DIR}/libs/video")
    target_compile_definitions(${PROJECT_NAME}_window PRIVATE HOST_WINDOW_TITLE="${PROJECT_NAME}")
    target_compile_options(${PROJECT_NAME}_window PRIVATE -fobjc-arc -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(${PROJECT_NAME}_window PRIVATE
        "-framework AppKit" "-framework Metal" "-framework QuartzCore" "-framework IOSurface")
    install(TARGETS ${PROJECT_NAME}_window RUNTIME DESTINATION bin)
endif()
