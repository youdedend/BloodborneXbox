# SPDX-License-Identifier: GPL-3.0-or-later
# The console application: x64, WindowsStore, clang-cl, Game mode.
#
# Two rules shape this file.
#
# 1. The toolchain is clang-cl, because bbhost calls guest code through
#    __attribute__((sysv_abi)) function pointers and MSVC has no equivalent. The
#    SDL3-uwp dependency is the one thing built with MSVC (/ZW), once, by
#    xbox/scripts/build-deps.ps1: its C API is the boundary, so the two
#    toolchains meet at a C ABI, which they can.
# 2. /STACK:8388608,65536. Test-project committed 16 MiB per OS thread
#    (/STACK:16777216,16777216) and 82 threads cost ~1.28 GiB of the 5,120 MiB
#    before the game ran. 8 MiB with a 64 KiB commit granularity is the lesson.

cmake_minimum_required(VERSION 3.28)
project(bbxbox LANGUAGES C CXX)

# --- the CRT is static, because the console's loader runs first ---------------
#
# The packaged app was installed on a Series X, launched, and left LocalState
# empty: it died before wWinMain with 0xC0000135 (STATUS_DLL_NOT_FOUND). A DLL
# CRT is exactly that failure - bbxbox.exe imports VCRUNTIME140_APP.dll and
# MSVCP140_APP.dll from the Microsoft.VCLibs framework package, and a sideload
# that does not get that framework deployed cannot start the image at all. There
# is no code of ours to log it, because none of ours has run.
#
# /MT removes the question. Nothing of ours is a DLL import any more: the CRT is
# in the image, and what is left in the import table is the system's libraries
# and the two DLLs the package carries. VCLibs stays a dependency regardless -
# SDL3.dll is built /MD + /ZW and needs vccorlib140_app/msvcp140_app from it -
# but SDL3.dll is *in* the package, so its absence cannot be a loader failure.
#
# CMP0091 is what makes CMAKE_MSVC_RUNTIME_LIBRARY mean anything in the first
# place; it is NEW by default at 3.28 and is set here so a future
# `cmake_minimum_required` cannot quietly move it back.
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING
    "the console build links the static CRT; see the comment above")
if(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
    message(FATAL_ERROR
        "CMAKE_MSVC_RUNTIME_LIBRARY is '${CMAKE_MSVC_RUNTIME_LIBRARY}'.\n"
        "The console build links the static CRT (/MT): with the DLL CRT the loader fails\n"
        "on VCRUNTIME140_APP.dll before wWinMain, which is what a Series X did. Drop the\n"
        "override, and see xbox/scripts/check-imports.ps1 for the audit that enforces it.")
endif()
message(STATUS "runtime library: ${CMAKE_MSVC_RUNTIME_LIBRARY} (the CRT is in the image)")

if(NOT CMAKE_SYSTEM_NAME STREQUAL "WindowsStore")
    message(FATAL_ERROR "xbox/ must be configured with -DCMAKE_SYSTEM_NAME=WindowsStore")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "bbxbox is x64 only")
endif()

set(BBX_SDL3_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../build-deps/prefix/sdl3" CACHE PATH
    "SDL3-uwp prefix produced by xbox/scripts/build-deps.ps1")
set(BBX_LIBUWP_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../build-deps/prefix/libuwp" CACHE PATH
    "libuwp prefix produced by xbox/scripts/build-deps.ps1")

if(NOT EXISTS "${BBX_SDL3_PREFIX}/include/SDL3/SDL.h")
    message(FATAL_ERROR
        "SDL3-uwp is not in ${BBX_SDL3_PREFIX}.\n"
        "Run: pwsh xbox/scripts/build-deps.ps1 (it builds SDL3-uwp once, into build-deps/prefix).")
endif()

set(BBX_DXC_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/../build-deps/prefix/dxc" CACHE PATH
    "DXC from xbox/scripts/build-deps.ps1; used at build time only, never shipped")

# --- shaders: DXIL at build time, zero compiler at run time -------------------
# The console app cannot carry a shader compiler: dxcompiler.dll imports
# CreateFileW / LoadLibraryA / MapViewOfFile, which the AppContainer refuses, so
# LoadPackagedLibrary on it is a coin flip. Every fixed pass is therefore compiled
# here - at the shader model the console supports, with -WX - and embedded as
# bytes. A shader a console cannot run cannot be built into the package, and a
# broken shader fails CI instead of failing on the TV.
set(BBX_DXC "${BBX_DXC_PREFIX}/dxc.exe")
if(NOT EXISTS "${BBX_DXC}")
    message(FATAL_ERROR
        "dxc.exe is not in ${BBX_DXC_PREFIX}.\n"
        "Run: pwsh xbox/scripts/build-deps.ps1 (it downloads DXC v1.9.2609 into build-deps/prefix/dxc).")
endif()

set(BBX_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${BBX_SHADER_DIR}")
find_program(BBX_PWSH NAMES pwsh powershell)
if(NOT BBX_PWSH)
    message(FATAL_ERROR "pwsh or powershell is required to run dxc (see xbox/scripts/dxc-run.ps1)")
endif()
set_property(GLOBAL PROPERTY BBX_SHADER_OUTPUTS "")
set_property(GLOBAL PROPERTY BBX_SHADER_PAIRS "")

function(bbx_shader symbol entry profile source)
    set(out "${BBX_SHADER_DIR}/${symbol}.dxil")
    add_custom_command(OUTPUT "${out}"
        COMMAND "${BBX_PWSH}" -NoProfile -ExecutionPolicy Bypass
                -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/dxc-run.ps1"
                -Dxc "${BBX_DXC}" -Out "${out}"
                -Profile "${profile}" -Entry "${entry}"
                -Source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source}"
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/dxc-run.ps1"
        COMMENT "dxc: ${source} -E ${entry} -T ${profile} -WX"
        VERBATIM)
    # No -enable-16bit-types: the console has no native 16-bit ALU (guard: SM 6.2
    # 16-bit types are lowered, and DXC's own lowering is what adds the helper
    # lane work). No ResourceDescriptorHeap: SM 6.6 is not there.
    get_property(outputs GLOBAL PROPERTY BBX_SHADER_OUTPUTS)
    set_property(GLOBAL PROPERTY BBX_SHADER_OUTPUTS ${outputs} "${out}")
    get_property(pairs GLOBAL PROPERTY BBX_SHADER_PAIRS)
    set_property(GLOBAL PROPERTY BBX_SHADER_PAIRS "${pairs}" "${symbol}=${out}")
endfunction()

# Keep this list in step with bbx_shaders.h's Manifest(); tools/local_precheck.sh
# compares the two.
bbx_shader(PresentVs PresentVs vs_6_4 present.hlsl)
bbx_shader(PresentPs PresentPs ps_6_4 present.hlsl)
bbx_shader(OverlayVs OverlayVs vs_6_4 overlay.hlsl)
bbx_shader(OverlayPs OverlayPs ps_6_4 overlay.hlsl)
bbx_shader(UntileCs UntileCs cs_6_4 untile.hlsl)
bbx_shader(SelftestCs SelftestCs cs_6_4 stream_selftest.hlsl)

get_property(BBX_SHADER_OUTPUTS GLOBAL PROPERTY BBX_SHADER_OUTPUTS)
get_property(BBX_SHADER_PAIRS GLOBAL PROPERTY BBX_SHADER_PAIRS)
set(BBX_SHADER_HEADER "${BBX_SHADER_DIR}/bbx_shaders_generated.h")
# The symbol/file pairs go through a file, not -DPAIRS=a;b: a semicolon-separated
# value in a -D argument is a CMake list, and a list of Windows paths that a
# generator may or may not quote is a bug waiting for a runner. A file has one
# meaning everywhere.
set(BBX_SHADER_PAIRS_FILE "${BBX_SHADER_DIR}/pairs.txt")
file(WRITE "${BBX_SHADER_PAIRS_FILE}" "")
foreach(pair IN LISTS BBX_SHADER_PAIRS)
    if(pair STREQUAL "")
        continue()
    endif()
    file(APPEND "${BBX_SHADER_PAIRS_FILE}" "${pair}\n")
endforeach()
add_custom_command(OUTPUT "${BBX_SHADER_HEADER}"
    COMMAND "${CMAKE_COMMAND}"
            "-DOUT=${BBX_SHADER_HEADER}"
            "-DPAIRS_FILE=${BBX_SHADER_PAIRS_FILE}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/embed_shaders.cmake"
    DEPENDS ${BBX_SHADER_OUTPUTS}
            "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/embed_shaders.cmake"
    COMMENT "embedding DXIL into bbx_shaders_generated.h"
    VERBATIM)
add_custom_target(bbx_shaders ALL DEPENDS "${BBX_SHADER_HEADER}")

# bbhost: vendored at upstream/bbhost, pinned, and compiled here (see
# cmake/bbhost.cmake). The guest core and the host stream hooks join as P1 lands.
option(BBX_BBHOST "compile the vendored bbhost sources" ON)
if(BBX_BBHOST)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/bbhost.cmake")
endif()

# The D3D12 console backend: the device, its swapchain and the error/log bridge.
# They include <d3d12.h>, so they are console-only, and they are compiled here
# (not merely listed) so CI type-checks and links them on every push.
set(BBX_D3D12_SOURCES
    ../src/host/d3d12/bbx_d3d12.cpp
    ../src/host/d3d12/bbx_budget.cpp
    ../src/host/d3d12/device.cpp
    ../src/host/d3d12/swapchain.cpp
    ../src/host/d3d12/pipeline.cpp
    ../src/host/d3d12/replay.cpp
    ../src/host/d3d12/bbx_psocache.cpp
    ../src/host/d3d12/bbx_cache.cpp
    ../src/host/d3d12/bbx_shader_cache.cpp
    ../src/host/d3d12/bbx_stream.cpp
    ../src/host/d3d12/bbx_untile.cpp
    ../src/host/d3d12/bbx_scanout.cpp
    ../src/host/d3d12/bbx_barriers.cpp
    ../src/host/d3d12/bbx_guest_mem.cpp
    # The resource table: the program's own instructions say which user SGPR holds
    # the pointer (platform/guest_compute.cpp logs it per program).
    ../src/host/d3d12/bbx_guest_vsharp.cpp
    ../src/host/d3d12/bbx_guest_path.cpp
    # The bake's binding assignment beside the cache, and the decision that turns
    # one plan into a descriptor (5B-2b): both are portable core files, and the
    # dispatch reads the first and writes from the second.
    ../src/host/d3d12/bbx_path_table.cpp
    ../src/host/d3d12/bbx_guest_binding.cpp
    # The draw's identity, decoded from the guest's own registers: the graphics
    # half's first step (host_gpu_d3d12.cpp's host_gpu_draw reads it).
    ../src/host/d3d12/bbx_guest_draw.cpp
    ../src/host/d3d12/bbx_guest_root.cpp
    ../src/host/d3d12/bbx_shader_bake.cpp
    # The GPU progress watch: the state machine that decides whether a console
    # may present (device.cpp, swapchain.cpp and replay.cpp all read it).
    ../src/host/d3d12/bbx_gpu_watch.cpp
    platform/guest_compute.cpp
    platform/guest_graphics.cpp
)

set(BBX_APP_SOURCES
    platform/main.cpp
    platform/log.cpp
    platform/storage.cpp
    platform/host_fs_uwp.cpp
    platform/guest_windows.cpp
    platform/guest_memory.cpp
    platform/memory_selftest.cpp
    platform/dump.cpp
    platform/ini_file.cpp
    platform/launcher.cpp
    platform/ux.cpp
    platform/display.cpp
    platform/display_winrt.cpp
    platform/protocol_uri.cpp
    platform/hud.cpp
    platform/boot_guard.cpp
    platform/wifi_log_page.cpp
    platform/wifi_log_server.cpp
    platform/d3d12_session.cpp
    platform/shaders.cpp
    platform/shader_baker.cpp
    # The one translation unit that includes bbhost's own host headers and
    # answers them on the console's behalf (see the file's head comment).
    platform/bbhost_bridge.cpp
    ${BBX_D3D12_SOURCES}
)

add_executable(bbxbox WIN32 ${BBX_APP_SOURCES})
set_target_properties(bbxbox PROPERTIES OUTPUT_NAME "bbxbox")

add_dependencies(bbxbox bbx_shaders)

target_include_directories(bbxbox PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "${BBX_SHADER_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../upstream/bbhost/src"
    "${BBX_SDL3_PREFIX}/include"
    # The winpthreads shim's header, for the boot self-test.
    "${CMAKE_CURRENT_SOURCE_DIR}/winpthreads_shim"
)

# The portable core and the platform model are compiled into the app; the D3D12
# backend objects join from P2 on.
target_sources(bbxbox PRIVATE
    # bbhost's virtual-memory layer: the guest's fixed windows are reserved
    # through it at startup (platform/guest_windows.cpp), and under BBX_UWP its
    # three entry points are the AppContainer's own.
    # (`core/host_fs_common.cpp` and `core/win_vm.cpp` used to be listed here
    # too; they are members of `bbhost_guest`, which is now linked below, so
    # listing them again would be a duplicate definition.)
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_format.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_barriers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_budget.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_cache.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_shader_cache.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_quarantine.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_precompile.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_descriptors.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_present.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_stream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_untile.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/d3d12/bbx_scanout.cpp"
    # A dumped eboot is a fake SELF, and the guest's loader (core/elf.cpp) asks
    # this file to unwrap it: the previous reader rejected it with "decrypt SELF
    # first", which sent the player looking for a step that does not exist.
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/core/bbx_self.cpp"
    # The first-chance handler's rules (xbox/platform/log.cpp calls them): the
    # console run at 954a97c died of the handler re-entering itself, and these are
    # the same functions the host tests hold to.
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/core/bbx_fault_filter.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/host/core/bbx_redzone.cpp"
)

target_compile_features(bbxbox PRIVATE cxx_std_20)

# The bridge answers three hundred declarations copied from bbhost's headers; a
# default that does not compile should cost one run, not one run per error.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(platform/bbhost_bridge.cpp PROPERTIES
        COMPILE_OPTIONS "-ferror-limit=0;-Wno-unused-parameter")
    # The unwrapper names the fields it parses; without zlib (the app does not
    # ask for it) the compressed-entry constants are read by no one.
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/../src/host/core/bbx_self.cpp"
        PROPERTIES COMPILE_OPTIONS "-Wno-unused-const-variable")
endif()
target_compile_definitions(bbxbox PRIVATE
    BBX_UWP=1
    BBX_HAVE_ZLIB=1
    # windows.h's min/max macros versus std::min/std::max in the same file.
    NOMINMAX
    WINAPI_FAMILY=WINAPI_FAMILY_APP
    # 0x0A00 is Windows 10. `0x10` is a *version*, not a header constant: with it
    # the SDK compiles out everything newer than NT 3.x and GetTickCount64,
    # AddVectoredExceptionHandler and friends vanish.
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=NTDDI_WIN10_19H1
    # The CRT's fopen/strncpy deprecation warnings are noise on a console build
    # where those calls are the correct ones.
    _CRT_SECURE_NO_WARNINGS
    SDL_MAIN_HANDLED=1
)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # System V ABI for guest calls, the lesson that forces clang-cl at all.
    # /WX only on the port's own TUs: upstream's code is built with /W3 and its
    # warnings are not this port's to fix.
    target_compile_options(bbxbox PRIVATE /EHsc /W4 /WX /permissive- /Zc:__cplusplus
        # Xbox Series X|S runs custom AMD Zen 2 silicon (AVX2, FMA, BMI2); tune
        # instruction scheduling and enable per-global COMDAT folding (/Gw) for
        # /OPT:REF /OPT:ICF without ThinLTO so bbxbox.map archive checks remain intact.
        /arch:AVX2 /clang:-mtune=znver2 /Gw
        # C++/WinRT is written for MSVC's non-conforming two-phase lookup, which
        # is what -fdelayed-template-parsing restores for clang-cl.
        -fdelayed-template-parsing
        # ... and clang calls the flag deprecated in C++20; with /WX that is an
        # error, and C++/WinRT still needs the behaviour.
        -Wno-delayed-template-parsing-in-cxx20)
    target_link_options(bbxbox PRIVATE
        /STACK:8388608,65536
        /APPCONTAINER
        /HIGHENTROPYVA:NO
        /OPT:REF /OPT:ICF
        # The map is the evidence of what the binary contains: which archive
        # member every symbol came from. package.ps1 copies it beside the .appx,
        # `.github/workflows/ci.yml` greps the guest's symbols out of it, and
        # `xbox/scripts/symbolicate.py` turns a console stack into names with it.
        # It has always been *expected* - the artifact upload and the packaging
        # both name it - but the link never made one until now. Named
        # explicitly so the file cannot land in whatever directory the generator
        # happens to run the linker in.
        "/MAP:${CMAKE_CURRENT_BINARY_DIR}/bbxbox.map")
else()
    message(WARNING "Building the console app with ${CMAKE_CXX_COMPILER_ID}: guest thunks need clang-cl")
    target_link_options(bbxbox PRIVATE /STACK:8388608,65536
        "/MAP:${CMAKE_CURRENT_BINARY_DIR}/bbxbox.map")
endif()

if(BBX_BBHOST)
    # The guest runtime, its host layer and the game's own code, linked into the
    # app: `main.cpp` boots the guest with them, and
    # `platform/bbhost_bridge.cpp` answers the host headers the archives call.
    #
    # The switch is ON. What had to be true first is the import audit: the
    # guest's translation units used `std::filesystem`, and MSVC's implementation
    # of it imports CreateFile2, FindFirstFileW/ExW, CreateDirectoryW and
    # MoveFileExW into every unit that includes the header - names a packaged
    # title may not import, and which are refused at run time on a granted dump
    # path even where they link. Those ten call sites now go through
    # `bbx::hostfs` instead (`xbox/platform/hostfs_extra.h` has the four shapes
    # they needed), and no compiled translation unit includes the header.
    #
    # lld-link resolves archives regardless of order, so these may name each
    # other's symbols freely - and it dead-strips an archive member no one
    # references, so `platform/bbhost_bridge.cpp` and `main.cpp`'s boot are what
    # pull the runtime in at all.
    #
    # The link is ON and CI builds it: a console build that *compiled* the guest
    # and did not link it packages an app whose StartGuest is the "not linked"
    # arm (`platform/bbhost_bridge.cpp`) - a launcher that boots nothing - and
    # nothing about that app looks broken until a player presses start. Turning
    # the link off is for renderer iteration, so it takes a second, explicit
    # switch rather than one forgotten `-D`:
    option(BBX_GUESTLESS "build the console app WITHOUT the guest runtime (renderer iteration only)" OFF)
    option(BBX_GUEST_LINK "link the guest runtime into the app and boot it" ON)
    if(NOT BBX_GUEST_LINK AND NOT BBX_GUESTLESS)
        message(FATAL_ERROR
            "BBX_GUEST_LINK=OFF packages a bbxbox.exe with no guest runtime in it.\n"
            "That is a renderer-iteration build, not something to install on a console: add\n"
            "  -DBBX_GUESTLESS=ON\n"
            "to say so, or drop -DBBX_GUEST_LINK=OFF to get the supported configuration.\n"
            "CI passes neither and checks the binary afterwards (.github/workflows/ci.yml,\n"
            "\"guest link evidence\").")
    endif()
    if(BBX_GUEST_LINK)
        target_link_libraries(bbxbox PRIVATE bbhost_gcn bbhost_guest bbhost_host bbhost_engine
            bbx_atrac9 bbx_monocypher ws2_32)
        target_compile_definitions(bbxbox PRIVATE BBX_GUEST_BOOT=1)
    else()
        target_link_libraries(bbxbox PRIVATE bbhost_gcn bbx_atrac9 bbx_monocypher ws2_32)
        # With the archives out of the link, the three TUs the app shares with
        # them are the app's own: the host-fs seam's shared half (the wrappers,
        # the path helpers and the boot self test), bbhost's virtual-memory layer
        # (the guest's fixed windows are reserved through it at startup), and the
        # winpthreads shim (the boot self test calls into it). With the link on,
        # all three arrive from the archives instead - two copies of either is a
        # duplicate definition.
        target_sources(bbxbox PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../upstream/bbhost/src/core/host_fs_common.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/../upstream/bbhost/src/core/win_vm.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/winpthreads_shim/winpthreads_shim.cpp")
    endif()
endif()


# The Store CRT. A console has vcruntime140_app.dll / msvcp140_app.dll and their
# siblings, not the desktop vcruntime140.dll: the *_app import libraries have to
# be named explicitly, and the desktop vcruntime140_1.lib (which supplies
# __CxxFrameHandler4) has to be refused, or the link picks it and the package
# fails import validation on the console.
#
# It is only reachable for a DLL-CRT build, and the guard at the top of this file
# refuses that configuration: with /MT (what ships) there is nothing to import,
# and linking vcruntime140_app.lib anyway would put VCRUNTIME140_APP.dll back
# into the import table - the failure this iteration exists to remove. So the
# block below is gated on the runtime library, and today it is documentation as
# much as code: what it knows about vcruntime140_1.lib and __CxxFrameHandler4 is
# the reason it is kept rather than deleted.
set(BBX_STORE_CRT_DIR "" CACHE PATH "the MSVC lib/x64/store directory (the Store CRT)")
if(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL" AND BBX_STORE_CRT_DIR AND EXISTS "${BBX_STORE_CRT_DIR}")
    # The directory goes first on the search path, so the store CRT wins over the
    # desktop one for every library name the CRT itself requests.
    target_link_directories(bbxbox BEFORE PRIVATE "${BBX_STORE_CRT_DIR}")
    target_compile_definitions(bbxbox PRIVATE _CRT_STDIO_ARBITRARY_WIDE_SPECIFIERS)
    # Toolchains differ: some name the store import libraries *_app.lib, others
    # keep the plain names and only the DLL they point at changes. Link the *_app
    # names when they exist, and refuse the desktop vcruntime140_1.lib, which
    # supplies __CxxFrameHandler4 but imports VCRUNTIME140_1.dll.
    foreach(name vcruntime140_app msvcp140_app vcruntime140_1_app)
        find_library(BBX_${name} ${name} PATHS "${BBX_STORE_CRT_DIR}" NO_DEFAULT_PATH)
    endforeach()
    if(BBX_vcruntime140_app AND BBX_msvcp140_app AND BBX_vcruntime140_1_app)
        target_link_libraries(bbxbox PRIVATE vcruntime140_app msvcp140_app vcruntime140_1_app)
        target_link_options(bbxbox PRIVATE /NODEFAULTLIB:vcruntime140_1.lib)
        message(STATUS "store CRT: linking the *_app import libraries")
    else()
        message(STATUS "store CRT: only the plain import-library names exist")
    endif()
elseif(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
    message(WARNING "BBX_STORE_CRT_DIR is not set; the link will import the desktop CRT")
else()
    message(STATUS "store CRT: not used, the CRT is linked statically (/MT)")
endif()

target_link_libraries(bbxbox PRIVATE
    "${BBX_SDL3_PREFIX}/lib/SDL3.lib"
    WindowsApp
    d3d12
    dxgi
    dxguid
    # No xaudio2: audio is SDL3's (which links XAudio2 itself). Importing it here
    # also asks for xaudio2_9.lib, which the SDK ships only for desktop targets.
)

# Debugging: the .map is what xbox/scripts/symbolicate.py resolves a console
# crash's module+RVA against.
# The EntryPoint export: see xbox/bbxbox.def and WINRT_GetActivationFactory.
if(MSVC OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_link_options(bbxbox PRIVATE "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/bbxbox.def")
endif()

# Bare /MAP: lld-link rejects the quoted CMake /MAP:"path" form ("cannot open
# ...: invalid argument"). Every driver here is clang-cl -> lld-link, and lld
# writes <image>.map beside the image, i.e. build/xbox/bbxbox.map, which is what
# package.ps1 and symbolicate.py expect.
target_link_options(bbxbox PRIVATE /MAP)
# Every unresolved symbol in one run, not the first twenty: the CI annotation is
# the port's only view of the link census (the job log is not reachable from a
# sandbox), and a link that names one symbol at a time costs a run each.
target_link_options(bbxbox PRIVATE /ERRORLIMIT:0)
if(MSVC)
    target_link_options(bbxbox PRIVATE /DEBUG /OPT:REF /OPT:ICF)
endif()

# The manifest, assets and DLLs are laid out by the packaging script; this keeps
# a plain build runnable for `make install`-style local checks.
install(TARGETS bbxbox RUNTIME DESTINATION .)
