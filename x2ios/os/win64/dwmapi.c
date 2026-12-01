/* dwmapi: desktop composition is always on, and the display reports 60 Hz. Time units are those of QueryPerformanceCounter (1 GHz). */
#include "win64.h"

#include <string.h>

#define S_OK 0u
#define E_INVALIDARG 0x80070057u
#define REFRESH_HZ 60u
#define QPC_PER_REFRESH (1000000000ull / REFRESH_HZ)

/* DwmIsCompositionEnabled(BOOL *enabled) */
static void h_DwmIsCompositionEnabled(CPU *c)
{
    if (!c->rcx) { x2_hle_return(c, E_INVALIDARG); return; }
    wr32(c->rcx, 1);
    x2_hle_return(c, S_OK);
}

/* DwmEnableComposition(UINT): a no-op since Windows 8 */
static void h_DwmEnableComposition(CPU *c) { x2_hle_return(c, S_OK); }

/* DwmGetCompositionTimingInfo(hwnd, DWM_TIMING_INFO *). The structure is 1-byte packed (pshpack1 in dwmapi.h):
 * cbSize@0, rateRefresh@4, qpcRefreshPeriod@12, rateCompose@20, qpcVBlank@28, cRefresh@36,
 * cDXRefresh@44, qpcCompose@48, cFrame@56. Only fields about the refresh cadence are filled; the rest are 0. */
static void h_DwmGetCompositionTimingInfo(CPU *c)
{
    uint64_t info = c->rdx;
    if (!info) { x2_hle_return(c, E_INVALIDARG); return; }
    uint32_t size = rd32(info);
    if (size < 64) { x2_hle_return(c, E_INVALIDARG); return; }
    memset((void *)(uintptr_t)(info + 4), 0, size - 4);
    uint64_t now = x2_win64_monotonic_ns();
    uint64_t count = now / QPC_PER_REFRESH;
    wr32(info + 4, REFRESH_HZ);        /* rateRefresh.uiNumerator */
    wr32(info + 8, 1);                 /* rateRefresh.uiDenominator */
    wr64(info + 12, QPC_PER_REFRESH);  /* qpcRefreshPeriod */
    wr32(info + 20, REFRESH_HZ);       /* rateCompose */
    wr32(info + 24, 1);
    wr64(info + 28, (count + 1) * QPC_PER_REFRESH);   /* the next vertical blank */
    wr64(info + 36, count);            /* cRefresh */
    wr64(info + 48, count * QPC_PER_REFRESH);         /* qpcCompose */
    wr64(info + 56, count);            /* cFrame */
    x2_hle_return(c, S_OK);
}

const x2_hle_entry x2_win64_hle_dwm[] = {
    { "dwmapi.dll", "DwmIsCompositionEnabled", h_DwmIsCompositionEnabled },
    { "dwmapi.dll", "DwmEnableComposition", h_DwmEnableComposition },
    { "dwmapi.dll", "#102", h_DwmEnableComposition },
    { "dwmapi.dll", "DwmGetCompositionTimingInfo", h_DwmGetCompositionTimingInfo },
    { 0, 0, 0 },
};
