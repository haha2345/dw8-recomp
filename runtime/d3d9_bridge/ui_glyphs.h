/*
 * runtime/d3d9_bridge/ui_glyphs.h
 *
 * Frozen Y700 tablet / physical-gamepad UI glyph polarity & Pack-7 prompt API.
 * Replaces legacy rp6_glyphs.h across the runtime and D3D9/Vulkan bridges.
 */
#ifndef DW8_UI_GLYPHS_H
#define DW8_UI_GLYPHS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_UI_GLYPH_LAYOUT_TOUCH       0  /* Y700 Tablet Touch / Virtual Pad overlay prompts */
#define DW8_UI_GLYPH_LAYOUT_XBOX        1  /* Physical Gamepad ABXY (South=A, East=B, West=X, North=Y) */
#define DW8_UI_GLYPH_LAYOUT_ORIG        2  /* Original PC LINKDATA icons */
#define DW8_UI_GLYPH_LAYOUT_DUALSENSE   3  /* Sony DualSense (Cross/Circle/Square/Triangle, L1/R1/L2/R2) */
#define DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L 4  /* GameSir X5 Lite (TB323FU Hall-effect ABXY) */
#define DW8_UI_GLYPH_LAYOUT_COUNT       5

/* Legacy layout constants kept for source compatibility with existing callers */
#define DW8_GLYPH_LAYOUT_RETRO       DW8_UI_GLYPH_LAYOUT_TOUCH
#define DW8_GLYPH_LAYOUT_XBOX        DW8_UI_GLYPH_LAYOUT_XBOX
#define DW8_GLYPH_LAYOUT_ORIG        DW8_UI_GLYPH_LAYOUT_ORIG
#define DW8_GLYPH_LAYOUT_DUALSENSE   DW8_UI_GLYPH_LAYOUT_DUALSENSE
#define DW8_GLYPH_LAYOUT_GAMESIR_X5L DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L
#define DW8_GLYPH_LAYOUT_COUNT       DW8_UI_GLYPH_LAYOUT_COUNT

#define DW8_UI_GLYPH_CACHE_CAP 256u

typedef enum {
    DW8_UI_BTN_NONE = 0,
    DW8_UI_BTN_SOUTH,
    DW8_UI_BTN_EAST,
    DW8_UI_BTN_WEST,
    DW8_UI_BTN_NORTH,
    DW8_UI_BTN_L1,
    DW8_UI_BTN_R1,
    DW8_UI_BTN_L2,
    DW8_UI_BTN_R2,
    DW8_UI_BTN_SELECT,
    DW8_UI_BTN_START,
    DW8_UI_BTN_L3,
    DW8_UI_BTN_R3,
    DW8_UI_BTN_LS,
    DW8_UI_BTN_RS,
    DW8_UI_BTN_RS_V,
    DW8_UI_BTN_RS_H,
    DW8_UI_BTN_DPAD_ALL,
    DW8_UI_BTN_DPAD_UD,
    DW8_UI_BTN_DPAD_LR,
    DW8_UI_BTN_DPAD_UP,
    DW8_UI_BTN_DPAD_DOWN,
    DW8_UI_BTN_DPAD_LEFT,
    DW8_UI_BTN_DPAD_RIGHT,
    DW8_UI_BTN_COUNT
} dw8_ui_btn_id_t;

int             dw8_ui_identify_pack7_tex(uint32_t width, uint32_t height, uint32_t pitch, const void *bgra_pixels);
dw8_ui_btn_id_t dw8_ui_resolve_sprite_btn(int spr_id, int *out_layout);
void            dw8_ui_render_glyph_bgra(dw8_ui_btn_id_t btn, int layout, uint32_t width, uint32_t height, uint8_t *out_bgra);
int             dw8_ui_get_glyph_layout(void);
void            dw8_ui_set_glyph_layout(int layout);

/* Compatibility aliases for callers not yet migrated from dw8_rp6_* symbols */
typedef dw8_ui_btn_id_t dw8_rp6_btn_id_t;
#define DW8_RP6_BTN_NONE       DW8_UI_BTN_NONE
#define DW8_RP6_BTN_SOUTH      DW8_UI_BTN_SOUTH
#define DW8_RP6_BTN_EAST       DW8_UI_BTN_EAST
#define DW8_RP6_BTN_WEST       DW8_UI_BTN_WEST
#define DW8_RP6_BTN_NORTH      DW8_UI_BTN_NORTH
#define DW8_RP6_BTN_L1         DW8_UI_BTN_L1
#define DW8_RP6_BTN_R1         DW8_UI_BTN_R1
#define DW8_RP6_BTN_L2         DW8_UI_BTN_L2
#define DW8_RP6_BTN_R2         DW8_UI_BTN_R2
#define DW8_RP6_BTN_SELECT     DW8_UI_BTN_SELECT
#define DW8_RP6_BTN_START      DW8_UI_BTN_START
#define DW8_RP6_BTN_L3         DW8_UI_BTN_L3
#define DW8_RP6_BTN_R3         DW8_UI_BTN_R3
#define DW8_RP6_BTN_LS         DW8_UI_BTN_LS
#define DW8_RP6_BTN_RS         DW8_UI_BTN_RS
#define DW8_RP6_BTN_RS_V       DW8_UI_BTN_RS_V
#define DW8_RP6_BTN_RS_H       DW8_UI_BTN_RS_H
#define DW8_RP6_BTN_DPAD_ALL   DW8_UI_BTN_DPAD_ALL
#define DW8_RP6_BTN_DPAD_UD    DW8_UI_BTN_DPAD_UD
#define DW8_RP6_BTN_DPAD_LR    DW8_UI_BTN_DPAD_LR
#define DW8_RP6_BTN_DPAD_UP    DW8_UI_BTN_DPAD_UP
#define DW8_RP6_BTN_DPAD_DOWN  DW8_UI_BTN_DPAD_DOWN
#define DW8_RP6_BTN_DPAD_LEFT  DW8_UI_BTN_DPAD_LEFT
#define DW8_RP6_BTN_DPAD_RIGHT DW8_UI_BTN_DPAD_RIGHT
#define DW8_RP6_BTN_COUNT      DW8_UI_BTN_COUNT

#define dw8_rp6_identify_pack7_tex dw8_ui_identify_pack7_tex
#define dw8_rp6_resolve_sprite_btn dw8_ui_resolve_sprite_btn
#define dw8_rp6_render_glyph_bgra  dw8_ui_render_glyph_bgra
#define dw8_rp6_get_glyph_layout   dw8_ui_get_glyph_layout
#define dw8_rp6_set_glyph_layout   dw8_ui_set_glyph_layout

#ifdef __cplusplus
}
#endif

#endif /* DW8_UI_GLYPHS_H */
