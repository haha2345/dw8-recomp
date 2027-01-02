cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(dw8_shader_lift LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

find_package(Threads REQUIRED)

set(_DW8_SL_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

if(NOT TARGET dw8_shader_lift_lib)
    add_library(dw8_shader_lift_lib STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/sm3_ir.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/sm3_spv_emit.cpp"
        "${_DW8_SL_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp"
    )
    target_include_directories(dw8_shader_lift_lib PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${_DW8_SL_REPO_ROOT}/runtime/w32_modern/rhi/re_spirv"
        "${_DW8_SL_REPO_ROOT}/third_party/dxvk/include/spirv/include"
    )
    target_compile_options(dw8_shader_lift_lib PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(dw8_shader_lift_lib PUBLIC Threads::Threads)
endif()

if(NOT TARGET dw8_shader_lift_cli AND NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
    add_executable(dw8_shader_lift_cli
        "${CMAKE_CURRENT_SOURCE_DIR}/dw8_shader_lift_cli.cpp"
    )
    target_include_directories(dw8_shader_lift_cli PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_compile_options(dw8_shader_lift_cli PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
    target_link_libraries(dw8_shader_lift_cli PRIVATE dw8_shader_lift_lib Threads::Threads)
endif()
