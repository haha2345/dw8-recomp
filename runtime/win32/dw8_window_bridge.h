#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the host window handle (SDL_Window* on Linux/desktop with SDL2,
 * ANativeWindow* on Android) associated with a guest HWND, or NULL if headless. */
void *dw8_host_get_native_window(uint32_t guest_hwnd);

/* Pumps host window/input events (SDL_PollEvent on desktop). */
void dw8_host_pump_events(void);

#ifdef __cplusplus
}
#endif
