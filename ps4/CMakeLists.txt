cmake_minimum_required(VERSION 3.20)
project(retri_ps4 C CXX ASM)
set(RETRI_PS4_VERSION "development" CACHE STRING "Version of the PS4 package")

# Profile-guided optimization of the Vulkan renderer (runtime/nvn/vulkan/*.c, rqueue.c). The game's generated C is
# never instrumented: it is the same for every build and the renderer is where a PS4 frame is spent.
#   off      the shipping build (no profile flags)
#   generate instrumented renderer for a training run (writes .profraw where LLVM_PROFILE_FILE says)
#   use      the renderer built with the profile from ps4/pgo/README.md
set(PS4_PGO "off" CACHE STRING "Profile-guided optimization of the Vulkan renderer: off, generate or use")
set(PS4_PGO_PROFILE "${CMAKE_CURRENT_LIST_DIR}/pgo/render.profdata" CACHE FILEPATH
    "Profile (.profdata) read by PS4_PGO=use")

set(PS4_KIT_NETFS OFF CACHE BOOL "" FORCE)
include($ENV{HOME}/ps4-kit/ps4-kit.cmake)

# Patch ps4-link.x to keep ReTri's ELF registration sections (hle_impls, resets, services)
# inside .data so PS4's ELF loader initializes them and defines __start_* / __stop_* symbols.
file(READ "${PS4_LINK_SCRIPT}" _ld_txt)
if (NOT _ld_txt MATCHES "__start_hle_impls")
    string(REPLACE "*(.data .data.*)"
        "*(.data .data.*); . = ALIGN(8); PROVIDE(__start_hle_impls = .); KEEP(*(hle_impls)); PROVIDE(__stop_hle_impls = .); . = ALIGN(8); PROVIDE(__start_resets = .); KEEP(*(resets)); PROVIDE(__stop_resets = .); . = ALIGN(8); PROVIDE(__start_services = .); KEEP(*(services)); PROVIDE(__stop_services = .);"
        _ld_txt "${_ld_txt}")
    file(WRITE "${PS4_LINK_SCRIPT}" "${_ld_txt}")
endif ()

set(RETRI_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(GEN_DIR "${RETRI_ROOT}/generated-ps4" CACHE PATH "Generated C code directory")
set(IMGUI_DIR "${RETRI_ROOT}/third_party/imgui")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RETRI_INCLUDES "${CMAKE_CURRENT_BINARY_DIR}/retri-includes")
set(RETRI_INCLUDE_FILES
    "${RETRI_INCLUDES}/hle_symbols.inc"
    "${RETRI_INCLUDES}/shader_variants.inc"
    "${RETRI_INCLUDES}/shader_variants_other.inc"
    "${RETRI_INCLUDES}/smaa_hlsl.inc")
add_custom_command(OUTPUT ${RETRI_INCLUDE_FILES}
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/make-includes.py" "${RETRI_INCLUDES}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/make-includes.py"
            "${RETRI_ROOT}/runtime/hle/hle_symbols.txt"
            "${RETRI_ROOT}/runtime/nvn/shader_variants.txt"
            "${RETRI_ROOT}/runtime/nvn/shader_variants_eow.txt"
            "${RETRI_ROOT}/third_party/smaa/SMAA.hlsl"
    VERBATIM)
add_custom_target(retri_ps4_includes DEPENDS ${RETRI_INCLUDE_FILES})


# ---- Recompiled game code (static library, -march=btver2)
file(GLOB GEN_MAIN_SRC "${GEN_DIR}/main/*.c")
file(GLOB GEN_SDK_SRC  "${GEN_DIR}/sdk/*.c")
if (NOT GEN_MAIN_SRC OR NOT GEN_SDK_SRC)
    message(FATAL_ERROR "No generated C files found in ${GEN_DIR}/main or ${GEN_DIR}/sdk")
endif ()
add_library(eowgame_ps4 STATIC ${GEN_MAIN_SRC} ${GEN_SDK_SRC} "${RETRI_ROOT}/tools/gamelib_entry.c")
target_include_directories(eowgame_ps4 PRIVATE "${RETRI_ROOT}/runtime")
target_compile_definitions(eowgame_ps4 PRIVATE LARECOMP_DYN_BASE GAMELIB_ID="ps4-static"
    SHADER_TRANSLATOR_ID="ps4-v1")
option(RETRI_PS4_GUEST_O2 "Compile the recompiled PS4 game code at -O2 for performance testing" OFF)
target_compile_options(eowgame_ps4 PRIVATE
    "$<$<BOOL:${RETRI_PS4_GUEST_O2}>:-O2>"
    "$<$<NOT:$<BOOL:${RETRI_PS4_GUEST_O2}>>:-O1>"
    -g0 -fno-strict-aliasing -Wno-return-type -Wno-unused-label
    -fvisibility=hidden -mllvm -disable-licm-promotion -Wno-format)

# Function-entry profiling adds a volatile load and a cold call site to every guest function.
# Keep the option for profiling builds; the normal PS4 build's smaller functions fit better in Jaguar's cache.
option(RETRI_PS4_FNPROF "Instrument guest function entries for LARECOMP_FNPROF" OFF)
if(NOT RETRI_PS4_FNPROF)
    target_compile_definitions(eowgame_ps4 PRIVATE LARECOMP_NO_FNPROF)
endif()

# ---- Runtime sources
file(GLOB RT_C_TOP      "${RETRI_ROOT}/runtime/*.c")
file(GLOB RT_CPP_TOP    "${RETRI_ROOT}/runtime/*.cpp")
file(GLOB RT_HLE        "${RETRI_ROOT}/runtime/hle/*.c")
file(GLOB RT_SERVICES   "${RETRI_ROOT}/runtime/services/*.c")
file(GLOB RT_NVN        "${RETRI_ROOT}/runtime/nvn/*.c")
file(GLOB RT_MAXWELL    "${RETRI_ROOT}/runtime/nvn/maxwell/*.c")
file(GLOB RT_VK_C       "${RETRI_ROOT}/runtime/nvn/vulkan/*.c")
file(GLOB RT_VK_CPP     "${RETRI_ROOT}/runtime/nvn/vulkan/*.cpp")
file(GLOB RT_GEN_CPP    "${RETRI_ROOT}/runtime/gen/*.cpp")
file(GLOB UI_MM         "${RETRI_ROOT}/runtime/ui/*.mm" "${RETRI_ROOT}/runtime/ui/mobile/*.mm")

list(FILTER RT_C_TOP   EXCLUDE REGEX "/(zipfile|iosexport)\\.c$")
list(FILTER RT_VK_C    EXCLUDE REGEX "/android_driver\\.c$")
list(FILTER RT_GEN_CPP EXCLUDE REGEX "/cli\\.cpp$")
list(FILTER UI_MM      EXCLUDE REGEX "/ios_export_ui\\.mm$")

set_source_files_properties(${UI_MM} PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-x;c++")

set(IMGUI_SRC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/imgui_impl_sdl3_ps4.cpp")

set(MONO_SRC
    "${RETRI_ROOT}/third_party/monocypher/monocypher.c"
    "${RETRI_ROOT}/third_party/monocypher/monocypher-ed25519.c")

add_executable(retri_ps4
    ${RT_C_TOP} ${RT_CPP_TOP}
    ${RT_HLE}
    ${RT_SERVICES}
    ${RT_NVN} ${RT_MAXWELL} ${RT_VK_C} ${RT_VK_CPP}
    ${RT_GEN_CPP}
    ${UI_MM}
    ${IMGUI_SRC}
    ${MONO_SRC}
    "${RETRI_ROOT}/runtime/platform/ps4.c"
    "${CMAKE_CURRENT_LIST_DIR}/fma_ps4.c"
    "${CMAKE_CURRENT_LIST_DIR}/ps4_sdl3_shim.c"
    "${PS4_SYSROOT}/include/volk.c")

add_dependencies(retri_ps4 retri_ps4_includes)

# ---- PGO of the renderer
# The flags go on these translation units only. exec.c is already in RT_VK_C.
set(PS4_PGO_SOURCES ${RT_VK_C} ${RT_VK_CPP} "${RETRI_ROOT}/runtime/nvn/rqueue.c")
if (PS4_PGO STREQUAL "off")
    message(STATUS "PS4 PGO: off (shipping renderer flags)")
elseif (PS4_PGO STREQUAL "generate")
    set_property(SOURCE ${PS4_PGO_SOURCES} APPEND PROPERTY COMPILE_OPTIONS -fprofile-generate)
    # the exit hook that writes the profile before the test path's _exit (runtime/nvn/vulkan/device.c)
    set_property(SOURCE ${PS4_PGO_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS LARECOMP_PROFILE_EXIT)
    # The freebsd12-elf target has no libclang_rt.profile: the host clang's x86-64 one is plain C over
    # open/write/getenv/atexit, which the kit's libc provides and wraps.
    execute_process(COMMAND "${CMAKE_C_COMPILER}" --print-resource-dir
        OUTPUT_VARIABLE _retri_rt_dir OUTPUT_STRIP_TRAILING_WHITESPACE)
    file(GLOB _retri_rt "${_retri_rt_dir}/lib/linux/libclang_rt.profile-x86_64.a")
    if (NOT _retri_rt)
        message(FATAL_ERROR "PS4_PGO=generate needs the host clang's ${_retri_rt_dir}/lib/linux/libclang_rt.profile-x86_64.a")
    endif ()
    list(GET _retri_rt 0 _retri_rt)
    target_link_libraries(retri_ps4 PRIVATE "${_retri_rt}")
    target_sources(retri_ps4 PRIVATE "${CMAKE_CURRENT_LIST_DIR}/profile_rt_shims.c")
    # the counters' section alone references nothing: the runtime's constructor (which registers the atexit
    # writer) is only pulled in by its dummy symbol, as clang's own driver does with -u__llvm_profile_runtime
    target_link_options(retri_ps4 PRIVATE "-u__llvm_profile_runtime")
    message(STATUS "PS4 PGO: generate (instrumented renderer; write LLVM_PROFILE_FILE, merge with llvm-profdata)")
elseif (PS4_PGO STREQUAL "use")
    if (NOT EXISTS "${PS4_PGO_PROFILE}")
        message(FATAL_ERROR "PS4_PGO=use: no profile at ${PS4_PGO_PROFILE} (make one with ps4/pgo-train.sh)")
    endif ()
    file(SIZE "${PS4_PGO_PROFILE}" _retri_prof_size)
    set_property(SOURCE ${PS4_PGO_SOURCES} APPEND PROPERTY COMPILE_OPTIONS
        "-fprofile-use=${PS4_PGO_PROFILE}"
        # functions whose control flow differs from the training build (the __ORBIS__ blocks the native twin
        # doesn't compile, a changed source) are simply left without a profile
        -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled)
    message(STATUS "PS4 PGO: use ${PS4_PGO_PROFILE} (${_retri_prof_size} bytes, renderer only)")
else ()
    message(FATAL_ERROR "PS4_PGO must be off, generate or use (got '${PS4_PGO}')")
endif ()

option(RETRI_PS4_CONTIGUOUS_VERTEX_HEAP "Test in-place vertex and index bindings across heap chunks" OFF)
if(RETRI_PS4_CONTIGUOUS_VERTEX_HEAP)
    set_property(SOURCE
        "${RETRI_ROOT}/runtime/platform/ps4.c" "${RETRI_ROOT}/runtime/nvn/vulkan/exec.c"
        APPEND PROPERTY COMPILE_DEFINITIONS RETRI_PS4_CONTIGUOUS_VERTEX_HEAP)
endif()

option(RETRI_PS4_INDEXED_VERTEX_PREFIX "Test direct bindings for bounded indexed vertex streams" OFF)
if(RETRI_PS4_INDEXED_VERTEX_PREFIX)
    set_property(SOURCE "${RETRI_ROOT}/runtime/nvn/vulkan/exec.c" APPEND PROPERTY
        COMPILE_DEFINITIONS RETRI_PS4_INDEXED_VERTEX_PREFIX)
endif()

set_property(SOURCE "${RETRI_ROOT}/runtime/platform/ps4.c" APPEND PROPERTY
    COMPILE_DEFINITIONS RETRI_PS4_PACKAGE_VERSION="${RETRI_PS4_VERSION}")

option(RETRI_PS4_RENDER_PROFILE "Enable detailed Vulkan profiling for a diagnostic package" OFF)
if(RETRI_PS4_RENDER_PROFILE)
    set_property(SOURCE "${RETRI_ROOT}/runtime/platform/ps4.c" APPEND PROPERTY
        COMPILE_DEFINITIONS RETRI_PS4_RENDER_PROFILE)
endif()

target_include_directories(retri_ps4 PRIVATE
    "${RETRI_ROOT}/runtime"
    "${RETRI_ROOT}/third_party"
    "${RETRI_ROOT}/third_party/smaa/Textures"
    "${RETRI_INCLUDES}"
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
    "${PS4_KIT_DIR}/runtime"
    "${PS4_KIT_DIR}/gpu")
target_include_directories(retri_ps4 SYSTEM PRIVATE "${PS4_SYSROOT}/include")

target_compile_definitions(retri_ps4 PRIVATE
    LARECOMP_DYN_BASE
    LARECOMP_IOSEXPORT=0
    GAMELIB_ID="ps4-static"
    IMGUI_IMPL_VULKAN_USE_VOLK
    VMA_STATIC_VULKAN_FUNCTIONS=0
    VMA_DYNAMIC_VULKAN_FUNCTIONS=1)

target_compile_options(retri_ps4 PRIVATE
    -O2 -Wno-format -Wno-unused-function -Wno-deprecated-declarations
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>)

target_link_libraries(retri_ps4 PRIVATE
    eowgame_ps4
    "${PS4_SYSROOT}/lib/libshaderc_combined.a"
    "${PS4_SYSROOT}/lib/libavformat.a"
    "${PS4_SYSROOT}/lib/libavcodec.a"
    "${PS4_SYSROOT}/lib/libswscale.a"
    "${PS4_SYSROOT}/lib/libswresample.a"
    "${PS4_SYSROOT}/lib/libavutil.a"
    -lScePad -lSceAudioOut -lSceMbus -lSceUserService -lSceSysmodule)

ps4_kit_link_mesa(retri_ps4)
ps4_kit_app(retri_ps4)
