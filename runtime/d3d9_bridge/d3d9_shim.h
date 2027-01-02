/*
 * runtime/d3d9_bridge/d3d9_shim.h
 *
 * Guest D3D9 COM object kind enum, wrapper allocation/recycling helpers, and
 * frame-dump hooks implemented by runtime/d3d9_bridge/d3d9_shim.c.
 */
#ifndef DW8_D3D9_SHIM_H
#define DW8_D3D9_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DW8_D3D9_KIND_D3D9 = 0,
    DW8_D3D9_KIND_DEVICE,
    DW8_D3D9_KIND_SURFACE,
    DW8_D3D9_KIND_TEXTURE,
    DW8_D3D9_KIND_CUBETEXTURE,
    DW8_D3D9_KIND_VOLTEXTURE,
    DW8_D3D9_KIND_VOLUME,
    DW8_D3D9_KIND_VBUFFER,
    DW8_D3D9_KIND_IBUFFER,
    DW8_D3D9_KIND_VDECL,
    DW8_D3D9_KIND_VSHADER,
    DW8_D3D9_KIND_PSHADER,
    DW8_D3D9_KIND_STATEBLOCK,
    DW8_D3D9_KIND_QUERY
} dw8_d3d9_obj_kind_t;

uint32_t dw8_d3d9_alloc_guest_obj(dw8_d3d9_obj_kind_t kind, uint32_t w, uint32_t h, uint32_t fmt);
void     dw8_d3d9_recycle_guest_obj(uint32_t guest_va);

void     dw8_d3d9_set_dump_frame(uint32_t frame_num, const char *ppm_path);
void     dw8_d3d9_add_dump_frame(uint32_t frame_num, const char *ppm_path);

#ifdef __cplusplus
}
#endif

#endif /* DW8_D3D9_SHIM_H */
