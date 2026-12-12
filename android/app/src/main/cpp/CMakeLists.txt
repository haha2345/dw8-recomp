cmake_minimum_required(VERSION 3.22.1)
project(dw8recomp_android LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Target guard: Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740) is strictly arm64-v8a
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
set(DW8_DXVK_DIR "${DW8_ANDROID_BUILD_DIR}/dxvk"
    CACHE PATH "Prebuilt Android ARM64 dxvk-native prefix (lib/libdxvk_d3d9.so, include/dxvk)")
set(DW8_FFMPEG_DIR "${DW8_ANDROID_BUILD_DIR}/ffmpeg"
    CACHE PATH "Prebuilt Android ARM64 FFmpeg prefix (lib/libavcodec.a, include/libavcodec)")

# Auto-detect prebuilt Phase 5/6 ARM64 backends by default (overridable via -DDW8_ENABLE_*=ON/OFF)
set(_DW8_DEFAULT_SDL2 OFF)
if(EXISTS "${DW8_SDL2_DIR}/lib/libSDL2.so" AND EXISTS "${DW8_SDL2_DIR}/include/SDL2/SDL.h")
    set(_DW8_DEFAULT_SDL2 ON)
endif()

set(_DW8_DEFAULT_FAUDIO OFF)
if(EXISTS "${DW8_FAUDIO_LIB}" AND EXISTS "${DW8_FAUDIO_INCLUDE_DIR}/FAudio.h" AND _DW8_DEFAULT_SDL2)
    set(_DW8_DEFAULT_FAUDIO ON)
endif()

set(_DW8_DEFAULT_DXVK OFF)
if(EXISTS "${DW8_DXVK_DIR}/lib/libdxvk_d3d9.so" AND EXISTS "${DW8_DXVK_DIR}/include/dxvk/d3d9.h")
    set(_DW8_DEFAULT_DXVK ON)
endif()

set(_DW8_DEFAULT_FFMPEG OFF)
if(EXISTS "${DW8_FFMPEG_DIR}/lib/libavcodec.a" AND EXISTS "${DW8_FFMPEG_DIR}/include/libavcodec/avcodec.h")
    set(_DW8_DEFAULT_FFMPEG ON)
endif()

option(DW8_ENABLE_SDL2         "Link Android ARM64 SDL2 (AAudio/OpenSLES/Gamepad/WSI)" ${_DW8_DEFAULT_SDL2})
option(DW8_ENABLE_FAUDIO       "Link Android ARM64 FAudio XAudio2/XAPO backend (NEON)" ${_DW8_DEFAULT_FAUDIO})
option(DW8_ENABLE_DXVK_NATIVE  "Link Android ARM64 dxvk-native D3D9-over-Vulkan backend" ${_DW8_DEFAULT_DXVK})
option(DW8_ENABLE_FFMPEG       "Link Android ARM64 static FFmpeg decoder (WMV3/VC-1 + WMAv2 + ASF)" ${_DW8_DEFAULT_FFMPEG})
option(DW8_LINK_LIFTED_ARCHIVE "Link prebuilt build/android_arm64/libdw8_lifted_arm64.a" ON)
option(DW8_LINK_RUNTIME        "Compile and link dw8-recomp runtime C/C++ shims" ON)
option(DW8_ENABLE_THINLTO      "Enable Clang ThinLTO across runtime and lifted archive" OFF)

set(DW8_ARM64_ISA_FLAGS "-march=armv8.5-a+crypto+fp16+dotprod -mtune=cortex-x3"
    CACHE STRING "ARM64 ISA/tuning flags for Snapdragon 8 Gen 2 (SM8550)")
separate_arguments(DW8_ARM64_ISA_FLAGS_LIST NATIVE_COMMAND "${DW8_ARM64_ISA_FLAGS}")
set(DW8_LTO_FLAGS "")
if(DW8_ENABLE_THINLTO)
    set(DW8_LTO_FLAGS "-flto=thin")
endif()

message(STATUS "=== dw8-recomp Android ARM64 Backend Configuration ===")
message(STATUS "  DW8_LINK_RUNTIME        = ${DW8_LINK_RUNTIME}")
message(STATUS "  DW8_LINK_LIFTED_ARCHIVE = ${DW8_LINK_LIFTED_ARCHIVE}")
message(STATUS "  DW8_ENABLE_SDL2         = ${DW8_ENABLE_SDL2} (${DW8_SDL2_DIR})")
message(STATUS "  DW8_ENABLE_FAUDIO       = ${DW8_ENABLE_FAUDIO} (${DW8_FAUDIO_LIB})")
message(STATUS "  DW8_ENABLE_DXVK_NATIVE  = ${DW8_ENABLE_DXVK_NATIVE} (${DW8_DXVK_DIR})")
message(STATUS "  DW8_ENABLE_FFMPEG       = ${DW8_ENABLE_FFMPEG} (${DW8_FFMPEG_DIR})")

# ---------------------------------------------------------------------------
# 1. Prebuilt Android ARM64 Backend Targets (SDL2, FAudio, dxvk-native)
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

if(DW8_ENABLE_DXVK_NATIVE)
    if(NOT EXISTS "${DW8_DXVK_DIR}/lib/libdxvk_d3d9.so" OR NOT EXISTS "${DW8_DXVK_DIR}/include/dxvk/d3d9.h")
        message(FATAL_ERROR "DW8_ENABLE_DXVK_NATIVE=ON but ARM64 libdxvk_d3d9.so not found in ${DW8_DXVK_DIR}. Run tools/android/build_dxvk_arm64.sh.")
    endif()
    add_library(dw8_dxvk_d3d9_arm64 SHARED IMPORTED GLOBAL)
    set_target_properties(dw8_dxvk_d3d9_arm64 PROPERTIES
        IMPORTED_LOCATION "${DW8_DXVK_DIR}/lib/libdxvk_d3d9.so"
        IMPORTED_NO_SONAME FALSE
        INTERFACE_INCLUDE_DIRECTORIES "${DW8_DXVK_DIR}/include/dxvk"
    )
    list(APPEND DW8_BUNDLED_SHARED_LIBS "${DW8_DXVK_DIR}/lib/libdxvk_d3d9.so")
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
# 2. bylaws/libadrenotools (rootless Adreno 740 Mesa Turnip loader)
# ---------------------------------------------------------------------------
set(DW8_ADRENOTOOLS_DIR "${DW8_THIRD_PARTY_DIR}/libadrenotools")
if(ANDROID AND EXISTS "${DW8_ADRENOTOOLS_DIR}/CMakeLists.txt")
    # libadrenotools checks CMAKE_ANDROID_ARCH_ABI
    if(NOT DEFINED CMAKE_ANDROID_ARCH_ABI)
        set(CMAKE_ANDROID_ARCH_ABI "${ANDROID_ABI}")
    endif()
    add_subdirectory("${DW8_ADRENOTOOLS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/libadrenotools")
    set(DW8_HAS_ADRENOTOOLS ON)
else()
    message(WARNING "third_party/libadrenotools not found; building without rootless Turnip loader")
    set(DW8_HAS_ADRENOTOOLS OFF)
endif()

# ---------------------------------------------------------------------------
# 3. dw8-recomp runtime library (core, Win32, vcomp, D3D9/DXVK, FAudio, video, SDL2 input)
# ---------------------------------------------------------------------------
if(DW8_LINK_RUNTIME)
    set(DW8_RUNTIME_SOURCES
        "${DW8_RUNTIME_DIR}/core/mem.c"
        "${DW8_RUNTIME_DIR}/core/dispatch.c"
        "${DW8_RUNTIME_DIR}/core/pe_loader.c"
        "${DW8_RUNTIME_DIR}/win32/kernel32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/user32_gdi32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/misc_win32_shim.c"
        "${DW8_RUNTIME_DIR}/win32/steam_api_shim.c"
        "${DW8_RUNTIME_DIR}/vcomp/vcomp_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_shim.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3d9_ctab.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/rp6_glyphs.c"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_math.cpp"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_c_bridge.cpp"
        "${DW8_RUNTIME_DIR}/audio/xaudio2_shim.c"
        "${DW8_RUNTIME_DIR}/video/dshow_shim.c"
        "${DW8_RUNTIME_DIR}/input/dinput8_shim.c"
    )

    if(DW8_ENABLE_DXVK_NATIVE)
        list(APPEND DW8_RUNTIME_SOURCES "${DW8_RUNTIME_DIR}/d3d9_bridge/dxvk_backend.cpp")
    endif()
    if(DW8_ENABLE_FAUDIO)
        list(APPEND DW8_RUNTIME_SOURCES "${DW8_RUNTIME_DIR}/audio/faudio_backend.c")
    endif()
    if(DW8_ENABLE_SDL2)
        list(APPEND DW8_RUNTIME_SOURCES "${DW8_RUNTIME_DIR}/input/sdl_input_backend.c")
    endif()

    add_library(dw8_runtime STATIC ${DW8_RUNTIME_SOURCES})
    target_include_directories(dw8_runtime PUBLIC
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/sal_compat"
        "${DW8_THIRD_PARTY_DIR}/DirectXMath/Inc"
        "${DW8_RUNTIME_DIR}/audio"
        "${DW8_RUNTIME_DIR}/input"
    )
    target_compile_options(dw8_runtime PRIVATE
        -O3
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        ${DW8_ARM64_ISA_FLAGS_LIST}
        ${DW8_LTO_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
    )
    target_link_libraries(dw8_runtime PUBLIC log m)

    if(DW8_ENABLE_SDL2)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_SDL2=1)
        target_link_libraries(dw8_runtime PUBLIC dw8_sdl2_arm64)
    endif()
    if(DW8_ENABLE_FAUDIO)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_FAUDIO=1)
        target_link_libraries(dw8_runtime PUBLIC dw8_faudio_arm64)
    endif()
    if(DW8_ENABLE_DXVK_NATIVE)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_DXVK_NATIVE=1)
        target_link_libraries(dw8_runtime PUBLIC dw8_dxvk_d3d9_arm64)
    endif()
    if(DW8_ENABLE_FFMPEG)
        target_compile_definitions(dw8_runtime PUBLIC DW8_ENABLE_FFMPEG=1)
        target_include_directories(dw8_runtime PUBLIC "${DW8_FFMPEG_DIR}/include")
        target_link_libraries(dw8_runtime PUBLIC ${DW8_FFMPEG_LIBS})
    endif()
endif()

# ---------------------------------------------------------------------------
# 4. Main JNI shared library: libdw8recomp.so
# ---------------------------------------------------------------------------
add_library(dw8recomp SHARED
    adreno_driver.h
    adreno_driver.cpp
    jni_bridge.cpp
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

# Ensure our Turnip/ANativeWindow C bridge symbols are always exported in .dynsym
# for dynamic resolution by libdxvk_d3d9.so via dlsym(RTLD_DEFAULT, ...).
target_link_options(dw8recomp PRIVATE
    ${DW8_LTO_FLAGS}
    "-Wl,--gc-sections"
    "-Wl,--export-dynamic-symbol=dw8_android_get_vk_instance_proc_addr"
    "-Wl,--export-dynamic-symbol=dw8_android_get_vulkan_handle"
    "-Wl,--export-dynamic-symbol=dw8_android_is_using_turnip"
    "-Wl,--export-dynamic-symbol=dw8_android_get_native_window"
    "-Wl,--export-dynamic-symbol=dw8_android_get_window_size"
    "-Wl,--export-dynamic-symbol=dw8_android_get_surface_generation"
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

if(DW8_HAS_ADRENOTOOLS)
    target_compile_definitions(dw8recomp PRIVATE DW8_HAVE_ADRENOTOOLS=1)
    target_link_libraries(dw8recomp PRIVATE adrenotools)
    # Ensure hook shared libraries are built alongside libdw8recomp.so so Gradle packages
    # them into nativeLibraryDir (with useLegacyPackaging = true).
    add_dependencies(dw8recomp main_hook hook_impl file_redirect_hook gsl_alloc_hook)
endif()

if(DW8_LINK_RUNTIME)
    target_compile_definitions(dw8recomp PRIVATE DW8_LINK_RUNTIME=1)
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

# Re-link backend targets directly on dw8recomp if runtime is disabled or to ensure link order
if(DW8_ENABLE_DXVK_NATIVE)
    target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_DXVK_NATIVE=1)
    target_link_libraries(dw8recomp PRIVATE dw8_dxvk_d3d9_arm64)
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

# Stage prebuilt shared backends (libSDL2.so, libdxvk_d3d9.so) alongside libdw8recomp.so
# so AGP/Gradle and standalone APK packaging pick them up into lib/arm64-v8a/ automatically.
foreach(_shared_lib IN LISTS DW8_BUNDLED_SHARED_LIBS)
    add_custom_command(TARGET dw8recomp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_shared_lib}"
            "$<TARGET_FILE_DIR:dw8recomp>/"
        COMMENT "Staging ${_shared_lib} into $<TARGET_FILE_DIR:dw8recomp>"
    )
endforeach()
