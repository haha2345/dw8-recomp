/*
 * runtime/w32_modern/rhi/rhi_contract_main.cpp
 *
 * Standalone Layer-1 (w32_modern + dw8_debug_obs ONLY) link-isolation and
 * explicit-TBDR thin RHI contract test. Proves w32_modern compiles and links
 * with zero x86_librecomp / CPU / game-patch dependencies.
 */
#include "vk_adreno_rhi_device.h"
#include <cstdio>

int main() {
    const int rc = dw8_w32_rhi_self_check();
    if (rc != 0) {
        std::fprintf(stderr, "[FAIL] dw8_w32_rhi_self_check failed with rc=%d\n", rc);
        return 1;
    }
    std::printf("[PASS] w32_modern thin RHI (64B push constants, LRZ fast-clear, TBDR pass guards) & Layer-1 link isolation verified!\n");
    return 0;
}
