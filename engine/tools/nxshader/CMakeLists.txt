# nxshader: the Maxwell shader translator (eden's shader_recompiler + sirit, third_party/eden, third_party/sirit) and
# nxnative's front end over it (nxshader.cpp: the C API in runtime64/nvn/xlate.h). One static library, linked by every
# game's runtime (the fallback: a stage the pak lacks is translated while the game runs), and nxxlate, the command
# line tool pipeline/shaders.py translates the pak with ahead of time. Both are the same code, so a stage translated
# ahead of time and one translated by the fallback are the same bytes.
#
# Built once, in the shared tools' tree (build/hub/cmake, pipeline/build.py tools()): a game's tree links the library
# from there (CMakeLists.txt NX_SHADER_LIB) instead of compiling eden again.
#
# Needs (header-only use): boost (container, intrusive, unordered), fmt (FMT_HEADER_ONLY), SPIRV-Headers - vcpkg on
# Windows (boost-container boost-intrusive boost-unordered fmt spirv-headers), Homebrew on macOS (boost fmt
# spirv-headers).
set(NXS_EDEN ${NX_ROOT}/third_party/eden/src)
set(NXS_SIRIT ${NX_ROOT}/third_party/sirit)
file(GLOB_RECURSE NXS_EDEN_SOURCES CONFIGURE_DEPENDS ${NXS_EDEN}/shader_recompiler/*.cpp)
file(GLOB NXS_SIRIT_SOURCES CONFIGURE_DEPENDS ${NXS_SIRIT}/src/*.cpp ${NXS_SIRIT}/src/instructions/*.cpp)

add_library(nxshader_flags INTERFACE)
target_include_directories(nxshader_flags INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/compat  # (common/logging.h, common/settings.h: nxnative's, before eden's tree)
    ${NXS_EDEN} ${NXS_SIRIT}/include ${NX_VCPKG_INSTALLED}/include ${NX_ROOT}/runtime64/nvn)
target_compile_definitions(nxshader_flags INTERFACE FMT_HEADER_ONLY BOOST_ALL_NO_LIB
    _ALLOW_COMPILER_AND_STL_VERSION_MISMATCH _CRT_SECURE_NO_WARNINGS)
target_compile_options(nxshader_flags INTERFACE -O2 -g -std=c++20 -w -march=${NX_MARCH})
if(WIN32)
    # (the MSVC STL now expects clang 20: what clang 18 lacks, as the runtime's C++ does it - CMakeLists.txt)
    target_compile_options(nxshader_flags INTERFACE "-D__builtin_verbose_trap(a,b)=__builtin_trap()"
        "-D__is_layout_compatible(a,b)=false" "-D__is_pointer_interconvertible_base_of(a,b)=false")
endif()

add_library(nxshader STATIC ${NXS_EDEN_SOURCES} ${NXS_SIRIT_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/nxshader.cpp ${CMAKE_CURRENT_SOURCE_DIR}/meshpatch.cpp)
target_include_directories(nxshader PRIVATE ${NXS_SIRIT}/src)
target_link_libraries(nxshader PRIVATE nxshader_flags)

add_executable(nxxlate ${CMAKE_CURRENT_SOURCE_DIR}/nxxlate.cpp)
target_link_libraries(nxxlate PRIVATE nxshader_flags nxshader)
if(WIN32)
    target_link_options(nxxlate PRIVATE -fuse-ld=lld -Wl,/debug)  # (the PDB: a stuck translation can be looked at)
endif()
