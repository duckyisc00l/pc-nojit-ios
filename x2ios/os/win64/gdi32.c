/* GDI: only opaque handles of stock objects (brushes, pens, fonts); a headless backend draws nothing. */
#include "win64.h"

#define STOCK_BASE 0x00F00000ull

/* GetStockObject(i): WHITE_BRUSH 0 ... DC_PEN 19; 9 is undefined */
static void h_GetStockObject(CPU *c)
{
    uint32_t i = (uint32_t)c->rcx;
    x2_hle_return(c, i <= 19 && i != 9 ? STOCK_BASE + 4ull * i : 0);
}

/* DeleteObject: deleting a stock object is a harmless no-op returning TRUE; no other handles are made here */
static void h_DeleteObject(CPU *c)
{
    uint64_t h = c->rcx;
    x2_hle_return(c, h >= STOCK_BASE && h <= STOCK_BASE + 4 * 19 ? 1 : 0);
}

const x2_hle_entry x2_win64_hle_gdi32[] = {
    { "gdi32.dll", "GetStockObject", h_GetStockObject },
    { "gdi32.dll", "DeleteObject", h_DeleteObject },
    { 0, 0, 0 },
};
