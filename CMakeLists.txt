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
    if(NOT _DW8_TEST_AUTOMATION_INT EQUAL 0)
        message(FATAL_ERROR "RT-C08 violation: DW8_TEST_AUTOMATION must be 0 for all Android builds (got '${DW8_TEST_AUTOMATION}')")
    endif()
    add_subdirectory(android/app/src/main/cpp)
    return()
endif()

message(STATUS "Host DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}")

set(DW8_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

option(DW8_BUILD_HOST_PC      "Build desktop PC host and smoke_test targets" ON)
option(DW8_LINK_LIFTED        "Link prebuilt build/lifted/libdw8_lifted.a into dw8_host" ON)
option(DW8_ENABLE_FULL_BACKEND "Auto-enable dxvk-native + FAudio + SDL2 when prebuilt libs exist" ON)

set(DW8_RUNTIME_C_SOURCES
    runtime/core/mem.c
    runtime/core/dispatch.c
    runtime/core/pe_loader.c
    runtime/hooks/dw8_hooks.c
    runtime/win32/kernel32_shim.c
    runtime/win32/archive_vfs.c
    runtime/win32/user32_gdi32_shim.c
    runtime/win32/misc_win32_shim.c
    runtime/win32/steam_api_shim.c
    runtime/vcomp/vcomp_shim.c
    runtime/d3d9_bridge/d3d9_ctab.c
    runtime/d3d9_bridge/d3d9_shim.c
    runtime/d3d9_bridge/y700_glyphs.c
    runtime/audio/xaudio2_shim.c
    runtime/video/dshow_shim.c
    runtime/input/dinput8_shim.c
)

# Host/WSL2 builds link unified y700-sim-kit when available; Android ARM64 keeps runtime/sim/y700_sim.c (-ffixed-x28).
set(Y700_SIM_KIT_DIR "" CACHE PATH "Path to unified y700-sim-kit root")
set(_DW8_SIM_KIT_FOUND OFF)
set(_DW8_SIM_KIT_CANDIDATES
    "${Y700_SIM_KIT_DIR}"
    "$ENV{Y700_SIM_KIT_DIR}"
    "$ENV{HOME}/workspace/y700-sim-kit"
    "${CMAKE_CURRENT_SOURCE_DIR}/../y700-sim-kit"
    "/mnt/d/BaiduNetdiskDownload/y700_universal_sim_kit_bundle/y700-sim-kit"
)
foreach(_cand ${_DW8_SIM_KIT_CANDIDATES})
    if(NOT _DW8_SIM_KIT_FOUND AND _cand AND
       EXISTS "${_cand}/include/y700_sim.h" AND
       EXISTS "${_cand}/build/liby700_sim.a")
        set(DW8_Y700_SIM_KIT_ROOT "${_cand}")
        set(_DW8_SIM_KIT_FOUND ON)
    endif()
endforeach()

set(DW8_SIM_KIT_INCLUDES "")
set(DW8_SIM_KIT_DEFS "")
set(DW8_SIM_KIT_LIBS "")
if(_DW8_SIM_KIT_FOUND)
    message(STATUS "Linking unified y700-sim-kit from: ${DW8_Y700_SIM_KIT_ROOT}")
    set(DW8_SIM_KIT_INCLUDES "${DW8_Y700_SIM_KIT_ROOT}/include")
    set(DW8_SIM_KIT_DEFS "DW8_USE_Y700_SIM_KIT=1")
    set(DW8_SIM_KIT_LIBS "${DW8_Y700_SIM_KIT_ROOT}/build/liby700_sim.a")
else()
    message(STATUS "y700-sim-kit not found; falling back to bundled runtime/sim/y700_sim.c")
    list(APPEND DW8_RUNTIME_C_SOURCES runtime/sim/y700_sim.c)
endif()

set(DW8_RUNTIME_CXX_SOURCES
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
)

# Optional per-milestone modular fragments (M1..M4 register additional sources/includes/libs)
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

add_library(dw8_runtime STATIC
    ${DW8_RUNTIME_C_SOURCES}
    ${DW8_RUNTIME_CXX_SOURCES}
    ${DW8_MOD_RUNTIME_SOURCES}
)

target_include_directories(dw8_runtime PUBLIC
    ${DW8_SIM_KIT_INCLUDES}
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/hooks"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/sim"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge/sal_compat"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DirectXMath/Inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/input"
    ${DW8_MOD_INCLUDE_DIRS}
)

target_compile_definitions(dw8_runtime PUBLIC
    DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
    ${DW8_SIM_KIT_DEFS}
    ${DW8_MOD_COMPILE_DEFS}
)

set(DW8_DEBUG_C_SOURCES
    runtime/debug/dw8_crash_handler.c
    runtime/debug/dw8_ring_log.c
)

set(DW8_TARGET_ARCH_BASE_FLAGS "")
set(DW8_TARGET_ARCH_FLAGS "")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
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
    target_compile_definitions(dw8_runtime PRIVATE DW8_USE_FIXED_X28=1)
endif()

add_library(dw8_debug_obs STATIC ${DW8_DEBUG_C_SOURCES})
target_include_directories(dw8_debug_obs PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runtime/debug")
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

target_compile_options(dw8_runtime PRIVATE
    -O3
    -g
    -ffunction-sections
    -fdata-sections
    ${DW8_TARGET_ARCH_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
target_link_libraries(dw8_runtime PUBLIC ${DW8_SIM_KIT_LIBS} Threads::Threads m dl ZLIB::ZLIB ${DW8_MOD_LINK_LIBS})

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

    add_executable(smoke_test host_pc/smoke_test.c ${_DW8_HOST_DET_SRCS})
    target_compile_definitions(smoke_test PRIVATE DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT})
    target_compile_options(smoke_test PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra)
    target_link_options(smoke_test PRIVATE "-Wl,--gc-sections")
    target_link_libraries(smoke_test PRIVATE dw8_runtime dw8_debug_obs)

    add_executable(y700_twin_selftest tools/sim/y700_twin_selftest.c ${_DW8_HOST_DET_SRCS})
    target_compile_definitions(y700_twin_selftest PRIVATE DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT})
    target_compile_options(y700_twin_selftest PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra)
    target_link_options(y700_twin_selftest PRIVATE "-Wl,--gc-sections")
    target_link_libraries(y700_twin_selftest PRIVATE dw8_runtime dw8_debug_obs)

    set(DW8_LIFTED_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/build/lifted/libdw8_lifted.a")
    if(DW8_LINK_LIFTED AND EXISTS "${DW8_LIFTED_ARCHIVE}")
        set(_DW8_WPN_WRAP_OPTS
            "-Wl,--wrap=L_008AEFA0" "-Wl,--wrap=L_008B0500"
            "-Wl,--wrap=L_0086BBF0" "-Wl,--wrap=L_0086BAF0"
            "-Wl,--wrap=L_0086BA50" "-Wl,--wrap=L_0083B450"
            "-Wl,--wrap=L_008B8410" "-Wl,--wrap=L_008B8C00"
            "-Wl,--wrap=L_0086BC90" "-Wl,--wrap=L_008A89A0"
        )
        if(_DW8_TEST_AUTOMATION_INT)
            list(APPEND _DW8_WPN_WRAP_OPTS "-Wl,--wrap=L_00901580")
        endif()
        add_executable(dw8_host host_pc/main.c ${_DW8_HOST_DET_SRCS})
        target_compile_definitions(dw8_host PRIVATE DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT})
        target_compile_options(dw8_host PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra)
        target_link_options(dw8_host PRIVATE "-Wl,--gc-sections" "-rdynamic" ${_DW8_WPN_WRAP_OPTS})
        target_link_libraries(dw8_host PRIVATE "${DW8_LIFTED_ARCHIVE}" dw8_runtime dw8_debug_obs)

        set(DW8_DXVK_X64_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/dxvk_native_x64")
        set(DW8_FAUDIO_X64_LIB "${CMAKE_CURRENT_SOURCE_DIR}/build/faudio_x64/libFAudio.a")
        set(DW8_FFMPEG_X64_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/ffmpeg_x64")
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
                ${DW8_RUNTIME_C_SOURCES}
                ${DW8_RUNTIME_CXX_SOURCES}
                ${DW8_MOD_RUNTIME_SOURCES}
                runtime/audio/faudio_backend.c
                runtime/input/sdl_input_backend.c
                runtime/d3d9_bridge/dxvk_backend.cpp
            )
            target_compile_definitions(dw8_host_full PRIVATE
                DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
                DW8_ENABLE_DXVK_NATIVE=1
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                ${DW8_SIM_KIT_DEFS}
                ${_DW8_HOST_FFMPEG_DEFS}
                ${DW8_MOD_COMPILE_DEFS}
            )
            target_include_directories(dw8_host_full PRIVATE
                ${DW8_SIM_KIT_INCLUDES}
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/hooks"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/sim"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win32"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge/sal_compat"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DirectXMath/Inc"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/FAudio/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/input"
                "${DW8_DXVK_X64_DIR}/include/dxvk"
                ${_DW8_HOST_FFMPEG_INCS}
                ${SDL2_INCLUDE_DIRS}
                ${DW8_MOD_INCLUDE_DIRS}
            )
            target_compile_options(dw8_host_full PRIVATE -O3 -g -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra -Wno-unused-parameter)
            target_link_options(dw8_host_full PRIVATE "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${DW8_DXVK_X64_DIR}/lib"
                ${_DW8_WPN_WRAP_OPTS})
            target_link_libraries(dw8_host_full PRIVATE
                "${DW8_LIFTED_ARCHIVE}"
                dw8_debug_obs
                "${DW8_FAUDIO_X64_LIB}"
                "${DW8_DXVK_X64_DIR}/lib/libdxvk_d3d9.so"
                ${DW8_SIM_KIT_LIBS}
                ${_DW8_HOST_FFMPEG_LIBS}
                ${SDL2_LIBRARIES}
                ${DW8_MOD_LINK_LIBS}
                Threads::Threads
                ZLIB::ZLIB
                m
                dl
            )

            # Y700 production-stack simulator (vk_adreno + ktgl_hook + FAudio + SDL2 + FFmpeg, NO dxvk-native)
            add_executable(dw8_host_y700
                host_pc/main.c
                ${_DW8_HOST_DET_SRCS}
                ${DW8_RUNTIME_C_SOURCES}
                ${DW8_RUNTIME_CXX_SOURCES}
                ${DW8_MOD_RUNTIME_SOURCES}
                runtime/audio/faudio_backend.c
                runtime/input/sdl_input_backend.c
            )
            target_compile_definitions(dw8_host_y700 PRIVATE
                DW8_TEST_AUTOMATION=${_DW8_TEST_AUTOMATION_INT}
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                ${DW8_SIM_KIT_DEFS}
                ${_DW8_HOST_FFMPEG_DEFS}
                ${DW8_MOD_COMPILE_DEFS}
            )
            target_include_directories(dw8_host_y700 PRIVATE
                ${DW8_SIM_KIT_INCLUDES}
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/hooks"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/sim"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win32"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge/sal_compat"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DirectXMath/Inc"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/FAudio/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio"
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/input"
                ${_DW8_HOST_FFMPEG_INCS}
                ${SDL2_INCLUDE_DIRS}
                ${DW8_MOD_INCLUDE_DIRS}
            )
            target_compile_options(dw8_host_y700 PRIVATE -O3 -g -funsigned-char -ffunction-sections -fdata-sections ${DW8_TARGET_ARCH_FLAGS} -Wall -Wextra -Wno-unused-parameter)
            target_link_options(dw8_host_y700 PRIVATE "-Wl,--gc-sections" "-rdynamic"
                ${_DW8_WPN_WRAP_OPTS}
                "-Wl,-u,dw8_atomic_write_file"
                "-Wl,-u,dw8_android_acquire_window_for_present"
                "-Wl,-u,dw8_watchdog_heartbeat"
                "-Wl,-u,dw8_crash_register_vk_breadcrumbs"
                "-Wl,-u,dw8_hitch_record")
            target_link_libraries(dw8_host_y700 PRIVATE
                "${DW8_LIFTED_ARCHIVE}"
                dw8_debug_obs
                "${DW8_FAUDIO_X64_LIB}"
                ${DW8_SIM_KIT_LIBS}
                ${_DW8_HOST_FFMPEG_LIBS}
                ${SDL2_LIBRARIES}
                ${DW8_MOD_LINK_LIBS}
                Threads::Threads
                ZLIB::ZLIB
                m
                dl
            )
        endif()
    endif()
endif()
