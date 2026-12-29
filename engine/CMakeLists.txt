# nxnative: the shared runtime (nxrt, compiled once) and one executable per generated game.
#
#   cmake --preset default            (Ninja + clang; see CMakePresets.json)
#   cmake --build build/cmake --target fe3h
#
# Games appear here once `python nx.py gen <title>` has written build/<title>/gen/game.cmake (nx.py build does
# both). The compiler must be clang: the game code is LLVM IR, and the runtime and the C fallbacks use clang's GNU C
# extensions (__int128, musttail, vector types, __builtin_elementwise_*).
cmake_minimum_required(VERSION 3.25)
project(nxnative C CXX)

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "nxnative needs clang/clang++ (got ${CMAKE_C_COMPILER_ID}): -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++")
endif()
if(CMAKE_C_SIMULATE_ID STREQUAL "MSVC" AND CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    message(FATAL_ERROR "use clang's GNU-style driver (clang.exe), not clang-cl")
endif()

set(NX_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
# iOS (docs/IOS.md): a tree of its own, build/cmake-ios (python nx.py ios <title> lib): the NCE runtime only, as a
# static library for the app, linked against build/ios/deps (tools/ios/deps.py)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(NX_IOS ON)
endif()
# host ISA level for the runtime and the game code (pipeline/config.py MARCH has the same default)
if(NX_IOS OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
    set(NX_MARCH "armv8.4-a" CACHE STRING "host ISA level for the runtime and the game code")
else()
    set(NX_MARCH "x86-64-v3" CACHE STRING "host ISA level for the runtime and the game code")
endif()
# where the libraries come from (SDL3, Vulkan, glslc, libvpx, libvorbis, zstd): vcpkg on Windows, Homebrew on macOS (or
# any prefix with include/ lib/ bin/: -DNX_VCPKG_INSTALLED=<prefix>). VMA: the copy in third_party/vma.
if(WIN32)
    set(NX_VCPKG_INSTALLED "$ENV{VCPKG_ROOT}/installed/x64-windows" CACHE PATH "vcpkg installed tree (SDL3, Vulkan, glslc, VMA, libvpx, libvorbis, zstd)")
    if(NOT EXISTS "${NX_VCPKG_INSTALLED}/include/SDL3")
        set(NX_VCPKG_INSTALLED "D:/Programs/vcpkg/installed/x64-windows" CACHE PATH "" FORCE)
    endif()
    set(NX_GLSLC_DIR ${NX_VCPKG_INSTALLED}/tools/shaderc)
    set(NX_VULKAN_LIB vulkan-1)
else()
    if(NX_IOS)
        set(NX_VCPKG_INSTALLED "${NX_ROOT}/build/ios/deps/prefix" CACHE PATH "library prefix (tools/ios/deps.py)")
    elseif(DEFINED ENV{NX_PREFIX})
        set(NX_VCPKG_INSTALLED "$ENV{NX_PREFIX}" CACHE PATH "library prefix")
    elseif(APPLE AND EXISTS /opt/homebrew/include/SDL3)
        set(NX_VCPKG_INSTALLED "/opt/homebrew" CACHE PATH "library prefix (Homebrew)")
    elseif(NOT APPLE AND NOT EXISTS /usr/local/include/SDL3 AND EXISTS /usr/include/SDL3)
        set(NX_VCPKG_INSTALLED "/usr" CACHE PATH "library prefix (the distribution's packages)")
    else()
        set(NX_VCPKG_INSTALLED "/usr/local" CACHE PATH "library prefix")
    endif()
    set(NX_GLSLC_DIR ${NX_VCPKG_INSTALLED}/bin)
    set(NX_VULKAN_LIB vulkan)
endif()
# only the prefix (vcpkg, Homebrew, iOS deps); on Linux the prefix first, then the system's own paths (a distribution's
# packages in /usr/lib/<multiarch>, a library built by hand - SDL3 on Ubuntu 24.04 - in /usr/local)
if(WIN32 OR APPLE)
    set(NX_FIND_SCOPE NO_DEFAULT_PATH)
else()
    set(NX_FIND_SCOPE)
endif()
# the graphics backend: Metal on Apple (nvn/metal, Objective-C), Vulkan elsewhere (nvn/vulkan)
if(APPLE)
    set(NX_GFX metal)
    enable_language(OBJC)
    set(NX_VULKAN_LIB)
else()
    set(NX_GFX vulkan)
endif()
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
set(NX_PYTHON "${Python3_EXECUTABLE}" CACHE FILEPATH "Python for the generators")
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)

include(cmake/nxnative.cmake)

# ---- generated inputs of the runtime
set(NX_INC ${CMAKE_BINARY_DIR}/inc)
add_custom_command(
    OUTPUT ${NX_ROOT}/runtime64/nvn/nvn_sigs.h
    COMMAND ${NX_PYTHON} -I ${NX_ROOT}/tools/nvn_sigs.py
    DEPENDS ${NX_ROOT}/runtime64/nvn/nvn_sigs.txt ${NX_ROOT}/tools/nvn_sigs.py
    COMMENT "NVN signatures" VERBATIM)
# the runtime's own shaders (present, post passes, clears), compiled at build time: the runtime has no GLSL compiler
# (NVN shaders are translated by tools/nxshader: ahead of time, pipeline/shaders.py, and as the fallback)
# (Metal: its few built-in shaders are MSL source in nvn/metal/device.m, compiled when the runtime starts)
if(NX_GFX STREQUAL vulkan)
    file(GLOB NX_BUILTIN_GLSL CONFIGURE_DEPENDS ${NX_ROOT}/runtime64/nvn/vulkan/builtin/*.glsl)
    find_program(NX_GLSLC glslc PATHS ${NX_GLSLC_DIR} ${NX_FIND_SCOPE} REQUIRED)
    add_custom_command(
        OUTPUT ${NX_INC}/builtin_spv.inc
        COMMAND ${NX_PYTHON} -I ${NX_ROOT}/tools/builtin_spv.py ${NX_GLSLC} ${NX_ROOT}/runtime64/nvn/vulkan/builtin
                ${NX_ROOT}/third_party/smaa ${NX_INC}/builtin_spv.inc
        DEPENDS ${NX_BUILTIN_GLSL} ${NX_ROOT}/third_party/smaa/SMAA.hlsl ${NX_ROOT}/tools/builtin_spv.py
        COMMENT "built-in shaders" VERBATIM)
    add_custom_target(nxrt_generated DEPENDS ${NX_ROOT}/runtime64/nvn/nvn_sigs.h ${NX_INC}/builtin_spv.inc)
else()
    add_custom_target(nxrt_generated DEPENDS ${NX_ROOT}/runtime64/nvn/nvn_sigs.h)
endif()

# ---- nxrt: kernel, IPC, services, HLE, NVN -> Vulkan / Metal, SDL3 window (an OBJECT library: services register
# themselves through linker sections, so every object must be linked, not picked from an archive)
set(NX_RT_DIRS . services services/audio_fx hle nvn nvn/${NX_GFX})
# the front end (runtime64/front.h): UIKit on iOS, SDL3 on the desktop (its window for Metal in front/sdl/metal)
if(NX_IOS)
    list(APPEND NX_RT_DIRS front/ios)
elseif(NX_GFX STREQUAL metal)
    list(APPEND NX_RT_DIRS front/sdl front/sdl/metal)
else()
    list(APPEND NX_RT_DIRS front/sdl)
endif()
set(NX_RT_SOURCES)
foreach(d ${NX_RT_DIRS})
    file(GLOB s CONFIGURE_DEPENDS ${NX_ROOT}/runtime64/${d}/*.c ${NX_ROOT}/runtime64/${d}/*.cpp ${NX_ROOT}/runtime64/${d}/*.m)
    list(APPEND NX_RT_SOURCES ${s})
endforeach()
add_library(nxrt_flags INTERFACE)
target_include_directories(nxrt_flags INTERFACE
    ${NX_ROOT}/runtime64 ${NX_VCPKG_INSTALLED}/include ${NX_INC} ${NX_ROOT}/third_party/smaa/Textures)
if(WIN32)  # (pthread.h / unistd.h on Win32)
    target_include_directories(nxrt_flags INTERFACE ${NX_ROOT}/runtime64/compat)
endif()
if(NX_GFX STREQUAL vulkan)
    target_include_directories(nxrt_flags INTERFACE ${NX_ROOT}/third_party/vma/include)  # (after vcpkg's: same header)
endif()
if(NX_IOS)
    target_compile_definitions(nxrt_flags INTERFACE NX_FRONT_IOS)
endif()
if(APPLE AND NOT NX_IOS)  # (Metal's shader fallback needs spirv-cross: runtime64/nvn/metal/xlate_msl.cpp)
    find_library(NX_LIB_SPIRV_CROSS spirv-cross-c-shared PATHS ${NX_VCPKG_INSTALLED}/lib)
endif()
if(APPLE AND NOT NX_LIB_SPIRV_CROSS)
    target_compile_definitions(nxrt_flags INTERFACE NX_NO_XLATE)
endif()
# the FP / SIMD out-of-line paths only declared, as in the generated chunks (cmake/nxnative.cmake): runtime64/simd_slow.c
# has the one copy, and a change to them (simd_fp_slow.h) rebuilds that file alone
target_compile_definitions(nxrt_flags INTERFACE SIMD_OUTLINE)
target_compile_options(nxrt_flags INTERFACE
    -march=${NX_MARCH} -fno-strict-aliasing -D_CRT_SECURE_NO_WARNINGS -D_CRT_NONSTDC_NO_DEPRECATE -g
    $<$<COMPILE_LANGUAGE:C>:-O2 -std=gnu11 -Wall -Wno-unused-label -Wno-unused-variable -Wno-unused-function>
    $<$<COMPILE_LANGUAGE:OBJC>:-O2 -std=gnu11 -fno-objc-arc -Wall -Wno-unused-variable -Wno-unused-function>
    $<$<COMPILE_LANGUAGE:CXX>:-O2 -std=c++17 -D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH -D__builtin_verbose_trap\(a,b\)=__builtin_trap\(\) -w>)
if(NOT NX_IOS)  # (the IR backend: not on iOS)
    add_library(nxrt OBJECT ${NX_RT_SOURCES})
    target_link_libraries(nxrt PRIVATE nxrt_flags)
    add_dependencies(nxrt nxrt_generated)
endif()

# ---- nxrt_nce: the same runtime for the NCE backend (Apple arm64: the game's own code runs natively, rewritten
# offline by tools/nce/patch_nso.py and embedded; runtime64/cpu_nce, pipeline/nce.py, docs/IOS.md)
# (iOS: a static library; the app links it whole, -force_load: services register through linker sections)
if(NX_IOS OR (APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$"))
    enable_language(ASM)
    file(GLOB NX_NCE_SOURCES CONFIGURE_DEPENDS ${NX_ROOT}/runtime64/cpu_nce/*.c ${NX_ROOT}/runtime64/cpu_nce/*.S)
    if(NX_IOS)
        add_library(nxrt_nce STATIC ${NX_RT_SOURCES} ${NX_NCE_SOURCES})
        set(NX_IOS_LIB_DIR "${NX_ROOT}/build/ios/lib" CACHE PATH "where libnxrt_nce.a goes (the simulator's tree: build/ios-sim/lib)")
        set_target_properties(nxrt_nce PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${NX_IOS_LIB_DIR})
    else()
        add_library(nxrt_nce OBJECT ${NX_RT_SOURCES} ${NX_NCE_SOURCES})
    endif()
    target_link_libraries(nxrt_nce PRIVATE nxrt_flags)
    target_compile_definitions(nxrt_nce PRIVATE NX_CPU_NCE)
    add_dependencies(nxrt_nce nxrt_generated)
    set(NX_HAVE_NCE ON)
endif()

# libraries the runtime links (vcpkg)
set(NX_LIBS)
set(NX_FRONT_LIB SDL3)
if(NX_IOS)
    set(NX_FRONT_LIB)  # (UIKit, AVFAudio: system frameworks)
endif()
foreach(l ${NX_FRONT_LIB} ${NX_VULKAN_LIB} vpx vorbis ogg zstd)  # (zstd: texture packs' .dds.zst)
    find_library(NX_LIB_${l} NAMES ${l} PATHS ${NX_VCPKG_INSTALLED}/lib ${NX_VCPKG_INSTALLED}/lib/${CMAKE_LIBRARY_ARCHITECTURE} ${NX_FIND_SCOPE} NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    list(APPEND NX_LIBS ${NX_LIB_${l}})
endforeach()
# OpenH264 (optional: vcpkg openh264 / Homebrew openh264): H.264 movies (runtime64/hle/movie64.c; Mario Kart 8 Deluxe)
find_library(NX_LIB_openh264 NAMES openh264 PATHS ${NX_VCPKG_INSTALLED}/lib ${NX_VCPKG_INSTALLED}/lib/${CMAKE_LIBRARY_ARCHITECTURE} ${NX_FIND_SCOPE} NO_CMAKE_FIND_ROOT_PATH)
set(NX_MOVIE_DEFS)
if(NX_LIB_openh264)
    list(APPEND NX_LIBS ${NX_LIB_openh264})
    list(APPEND NX_MOVIE_DEFS NX_HAVE_OPENH264=1)
endif()
# FAAD2 (optional: vcpkg faad2 / Homebrew faad2): AAC soundtracks of MP4 movies (movie64.c; Darksiders II)
find_library(NX_LIB_faad NAMES faad PATHS ${NX_VCPKG_INSTALLED}/lib ${NX_VCPKG_INSTALLED}/lib/${CMAKE_LIBRARY_ARCHITECTURE} ${NX_FIND_SCOPE} NO_CMAKE_FIND_ROOT_PATH)
if(NX_LIB_faad)
    list(APPEND NX_LIBS ${NX_LIB_faad})
    list(APPEND NX_MOVIE_DEFS NX_HAVE_FAAD=1)
endif()
# dav1d (optional: vcpkg dav1d / Homebrew dav1d): AV1 movies (runtime64/hle/movie2_64.c; Fire Emblem: Fortune's Weave)
find_library(NX_LIB_dav1d NAMES dav1d PATHS ${NX_VCPKG_INSTALLED}/lib ${NX_VCPKG_INSTALLED}/lib/${CMAKE_LIBRARY_ARCHITECTURE} ${NX_FIND_SCOPE} NO_CMAKE_FIND_ROOT_PATH)
if(NX_LIB_dav1d)
    list(APPEND NX_LIBS ${NX_LIB_dav1d})
    set_source_files_properties(${NX_ROOT}/runtime64/hle/movie2_64.c PROPERTIES COMPILE_DEFINITIONS NX_HAVE_DAV1D=1)
endif()
if(NX_MOVIE_DEFS)  # (on that one file only: a definition for every compile would rebuild every game's objects)
    set_source_files_properties(${NX_ROOT}/runtime64/hle/movie64.c PROPERTIES COMPILE_DEFINITIONS "${NX_MOVIE_DEFS}")
endif()
if(NX_IOS)
    list(APPEND NX_LIBS "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework UIKit"
         "-framework AudioToolbox" "-framework AVFAudio" "-framework GameController")
elseif(APPLE)
    list(APPEND NX_LIBS "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework AppKit" "-framework IOSurface")
endif()
# ---- nxshader: the shader translator (tools/nxshader: eden's shader_recompiler and nxnative's front end; the library
# and nxxlate, the offline tool). Built once, in the shared tools' tree (build/hub/cmake: pipeline/build.py tools()),
# into build/hub/nxshader; a game's tree links the library from there instead of compiling eden again.
set(NX_SHADER_DIR ${NX_ROOT}/build/hub/nxshader)
if(NOT NX_IOS)
    if(NX_GAME)
        add_library(nxshader STATIC IMPORTED)
        set_target_properties(nxshader PROPERTIES
            IMPORTED_LOCATION ${NX_SHADER_DIR}/${CMAKE_STATIC_LIBRARY_PREFIX}nxshader${CMAKE_STATIC_LIBRARY_SUFFIX})
    else()
        add_subdirectory(tools/nxshader)
        set_target_properties(nxshader nxxlate PROPERTIES ARCHIVE_OUTPUT_DIRECTORY ${NX_SHADER_DIR}
                                                          RUNTIME_OUTPUT_DIRECTORY ${NX_SHADER_DIR})
    endif()
    if(NOT APPLE OR NX_LIB_SPIRV_CROSS)  # (the fallback: see NX_NO_XLATE)
        list(APPEND NX_LIBS nxshader ${NX_LIB_SPIRV_CROSS})
    endif()
endif()
file(GLOB NX_CLANG_BUILTINS "${CMAKE_C_COMPILER}/../../lib/clang/*/lib/windows/clang_rt.builtins-x86_64.lib")
set(NX_RT_DLLS)
foreach(d SDL3.dll vulkan-1.dll vorbis.dll ogg.dll zstd.dll openh264-7.dll faad-2.dll dav1d.dll opus.dll)  # (opus: hwopus64.c loads it)
    if(EXISTS ${NX_VCPKG_INSTALLED}/bin/${d})
        list(APPEND NX_RT_DLLS ${NX_VCPKG_INSTALLED}/bin/${d})
    endif()
endforeach()

# Real DLSS (optional: the NVIDIA DLSS SDK, github.com/NVIDIA/DLSS, cloned into build/sdk/DLSS; runtime64/nvn/vulkan/ngx_vk.cpp)
set(NX_NGX_SDK ${NX_ROOT}/build/sdk/DLSS)
if(WIN32 AND EXISTS ${NX_NGX_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib)
    list(APPEND NX_LIBS ${NX_NGX_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib)
    list(APPEND NX_RT_DLLS ${NX_NGX_SDK}/lib/Windows_x86_64/rel/nvngx_dlss.dll)
    set_source_files_properties(${NX_ROOT}/runtime64/nvn/vulkan/ngx_vk.cpp PROPERTIES COMPILE_DEFINITIONS NX_HAVE_NGX=1
                                COMPILE_OPTIONS "-I${NX_NGX_SDK}/include")
endif()

# ---- games: each build/<title>/gen/game.cmake calls nx_game() (cmake/nxnative.cmake); the iOS tree builds none
set(NX_GAME_FILES)
set(NX_NCE_GAME_FILES)
if(NX_IOS)
    return()
endif()
# A game's own CMake tree (build/game_<title>/cmake, -DNX_GAME=<title>) takes only that game; the shared tools' tree
# (build/hub/cmake) takes none, so another game's stale files can never break it.
if(NX_GAME)
    set(NX_GAME_FILES ${NX_ROOT}/build/game_${NX_GAME}/gen/game.cmake)
endif()
foreach(g ${NX_GAME_FILES})
    include(${g} OPTIONAL)  # (not generated: a direct (NCE) build only)
endforeach()
if(NX_HAVE_NCE)  # (build/<title>/nce/game.cmake: pipeline/nce.py, nx_game_nce())
    file(GLOB NX_NCE_GAME_FILES CONFIGURE_DEPENDS ${NX_ROOT}/build/game_${NX_GAME}/nce/game.cmake)
    foreach(g ${NX_NCE_GAME_FILES})
        include(${g})
    endforeach()
endif()

# The engine with no game in it: a prepared game's folder is read at start (runtime64/cpu_nce/pack/pack.c; nce.engine)
if(NX_HAVE_NCE AND NOT NX_IOS AND NOT NX_GAME AND EXISTS ${NX_ROOT}/build/engine/marked.c)
    add_executable(koi_engine EXCLUDE_FROM_ALL ${NX_ROOT}/runtime64/cpu_nce/pack/pack.c ${NX_ROOT}/build/engine/marked.c
                   $<TARGET_OBJECTS:nxrt_nce>)
    target_link_libraries(koi_engine PRIVATE nxrt_flags ${NX_LIBS})
    target_compile_definitions(koi_engine PRIVATE NX_CPU_NCE)
    set_target_properties(koi_engine PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${NX_ROOT}/build/engine)
endif()

# Windows: the same, for games translated to its processor (pipeline/ir.py): exports.def is what their code calls
if(WIN32 AND EXISTS ${NX_ROOT}/build/engine/exports.def)
    add_executable(koi_engine EXCLUDE_FROM_ALL ${NX_ROOT}/runtime64/cpu_nce/pack/pack.c ${NX_ROOT}/build/engine/exports.def $<TARGET_OBJECTS:nxrt>)
    target_link_libraries(koi_engine PRIVATE nxrt_flags ${NX_LIBS} ${NX_CLANG_BUILTINS} user32 gdi32 shell32 advapi32 ole32 winmm)
    # (LINKER_TYPE: CMake takes lld with clang, and vcpkg's libvpx is made for Microsoft's linker alone)
    set_target_properties(koi_engine PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${NX_ROOT}/build/engine ARCHIVE_OUTPUT_DIRECTORY ${NX_ROOT}/build/engine
                                                ENABLE_EXPORTS ON LINKER_TYPE MSVC)
endif()
