cmake_minimum_required(VERSION 3.22.1)
project(dw8recomp_android LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Target guard: Lenovo Legion Y700 Gen 5 (SM8850P, Oryon 2+6, Adreno 840) is strictly arm64-v8a
if(ANDROID AND NOT "${ANDROID_ABI}" STREQUAL "arm64-v8a")
    message(FATAL_ERROR "dw8-recomp Android only supports arm64-v8a (got: ${ANDROID_ABI})")
endif()

# Repository root relative to android/app/src/main/cpp
get_filename_component(DW8_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
set(DW8_RUNTIME_DIR       "${DW8_REPO_ROOT}/runtime")
set(DW8_THIRD_PARTY_DIR   "${DW8_REPO_ROOT}/third_party")
set(DW8_ANDROID_BUILD_DIR "${DW8_REPO_ROOT}/build/android_arm64")

set(DW8_LIFTED_ARCHIVE "${DW8_ANDROID_BUILD_DIR}/libdw8_lifted_arm64.a"
    CACHE FILEPATH "Prebuilt ARM64 archive of lifted DW8 functions")
set(DW8_SDL2_DIR "${DW8_ANDROID_BUILD_DIR}/sdl2"
    CACHE PATH "Prebuilt Android ARM64 SDL2 prefix (lib/libSDL2.so, include/SDL2)")
set(DW8_FAUDIO_LIB "${DW8_ANDROID_BUILD_DIR}/faudio/libFAudio.a"
    CACHE FILEPATH "Prebuilt Android ARM64 FAudio static library")
set(DW8_FAUDIO_INCLUDE_DIR "${DW8_THIRD_PARTY_DIR}/FAudio/include"
    CACHE PATH "FAudio public header directory")
set(DW8_FFMPEG_DIR "${DW8_ANDROID_BUILD_DIR}/ffmpeg"
    CACHE PATH "Prebuilt Android ARM64 FFmpeg prefix (lib/libavcodec.a, include/libavcodec)")

# Auto-detect prebuilt ARM64 middleware (SDL2, FAudio, FFmpeg)
set(_DW8_DEFAULT_SDL2 OFF)
if(EXISTS "${DW8_SDL2_DIR}/lib/libSDL2.so" AND EXISTS "${DW8_SDL2_DIR}/include/SDL2/SDL.h")
    set(_DW8_DEFAULT_SDL2 ON)
endif()

set(_DW8_DEFAULT_FAUDIO OFF)
if(EXISTS "${DW8_FAUDIO_LIB}" AND EXISTS "${DW8_FAUDIO_INCLUDE_DIR}/FAudio.h" AND _DW8_DEFAULT_SDL2)
    set(_DW8_DEFAULT_FAUDIO ON)
endif()

set(_DW8_DEFAULT_FFMPEG OFF)
if(EXISTS "${DW8_FFMPEG_DIR}/lib/libavcodec.a" AND EXISTS "${DW8_FFMPEG_DIR}/include/libavcodec/avcodec.h")
    set(_DW8_DEFAULT_FFMPEG ON)
endif()

option(DW8_ENABLE_SDL2         "Link Android ARM64 SDL2 (AAudio/Gamepad/WSI)" ${_DW8_DEFAULT_SDL2})
option(DW8_ENABLE_FAUDIO       "Link Android ARM64 FAudio XAudio2/XAPO backend (NEON)" ${_DW8_DEFAULT_FAUDIO})
option(DW8_ENABLE_FFMPEG       "Link Android ARM64 static FFmpeg decoder (WMV3/VC-1 + WMAv2 + ASF)" ${_DW8_DEFAULT_FFMPEG})
option(DW8_LINK_LIFTED_ARCHIVE "Link prebuilt build/android_arm64/libdw8_lifted_arm64.a" ON)
option(DW8_LINK_RUNTIME        "Compile and link dw8-recomp runtime C/C++ shims" ON)
option(DW8_ENABLE_THINLTO      "Enable Clang ThinLTO across runtime and lifted archive" OFF)

set(DW8_ARM64_ISA_FLAGS "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer"
    CACHE STRING "ARM64 ISA/tuning flags for Snapdragon 8 Elite Gen 5 (SM8850P, Oryon)")
separate_arguments(DW8_ARM64_ISA_FLAGS_LIST NATIVE_COMMAND "${DW8_ARM64_ISA_FLAGS}")

set(DW8_FIXED_X28_FLAG "-ffixed-x28")

set(DW8_LTO_FLAGS "")
if(DW8_ENABLE_THINLTO)
    set(DW8_LTO_FLAGS "-flto=thin")
endif()

message(STATUS "=== dw8-recomp Android ARM64 Y700 Configuration ===")
message(STATUS "  DW8_LINK_RUNTIME        = ${DW8_LINK_RUNTIME}")
message(STATUS "  DW8_LINK_LIFTED_ARCHIVE = ${DW8_LINK_LIFTED_ARCHIVE}")
message(STATUS "  DW8_ENABLE_SDL2         = ${DW8_ENABLE_SDL2} (${DW8_SDL2_DIR})")
message(STATUS "  DW8_ENABLE_FAUDIO       = ${DW8_ENABLE_FAUDIO} (${DW8_FAUDIO_LIB})")
message(STATUS "  DW8_ENABLE_FFMPEG       = ${DW8_ENABLE_FFMPEG} (${DW8_FFMPEG_DIR})")

# ---------------------------------------------------------------------------
# 1. Prebuilt Android ARM64 Middleware Targets (SDL2, FAudio, FFmpeg)
# ---------------------------------------------------------------------------
set(DW8_BUNDLED_SHARED_LIBS "")

if(DW8_ENABLE_SDL2)
    if(NOT EXISTS "${DW8_SDL2_DIR}/lib/libSDL2.so" OR NOT EXISTS "${DW8_SDL2_DIR}/include/SDL2/SDL.h")
        message(FATAL_ERROR "DW8_ENABLE_SDL2=ON but ARM64 SDL2 not found in ${DW8_SDL2_DIR}. Run tools/android/build_sdl2_arm64.sh.")
    endif()
    add_library(dw8_sdl2_arm64 SHARED IMPORTED GLOBAL)
    set_target_properties(dw8_sdl2_arm64 PROPERTIES
        IMPORTED_LOCATION "${DW8_SDL2_DIR}/lib/libSDL2.so"
        IMPORTED_NO_SONAME FALSE
        INTERFACE_INCLUDE_DIRECTORIES "${DW8_SDL2_DIR}/include;${DW8_SDL2_DIR}/include/SDL2"
    )
    list(APPEND DW8_BUNDLED_SHARED_LIBS "${DW8_SDL2_DIR}/lib/libSDL2.so")
endif()

if(DW8_ENABLE_FAUDIO)
    if(NOT EXISTS "${DW8_FAUDIO_LIB}" OR NOT EXISTS "${DW8_FAUDIO_INCLUDE_DIR}/FAudio.h")
        message(FATAL_ERROR "DW8_ENABLE_FAUDIO=ON but ARM64 libFAudio.a not found at ${DW8_FAUDIO_LIB}. Run tools/android/build_faudio_arm64.sh.")
    endif()
    if(NOT DW8_ENABLE_SDL2)
        message(FATAL_ERROR "DW8_ENABLE_FAUDIO=ON requires DW8_ENABLE_SDL2=ON on Android.")
    endif()
    add_library(dw8_faudio_arm64 STATIC IMPORTED GLOBAL)
    set_target_properties(dw8_faudio_arm64 PROPERTIES
        IMPORTED_LOCATION "${DW8_FAUDIO_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${DW8_FAUDIO_INCLUDE_DIR}"
        INTERFACE_LINK_LIBRARIES "dw8_sdl2_arm64;m"
    )
endif()

set(DW8_FFMPEG_LIBS "")
if(DW8_ENABLE_FFMPEG)
    if(NOT EXISTS "${DW8_FFMPEG_DIR}/lib/libavcodec.a" OR NOT EXISTS "${DW8_FFMPEG_DIR}/include/libavcodec/avcodec.h")
        message(FATAL_ERROR "DW8_ENABLE_FFMPEG=ON but ARM64 FFmpeg not found in ${DW8_FFMPEG_DIR}. Run tools/android/build_ffmpeg_arm64.sh.")
    endif()
    set(DW8_FFMPEG_LIBS
        "${DW8_FFMPEG_DIR}/lib/libavformat.a"
        "${DW8_FFMPEG_DIR}/lib/libavcodec.a"
        "${DW8_FFMPEG_DIR}/lib/libswresample.a"
        "${DW8_FFMPEG_DIR}/lib/libswscale.a"
        "${DW8_FFMPEG_DIR}/lib/libavutil.a"
    )
endif()

# ---------------------------------------------------------------------------
# 2. Optional per-milestone modular build fragments (M1..M4)
# ---------------------------------------------------------------------------
set(DW8_MOD_RUNTIME_SOURCES "")
set(DW8_MOD_INCLUDE_DIRS "")
set(DW8_MOD_COMPILE_DEFS "")
set(DW8_MOD_LINK_LIBS "")
foreach(_m_idx 1 2 3 4)
    if(EXISTS "${DW8_REPO_ROOT}/cmake/m${_m_idx}_sources.cmake")
        include("${DW8_REPO_ROOT}/cmake/m${_m_idx}_sources.cmake")
    endif()
endforeach()

if(EXISTS "${DW8_REPO_ROOT}/tools/shader_lift/CMakeLists.txt")
    add_subdirectory("${DW8_REPO_ROOT}/tools/shader_lift" "${CMAKE_CURRENT_BINARY_DIR}/tools_shader_lift")
endif()

# ---------------------------------------------------------------------------
# 3. dw8-recomp runtime library (core, hooks, Win32, vcomp, D3D9/vk_adreno, FAudio, video, SDL2 input)
#    ALL runtime TUs compile with -ffixed-x28 + ARMv9.2+nosve ISA flags.
# ---------------------------------------------------------------------------
if(DW8_LINK_RUNTIME)
    set(DW8_RUNTIME_SOURCES
        "${DW8_RUNTIME_DIR}/core/mem.c"
        "${DW8_RUNTIME_DIR}/core/dispatch.c"
        "${DW8_RUNTIME_DIR}/core/pe_loader.c"
        "${DW8_RUNTIME_DIR}/hooks/dw8_hooks.c"
        "${DW8_RUNTIME_DIR}/win32/kernel32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/archive_vfs.c"
        "${DW8_RUNTIME_DIR}/win32/user32_gdi32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/misc_win32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/steam_api_shim.c"
        "${DW8_RUNTIME_DIR}/vcomp/vcomp_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_ctab.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/y700_glyphs.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_math.cpp"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_c_bridge.cpp"
        "${DW8_RUNTIME_DIR}/audio/xaudio2_shim.c"
        "${DW8_RUNTIME_DIR}/video/dshow_shim.c"
        "${DW8_RUNTIME_DIR}/input/dinput8_shim.c"
        ${DW8_MOD_RUNTIME_SOURCES}
    )

    if(DW8_ENABLE_FAUDIO)
        list(APPEND DW8_RUNTIME_SOURCES "${DW8_RUNTIME_DIR}/audio/faudio_backend.c")
    endif()
    if(DW8_ENABLE_SDL2)
        list(APPEND DW8_RUNTIME_SOURCES "${DW8_RUNTIME_DIR}/input/sdl_input_backend.c")
    endif()

    add_library(dw8_runtime STATIC ${DW8_RUNTIME_SOURCES})
    target_include_directories(dw8_runtime PUBLIC
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/hooks"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/sal_compat"
        "${DW8_THIRD_PARTY_DIR}/DirectXMath/Inc"
        "${DW8_RUNTIME_DIR}/audio"
        "${DW8_RUNTIME_DIR}/input"
        ${DW8_MOD_INCLUDE_DIRS}
    )
    target_compile_definitions(dw8_runtime PUBLIC
        ${DW8_MOD_COMPILE_DEFS}
    )
    target_compile_definitions(dw8_runtime PRIVATE
        DW8_USE_FIXED_X28=1
    )
    target_compile_options(dw8_runtime PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        ${DW8_FIXED_X28_FLAG}
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
    )
    target_link_libraries(dw8_runtime PUBLIC log m z ${DW8_MOD_LINK_LIBS})

    if(DW8_ENABLE_SDL2)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_SDL2=1)
        target_link_libraries(dw8_runtime PUBLIC dw8_sdl2_arm64)
    endif()
    if(DW8_ENABLE_FAUDIO)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_FAUDIO=1)
        target_link_libraries(dw8_runtime PUBLIC dw8_faudio_arm64)
    endif()
    if(DW8_ENABLE_FFMPEG)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_FFMPEG=1)
        target_include_directories(dw8_runtime PUBLIC "${DW8_FFMPEG_DIR}/include")
        target_link_libraries(dw8_runtime PUBLIC ${DW8_FFMPEG_LIBS})
    endif()

    add_library(dw8_patches OBJECT
        "${DW8_REPO_ROOT}/patches/dw8/dw8_ui_keyconfig_patch.cpp"
        "${DW8_REPO_ROOT}/patches/dw8/dw8_crt_wpn_audio_patch.cpp"
        "${DW8_REPO_ROOT}/patches/dw8/dw8_ktgl_engine_patch.cpp"
    )
    target_include_directories(dw8_patches PRIVATE
        "${DW8_RUNTIME_DIR}/x86_librecomp"
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/hooks"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
        "${DW8_RUNTIME_DIR}/ktgl_hook"
        ${DW8_MOD_INCLUDE_DIRS}
    )
    target_compile_definitions(dw8_patches PRIVATE
        DW8_USE_FIXED_X28=1
        ${DW8_MOD_COMPILE_DEFS}
    )
    target_compile_options(dw8_patches PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        ${DW8_FIXED_X28_FLAG}
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
    )
endif()

# ---------------------------------------------------------------------------
# 4. Main JNI shared library: libdw8recomp.so
#    Note: jni_bridge.cpp, dw8_crash_handler.c, and dw8_ring_log.c are
#    compiled WITHOUT -ffixed-x28 / DW8_USE_FIXED_X28 per SPEC §4.2.2 & §9.1.
# ---------------------------------------------------------------------------
add_library(dw8recomp SHARED
    jni_bridge.cpp
    "${DW8_RUNTIME_DIR}/debug/dw8_crash_handler.c"
    "${DW8_RUNTIME_DIR}/debug/dw8_ring_log.c"
    "${DW8_RUNTIME_DIR}/debug/dw8_bug_bundle.c"
)

target_include_directories(dw8recomp PRIVATE
    "${DW8_RUNTIME_DIR}/debug"
)

set_source_files_properties("${DW8_RUNTIME_DIR}/debug/dw8_crash_handler.c"
    PROPERTIES COMPILE_OPTIONS "-Wframe-larger-than=4096"
)

target_compile_options(dw8recomp PRIVATE
    -O3
    -fPIC
    -fvisibility=hidden
    -ffunction-sections
    -fdata-sections
    ${DW8_ARM64_ISA_FLAGS_LIST}
    ${DW8_LTO_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
)

# Force DT_NEEDED: libvulkan.so despite NDK LLD --as-needed default, emit SHA-1
# GNU build-id for symbolization archival, and export native window / lease /
# Vulkan bridge accessors in .dynsym.
target_link_options(dw8recomp PRIVATE
    ${DW8_LTO_FLAGS}
    "-Wl,--build-id=sha1"
    "-Wl,--gc-sections"
    "-Wl,--no-as-needed"
    "-lvulkan"
    "-Wl,--as-needed"
    "-Wl,--export-dynamic-symbol=dw8_android_get_vk_instance_proc_addr"
    "-Wl,--export-dynamic-symbol=dw8_android_get_vulkan_handle"
    "-Wl,--export-dynamic-symbol=dw8_android_get_native_window"
    "-Wl,--export-dynamic-symbol=dw8_android_get_window_size"
    "-Wl,--export-dynamic-symbol=dw8_android_get_surface_generation"
    "-Wl,--export-dynamic-symbol=dw8_android_acquire_window_for_present"
    "-Wl,--export-dynamic-symbol=dw8_android_release_window_after_present"
    "-Wl,--export-dynamic-symbol=dw8_android_is_surface_gen_stale"
    "-Wl,--export-dynamic-symbol=dw8_android_get_active_bound_gen"
    "-Wl,--export-dynamic-symbol=dw8_android_begin_present"
    "-Wl,--export-dynamic-symbol=dw8_android_end_present"
    "-Wl,--export-dynamic-symbol=dw8_android_is_game_running"
)

target_link_libraries(dw8recomp PRIVATE
    android
    log
    vulkan
    z
    dl
    m
)

if(DW8_LINK_RUNTIME)
    target_compile_definitions(dw8recomp PRIVATE DW8_LINK_RUNTIME=1)
    target_sources(dw8recomp PRIVATE $<TARGET_OBJECTS:dw8_patches>)
    target_link_libraries(dw8recomp PRIVATE dw8_runtime)
endif()

if(DW8_LINK_LIFTED_ARCHIVE AND EXISTS "${DW8_LIFTED_ARCHIVE}")
    message(STATUS "Linking prebuilt lifted ARM64 archive: ${DW8_LIFTED_ARCHIVE}")
    add_library(dw8_lifted_arm64 STATIC IMPORTED GLOBAL)
    set_target_properties(dw8_lifted_arm64 PROPERTIES
        IMPORTED_LOCATION "${DW8_LIFTED_ARCHIVE}"
    )
    target_link_libraries(dw8recomp PRIVATE dw8_lifted_arm64)
else()
    message(WARNING "Lifted ARM64 archive not found at ${DW8_LIFTED_ARCHIVE}; "
                    "run tools/android/build_android_arm64.sh to generate it.")
endif()

if(DW8_ENABLE_FAUDIO)
    target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_FAUDIO=1)
    target_link_libraries(dw8recomp PRIVATE dw8_faudio_arm64)
endif()
if(DW8_ENABLE_SDL2)
    target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_SDL2=1)
    target_link_libraries(dw8recomp PRIVATE dw8_sdl2_arm64)
endif()
if(DW8_ENABLE_FFMPEG)
    target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_FFMPEG=1)
    target_include_directories(dw8recomp PRIVATE "${DW8_FFMPEG_DIR}/include")
    target_link_libraries(dw8recomp PRIVATE ${DW8_FFMPEG_LIBS} m)
endif()

# Stage prebuilt shared backends (e.g. libSDL2.so) alongside libdw8recomp.so
foreach(_shared_lib IN LISTS DW8_BUNDLED_SHARED_LIBS)
    add_custom_command(TARGET dw8recomp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_shared_lib}"
            "$<TARGET_FILE_DIR:dw8recomp>/"
        COMMENT "Staging ${_shared_lib} into $<TARGET_FILE_DIR:dw8recomp>"
    )
endforeach()

# SIGILL gate: the final linked libdw8recomp.so must contain no SVE, FEAT_MOPS,
# or FEAT_CSSC instructions (Y700 policy: +nosve, MOPS/CSSC absent from flag set).
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_custom_command(TARGET dw8recomp POST_BUILD
    COMMAND "${Python3_EXECUTABLE}" "${DW8_REPO_ROOT}/tools/android/check_arm64_isa.py"
            --objdump "${CMAKE_OBJDUMP}" "$<TARGET_FILE:dw8recomp>"
    COMMENT "SIGILL gate: scanning libdw8recomp.so for SVE/MOPS/CSSC"
)
