#include "x2_display.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

extern uint64_t x2_win64_monotonic_ns(void);

static x2_display_mode g_mode = { 1920, 1080, 60 };
static int g_init;

const x2_display_mode *x2_gfx_display(void)
{
    if (!g_init) {
        g_init = 1;
        const char *env = getenv("X2_DISPLAY");
        unsigned w, h, hz = 60;
        if (env && sscanf(env, "%ux%u@%u", &w, &h, &hz) >= 2 && w && h && hz)
            g_mode = (x2_display_mode){ w, h, hz };
    }
    return &g_mode;
}

void x2_gfx_set_display(uint32_t width, uint32_t height, uint32_t refresh_hz)
{
    g_mode = (x2_display_mode){ width, height, refresh_hz ? refresh_hz : 60 };
    g_init = 1;
}

uint32_t x2_gfx_mode_list(uint32_t out[][2], uint32_t cap)
{
    static const uint32_t std[][2] = {
        { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 800 }, { 1280, 1024 },
        { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 },
        { 2560, 1440 }, { 2560, 1600 }, { 3840, 2160 },
    };
    const x2_display_mode *d = x2_gfx_display();
    uint32_t n = 0;
    int have_native = 0;
    for (size_t i = 0; i < sizeof std / sizeof std[0] && n < cap; i++) {
        if (std[i][0] > d->width || std[i][1] > d->height) continue;
        if (std[i][0] == d->width && std[i][1] == d->height) have_native = 1;
        out[n][0] = std[i][0];
        out[n++][1] = std[i][1];
    }
    if (!have_native && n < cap) {               /* insert the native resolution, sorted by width then height */
        uint32_t k = n++;
        while (k > 0 && (out[k - 1][0] > d->width || (out[k - 1][0] == d->width && out[k - 1][1] > d->height))) {
            out[k][0] = out[k - 1][0];
            out[k][1] = out[k - 1][1];
            k--;
        }
        out[k][0] = d->width;
        out[k][1] = d->height;
    }
    return n;
}

void x2_gfx_wait_vblank(void)
{
    /* X2_HOST_NO_VSYNC=1: measurement runs without the simulated refresh pacing. */
    static int novsync = -1;
    if (novsync < 0) { const char *e = getenv("X2_HOST_NO_VSYNC"); novsync = e && e[0] == '1'; }
    if (novsync) return;
    uint64_t period = 1000000000ull / x2_gfx_display()->refresh_hz;
    uint64_t now = x2_win64_monotonic_ns(), next = (now / period + 1) * period;
#ifdef _WIN32
    Sleep((DWORD)((next - now) / 1000000));
#else
    struct timespec ts = { 0, (long)(next - now) };
    nanosleep(&ts, NULL);
#endif
}
