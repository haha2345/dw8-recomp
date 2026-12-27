/*
 * runtime/input/sdl_input_backend.h
 *
 * SDL2 window, event pump, keyboard (DIK_*), and gamepad (DIJOYSTATE/DIJOYSTATE2)
 * backend for dw8-recomp, plus automated test injection hooks.
 */
#ifndef DW8_SDL_INPUT_BACKEND_H
#define DW8_SDL_INPUT_BACKEND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DirectInput DIK_* scancodes commonly used by DW8 & tests */
#define DW8_DIK_ESCAPE      0x01u
#define DW8_DIK_1           0x02u
#define DW8_DIK_2           0x03u
#define DW8_DIK_3           0x04u
#define DW8_DIK_Q           0x10u
#define DW8_DIK_W           0x11u
#define DW8_DIK_E           0x12u
#define DW8_DIK_R           0x13u
#define DW8_DIK_T           0x14u
#define DW8_DIK_I           0x17u
#define DW8_DIK_O           0x18u
#define DW8_DIK_RETURN      0x1Cu
#define DW8_DIK_A           0x1Eu
#define DW8_DIK_S           0x1Fu
#define DW8_DIK_D           0x20u
#define DW8_DIK_F           0x21u
#define DW8_DIK_G           0x22u
#define DW8_DIK_H           0x23u
#define DW8_DIK_J           0x24u
#define DW8_DIK_K           0x25u
#define DW8_DIK_L           0x26u
#define DW8_DIK_LSHIFT      0x2Au
#define DW8_DIK_M           0x32u
#define DW8_DIK_COMMA       0x33u
#define DW8_DIK_PERIOD      0x34u
#define DW8_DIK_SLASH       0x35u
#define DW8_DIK_SPACE       0x39u
#define DW8_DIK_F1          0x3Bu
#define DW8_DIK_UP          0xC8u
#define DW8_DIK_LEFT        0xCBu
#define DW8_DIK_RIGHT       0xCDu
#define DW8_DIK_DOWN        0xD0u

/* Buffered edge event for DirectInput GetDeviceData FIFO */
typedef struct {
    uint32_t ofs;
    uint32_t data;
    uint32_t timestamp_ms;
} dw8_input_edge_ev_t;

/* Y700 Tablet Touch vs Physical Gamepad mode & Pack-7 glyph auto-sync */
#define DW8_INPUT_MODE_TOUCH   0
#define DW8_INPUT_MODE_GAMEPAD 1

/* XInput-compatible bitmasks used by TouchOverlayView.kt -> JNI -> Touch Lane */
#define DW8_XBTN_DPAD_UP        0x0001u
#define DW8_XBTN_DPAD_DOWN      0x0002u
#define DW8_XBTN_DPAD_LEFT      0x0004u
#define DW8_XBTN_DPAD_RIGHT     0x0008u
#define DW8_XBTN_START          0x0010u
#define DW8_XBTN_BACK           0x0020u
#define DW8_XBTN_LEFT_THUMB     0x0040u
#define DW8_XBTN_RIGHT_THUMB    0x0080u
#define DW8_XBTN_LEFT_SHOULDER  0x0100u
#define DW8_XBTN_RIGHT_SHOULDER 0x0200u
#define DW8_XBTN_A              0x1000u
#define DW8_XBTN_B              0x2000u
#define DW8_XBTN_X              0x4000u
#define DW8_XBTN_Y              0x8000u

/* Automated testing input injection hooks (always available) */
void dw8_input_inject_key(uint8_t dik_code, int down);
void dw8_input_inject_button(int btn_idx, int down);
void dw8_input_inject_axis(int axis_idx, int16_t value); /* 0:LX, 1:LY, 2:RX, 3:RY, 4:LT, 5:RT */
void dw8_input_inject_pov(uint32_t pov_hundredths_deg);  /* 0xFFFFFFFF = centered */
void dw8_input_clear_injected(void);
int  dw8_input_has_injected_gamepad(void);

/* Touch overlay & physical gamepad hot-plug auto-switch + Pack-7 glyph sync */
void dw8_input_set_touch_active(int active);
void dw8_input_set_touch_state(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt);
void dw8_input_set_touch_state_ex(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt, int pre_shaped);
int  dw8_input_touch_single_deadzone_enabled(void);
int  dw8_input_get_trigger_mode(void); /* 0 = last_wins (default), 1 = cancel */
int32_t dw8_input_compute_trig_z(int pad_idx, int16_t lt, int16_t rt, int mode);
void dw8_input_set_physical_pad_active(int active);
int  dw8_input_get_active_mode(void);
void dw8_input_set_auto_glyph_sync(int enabled);
int  dw8_input_get_auto_glyph_sync(void);

/* 2P-aware pad injection, hotplug, & force-feedback rumble callback */
void dw8_input_inject_pad_button(int pad_idx, int btn, int pressed);
void dw8_input_inject_pad_axis(int pad_idx, int axis, float value); /* axes: 0=LX, 1=LY, 2=RX, 3=RY, 4=LT(0..1), 5=RT(0..1) */
void dw8_input_inject_pad_pov(int pad_idx, int pov_deg_x100);       /* -1 = centered, else 0..31500 */
void dw8_input_set_pad_connected(int pad_idx, int connected);
typedef void (*dw8_rumble_cb_t)(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);
typedef void (*dw8_rumble_ex_cb_t)(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);
void dw8_input_set_rumble_callback(dw8_rumble_cb_t cb);
void dw8_input_set_rumble_ex_callback(dw8_rumble_ex_cb_t cb);

#ifdef DW8_ENABLE_SDL2

/* Window management (called by user32_gdi32_shim.c) */
void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title);
void  dw8_sdl_resize_window(uint32_t guest_hwnd, int width, int height);
void  dw8_sdl_destroy_window(uint32_t guest_hwnd);
void *dw8_sdl_get_window(uint32_t guest_hwnd);
void  dw8_sdl_pump_events(void);
int   dw8_sdl_consume_quit(int remove_flag);

/* DirectInput8 state & edge FIFO readback (called by dinput8_shim.c) */
void        dw8_sdl_get_keyboard_state(uint8_t out_dik[256]);
void        dw8_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                                      uint8_t *dst, uint32_t cb_data);
uint32_t    dw8_sdl_pop_key_events(dw8_input_edge_ev_t *out, uint32_t max_out, int peek);
uint32_t    dw8_sdl_pop_pad_events(int pad_idx, dw8_input_edge_ev_t *out, uint32_t max_out, int peek);
void        dw8_sdl_clear_edge_events(void);
int         dw8_sdl_get_gamepad_count(void);
int         dw8_sdl_is_gamepad_connected(int pad_idx);
const char *dw8_sdl_get_gamepad_name(int pad_idx);
void        dw8_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);
void        dw8_sdl_set_gamepad_rumble_ex(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);

/* Clean teardown */
void dw8_sdl_shutdown(void);

#endif /* DW8_ENABLE_SDL2 */

#ifdef __cplusplus
}
#endif

#endif /* DW8_SDL_INPUT_BACKEND_H */
