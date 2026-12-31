# cmake/m3_sources.cmake
# Milestone M3: ktgl high-level pass interception, SM3.0 SPIR-V shader lifter & Adreno 840 Vulkan 1.4 backend

list(APPEND DW8_MOD_RUNTIME_SOURCES
    "${DW8_REPO_ROOT}/runtime/ktgl_hook/ktgl_hook.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_adreno_core.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_adreno_ops.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_pso_prewarm.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_micro_probe.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_pass_bisector.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_vvl_loader.cpp"
    "${DW8_REPO_ROOT}/tools/shader_lift/sm3_ir.cpp"
    "${DW8_REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp"
)

set_source_files_properties(
    "${DW8_REPO_ROOT}/runtime/ktgl_hook/ktgl_hook.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_adreno_core.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_adreno_ops.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_pso_prewarm.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_micro_probe.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_pass_bisector.cpp"
    "${DW8_REPO_ROOT}/runtime/vk_adreno/vk_vvl_loader.cpp"
    "${DW8_REPO_ROOT}/tools/shader_lift/sm3_ir.cpp"
    "${DW8_REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp"
    PROPERTIES COMPILE_OPTIONS "-std=c++20;-Wno-unused-parameter;-Wno-missing-field-initializers"
)

list(APPEND DW8_MOD_INCLUDE_DIRS
    "${DW8_REPO_ROOT}/runtime/ktgl_hook"
    "${DW8_REPO_ROOT}/runtime/vk_adreno"
    "${DW8_REPO_ROOT}/tools/shader_lift"
)

list(APPEND DW8_MOD_COMPILE_DEFS
    DW8_ENABLE_VK_ADRENO=1
    DW8_ENABLE_KTGL_HOOK=1
)

if(DW8_BUILD_HOST_PC AND NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
    if(NOT TARGET dw8_shader_lift_cli)
        add_executable(dw8_shader_lift_cli
            "${DW8_REPO_ROOT}/tools/shader_lift/dw8_shader_lift_cli.cpp"
            "${DW8_REPO_ROOT}/tools/shader_lift/sm3_ir.cpp"
            "${DW8_REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp"
        )
        target_include_directories(dw8_shader_lift_cli PRIVATE "${DW8_REPO_ROOT}/tools/shader_lift")
        target_compile_options(dw8_shader_lift_cli PRIVATE -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter)
        target_link_libraries(dw8_shader_lift_cli PRIVATE Threads::Threads)
    endif()
endif()
