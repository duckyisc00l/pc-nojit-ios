/* The primary display: one description shared by the DXGI output and USER32's monitor/desktop queries. */
#ifndef X2_DISPLAY_H
#define X2_DISPLAY_H

#include <stdint.h>

typedef struct {
    uint32_t width, height, refresh_hz;
} x2_display_mode;

/* Default 1920x1080@60; the environment variable X2_DISPLAY=<width>x<height>[@<hertz>] changes it (the iOS host sets it from the screen). */
const x2_display_mode *x2_gfx_display(void);
void x2_gfx_set_display(uint32_t width, uint32_t height, uint32_t refresh_hz);

/* Full-screen modes (width, height) the primary display supports, ascending by width then height; includes the native resolution. Returns the count. */
uint32_t x2_gfx_mode_list(uint32_t out[][2], uint32_t cap);

/* Wait for the next vertical sync (time slots by refresh rate) */
void x2_gfx_wait_vblank(void);

/* Window client area size (USER32 implementation); 0 for an invalid hwnd */
int x2_window_client_size(uint64_t hwnd, uint32_t *width, uint32_t *height);

/* The HMONITOR of the only display (a handle value, not a pointer) */
#define X2_HMONITOR_PRIMARY 0x5000ull

#endif
