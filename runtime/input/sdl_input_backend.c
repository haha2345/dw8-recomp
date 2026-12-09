/*
 * runtime/input/sdl_input_backend.c
 *
 * SDL2 window, event pump, keyboard (DIK_*), and gamepad (DIJOYSTATE /
 * DIJOYSTATE2) backend for dw8-recomp, plus automated test injection hooks.
 */
#include "sdl_input_backend.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Automated testing input injection state (always compiled) ---- */
static pthread_mutex_t g_inj_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t         g_inj_keys[256];
static uint8_t         g_inj_buttons[32];
static int16_t         g_inj_axes[6];
static uint8_t         g_inj_axis_active[6];
static uint32_t        g_inj_pov = 0xFFFFFFFFu;
static uint8_t         g_inj_pov_active = 0;

void dw8_input_inject_key(uint8_t dik_code, int down) {
    pthread_mutex_lock(&g_inj_lock);
    g_inj_keys[dik_code] = down ? 0x80u : 0x00u;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_button(int btn_idx, int down) {
    if (btn_idx < 0 || btn_idx >= 32) return;
    pthread_mutex_lock(&g_inj_lock);
    g_inj_buttons[btn_idx] = down ? 0x80u : 0x00u;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_axis(int axis_idx, int16_t value) {
    if (axis_idx < 0 || axis_idx >= 6) return;
    pthread_mutex_lock(&g_inj_lock);
    g_inj_axes[axis_idx] = value;
    g_inj_axis_active[axis_idx] = 1;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_pov(uint32_t pov_hundredths_deg) {
    pthread_mutex_lock(&g_inj_lock);
    g_inj_pov = pov_hundredths_deg;
    g_inj_pov_active = (pov_hundredths_deg != 0xFFFFFFFFu) ? 1u : 0u;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_clear_injected(void) {
    pthread_mutex_lock(&g_inj_lock);
    memset(g_inj_keys, 0, sizeof(g_inj_keys));
    memset(g_inj_buttons, 0, sizeof(g_inj_buttons));
    memset(g_inj_axes, 0, sizeof(g_inj_axes));
    memset(g_inj_axis_active, 0, sizeof(g_inj_axis_active));
    g_inj_pov = 0xFFFFFFFFu;
    g_inj_pov_active = 0;
    pthread_mutex_unlock(&g_inj_lock);
}

#ifdef DW8_ENABLE_SDL2

static int32_t scale_axis_to_range(int16_t raw, int32_t range_min, int32_t range_max) {
    if (range_min >= range_max) return 0;
    double mid = 0.5 * ((double)range_min + (double)range_max);
    if (raw == 0) {
        return (int32_t)llround(mid);
    }
    double val;
    if (raw < 0) {
        val = mid + ((double)raw / 32768.0) * (mid - (double)range_min);
    } else {
        val = mid + ((double)raw / 32767.0) * ((double)range_max - mid);
    }
    int32_t out = (int32_t)llround(val);
    if (out < range_min) out = range_min;
    if (out > range_max) out = range_max;
    return out;
}

static void wr_i32_le(uint8_t *base, size_t off, int32_t v) {
    memcpy(base + off, &v, sizeof(v));
}

static void wr_u32_le(uint8_t *base, size_t off, uint32_t v) {
    memcpy(base + off, &v, sizeof(v));
}

#if !defined(__ANDROID__)

#include <SDL.h>

#define DW8_MAX_SDL_WINDOWS 16
#define DW8_MAX_SDL_PADS    4

typedef struct {
    int         used;
    uint32_t    guest_hwnd;
    SDL_Window *win;
} sdl_win_slot_t;

typedef struct {
    int                 used;
    SDL_JoystickID      instance_id;
    SDL_GameController *ctrl;
    char                name[128];
} sdl_pad_slot_t;

static pthread_mutex_t g_sdl_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_sdl_video_inited = 0;
static int             g_sdl_pad_inited   = 0;
static int             g_quit_requested   = 0;
static sdl_win_slot_t  g_windows[DW8_MAX_SDL_WINDOWS];
static sdl_pad_slot_t  g_pads[DW8_MAX_SDL_PADS];
static uint8_t         g_sdl_dik_state[256];

/* Map SDL_Scancode -> Windows DirectInput DIK_* scancode */
static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:       return 0x01u;
        case SDL_SCANCODE_1:            return 0x02u;
        case SDL_SCANCODE_2:            return 0x03u;
        case SDL_SCANCODE_3:            return 0x04u;
        case SDL_SCANCODE_4:            return 0x05u;
        case SDL_SCANCODE_5:            return 0x06u;
        case SDL_SCANCODE_6:            return 0x07u;
        case SDL_SCANCODE_7:            return 0x08u;
        case SDL_SCANCODE_8:            return 0x09u;
        case SDL_SCANCODE_9:            return 0x0Au;
        case SDL_SCANCODE_0:            return 0x0Bu;
        case SDL_SCANCODE_MINUS:        return 0x0Cu;
        case SDL_SCANCODE_EQUALS:       return 0x0Du;
        case SDL_SCANCODE_BACKSPACE:    return 0x0Eu;
        case SDL_SCANCODE_TAB:          return 0x0Fu;

        case SDL_SCANCODE_Q:            return 0x10u;
        case SDL_SCANCODE_W:            return 0x11u;
        case SDL_SCANCODE_E:            return 0x12u;
        case SDL_SCANCODE_R:            return 0x13u;
        case SDL_SCANCODE_T:            return 0x14u;
        case SDL_SCANCODE_Y:            return 0x15u;
        case SDL_SCANCODE_U:            return 0x16u;
        case SDL_SCANCODE_I:            return 0x17u;
        case SDL_SCANCODE_O:            return 0x18u;
        case SDL_SCANCODE_P:            return 0x19u;
        case SDL_SCANCODE_LEFTBRACKET:  return 0x1Au;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x1Bu;
        case SDL_SCANCODE_RETURN:       return 0x1Cu;
        case SDL_SCANCODE_LCTRL:        return 0x1Du;

        case SDL_SCANCODE_A:            return 0x1Eu;
        case SDL_SCANCODE_S:            return 0x1Fu;
        case SDL_SCANCODE_D:            return 0x20u;
        case SDL_SCANCODE_F:            return 0x21u;
        case SDL_SCANCODE_G:            return 0x22u;
        case SDL_SCANCODE_H:            return 0x23u;
        case SDL_SCANCODE_J:            return 0x24u;
        case SDL_SCANCODE_K:            return 0x25u;
        case SDL_SCANCODE_L:            return 0x26u;
        case SDL_SCANCODE_SEMICOLON:    return 0x27u;
        case SDL_SCANCODE_APOSTROPHE:   return 0x28u;
        case SDL_SCANCODE_GRAVE:        return 0x29u;
        case SDL_SCANCODE_LSHIFT:       return 0x2Au;
        case SDL_SCANCODE_BACKSLASH:    return 0x2Bu;

        case SDL_SCANCODE_Z:            return 0x2Cu;
        case SDL_SCANCODE_X:            return 0x2Du;
        case SDL_SCANCODE_C:            return 0x2Eu;
        case SDL_SCANCODE_V:            return 0x2Fu;
        case SDL_SCANCODE_B:            return 0x30u;
        case SDL_SCANCODE_N:            return 0x31u;
        case SDL_SCANCODE_M:            return 0x32u;
        case SDL_SCANCODE_COMMA:        return 0x33u;
        case SDL_SCANCODE_PERIOD:       return 0x34u;
        case SDL_SCANCODE_SLASH:        return 0x35u;
        case SDL_SCANCODE_RSHIFT:       return 0x36u;
        case SDL_SCANCODE_KP_MULTIPLY:  return 0x37u;
        case SDL_SCANCODE_LALT:         return 0x38u;
        case SDL_SCANCODE_SPACE:        return 0x39u;
        case SDL_SCANCODE_CAPSLOCK:     return 0x3Au;

        case SDL_SCANCODE_F1:           return 0x3Bu;
        case SDL_SCANCODE_F2:           return 0x3Cu;
        case SDL_SCANCODE_F3:           return 0x3Du;
        case SDL_SCANCODE_F4:           return 0x3Eu;
        case SDL_SCANCODE_F5:           return 0x3Fu;
        case SDL_SCANCODE_F6:           return 0x40u;
        case SDL_SCANCODE_F7:           return 0x41u;
        case SDL_SCANCODE_F8:           return 0x42u;
        case SDL_SCANCODE_F9:           return 0x43u;
        case SDL_SCANCODE_F10:          return 0x44u;
        case SDL_SCANCODE_F11:          return 0x57u;
        case SDL_SCANCODE_F12:          return 0x58u;

        case SDL_SCANCODE_KP_7:         return 0x47u;
        case SDL_SCANCODE_KP_8:         return 0x48u;
        case SDL_SCANCODE_KP_9:         return 0x49u;
        case SDL_SCANCODE_KP_MINUS:     return 0x4Au;
        case SDL_SCANCODE_KP_4:         return 0x4Bu;
        case SDL_SCANCODE_KP_5:         return 0x4Cu;
        case SDL_SCANCODE_KP_6:         return 0x4Du;
        case SDL_SCANCODE_KP_PLUS:      return 0x4Eu;
        case SDL_SCANCODE_KP_1:         return 0x4Fu;
        case SDL_SCANCODE_KP_2:         return 0x50u;
        case SDL_SCANCODE_KP_3:         return 0x51u;
        case SDL_SCANCODE_KP_0:         return 0x52u;
        case SDL_SCANCODE_KP_PERIOD:    return 0x53u;
        case SDL_SCANCODE_KP_ENTER:     return 0x9Cu;
        case SDL_SCANCODE_RCTRL:        return 0x9Du;
        case SDL_SCANCODE_KP_DIVIDE:    return 0xB5u;
        case SDL_SCANCODE_RALT:         return 0xB8u;

        case SDL_SCANCODE_HOME:         return 0xC7u;
        case SDL_SCANCODE_UP:           return 0xC8u;
        case SDL_SCANCODE_PAGEUP:       return 0xC9u;
        case SDL_SCANCODE_LEFT:         return 0xCBu;
        case SDL_SCANCODE_RIGHT:        return 0xCDu;
        case SDL_SCANCODE_END:          return 0xCFu;
        case SDL_SCANCODE_DOWN:         return 0xD0u;
        case SDL_SCANCODE_PAGEDOWN:     return 0xD1u;
        case SDL_SCANCODE_INSERT:       return 0xD2u;
        case SDL_SCANCODE_DELETE:       return 0xD3u;
        default:                        return 0x00u;
    }
}

static void open_controller_index_locked(int joy_index) {
    if (!SDL_IsGameController(joy_index)) return;
    SDL_GameController *ctrl = SDL_GameControllerOpen(joy_index);
    if (!ctrl) return;
    SDL_Joystick *joy = SDL_GameControllerGetJoystick(ctrl);
    SDL_JoystickID id = joy ? SDL_JoystickInstanceID(joy) : -1;

    /* Avoid duplicate open */
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            SDL_GameControllerClose(ctrl);
            return;
        }
    }
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (!g_pads[i].used) {
            g_pads[i].used        = 1;
            g_pads[i].instance_id = id;
            g_pads[i].ctrl        = ctrl;
            const char *nm = SDL_GameControllerName(ctrl);
            snprintf(g_pads[i].name, sizeof(g_pads[i].name), "%s",
                     nm ? nm : "SDL2 GameController");
            fprintf(stderr, "[sdl2] Connected gamepad slot %d: \"%s\" (id=%d)\n",
                    i, g_pads[i].name, (int)id);
            return;
        }
    }
    SDL_GameControllerClose(ctrl);
}

static void close_controller_id_locked(SDL_JoystickID id) {
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            fprintf(stderr, "[sdl2] Disconnected gamepad slot %d: \"%s\" (id=%d)\n",
                    i, g_pads[i].name, (int)id);
            if (g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].used = 0;
            g_pads[i].ctrl = NULL;
            g_pads[i].instance_id = -1;
            return;
        }
    }
}

static int ensure_sdl_video_locked(void) {
    if (g_sdl_video_inited) return 0;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[sdl2] SDL_InitSubSystem(VIDEO) failed: %s\n", SDL_GetError());
        return -1;
    }
    g_sdl_video_inited = 1;
    return 0;
}

static void ensure_sdl_pads_locked(void) {
    if (g_sdl_pad_inited) return;
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[sdl2] SDL_InitSubSystem(GAMECONTROLLER) failed: %s\n", SDL_GetError());
        return;
    }
    g_sdl_pad_inited = 1;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        open_controller_index_locked(i);
    }
}

void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    pthread_mutex_lock(&g_sdl_lock);
    if (ensure_sdl_video_locked() != 0) {
        pthread_mutex_unlock(&g_sdl_lock);
        return NULL;
    }
    ensure_sdl_pads_locked();

    if (width <= 0 || width > 4096)  width  = 1280;
    if (height <= 0 || height > 2160) height = 720;
    const char *win_title = (title && title[0]) ? title : "Dynasty Warriors 8 (dw8-recomp)";

    SDL_Window *win = SDL_CreateWindow(
        win_title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN
    );
    if (!win) {
        fprintf(stderr, "[sdl2] SDL_CreateWindow(VULKAN) failed (%s); retrying without SDL_WINDOW_VULKAN\n",
                SDL_GetError());
        win = SDL_CreateWindow(
            win_title,
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            width, height,
            SDL_WINDOW_SHOWN
        );
    }
    if (!win) {
        fprintf(stderr, "[sdl2] SDL_CreateWindow failed: %s\n", SDL_GetError());
        pthread_mutex_unlock(&g_sdl_lock);
        return NULL;
    }

    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (!g_windows[i].used) {
            g_windows[i].used       = 1;
            g_windows[i].guest_hwnd = guest_hwnd;
            g_windows[i].win        = win;
            break;
        }
    }
    fprintf(stderr, "[sdl2] Created SDL_Window %p (%dx%d, title=\"%s\") for HWND 0x%08X\n",
            (void *)win, width, height, win_title, guest_hwnd);
    pthread_mutex_unlock(&g_sdl_lock);
    return (void *)win;
}

void dw8_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    if (width <= 0 || height <= 0 || width > 4096 || height > 2160) return;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd && g_windows[i].win) {
            SDL_SetWindowSize(g_windows[i].win, width, height);
            fprintf(stderr, "[sdl2] Resized SDL_Window %p to %dx%d for HWND 0x%08X\n",
                    (void *)g_windows[i].win, width, height, guest_hwnd);
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void dw8_sdl_destroy_window(uint32_t guest_hwnd) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            if (g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
            g_windows[i].used = 0;
            g_windows[i].win  = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void *dw8_sdl_get_window(uint32_t guest_hwnd) {
    SDL_Window *res = NULL;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            res = g_windows[i].win;
            break;
        }
    }
    /* Fallback to primary active window if caller passed 0 or unmapped child HWND */
    if (!res) {
        for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
            if (g_windows[i].used && g_windows[i].win) {
                res = g_windows[i].win;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return (void *)res;
}

void dw8_sdl_pump_events(void) {
    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_video_inited && !g_sdl_pad_inited) {
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }

    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                g_quit_requested = 1;
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                    g_quit_requested = 1;
                }
                break;
            case SDL_KEYDOWN: {
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                if (dik) g_sdl_dik_state[dik] = 0x80u;
                break;
            }
            case SDL_KEYUP: {
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                if (dik) g_sdl_dik_state[dik] = 0x00u;
                break;
            }
            case SDL_CONTROLLERDEVICEADDED:
                open_controller_index_locked(ev.cdevice.which);
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                close_controller_id_locked(ev.cdevice.which);
                break;
            default:
                break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

int dw8_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_sdl_lock);
    int q = g_quit_requested;
    if (q && remove_flag) g_quit_requested = 0;
    pthread_mutex_unlock(&g_sdl_lock);
    return q;
}

void dw8_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);

    pthread_mutex_lock(&g_sdl_lock);
    if (g_sdl_video_inited) {
        /* Merge event-tracked state + live SDL_GetKeyboardState snapshot */
        int num_keys = 0;
        const Uint8 *ks = SDL_GetKeyboardState(&num_keys);
        for (int i = 0; i < 256; ++i) {
            out_dik[i] = g_sdl_dik_state[i];
        }
        if (ks && num_keys > 0) {
            for (int sc = 0; sc < num_keys; ++sc) {
                if (ks[sc]) {
                    uint8_t dik = sdl_scancode_to_dik((SDL_Scancode)sc);
                    if (dik) out_dik[dik] = 0x80u;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);

    /* Merge automated-test injected keys */
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_sdl_get_gamepad_state(int pad_idx, int32_t axis_min, int32_t axis_max,
                               uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0) return;
    memset(dst, 0, cb_data);

    int16_t lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    uint8_t btns[32];
    memset(btns, 0, sizeof(btns));
    uint32_t pov = 0xFFFFFFFFu;

    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
    if (pad_idx >= 0 && pad_idx < DW8_MAX_SDL_PADS && g_pads[pad_idx].used && g_pads[pad_idx].ctrl) {
        SDL_GameController *c = g_pads[pad_idx].ctrl;
        lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
        ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
        rx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
        ry = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY);
        lt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        rt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);

        /* Standard Xbox / Retroid Pocket 6 DirectInput button layout */
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A))             btns[0]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B))             btns[1]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X))             btns[2]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y))             btns[3]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  btns[4]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btns[5]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))          btns[6]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))         btns[7]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK))     btns[8]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    btns[9]  = 0x80u;
        if (lt > 8000)                                                           btns[10] = 0x80u;
        if (rt > 8000)                                                           btns[11] = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_GUIDE))         btns[12] = 0x80u;

        int up    = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP);
        int down  = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
        int left  = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
        int right = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);

        if      (up && right)   pov = 4500u;
        else if (down && right) pov = 13500u;
        else if (down && left)  pov = 22500u;
        else if (up && left)    pov = 31500u;
        else if (up)            pov = 0u;
        else if (right)         pov = 9000u;
        else if (down)          pov = 18000u;
        else if (left)          pov = 27000u;
    }
    pthread_mutex_unlock(&g_sdl_lock);

    /* Merge automated-test injected gamepad inputs (slot 0) */
    if (pad_idx == 0) {
        pthread_mutex_lock(&g_inj_lock);
        for (int i = 0; i < 32; ++i) {
            if (g_inj_buttons[i]) btns[i] = 0x80u;
        }
        if (g_inj_axis_active[0]) lx = g_inj_axes[0];
        if (g_inj_axis_active[1]) ly = g_inj_axes[1];
        if (g_inj_axis_active[2]) rx = g_inj_axes[2];
        if (g_inj_axis_active[3]) ry = g_inj_axes[3];
        if (g_inj_axis_active[4]) lt = g_inj_axes[4];
        if (g_inj_axis_active[5]) rt = g_inj_axes[5];
        if (g_inj_pov_active)     pov = g_inj_pov;
        pthread_mutex_unlock(&g_inj_lock);
    }

    int32_t trig_z = (int32_t)lt - (int32_t)rt;
    if (trig_z < -32768) trig_z = -32768;
    if (trig_z >  32767) trig_z =  32767;

    int32_t center = scale_axis_to_range(0, axis_min, axis_max);

    /* DIJOYSTATE (80 bytes) & DIJOYSTATE2 (272 bytes) share the exact same first 80 bytes */
    if (cb_data >= 24u) {
        wr_i32_le(dst,  0u, scale_axis_to_range(lx, axis_min, axis_max));               /* lX  */
        wr_i32_le(dst,  4u, scale_axis_to_range(ly, axis_min, axis_max));               /* lY  */
        wr_i32_le(dst,  8u, scale_axis_to_range((int16_t)trig_z, axis_min, axis_max));  /* lZ  */
        wr_i32_le(dst, 12u, scale_axis_to_range(rx, axis_min, axis_max));               /* lRx */
        wr_i32_le(dst, 16u, scale_axis_to_range(ry, axis_min, axis_max));               /* lRy */
        wr_i32_le(dst, 20u, scale_axis_to_range(rt, axis_min, axis_max));               /* lRz */
    }
    if (cb_data >= 32u) {
        wr_i32_le(dst, 24u, center); /* rglSlider[0] */
        wr_i32_le(dst, 28u, center); /* rglSlider[1] */
    }
    if (cb_data >= 48u) {
        wr_u32_le(dst, 32u, pov);         /* rgdwPOV[0] */
        wr_u32_le(dst, 36u, 0xFFFFFFFFu); /* rgdwPOV[1] */
        wr_u32_le(dst, 40u, 0xFFFFFFFFu); /* rgdwPOV[2] */
        wr_u32_le(dst, 44u, 0xFFFFFFFFu); /* rgdwPOV[3] */
    }
    if (cb_data > 48u) {
        uint32_t max_btns = cb_data - 48u;
        if (max_btns > 32u) max_btns = 32u;
        memcpy(dst + 48u, btns, max_btns);
    }
}

int dw8_sdl_get_gamepad_count(void) {
    int count = 0;
    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used) count++;
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return count;
}

const char *dw8_sdl_get_gamepad_name(int pad_idx) {
    static char s_name[128];
    pthread_mutex_lock(&g_sdl_lock);
    if (pad_idx >= 0 && pad_idx < DW8_MAX_SDL_PADS && g_pads[pad_idx].used) {
        snprintf(s_name, sizeof(s_name), "%s", g_pads[pad_idx].name);
    } else {
        snprintf(s_name, sizeof(s_name), "DW8 SDL2 Gamepad %d", pad_idx + 1);
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return s_name;
}

void dw8_sdl_shutdown(void) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used) {
            if (g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
            g_windows[i].used = 0;
            g_windows[i].win  = NULL;
        }
    }
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used) {
            if (g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].used = 0;
            g_pads[i].ctrl = NULL;
        }
    }
    if (g_sdl_pad_inited) {
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        g_sdl_pad_inited = 0;
    }
    if (g_sdl_video_inited) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        g_sdl_video_inited = 0;
    }
    g_quit_requested = 0;
    memset(g_sdl_dik_state, 0, sizeof(g_sdl_dik_state));
    pthread_mutex_unlock(&g_sdl_lock);
}

#else /* defined(__ANDROID__) */

/*
 * Android native window & input isolation (no SDLActivity):
 * - Window handle comes directly from jni_bridge.cpp's ANativeWindow accessor.
 * - Keyboard/gamepad state is fed thread-safely via MainActivity.kt JNI callbacks
 *   into g_inj_keys[], g_inj_buttons[], g_inj_axes[], and g_inj_pov.
 * - SDL2 video/events/gamecontroller subsystems are NEVER initialized on Android
 *   (SDL2 is reserved strictly for FAudio's AAudio playback backend).
 */
__attribute__((weak)) extern void *dw8_android_get_native_window(void);

static int g_android_quit_requested = 0;
static int g_android_pad_connected  = 1;

void dw8_android_request_quit(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 1;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_android_set_gamepad_connected(int connected) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_pad_connected = connected ? 1 : 0;
    pthread_mutex_unlock(&g_inj_lock);
}

void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    (void)guest_hwnd;
    (void)width;
    (void)height;
    (void)title;
    return dw8_android_get_native_window ? dw8_android_get_native_window() : NULL;
}

void dw8_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    (void)guest_hwnd;
    (void)width;
    (void)height;
}

void dw8_sdl_destroy_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
}

void *dw8_sdl_get_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
    return dw8_android_get_native_window ? dw8_android_get_native_window() : NULL;
}

void dw8_sdl_pump_events(void) {
    /* Events are pushed directly from MainActivity.kt via JNI callbacks. */
}

int dw8_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_inj_lock);
    int q = g_android_quit_requested;
    if (q && remove_flag) {
        g_android_quit_requested = 0;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return q;
}

void dw8_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_sdl_get_gamepad_state(int pad_idx, int32_t axis_min, int32_t axis_max,
                               uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0) return;
    memset(dst, 0, cb_data);

    int16_t lx = 0, ly = 0, rx = 0, ry = 0, lz = 0, rz = 0;
    uint8_t btns[32];
    memset(btns, 0, sizeof(btns));
    uint32_t pov = 0xFFFFFFFFu;

    if (pad_idx == 0) {
        pthread_mutex_lock(&g_inj_lock);
        for (int i = 0; i < 32; ++i) {
            if (g_inj_buttons[i]) btns[i] = 0x80u;
        }
        if (g_inj_axis_active[0]) lx = g_inj_axes[0];
        if (g_inj_axis_active[1]) ly = g_inj_axes[1];
        if (g_inj_axis_active[2]) rx = g_inj_axes[2];
        if (g_inj_axis_active[3]) ry = g_inj_axes[3];
        if (g_inj_axis_active[4]) lz = g_inj_axes[4];
        if (g_inj_axis_active[5]) rz = g_inj_axes[5];
        /* Mirror right-stick Y between lRy and lRz if only one axis index was written */
        if (!g_inj_axis_active[3] && g_inj_axis_active[5]) ry = rz;
        if (!g_inj_axis_active[5] && g_inj_axis_active[3]) rz = ry;
        if (g_inj_pov_active)     pov = g_inj_pov;
        pthread_mutex_unlock(&g_inj_lock);
    }

    int32_t center = scale_axis_to_range(0, axis_min, axis_max);

    /* DIJOYSTATE (80 bytes) & DIJOYSTATE2 (272 bytes) share the exact same first 80 bytes */
    if (cb_data >= 24u) {
        wr_i32_le(dst,  0u, scale_axis_to_range(lx, axis_min, axis_max)); /* lX  */
        wr_i32_le(dst,  4u, scale_axis_to_range(ly, axis_min, axis_max)); /* lY  */
        wr_i32_le(dst,  8u, scale_axis_to_range(lz, axis_min, axis_max)); /* lZ  */
        wr_i32_le(dst, 12u, scale_axis_to_range(rx, axis_min, axis_max)); /* lRx */
        wr_i32_le(dst, 16u, scale_axis_to_range(ry, axis_min, axis_max)); /* lRy */
        wr_i32_le(dst, 20u, scale_axis_to_range(rz, axis_min, axis_max)); /* lRz */
    }
    if (cb_data >= 32u) {
        wr_i32_le(dst, 24u, center); /* rglSlider[0] */
        wr_i32_le(dst, 28u, center); /* rglSlider[1] */
    }
    if (cb_data >= 48u) {
        wr_u32_le(dst, 32u, pov);         /* rgdwPOV[0] */
        wr_u32_le(dst, 36u, 0xFFFFFFFFu); /* rgdwPOV[1] */
        wr_u32_le(dst, 40u, 0xFFFFFFFFu); /* rgdwPOV[2] */
        wr_u32_le(dst, 44u, 0xFFFFFFFFu); /* rgdwPOV[3] */
    }
    if (cb_data > 48u) {
        uint32_t max_btns = cb_data - 48u;
        if (max_btns > 32u) max_btns = 32u;
        memcpy(dst + 48u, btns, max_btns);
    }
}

int dw8_sdl_get_gamepad_count(void) {
    pthread_mutex_lock(&g_inj_lock);
    int n = g_android_pad_connected ? 1 : 0;
    pthread_mutex_unlock(&g_inj_lock);
    return n;
}

const char *dw8_sdl_get_gamepad_name(int pad_idx) {
    static char s_name[128];
    if (pad_idx == 0) {
        /* Exact match for Launch.exe built-in Xbox 360 DirectInput profile (0x00A02CF4 -> Profile 10):
         * A(0)=Cancel/Jump, B(1)=Confirm/Musou, X(2)=Normal Atk, Y(3)=Charge Atk,
         * L1(4)=Guard, R1(5)=Switch, Select(6)=Map, Start(7)=Pause, L3(8), R3(9), L2(10), R2(11). */
        snprintf(s_name, sizeof(s_name), "Controller (XBOX 360 For Windows)");
    } else {
        snprintf(s_name, sizeof(s_name), "DW8 Android Gamepad %d", pad_idx + 1);
    }
    return s_name;
}

void dw8_sdl_shutdown(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 0;
    pthread_mutex_unlock(&g_inj_lock);
    dw8_input_clear_injected();
}

#endif /* !defined(__ANDROID__) */

#endif /* DW8_ENABLE_SDL2 */
