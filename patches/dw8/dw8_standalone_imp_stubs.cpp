/*
 * patches/dw8/dw8_standalone_imp_stubs.cpp
 *
 * Minimal fallback __imp__L_* definitions linked ONLY into standalone host
 * test harnesses (such as smoke_test) that link dw8_patches without
 * libdw8_lifted.a. Production targets (libdw8recomp.so, dw8_host*) resolve
 * __imp__L_* directly from the lifted archive.
 */
#include "../../runtime/core/cpu.h"
#include "../../runtime/core/dw8_abi.h"
#include "../../runtime/core/mem.h"

#include <cstring>

extern "C" {

void dw8_ktgl_internal_cam_persp_fallback(CPU *c);

void __imp__L_005B1DD0(CPU *c) {
    const uint32_t dst = rd32(c->esp + 4u);
    const uint32_t src = rd32(c->esp + 8u);
    const uint32_t len = rd32(c->esp + 12u);
    if (len > 0u && dst && src && g_dw8_mem_base &&
        dw8_mem_check_guest_range(dst, len) == 0 &&
        dw8_mem_check_guest_range(src, len) == 0) {
        std::memmove(DW8_PTR(dst), DW8_PTR(src), static_cast<size_t>(len));
    }
    c->eax = dst;
    c->esp += 4u;
}

void __imp__L_005B3A90(CPU *c) {
    __imp__L_005B1DD0(c);
}

void __imp__L_005B3910(CPU *c) {
    const uint32_t dst = rd32(c->esp + 4u);
    const uint32_t val = rd32(c->esp + 8u);
    const uint32_t len = rd32(c->esp + 12u);
    if (len > 0u && dst && g_dw8_mem_base &&
        dw8_mem_check_guest_range(dst, len) == 0) {
        std::memset(DW8_PTR(dst), static_cast<int>(val & 0xFFu), static_cast<size_t>(len));
    }
    c->eax = dst;
    c->esp += 4u;
}

void __imp__L_00515A60(CPU *c) {
    dw8_ktgl_internal_cam_persp_fallback(c);
}

void __imp__L_009C1380(CPU *c) {
    const uint32_t out_ptr = DW8_ARG(c, 1);
    if (out_ptr && g_dw8_mem_base) {
        wr8(GVA(0x00D28F20u), 0u);
        wr32(out_ptr, GVA(0x00D28F20u));
    }
    DW8_RET_CDECL_VOID(c);
}

void __imp__L_007E9D00(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_008AEFA0(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_008B0500(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0086BBF0(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0086BAF0(CPU *c) { DW8_RET_STDCALL_VOID(c, 2); }
void __imp__L_0086BA50(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0083B450(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_008B8410(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_008B8C00(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0086BC90(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_008A89A0(CPU *c) { DW8_RET_STDCALL_VOID(c, 1); }

void __imp__L_0047E450(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0047CCA0(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_00551BC0(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0047D760(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_00546890(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_0054C060(CPU *c) { DW8_RET_STDCALL(c, 3, 0u); }
void __imp__L_00820100(CPU *c) { DW8_RET_CDECL_VOID(c); }
void __imp__L_009B7620(CPU *c) { DW8_RET_CDECL(c, 0x00ABBA80u); }
void __imp__L_00901580(CPU *c) { DW8_RET_STDCALL_VOID(c, 1); }

} /* extern "C" */
