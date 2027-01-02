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
option(DW8_LINK_RUNTIME        "Compile and link dw8-recomp 4-layer runtime targets" ON)
option(DW8_ENABLE_THINLTO      "Enable Clang ThinLTO across runtime and lifted archive" OFF)

set(DW8_ARM64_ISA_FLAGS "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4 -gdwarf-4 -gline-tables-only -fno-omit-frame-pointer"
    CACHE STRING "ARM64 ISA/tuning flags for Snapdragon 8 Elite Gen 5 (SM8850P, Oryon)")
separate_arguments(DW8_ARM64_ISA_FLAGS_LIST NATIVE_COMMAND "${DW8_ARM64_ISA_FLAGS}")

set(DW8_LTO_FLAGS "")
if(DW8_ENABLE_THINLTO)
    set(DW8_LTO_FLAGS "-flto=thin")
endif()

message(STATUS "=== dw8-recomp Android ARM64 Y700 4-Layer Configuration ===")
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

if(EXISTS "${DW8_REPO_ROOT}/tools/shader_lift/CMakeLists.txt")
    add_subdirectory("${DW8_REPO_ROOT}/tools/shader_lift" "${CMAKE_CURRENT_BINARY_DIR}/tools_shader_lift")
endif()

# ---------------------------------------------------------------------------
# 2. Layer 0: dw8_debug_obs (FORBIDS -ffixed-x28, cpu.h, dispatch.h)
# ---------------------------------------------------------------------------
add_library(dw8_debug_obs STATIC
    "${DW8_RUNTIME_DIR}/debug/dw8_crash_handler.c"
    "${DW8_RUNTIME_DIR}/debug/dw8_ring_log.c"
    "${DW8_RUNTIME_DIR}/debug/dw8_bug_bundle.c"
)
target_include_directories(dw8_debug_obs PUBLIC
    "${DW8_RUNTIME_DIR}/debug"
)
set_source_files_properties("${DW8_RUNTIME_DIR}/debug/dw8_crash_handler.c"
    PROPERTIES COMPILE_OPTIONS "-Wframe-larger-than=4096"
)
target_compile_options(dw8_debug_obs PRIVATE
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
target_link_libraries(dw8_debug_obs PUBLIC log dl)

# ---------------------------------------------------------------------------
# 3. Layers 1..3: w32_modern -> x86_librecomp -> dw8_patches
# ---------------------------------------------------------------------------
if(DW8_LINK_RUNTIME)
    # Layer 1: w32_modern (NO -ffixed-x28, NO DW8_USE_FIXED_X28, NO cpu.h/dispatch.h)
    set(DW8_W32_MODERN_SOURCES
        "${DW8_RUNTIME_DIR}/win32/archive_vfs.c"
        "${DW8_RUNTIME_DIR}/win32/atomic_file.c"
        "${DW8_RUNTIME_DIR}/win32/save_backup.c"
        "${DW8_RUNTIME_DIR}/audio/faudio_backend.c"
        "${DW8_RUNTIME_DIR}/input/sdl_input_backend.c"
        "${DW8_RUNTIME_DIR}/sched/dw8_sched.c"
        "${DW8_RUNTIME_DIR}/sched/dw8_telemetry.c"
        "${DW8_RUNTIME_DIR}/sched/dw8_surface_lease.c"
        "${DW8_RUNTIME_DIR}/sched/dw8_present_pacer.c"
        "${DW8_RUNTIME_DIR}/sched/dw8_frame_step_gov.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_fmt_table.c"
        "${DW8_RUNTIME_DIR}/w32_modern/rhi/vk_adreno_rhi_device.cpp"
        "${DW8_RUNTIME_DIR}/w32_modern/rhi/re_spirv/re-spirv.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_adreno_core.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_adreno_ops.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_pso_prewarm.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_micro_probe.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_pass_bisector.cpp"
        "${DW8_RUNTIME_DIR}/vk_adreno/vk_vvl_loader.cpp"
        "${DW8_REPO_ROOT}/tools/shader_lift/sm3_ir.cpp"
        "${DW8_REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp"
    )

    add_library(w32_modern STATIC ${DW8_W32_MODERN_SOURCES})
    target_include_directories(w32_modern PUBLIC
        "${DW8_RUNTIME_DIR}/w32_modern"
        "${DW8_RUNTIME_DIR}/w32_modern/rhi"
        "${DW8_RUNTIME_DIR}/w32_modern/rhi/re_spirv"
        "${DW8_RUNTIME_DIR}/w32_modern/audio"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/audio"
        "${DW8_RUNTIME_DIR}/input"
        "${DW8_RUNTIME_DIR}/sched"
        "${DW8_RUNTIME_DIR}/vk_adreno"
        "${DW8_REPO_ROOT}/tools/shader_lift"
        "${DW8_REPO_ROOT}/third_party/dxvk/include/spirv/include"
    )
    target_compile_definitions(w32_modern PUBLIC
        DW8_M2_MEMORY_GOV=1
        DW8_M2_STREAM_POOL_MIB=640
        DW8_M2_ORYON_PERF_MASK=0x1E
        DW8_ENABLE_VK_ADRENO=1
        DW8_HAVE_Y700_SCHED=1
        DW8_HAVE_Y700_TELEMETRY=1
    )
    target_compile_options(w32_modern PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
        -Wno-missing-field-initializers
    )
    target_link_libraries(w32_modern PUBLIC dw8_debug_obs log vulkan m z dl)

    if(DW8_ENABLE_SDL2)
        target_compile_definitions(w32_modern PUBLIC DW8_ENABLE_SDL2=1)
        target_link_libraries(w32_modern PUBLIC dw8_sdl2_arm64)
    endif()
    if(DW8_ENABLE_FAUDIO)
        target_compile_definitions(w32_modern PUBLIC DW8_ENABLE_FAUDIO=1)
        target_link_libraries(w32_modern PUBLIC dw8_faudio_arm64)
    endif()

    # Layer 2: x86_librecomp (PRIVATE -ffixed-x28 & DW8_USE_FIXED_X28=1)
    set(DW8_X86_LIBRECOMP_SOURCES
        "${DW8_RUNTIME_DIR}/core/mem.c"
        "${DW8_RUNTIME_DIR}/core/dispatch.c"
        "${DW8_RUNTIME_DIR}/core/pe_loader.c"
        "${DW8_RUNTIME_DIR}/core/dw8_stub_tracker.c"
        "${DW8_RUNTIME_DIR}/core/dw8_level_watch.c"
        "${DW8_RUNTIME_DIR}/hooks/dw8_hooks.c"
        "${DW8_RUNTIME_DIR}/win32/seh_unwinder.c"
        "${DW8_RUNTIME_DIR}/win32/steam_dlc_table.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/y700_glyphs.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_math.cpp"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_c_bridge.cpp"
        "${DW8_RUNTIME_DIR}/x86_librecomp/shims/faudio_guest_bridge.c"
        "${DW8_RUNTIME_DIR}/win32/kernel32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/user32_gdi32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/misc_win32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/steam_api_shim.c"
        "${DW8_RUNTIME_DIR}/vcomp/vcomp_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_ctab.c"
        "${DW8_RUNTIME_DIR}/audio/xaudio2_shim.c"
        "${DW8_RUNTIME_DIR}/video/dshow_shim.c"
        "${DW8_RUNTIME_DIR}/input/dinput8_shim.c"
    )

    add_library(x86_librecomp STATIC ${DW8_X86_LIBRECOMP_SOURCES})
    target_include_directories(x86_librecomp PUBLIC
        "${DW8_RUNTIME_DIR}/x86_librecomp"
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/hooks"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/sal_compat"
        "${DW8_THIRD_PARTY_DIR}/DirectXMath/Inc"
        "${DW8_RUNTIME_DIR}/audio"
        "${DW8_RUNTIME_DIR}/input"
    )
    target_compile_definitions(x86_librecomp PUBLIC
        DW8_ENABLE_KTGL_HOOK=1
    )
    target_compile_definitions(x86_librecomp PRIVATE
        DW8_USE_FIXED_X28=1
    )
    target_compile_options(x86_librecomp PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        -ffixed-x28
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
    )
    target_link_libraries(x86_librecomp PUBLIC w32_modern dw8_debug_obs)

    if(DW8_ENABLE_FFMPEG)
        target_compile_definitions(x86_librecomp PUBLIC DW8_ENABLE_FFMPEG=1)
        target_include_directories(x86_librecomp PUBLIC "${DW8_FFMPEG_DIR}/include")
        target_link_libraries(x86_librecomp PUBLIC ${DW8_FFMPEG_LIBS})
    endif()

    # Layer 3: dw8_patches (OBJECT library, PRIVATE -ffixed-x28 & DW8_USE_FIXED_X28=1)
    add_library(dw8_patches OBJECT
        "${DW8_REPO_ROOT}/patches/dw8/dw8_ui_keyconfig_patch.cpp"
        "${DW8_REPO_ROOT}/patches/dw8/dw8_crt_wpn_audio_patch.cpp"
        "${DW8_REPO_ROOT}/patches/dw8/dw8_ktgl_engine_patch.cpp"
        "${DW8_RUNTIME_DIR}/ktgl_hook/ktgl_hook.cpp"
    )
    target_include_directories(dw8_patches PRIVATE
        "${DW8_RUNTIME_DIR}/x86_librecomp"
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/hooks"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
        "${DW8_RUNTIME_DIR}/ktgl_hook"
        "${DW8_RUNTIME_DIR}/vk_adreno"
        "${DW8_RUNTIME_DIR}/w32_modern/rhi"
        "${DW8_RUNTIME_DIR}/debug"
    )
    target_compile_definitions(dw8_patches PRIVATE
        DW8_USE_FIXED_X28=1
        DW8_ENABLE_VK_ADRENO=1
        DW8_ENABLE_KTGL_HOOK=1
    )
    target_compile_options(dw8_patches PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        -ffixed-x28
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
        -Wno-missing-field-initializers
    )
endif()

# ---------------------------------------------------------------------------
# 4. Main JNI shared library: libdw8recomp.so
#    jni_bridge.cpp & dw8_debug_obs compile WITHOUT -ffixed-x28.
# ---------------------------------------------------------------------------
add_library(dw8recomp SHARED
    jni_bridge.cpp
)

target_include_directories(dw8recomp PRIVATE
    "${DW8_RUNTIME_DIR}/debug"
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

target_link_options(dw8recomp PRIVATE
    ${DW8_LTO_FLAGS}
    "-Wl,--build-id=sha1"
    "-Wl,--gc-sections"
    "-Wl,--no-as-needed"
    "-lvulkan"
    "-Wl,--as-needed"
    "-Wl,-u,dw8_w32_rhi_self_check"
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
    target_link_libraries(dw8recomp PRIVATE x86_librecomp w32_modern "-Wl,--whole-archive" dw8_debug_obs "-Wl,--no-whole-archive")
else()
    target_link_libraries(dw8recomp PRIVATE "-Wl,--whole-archive" dw8_debug_obs "-Wl,--no-whole-archive")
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
