# host_pc/modules.d/m3.sh
# Milestone M3: ktgl pass hooks, SM3.0 SPIR-V shader lifter, and Adreno 840 Vulkan 1.4 backend

MOD_CXX_SOURCES+=(
    "runtime/ktgl_hook/ktgl_hook.cpp"
    "runtime/vk_adreno/vk_adreno_core.cpp"
    "runtime/vk_adreno/vk_adreno_ops.cpp"
    "runtime/vk_adreno/vk_pso_prewarm.cpp"
    "runtime/vk_adreno/vk_micro_probe.cpp"
    "runtime/vk_adreno/vk_pass_bisector.cpp"
    "runtime/vk_adreno/vk_vvl_loader.cpp"
    "runtime/w32_modern/rhi/re_spirv/re-spirv.cpp"
    "tools/shader_lift/sm3_ir.cpp"
    "tools/shader_lift/sm3_spv_emit.cpp"
)

MOD_CFLAGS="${MOD_CFLAGS} -I${REPO_ROOT}/runtime/ktgl_hook -I${REPO_ROOT}/runtime/vk_adreno -I${REPO_ROOT}/runtime/w32_modern/rhi/re_spirv -I${REPO_ROOT}/third_party/dxvk/include/spirv/include -I${REPO_ROOT}/tools/shader_lift -DDW8_ENABLE_VK_ADRENO=1 -DDW8_ENABLE_KTGL_HOOK=1"
MOD_CXXFLAGS="${MOD_CXXFLAGS} -I${REPO_ROOT}/runtime/ktgl_hook -I${REPO_ROOT}/runtime/vk_adreno -I${REPO_ROOT}/runtime/w32_modern/rhi/re_spirv -I${REPO_ROOT}/third_party/dxvk/include/spirv/include -I${REPO_ROOT}/tools/shader_lift -DDW8_ENABLE_VK_ADRENO=1 -DDW8_ENABLE_KTGL_HOOK=1 -Wno-unused-parameter -Wno-missing-field-initializers"

if [[ -n "${BUILD_DIR:-}" ]] && command -v "${CXX:-clang++}" >/dev/null 2>&1; then
    mkdir -p "${BUILD_DIR}"
    if [[ ! -x "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/tools/shader_lift/sm3_ir.cpp" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/tools/shader_lift/sm3_ir.h" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/tools/shader_lift/sm3_spv_emit.h" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]] || \
       [[ "${REPO_ROOT}/tools/shader_lift/dw8_shader_lift_cli.cpp" -nt "${BUILD_DIR}/dw8_shader_lift_cli" ]]; then
        "${CXX:-clang++}" -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter \
            -I"${REPO_ROOT}/tools/shader_lift" \
            -I"${REPO_ROOT}/runtime/w32_modern/rhi/re_spirv" \
            -I"${REPO_ROOT}/third_party/dxvk/include/spirv/include" \
            "${REPO_ROOT}/tools/shader_lift/sm3_ir.cpp" \
            "${REPO_ROOT}/tools/shader_lift/sm3_spv_emit.cpp" \
            "${REPO_ROOT}/runtime/w32_modern/rhi/re_spirv/re-spirv.cpp" \
            "${REPO_ROOT}/tools/shader_lift/dw8_shader_lift_cli.cpp" \
            -lpthread -o "${BUILD_DIR}/dw8_shader_lift_cli"
    fi
fi
