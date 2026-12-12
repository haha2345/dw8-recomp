#ifndef DW8_RP6_GLYPHS_H
#define DW8_RP6_GLYPHS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_GLYPH_LAYOUT_RETRO 0  /* DEFAULT: RP6 Retro physical layout (South=B, East=A, West=Y, North=X) */
#define DW8_GLYPH_LAYOUT_XBOX  1  /* Xbox layout (South=A, East=B, West=X, North=Y) */
#define DW8_GLYPH_LAYOUT_ORIG  2  /* Original PC LINKDATA icons */

typedef enum {
    DW8_RP6_BTN_NONE = 0,
    DW8_RP6_BTN_SOUTH,
    DW8_RP6_BTN_EAST,
    DW8_RP6_BTN_WEST,
    DW8_RP6_BTN_NORTH,
    DW8_RP6_BTN_L1,
    DW8_RP6_BTN_R1,
    DW8_RP6_BTN_L2,
    DW8_RP6_BTN_R2,
    DW8_RP6_BTN_SELECT,
    DW8_RP6_BTN_START,
    DW8_RP6_BTN_L3,
    DW8_RP6_BTN_R3,
    DW8_RP6_BTN_LS,
    DW8_RP6_BTN_RS,
    DW8_RP6_BTN_RS_V,
    DW8_RP6_BTN_RS_H,
    DW8_RP6_BTN_DPAD_ALL,
    DW8_RP6_BTN_DPAD_UD,
    DW8_RP6_BTN_DPAD_LR,
    DW8_RP6_BTN_DPAD_UP,
    DW8_RP6_BTN_DPAD_DOWN,
    DW8_RP6_BTN_DPAD_LEFT,
    DW8_RP6_BTN_DPAD_RIGHT,
    DW8_RP6_BTN_COUNT
} dw8_rp6_btn_id_t;

int dw8_rp6_identify_pack7_tex(uint32_t width, uint32_t height, uint32_t pitch, const void *bgra_pixels);
dw8_rp6_btn_id_t dw8_rp6_resolve_sprite_btn(int spr_id, int *out_layout);
void dw8_rp6_render_glyph_bgra(dw8_rp6_btn_id_t btn, int layout, uint32_t width, uint32_t height, uint8_t *out_bgra);
int  dw8_rp6_get_glyph_layout(void);
void dw8_rp6_set_glyph_layout(int layout);

#ifdef __cplusplus
}
#endif
#endif
