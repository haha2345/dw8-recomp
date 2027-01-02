cmake_minimum_required(VERSION 3.22)
project(dw8_recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Single global test automation macro (RT-C08):
# - Host (non-Android): defaults to 1, overridable via -DDW8_TEST_AUTOMATION=0 or env DW8_TEST_AUTOMATION=0.
# - Android: strictly locked to 0; any non-0 value is a hard configure error.
if(NOT DEFINED DW8_TEST_AUTOMATION)
    if(DEFINED ENV{DW8_TEST_AUTOMATION})
        set(DW8_TEST_AUTOMATION "$ENV{DW8_TEST_AUTOMATION}" CACHE STRING "Global DW8 test automation macro (0 or 1)")
    elseif(ANDROID)
        set(DW8_TEST_AUTOMATION "0" CACHE STRING "Global DW8 test automation macro (0 or 1)")
    else()
        set(DW8_TEST_AUTOMATION "1" CACHE STRING "Global DW8 test automation macro (0 or 1)")
    endif()
endif()
string(TOUPPER "${DW8_TEST_AUTOMATION}" _DW8_TA_UPPER)
if(_DW8_TA_UPPER STREQUAL "ON" OR _DW8_TA_UPPER STREQUAL "TRUE" OR _DW8_TA_UPPER STREQUAL "1")
    set(_DW8_TEST_AUTOMATION_INT 1)
elseif(_DW8_TA_UPPER STREQUAL "OFF" OR _DW8_TA_UPPER STREQUAL "FALSE" OR _DW8_TA_UPPER STREQUAL "0")
    set(_DW8_TEST_AUTOMATION_INT 0)
else()
    message(FATAL_ERROR "Invalid DW8_TEST_AUTOMATION='${DW8_TEST_AUTOMATION}' (expected 0 or 1)")
endif()

if(ANDROID)
    if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT _DW8_TEST_AUTOMATION_INT EQUAL 0)
        message(FATAL_ERROR "RT-C08 violation: DW8_TEST_AUTOMATION must be 0 for Android Release builds (got '${DW8_TEST_AUTOMATION}')")
    endif()
    add_subdirectory(android/app/src/main/cpp)
    return()
endif()

message(STATUS "Host DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}")

set(DW8_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

option(DW8_BUILD_HOST_PC       "Build desktop PC host and smoke_test targets" ON)
option(DW8_LINK_LIFTED         "Link prebuilt build/lifted/libdw8_lifted.a into dw8_host" ON)
option(DW8_ENABLE_FULL_BACKEND "Auto-enable dxvk-native + FAudio + SDL2 when prebuilt libs exist" ON)

set(DW8_TARGET_ARCH_BASE_FLAGS "")
set(DW8_TARGET_ARCH_FLAGS "")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND NOT APPLE)
    set(DW8_TARGET_ARCH_BASE_FLAGS
        -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve
        -mtune=cortex-x4
        -gdwarf-4
        -gline-tables-only
        -fno-omit-frame-pointer
    )
    set(DW8_TARGET_ARCH_FLAGS
        ${DW8_TARGET_ARCH_BASE_FLAGS}
        -ffixed-x28
    )
endif()
if(APPLE)
    set(_DW8_HOST_GC_LINK_OPTS "-Wl,-dead_strip" "-Wl,-u,_dw8_w32_rhi_self_check")
    set(_DW8_HOST_EXE_LINK_OPTS "-Wl,-dead_strip" "-Wl,-u,_dw8_w32_rhi_self_check")
else()
    set(_DW8_HOST_GC_LINK_OPTS "-Wl,--gc-sections" "-Wl,-u,dw8_w32_rhi_self_check")
    set(_DW8_HOST_EXE_LINK_OPTS "-Wl,--gc-sections" "-rdynamic" "-Wl,-u,dw8_w32_rhi_self_check")
endif()

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

if(EXISTS "${DW8_REPO_ROOT}/tools/shader_lift/CMakeLists.txt")
    add_subdirectory("${DW8_REPO_ROOT}/tools/shader_lift" "${CMAKE_CURRENT_BINARY_DIR}/tools_shader_lift")
endif()

if(DW8_BUILD_HOST_PC AND NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
    if(NOT TARGET dw8_shader_lift_cli)
        add_executable(dw8_shader_lift_cli
            "${DW8_REPO_ROOT}/tools/shader_lift/dw8_shader_lift_cli.cpp"
            "${DW8_REPO_ROOT}/tools/shader_lift/sm3_ir.cpp"
            "${DW8_REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp"
            "${DW8_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp"
        )
        target_include_directories(dw8_shader_lift_cli PRIVATE
            "${DW8_REPO_ROOT}/tools/shader_lift"
            "${DW8_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv"
            "${DW8_REPO_ROOT}/third_party/dxvk/include/spirv/include"
        )
        target_compile_options(dw8_shader_lift_cli PRIVATE -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter)
        target_link_libraries(dw8_shader_lift_cli PRIVATE Threads::Threads)
    endif()
endif()

# ===========================================================================
# Layer 0: dw8_debug_obs (FORBIDS -ffixed-x28, cpu.h, dispatch.h)
# ===========================================================================
set(DW8_DEBUG_OBS_SOURCES
    runtime/debug/dw8_crash_handler.c
    runtime/debug/dw8_ring_log.c
    runtime/debug/dw8_bug_bundle.c
)

add_library(dw8_debug_obs STATIC ${DW8_DEBUG_OBS_SOURCES})
target_include_directories(dw8_debug_obs PUBLIC
    "${DW8_REPO_ROOT}/runtime/debug"
)
target_compile_definitions(dw8_debug_obs PRIVATE
    DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
)
target_compile_options(dw8_debug_obs PRIVATE
    -O2
    -g
    -fno-omit-frame-pointer
    -ffunction-sections
    -fdata-sections
    ${DW8_TARGET_ARCH_BASE_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
)
set_source_files_properties(runtime/debug/dw8_crash_handler.c
    PROPERTIES COMPILE_OPTIONS "-Wframe-larger-than=4096"
)
target_link_libraries(dw8_debug_obs PUBLIC Threads::Threads dl)

# ===========================================================================
# Layer 1: w32_modern (FORBIDS -ffixed-x28; physically blind to cpu.h/dispatch.h)
# ===========================================================================
set(DW8_W32_MODERN_CORE_SOURCES
    runtime/win32/archive_vfs.c
    runtime/win32/atomic_file.c
    runtime/win32/save_backup.c
    runtime/input/sdl_input_backend.c
    runtime/audio/faudio_backend.c
    runtime/sched/dw8_sched.c
    runtime/sched/dw8_telemetry.c
    runtime/sched/dw8_surface_lease.c
    runtime/sched/dw8_present_pacer.c
    runtime/sched/dw8_frame_step_gov.c
    runtime/d3d9_bridge/d3d9_fmt_table.c
)

set(DW8_W32_MODERN_VK_SOURCES
    runtime/w32_modern/rhi/vk_adreno_rhi_device.cpp
    runtime/w32_modern/rhi/re_spirv/re-spirv.cpp
    runtime/vk_adreno/vk_adreno_core.cpp
    runtime/vk_adreno/vk_adreno_ops.cpp
    runtime/vk_adreno/vk_pso_prewarm.cpp
    runtime/vk_adreno/vk_micro_probe.cpp
    runtime/vk_adreno/vk_pass_bisector.cpp
    runtime/vk_adreno/vk_vvl_loader.cpp
    tools/shader_lift/sm3_ir.cpp
    tools/shader_lift/sm3_spv_emit.cpp
)

add_library(w32_modern STATIC
    ${DW8_W32_MODERN_CORE_SOURCES}
    ${DW8_W32_MODERN_VK_SOURCES}
)
target_include_directories(w32_modern PUBLIC
    "${DW8_REPO_ROOT}/runtime/w32_modern"
    "${DW8_REPO_ROOT}/runtime/w32_modern/rhi"
    "${DW8_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv"
    "${DW8_REPO_ROOT}/runtime/w32_modern/audio"
    "${DW8_REPO_ROOT}/runtime/win32"
    "${DW8_REPO_ROOT}/runtime/audio"
    "${DW8_REPO_ROOT}/runtime/input"
    "${DW8_REPO_ROOT}/runtime/sched"
    "${DW8_REPO_ROOT}/runtime/vk_adreno"
    "${DW8_REPO_ROOT}/tools/shader_lift"
    "${DW8_REPO_ROOT}/third_party/dxvk/include/vulkan/include"
    "${DW8_REPO_ROOT}/third_party/dxvk/include/spirv/include"
)
target_compile_definitions(w32_modern PUBLIC
    DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
    DW8_M2_MEMORY_GOV=1
    DW8_M2_STREAM_POOL_MIB=640
    DW8_M2_ORYON_PERF_MASK=0x1E
    DW8_ENABLE_VK_ADRENO=1
    DW8_HAVE_Y700_SCHED=1
    DW8_HAVE_Y700_TELEMETRY=1
)
target_compile_options(w32_modern PRIVATE
    -O3
    -g
    -ffunction-sections
    -fdata-sections
    ${DW8_TARGET_ARCH_BASE_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
)
target_link_libraries(w32_modern PUBLIC dw8_debug_obs Threads::Threads m dl ZLIB::ZLIB)

# ===========================================================================
# Layer 2: x86_librecomp (PRIVATE -ffixed-x28; guest arena, dispatch & ABI shims)
# ===========================================================================
set(DW8_X86_LIBRECOMP_SOURCES
    runtime/core/mem.c
    runtime/core/pe_loader.c
    runtime/core/dispatch.c
    runtime/core/dw8_stub_tracker.c
    runtime/core/dw8_level_watch.c
    runtime/hooks/dw8_hooks.c
    runtime/win32/seh_unwinder.c
    runtime/win32/steam_dlc_table.c
    runtime/d3d9_bridge/y700_glyphs.c
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
    runtime/x86_librecomp/shims/faudio_guest_bridge.c
    runtime/win32/kernel32_shim.c
    runtime/win32/user32_gdi32_shim.c
    runtime/win32/misc_win32_shim.c
    runtime/win32/steam_api_shim.c
    runtime/vcomp/vcomp_shim.c
    runtime/d3d9_bridge/d3d9_ctab.c
    runtime/d3d9_bridge/d3d9_shim.c
    runtime/audio/xaudio2_shim.c
    runtime/video/dshow_shim.c
    runtime/input/dinput8_shim.c
)

add_library(x86_librecomp STATIC ${DW8_X86_LIBRECOMP_SOURCES})
target_include_directories(x86_librecomp PUBLIC
    "${DW8_REPO_ROOT}/runtime/x86_librecomp"
    "${DW8_REPO_ROOT}/runtime/core"
    "${DW8_REPO_ROOT}/runtime/hooks"
    "${DW8_REPO_ROOT}/runtime/win32"
    "${DW8_REPO_ROOT}/runtime/d3d9_bridge"
    "${DW8_REPO_ROOT}/runtime/d3d9_bridge/sal_compat"
    "${DW8_REPO_ROOT}/third_party/DirectXMath/Inc"
    "${DW8_REPO_ROOT}/runtime/audio"
    "${DW8_REPO_ROOT}/runtime/input"
)
target_compile_definitions(x86_librecomp PUBLIC
    DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
    DW8_ENABLE_KTGL_HOOK=1
)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND NOT APPLE)
    target_compile_definitions(x86_librecomp PRIVATE DW8_USE_FIXED_X28=1)
endif()
target_compile_options(x86_librecomp PRIVATE
    -O3
    -g
    -ffunction-sections
    -fdata-sections
    ${DW8_TARGET_ARCH_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
)
target_link_libraries(x86_librecomp PUBLIC w32_modern dw8_debug_obs)

# ===========================================================================
# Layer 3: dw8_patches (OBJECT library, PRIVATE -ffixed-x28, linked ahead of archive)
# ===========================================================================
set(DW8_PATCHES_CXX_SOURCES
    patches/dw8/dw8_ui_keyconfig_patch.cpp
    patches/dw8/dw8_crt_wpn_audio_patch.cpp
    patches/dw8/dw8_ktgl_engine_patch.cpp
    runtime/ktgl_hook/ktgl_hook.cpp
)

add_library(dw8_patches OBJECT ${DW8_PATCHES_CXX_SOURCES})
target_include_directories(dw8_patches PRIVATE
    "${DW8_REPO_ROOT}/runtime/x86_librecomp"
    "${DW8_REPO_ROOT}/runtime/core"
    "${DW8_REPO_ROOT}/runtime/hooks"
    "${DW8_REPO_ROOT}/runtime/win32"
    "${DW8_REPO_ROOT}/runtime/d3d9_bridge"
    "${DW8_REPO_ROOT}/runtime/ktgl_hook"
    "${DW8_REPO_ROOT}/runtime/vk_adreno"
    "${DW8_REPO_ROOT}/runtime/w32_modern/rhi"
    "${DW8_REPO_ROOT}/runtime/debug"
)
target_compile_definitions(dw8_patches PRIVATE
    DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
    DW8_ENABLE_VK_ADRENO=1
    DW8_ENABLE_KTGL_HOOK=1
)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND NOT APPLE)
    target_compile_definitions(dw8_patches PRIVATE DW8_USE_FIXED_X28=1)
endif()
target_compile_options(dw8_patches PRIVATE
    -O3
    -g
    -ffunction-sections
    -fdata-sections
    ${DW8_TARGET_ARCH_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
)

# ===========================================================================
# CTest Contract Suites (x86_function ABI + standalone Layer-1 w32_modern RHI)
# ===========================================================================
enable_testing()

add_executable(test_x86_function tests/test_x86_function.cpp)
target_include_directories(test_x86_function PRIVATE
    "${DW8_REPO_ROOT}/runtime/x86_librecomp"
)
target_compile_options(test_x86_function PRIVATE -O2 -UNDEBUG -Wall -Wextra -Werror)
add_test(NAME test_x86_function COMMAND test_x86_function)

add_executable(test_w32_thin_rhi runtime/w32_modern/rhi/rhi_contract_main.cpp)
target_compile_options(test_w32_thin_rhi PRIVATE -O2 -UNDEBUG -Wall -Wextra -Werror)
target_link_libraries(test_w32_thin_rhi PRIVATE w32_modern dw8_debug_obs)
add_test(NAME test_w32_thin_rhi COMMAND test_w32_thin_rhi)

# ===========================================================================
# Desktop Host Targets
# ===========================================================================
if(DW8_BUILD_HOST_PC)
    set(_DW8_HOST_DET_SRCS "")
    if(_DW8_TEST_AUTOMATION_INT EQUAL 1)
        list(APPEND _DW8_HOST_DET_SRCS
            host_pc/dw8_det_runtime.c
            host_pc/dw8_mem_scan.c
            host_pc/dw8_nav_bot.c
            host_pc/dw8_test_bot.c
            host_pc/dw8_combat_bot.c
        )
    endif()

    add_executable(smoke_test
        host_pc/smoke_test.c
        ${_DW8_HOST_DET_SRCS}
        $<TARGET_OBJECTS:dw8_patches>
        patches/dw8/dw8_standalone_imp_stubs.cpp
    )
    target_compile_definitions(smoke_test PRIVATE DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT})
    target_compile_options(smoke_test PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra)
    target_link_options(smoke_test PRIVATE ${_DW8_HOST_GC_LINK_OPTS})
    target_link_libraries(smoke_test PRIVATE x86_librecomp w32_modern dw8_debug_obs)

    set(DW8_LIFTED_ARCHIVE "${DW8_REPO_ROOT}/build/lifted/libdw8_lifted.a")
    if(DW8_LINK_LIFTED AND EXISTS "${DW8_LIFTED_ARCHIVE}")
        add_executable(dw8_host
            host_pc/main.c
            ${_DW8_HOST_DET_SRCS}
            $<TARGET_OBJECTS:dw8_patches>
        )
        target_compile_definitions(dw8_host PRIVATE DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT})
        target_compile_options(dw8_host PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra)
        target_link_options(dw8_host PRIVATE ${_DW8_HOST_EXE_LINK_OPTS})
        target_link_libraries(dw8_host PRIVATE "${DW8_LIFTED_ARCHIVE}" x86_librecomp w32_modern dw8_debug_obs)

        set(DW8_DXVK_X64_DIR "${DW8_REPO_ROOT}/build/dxvk_native_x64")
        set(DW8_FAUDIO_X64_LIB "${DW8_REPO_ROOT}/build/faudio_x64/libFAudio.a")
        set(DW8_FFMPEG_X64_DIR "${DW8_REPO_ROOT}/build/ffmpeg_x64")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(SDL2 QUIET sdl2)
        endif()

        # Offline x86-64 pixel-reference baseline only (dxvk-native is strictly host-side)
        if(DW8_ENABLE_FULL_BACKEND AND SDL2_FOUND AND
           EXISTS "${DW8_DXVK_X64_DIR}/lib/libdxvk_d3d9.so" AND
           EXISTS "${DW8_FAUDIO_X64_LIB}")
            set(_DW8_HOST_FFMPEG_LIBS "")
            set(_DW8_HOST_FFMPEG_DEFS "")
            set(_DW8_HOST_FFMPEG_INCS "")
            if(EXISTS "${DW8_FFMPEG_X64_DIR}/lib/libavcodec.a" AND
               EXISTS "${DW8_FFMPEG_X64_DIR}/include/libavcodec/avcodec.h")
                set(_DW8_HOST_FFMPEG_DEFS "DW8_ENABLE_FFMPEG=1")
                set(_DW8_HOST_FFMPEG_INCS "${DW8_FFMPEG_X64_DIR}/include")
                set(_DW8_HOST_FFMPEG_LIBS
                    "${DW8_FFMPEG_X64_DIR}/lib/libavformat.a"
                    "${DW8_FFMPEG_X64_DIR}/lib/libavcodec.a"
                    "${DW8_FFMPEG_X64_DIR}/lib/libswresample.a"
                    "${DW8_FFMPEG_X64_DIR}/lib/libswscale.a"
                    "${DW8_FFMPEG_X64_DIR}/lib/libavutil.a"
                )
            endif()

            add_executable(dw8_host_full
                host_pc/main.c
                ${_DW8_HOST_DET_SRCS}
                $<TARGET_OBJECTS:dw8_patches>
                ${DW8_W32_MODERN_CORE_SOURCES}
                ${DW8_X86_LIBRECOMP_SOURCES}
                host_pc/dxvk_oracle/dxvk_backend.cpp
            )
            target_compile_definitions(dw8_host_full PRIVATE
                DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
                DW8_ENABLE_DXVK_NATIVE=1
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                DW8_ENABLE_KTGL_HOOK=1
                DW8_M2_MEMORY_GOV=1
                DW8_M2_STREAM_POOL_MIB=640
                DW8_M2_ORYON_PERF_MASK=0x1E
                DW8_HAVE_Y700_SCHED=1
                DW8_HAVE_Y700_TELEMETRY=1
                ${_DW8_HOST_FFMPEG_DEFS}
            )
            target_include_directories(dw8_host_full PRIVATE
                "${DW8_REPO_ROOT}/runtime/w32_modern"
                "${DW8_REPO_ROOT}/runtime/w32_modern/rhi"
                "${DW8_REPO_ROOT}/runtime/w32_modern/audio"
                "${DW8_REPO_ROOT}/runtime/x86_librecomp"
                "${DW8_REPO_ROOT}/runtime/core"
                "${DW8_REPO_ROOT}/runtime/hooks"
                "${DW8_REPO_ROOT}/runtime/win32"
                "${DW8_REPO_ROOT}/runtime/d3d9_bridge"
                "${DW8_REPO_ROOT}/runtime/d3d9_bridge/sal_compat"
                "${DW8_REPO_ROOT}/runtime/sched"
                "${DW8_REPO_ROOT}/runtime/ktgl_hook"
                "${DW8_REPO_ROOT}/runtime/vk_adreno"
                "${DW8_REPO_ROOT}/tools/shader_lift"
                "${DW8_REPO_ROOT}/third_party/DirectXMath/Inc"
                "${DW8_REPO_ROOT}/third_party/FAudio/include"
                "${DW8_REPO_ROOT}/runtime/audio"
                "${DW8_REPO_ROOT}/runtime/input"
                "${DW8_DXVK_X64_DIR}/include/dxvk"
                ${_DW8_HOST_FFMPEG_INCS}
                ${SDL2_INCLUDE_DIRS}
            )
            target_compile_options(dw8_host_full PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra -Wno-unused-parameter)
            target_link_options(dw8_host_full PRIVATE "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${DW8_DXVK_X64_DIR}/lib")
            target_link_libraries(dw8_host_full PRIVATE
                "${DW8_LIFTED_ARCHIVE}"
                dw8_debug_obs
                "${DW8_FAUDIO_X64_LIB}"
                "${DW8_DXVK_X64_DIR}/lib/libdxvk_d3d9.so"
                ${_DW8_HOST_FFMPEG_LIBS}
                ${SDL2_LIBRARIES}
                Threads::Threads
                ZLIB::ZLIB
                m
                dl
            )

            # Host vk_adreno native target (w32_modern_y700 isolated without -ffixed-x28/cpu.h + x86_librecomp + dw8_patches)
            add_library(w32_modern_y700 STATIC
                ${DW8_W32_MODERN_CORE_SOURCES}
                ${DW8_W32_MODERN_VK_SOURCES}
            )
            target_compile_definitions(w32_modern_y700 PRIVATE
                DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                DW8_ENABLE_VK_ADRENO=1
                DW8_M2_MEMORY_GOV=1
                DW8_M2_STREAM_POOL_MIB=640
                DW8_M2_ORYON_PERF_MASK=0x1E
                DW8_HAVE_Y700_SCHED=1
                DW8_HAVE_Y700_TELEMETRY=1
            )
            target_include_directories(w32_modern_y700 PRIVATE
                "${DW8_REPO_ROOT}/runtime/w32_modern"
                "${DW8_REPO_ROOT}/runtime/w32_modern/rhi"
                "${DW8_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv"
                "${DW8_REPO_ROOT}/runtime/w32_modern/audio"
                "${DW8_REPO_ROOT}/runtime/win32"
                "${DW8_REPO_ROOT}/runtime/d3d9_bridge"
                "${DW8_REPO_ROOT}/runtime/sched"
                "${DW8_REPO_ROOT}/runtime/vk_adreno"
                "${DW8_REPO_ROOT}/tools/shader_lift"
                "${DW8_REPO_ROOT}/third_party/dxvk/include/vulkan/include"
                "${DW8_REPO_ROOT}/third_party/dxvk/include/spirv/include"
                "${DW8_REPO_ROOT}/third_party/FAudio/include"
                "${DW8_REPO_ROOT}/runtime/audio"
                "${DW8_REPO_ROOT}/runtime/input"
                ${SDL2_INCLUDE_DIRS}
            )
            target_compile_options(w32_modern_y700 PRIVATE
                -O3 -g -funsigned-char -ffunction-sections -fdata-sections
                ${DW8_TARGET_ARCH_BASE_FLAGS}
                -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
            )
            target_link_libraries(w32_modern_y700 PUBLIC dw8_debug_obs)

            add_executable(dw8_host_y700
                host_pc/main.c
                ${_DW8_HOST_DET_SRCS}
                $<TARGET_OBJECTS:dw8_patches>
                ${DW8_X86_LIBRECOMP_SOURCES}
            )
            target_compile_definitions(dw8_host_y700 PRIVATE
                DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                DW8_ENABLE_VK_ADRENO=1
                DW8_ENABLE_KTGL_HOOK=1
                DW8_M2_MEMORY_GOV=1
                DW8_M2_STREAM_POOL_MIB=640
                DW8_M2_ORYON_PERF_MASK=0x1E
                DW8_HAVE_Y700_SCHED=1
                DW8_HAVE_Y700_TELEMETRY=1
                ${_DW8_HOST_FFMPEG_DEFS}
            )
            target_include_directories(dw8_host_y700 PRIVATE
                "${DW8_REPO_ROOT}/runtime/w32_modern"
                "${DW8_REPO_ROOT}/runtime/w32_modern/rhi"
                "${DW8_REPO_ROOT}/runtime/w32_modern/audio"
                "${DW8_REPO_ROOT}/runtime/x86_librecomp"
                "${DW8_REPO_ROOT}/runtime/core"
                "${DW8_REPO_ROOT}/runtime/hooks"
                "${DW8_REPO_ROOT}/runtime/win32"
                "${DW8_REPO_ROOT}/runtime/d3d9_bridge"
                "${DW8_REPO_ROOT}/runtime/d3d9_bridge/sal_compat"
                "${DW8_REPO_ROOT}/runtime/sched"
                "${DW8_REPO_ROOT}/runtime/ktgl_hook"
                "${DW8_REPO_ROOT}/runtime/vk_adreno"
                "${DW8_REPO_ROOT}/third_party/DirectXMath/Inc"
                "${DW8_REPO_ROOT}/third_party/FAudio/include"
                "${DW8_REPO_ROOT}/runtime/audio"
                "${DW8_REPO_ROOT}/runtime/input"
                ${_DW8_HOST_FFMPEG_INCS}
                ${SDL2_INCLUDE_DIRS}
            )
            target_compile_options(dw8_host_y700 PRIVATE -O3 -g -funsigned-char -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra -Wno-unused-parameter)
            target_link_options(dw8_host_y700 PRIVATE "-Wl,--gc-sections" "-rdynamic"
                "-Wl,-u,dw8_atomic_write_file"
                "-Wl,-u,dw8_android_acquire_window_for_present"
                "-Wl,-u,dw8_watchdog_heartbeat"
                "-Wl,-u,dw8_crash_register_vk_breadcrumbs"
                "-Wl,-u,dw8_hitch_record"
                "-Wl,-u,dw8_w32_rhi_self_check")
            target_link_libraries(dw8_host_y700 PRIVATE
                "${DW8_LIFTED_ARCHIVE}"
                w32_modern_y700
                dw8_debug_obs
                "${DW8_FAUDIO_X64_LIB}"
                ${_DW8_HOST_FFMPEG_LIBS}
                ${SDL2_LIBRARIES}
                Threads::Threads
                ZLIB::ZLIB
                m
                dl
            )
        endif()
    endif()
endif()
