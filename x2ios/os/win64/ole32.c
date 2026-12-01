/* OLE32 / OLEAUT32 basics: COM initialization, GUIDs and BSTRs.
 *
 * The guest sees a single-threaded apartment by default; class activation is
 * answered with REGDB_E_CLASSNOTREG unless a host COM class was registered
 * through x2_com (DXGI/D3D11 create their objects directly, not via COM).
 */
#include "win64.h"

#include <stdlib.h>
#include <string.h>

#define S_OK 0u
#define S_FALSE 1u
#define REGDB_E_CLASSNOTREG 0x80040154u
#define E_NOINTERFACE 0x80004002u

static void h_CoInitialize(CPU *c) { (void)c; x2_hle_return(c, S_OK); }
static void h_CoInitializeEx(CPU *c) { (void)c; x2_hle_return(c, S_OK); }
static void h_CoUninitialize(CPU *c) { (void)c; x2_hle_return(c, 0); }

static void h_CoCreateGuid(CPU *c)
{
    uint64_t out = c->rcx;
    if (!out) { x2_hle_return(c, E_NOINTERFACE); return; }
    uint64_t t = x2_win64_monotonic_ns();
    static uint32_t counter;
    uint32_t n = ++counter;
    uint8_t g[16];
    memcpy(g, &t, 8);
    memcpy(g + 8, &n, 4);
    g[6] = (uint8_t)((g[6] & 0x0f) | 0x40);   /* version 4 */
    g[8] = (uint8_t)((g[8] & 0x3f) | 0x80);   /* variant */
    memcpy((void *)(uintptr_t)out, g, sizeof g);
    x2_hle_return(c, S_OK);
}

static void h_CoCreateInstance(CPU *c)
{
    (void)c;
    x2_hle_return(c, REGDB_E_CLASSNOTREG);
}

static void h_CoSetProxyBlanket(CPU *c) { (void)c; x2_hle_return(c, S_OK); }

/* BSTR: a 4-byte byte-length prefix followed by UTF-16, as SysAllocString
 * returns a pointer to the first character. */
static void h_SysAllocString(CPU *c)
{
    uint64_t src = c->rcx;
    if (!src) { x2_hle_return(c, 0); return; }
    size_t units = 0;
    while (rd16(src + units * 2)) units++;
    uint8_t *p = malloc(4 + (units + 1) * 2);
    if (!p) { x2_hle_return(c, 0); return; }
    uint32_t bytes = (uint32_t)(units * 2);
    memcpy(p, &bytes, 4);
    for (size_t i = 0; i <= units; i++) {
        uint16_t ch = rd16(src + i * 2);
        memcpy(p + 4 + i * 2, &ch, 2);
    }
    x2_hle_return(c, (uint64_t)(uintptr_t)(p + 4));
}

static void h_SysFreeString(CPU *c)
{
    if (c->rcx) free((uint8_t *)(uintptr_t)c->rcx - 4);
    x2_hle_return(c, 0);
}

const x2_hle_entry x2_win64_hle_ole[] = {
    { "ole32.dll", "CoInitialize", h_CoInitialize },
    { "ole32.dll", "CoInitializeEx", h_CoInitializeEx },
    { "ole32.dll", "CoUninitialize", h_CoUninitialize },
    { "ole32.dll", "CoCreateGuid", h_CoCreateGuid },
    { "ole32.dll", "CoCreateInstance", h_CoCreateInstance },
    { "ole32.dll", "CoSetProxyBlanket", h_CoSetProxyBlanket },
    { "oleaut32.dll", "SysAllocString", h_SysAllocString },
    { "oleaut32.dll", "SysFreeString", h_SysFreeString },
    { 0, 0, 0 },
};
