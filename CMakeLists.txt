cmake_minimum_required(VERSION 3.22)
project(dw8_recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(ANDROID)
    add_subdirectory(android/app/src/main/cpp)
    return()
endif()

option(DW8_BUILD_HOST_PC      "Build desktop PC host and smoke_test targets" ON)
option(DW8_LINK_LIFTED        "Link prebuilt build/lifted/libdw8_lifted.a into dw8_host" ON)
option(DW8_ENABLE_FULL_BACKEND "Auto-enable dxvk-native + FAudio + SDL2 when prebuilt libs exist" ON)

set(DW8_RUNTIME_C_SOURCES
    runtime/core/mem.c
    runtime/core/dispatch.c
    runtime/core/pe_loader.c
    runtime/win32/kernel32_shim.c
    runtime/win32/user32_gdi32_shim.c
    runtime/win32/misc_win32_shim.c
    runtime/win32/steam_api_shim.c
    runtime/vcomp/vcomp_shim.c
    runtime/d3d9_bridge/d3d9_ctab.c
    runtime/d3d9_bridge/d3d9_shim.c
    runtime/d3d9_bridge/rp6_glyphs.c
    runtime/audio/xaudio2_shim.c
    runtime/video/dshow_shim.c
    runtime/input/dinput8_shim.c
)

set(DW8_RUNTIME_CXX_SOURCES
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
)

add_library(dw8_runtime STATIC
    ${DW8_RUNTIME_C_SOURCES}
    ${DW8_RUNTIME_CXX_SOURCES}
)

target_include_directories(dw8_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge/sal_compat"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DirectXMath/Inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/input"
)

target_compile_options(dw8_runtime PRIVATE
    -O3
    -g
    -ffunction-sections
    -fdata-sections
    -Wall
    -Wextra
    -Wno-unused-parameter
)

find_package(Threads REQUIRED)
target_link_libraries(dw8_runtime PUBLIC Threads::Threads m dl)

if(DW8_BUILD_HOST_PC)
    add_executable(smoke_test host_pc/smoke_test.c)
    target_compile_options(smoke_test PRIVATE -O3 -g -ffunction-sections -fdata-sections -Wall -Wextra)
    target_link_options(smoke_test PRIVATE "-Wl,--gc-sections")
    target_link_libraries(smoke_test PRIVATE dw8_runtime)

    set(DW8_LIFTED_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/build/lifted/libdw8_lifted.a")
    if(DW8_LINK_LIFTED AND EXISTS "${DW8_LIFTED_ARCHIVE}")
        add_executable(dw8_host host_pc/main.c)
        target_compile_options(dw8_host PRIVATE -O3 -g -ffunction-sections -fdata-sections -Wall -Wextra)
        target_link_options(dw8_host PRIVATE "-Wl,--gc-sections" "-rdynamic")
        target_link_libraries(dw8_host PRIVATE "${DW8_LIFTED_ARCHIVE}" dw8_runtime)

        set(DW8_DXVK_X64_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/dxvk_native_x64")
        set(DW8_FAUDIO_X64_LIB "${CMAKE_CURRENT_SOURCE_DIR}/build/faudio_x64/libFAudio.a")
        set(DW8_FFMPEG_X64_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/ffmpeg_x64")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(SDL2 QUIET sdl2)
        endif()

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
                ${DW8_RUNTIME_C_SOURCES}
                ${DW8_RUNTIME_CXX_SOURCES}
                runtime/audio/faudio_backend.c
                runtime/input/sdl_input_backend.c
                runtime/d3d9_bridge/dxvk_backend.cpp
            )
            target_compile_definitions(dw8_host_full PRIVATE
                DW8_ENABLE_DXVK_NATIVE=1
                DW8_ENABLE_FAUDIO=1
                DW8_ENABLE_SDL2=1
                ${_DW8_HOST_FFMPEG_DEFS}
            )
            target_include_directories(dw8_host_full PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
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
            )
            target_compile_options(dw8_host_full PRIVATE -O3 -g -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter)
            target_link_options(dw8_host_full PRIVATE "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${DW8_DXVK_X64_DIR}/lib")
            target_link_libraries(dw8_host_full PRIVATE
                "${DW8_LIFTED_ARCHIVE}"
                "${DW8_FAUDIO_X64_LIB}"
                "${DW8_DXVK_X64_DIR}/lib/libdxvk_d3d9.so"
                ${_DW8_HOST_FFMPEG_LIBS}
                ${SDL2_LIBRARIES}
                Threads::Threads
                m
                dl
            )
        endif()
    endif()
endif()
