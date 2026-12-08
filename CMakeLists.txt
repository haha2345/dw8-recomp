cmake_minimum_required(VERSION 3.22)
project(dw8_recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(DW8_BUILD_HOST_PC "Build desktop PC host for rapid bring-up and debugging" ON)
option(DW8_ENABLE_LIFTED_CODE "Compile locally generated lifted C sources in generated/" OFF)
option(DW8_VCOMP_SINGLE_THREAD_STUB "Run OpenMP (_vcomp_fork) synchronously on 1 thread for early bring-up" ON)
option(DW8_VIDEO_SKIP_STUB "Stub DirectShow movie playback to immediately complete" ON)

message(STATUS "dw8-recomp target system: ${CMAKE_SYSTEM_NAME} (${CMAKE_SYSTEM_PROCESSOR})")
message(STATUS "DW8_VCOMP_SINGLE_THREAD_STUB=${DW8_VCOMP_SINGLE_THREAD_STUB}")
message(STATUS "DW8_VIDEO_SKIP_STUB=${DW8_VIDEO_SKIP_STUB}")

# Runtime libraries will be added incrementally as Phase 1/2 progresses:
# - runtime/core
# - runtime/win32
# - runtime/vcomp
# - runtime/d3d9_bridge
# - runtime/audio
# - runtime/video
# - runtime/input
