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
set(DW8_RUNTIME_DIR      "${DW8_REPO_ROOT}/runtime")
set(DW8_THIRD_PARTY_DIR  "${DW8_REPO_ROOT}/third_party")
set(DW8_LIFTED_ARCHIVE   "${DW8_REPO_ROOT}/build/android_arm64/libdw8_lifted_arm64.a"
    CACHE FILEPATH "Prebuilt ARM64 archive of lifted DW8 functions")

# Phase 4 integration switches (ready for DXVK-Native & FAudio drop-in)
option(DW8_ENABLE_DXVK_NATIVE  "Link DXVK-Native D3D9-over-Vulkan backend (Phase 4)" OFF)
option(DW8_ENABLE_FAUDIO       "Link FAudio XAudio2/XAPO backend (Phase 4)" OFF)
option(DW8_LINK_LIFTED_ARCHIVE "Link prebuilt build/android_arm64/libdw8_lifted_arm64.a" ON)
option(DW8_LINK_RUNTIME        "Compile and link dw8-recomp runtime C/C++ shims" ON)

# ---------------------------------------------------------------------------
# 1. bylaws/libadrenotools (rootless Adreno 740 Mesa Turnip loader)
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
# 2. dw8-recomp runtime library (core, Win32, vcomp, D3D9/D3DX9, audio, video, input)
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
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_math.cpp"
        "${DW8_RUNTIME_DIR}/d3d9_bridge/d3dx9_c_bridge.cpp"
        "${DW8_RUNTIME_DIR}/audio/xaudio2_shim.c"
        "${DW8_RUNTIME_DIR}/video/dshow_shim.c"
        "${DW8_RUNTIME_DIR}/input/dinput8_shim.c"
    )
    add_library(dw8_runtime STATIC ${DW8_RUNTIME_SOURCES})
    target_include_directories(dw8_runtime PUBLIC
        "${DW8_RUNTIME_DIR}/core"
        "${DW8_RUNTIME_DIR}/win32"
        "${DW8_RUNTIME_DIR}/d3d9_bridge"
    )
    target_compile_options(dw8_runtime PRIVATE
        -O2
        -march=armv8.2-a+crypto+fp16
        -Wno-unused-parameter
        -Wno-unused-function
    )
    target_link_libraries(dw8_runtime PUBLIC log m)
endif()

# ---------------------------------------------------------------------------
# 3. Main JNI shared library: libdw8recomp.so
# ---------------------------------------------------------------------------
add_library(dw8recomp SHARED
    adreno_driver.h
    adreno_driver.cpp
    jni_bridge.cpp
)

target_compile_options(dw8recomp PRIVATE
    -O2
    -march=armv8.2-a+crypto+fp16
    -Wall
    -Wextra
    -Wno-unused-parameter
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

# ---------------------------------------------------------------------------
# 4. Phase 4 optional graphics & audio backends
# ---------------------------------------------------------------------------
if(DW8_ENABLE_DXVK_NATIVE)
    set(DW8_DXVK_DIR "${DW8_THIRD_PARTY_DIR}/dxvk-native" CACHE PATH "Path to DXVK-Native Android ARM64")
    if(EXISTS "${DW8_DXVK_DIR}/include")
        target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_DXVK_NATIVE=1)
        target_include_directories(dw8recomp PRIVATE "${DW8_DXVK_DIR}/include")
        target_link_libraries(dw8recomp PRIVATE "${DW8_DXVK_DIR}/lib/arm64-v8a/libdxvk_d3d9.so")
        message(STATUS "DXVK-Native enabled from ${DW8_DXVK_DIR}")
    else()
        message(FATAL_ERROR "DW8_ENABLE_DXVK_NATIVE=ON but ${DW8_DXVK_DIR}/include not found")
    endif()
endif()

if(DW8_ENABLE_FAUDIO)
    set(DW8_FAUDIO_DIR "${DW8_THIRD_PARTY_DIR}/FAudio" CACHE PATH "Path to FAudio Android ARM64")
    if(EXISTS "${DW8_FAUDIO_DIR}/CMakeLists.txt")
        target_compile_definitions(dw8recomp PRIVATE DW8_ENABLE_FAUDIO=1)
        add_subdirectory("${DW8_FAUDIO_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/FAudio")
        target_link_libraries(dw8recomp PRIVATE FAudio)
        message(STATUS "FAudio enabled from ${DW8_FAUDIO_DIR}")
    else()
        message(FATAL_ERROR "DW8_ENABLE_FAUDIO=ON but ${DW8_FAUDIO_DIR}/CMakeLists.txt not found")
    endif()
endif()
