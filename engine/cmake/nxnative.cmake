# nx_game(<title> GEN <gen dir> OUT <exe dir> RUNDIR <run dir> MODULES_C <modules.c>
#         LL <chunk.ll@O2> ... C <file.c@O1> ...)
#
# Called by the generated build/<title>/gen/game.cmake. LL: IR chunks relative to GEN, each with its -O level; each
# compiles in two steps: its C fallbacks (<chunk>_t.c) to bitcode, then the IR with that bitcode linked in before
# optimization (always_inline thunks: they inline like native code). C: whole functions kept in C, and the
# address tables (relative to GEN). The executable is <OUT>/<title>(.exe); on Windows its run folder gets the runtime DLLs.
# SIMD_OUTLINE: the FP / SIMD out-of-line paths (runtime64/simd_fp_slow.h) are only declared, the runtime has them once
# (simd_slow.c) - changing them rebuilds one file, not every chunk
set(NX_GEN_FLAGS -march=${NX_MARCH} -fno-strict-aliasing -I${NX_ROOT}/runtime64 -w -DSIMD_OUTLINE)
if(WIN32)
    list(APPEND NX_GEN_FLAGS -fms-runtime-lib=dll)
endif()
# The IR step's own flags. The greedy register allocator's region splitting is capped (LLVM's default budget is 10000):
# a chunk dense in inlined SIMD fallbacks (botw main_234) spent 97 of its 137 s of codegen in it; at 1000 it compiles
# in 68 s and its code is 9% smaller, and an ordinary chunk (main_137) takes the same time and differs by 0.2%.
set(NX_IR_FLAGS -mllvm -grow-region-complexity-budget=1000)
# pipeline/objcache.py: every compile of a game through a content-addressed cache (build/objcache, shared by all games
# and sessions): an object compiled before from the same inputs is copied back instead of compiled again
set(NX_OBJCACHE ${NX_PYTHON} -I ${NX_ROOT}/pipeline/objcache.py)

function(nx_game name)
    cmake_parse_arguments(G "" "GEN;OUT;RUNDIR;MODULES_C" "LL;C" ${ARGN})
    set(objdir ${CMAKE_BINARY_DIR}/games/${name})
    set(objs)
    set(gen_hdrs ${NX_ROOT}/runtime64/cpu.h ${NX_ROOT}/runtime64/simd.h ${NX_ROOT}/runtime64/simd_fp.h)
    foreach(e ${G_LL})
        string(REGEX REPLACE "@.*$" "" rel "${e}")
        string(REGEX REPLACE "^.*@" "" opt "${e}")
        string(REGEX REPLACE "\\.ll$" "" stem "${rel}")
        string(REPLACE "/" "_" flat "${stem}")
        set(ll ${G_GEN}/${rel})
        set(tc ${G_GEN}/${stem}_t.c)
        set(bc ${objdir}/${flat}_t.bc)
        set(obj ${objdir}/${flat}.o)
        # the chunks lowered for a huge function (build.py BIG_INSNS) go through pipeline/ircc.py: if clang crashes on one
        # (LLVM 18's greedy register allocator on lm3's f_7000046030) it compiles once more with the basic allocator
        set(wrap)
        set(slow)  # (Apple clang never finishes this module with its machine scheduler on)
        if(rel MATCHES "sdk_012")
            set(slow -mllvm -enable-misched=false)
        endif()
        if(opt STREQUAL "O1" OR opt STREQUAL "O0")
            set(wrap ${NX_PYTHON} ${NX_ROOT}/pipeline/ircc.py)
        endif()
        add_custom_command(
            OUTPUT ${obj}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${objdir}
            COMMAND ${NX_OBJCACHE} ${CMAKE_C_COMPILER} -c -emit-llvm -O2 ${NX_GEN_FLAGS} ${tc} -o ${bc}
            COMMAND ${NX_OBJCACHE} ${wrap} ${CMAKE_C_COMPILER} -c -${opt} -march=${NX_MARCH} -Wno-override-module ${slow} ${NX_IR_FLAGS} ${ll}
                    -Xclang -mlink-builtin-bitcode -Xclang ${bc} -o ${obj}
            DEPENDS ${ll} ${tc} ${gen_hdrs}
            COMMENT "IR ${name}/${rel} (-${opt})" VERBATIM)
        set_source_files_properties(${obj} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
        list(APPEND objs ${obj})
    endforeach()
    set(csrc)
    foreach(e ${G_C})  # (<file.c>@<-O level>; a plain <file.c> is -O1)
        string(REGEX REPLACE "@.*$" "" c "${e}")
        set(opt O1)
        if(e MATCHES "@")
            string(REGEX REPLACE "^.*@" "" opt "${e}")
        endif()
        list(APPEND csrc ${G_GEN}/${c})
        set_source_files_properties(${G_GEN}/${c} PROPERTIES COMPILE_OPTIONS "-${opt};-w;-Wno-return-type")
    endforeach()
    add_executable(${name} ${G_MODULES_C} ${csrc} ${objs} $<TARGET_OBJECTS:nxrt>)
    target_link_libraries(${name} PRIVATE nxrt_flags ${NX_LIBS} ${NX_CLANG_BUILTINS})
    if(WIN32)
        target_link_libraries(${name} PRIVATE user32 gdi32 shell32 advapi32 ole32 winmm)
        target_link_options(${name} PRIVATE -fuse-ld=lld -Wl,/debug)  # (the PDB: the CPU sampler, nx.py run --prof, names guest functions from it)
    endif()
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${G_OUT} OUTPUT_NAME ${name}_priv
                                             C_COMPILER_LAUNCHER "${NX_OBJCACHE}")  # (the whole-function C files)
    add_custom_command(TARGET ${name} POST_BUILD COMMAND ${CMAKE_COMMAND} -E make_directory ${G_RUNDIR} VERBATIM)
    if(NX_RT_DLLS)  # (Windows: the runtime DLLs; elsewhere the shared libraries are found where they are installed)
        add_custom_command(TARGET ${name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${NX_RT_DLLS} ${G_RUNDIR}
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${NX_RT_DLLS} ${G_OUT}  # (next to the exe: double-click, nxhub)
            VERBATIM)
    endif()
endfunction()

# nx_game_nce(<target> OUT <exe dir> RUNDIR <run dir> SOURCES <modules.c> <nce_images.c> <embed.S>
#             IMAGES <module.patched.bin> ... LINK_FLAGS <flag> ...)
#
# The NCE backend (Apple arm64): no recompiled code, the game's rewritten modules embedded (pipeline/nce.py
# generates the call, build/<title>/nce/game.cmake). Links nxrt_nce.
function(nx_game_nce name)
    cmake_parse_arguments(G "" "OUT;RUNDIR" "SOURCES;IMAGES;LINK_FLAGS" ${ARGN})
    foreach(s ${G_SOURCES})
        if(s MATCHES "\\.S$")
            set_source_files_properties(${s} PROPERTIES OBJECT_DEPENDS "${G_IMAGES}")
        endif()
    endforeach()
    add_executable(${name} ${G_SOURCES} $<TARGET_OBJECTS:nxrt_nce>)
    target_link_libraries(${name} PRIVATE nxrt_flags ${NX_LIBS})
    target_compile_definitions(${name} PRIVATE NX_CPU_NCE)
    target_link_options(${name} PRIVATE ${G_LINK_FLAGS})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${G_OUT} OUTPUT_NAME ${name})
    add_custom_command(TARGET ${name} POST_BUILD COMMAND ${CMAKE_COMMAND} -E make_directory ${G_RUNDIR} VERBATIM)
endfunction()
