/* DXGI: one factory, one adapter, one output (the primary display). Swap chains are implemented in the D3D11 device layer. */
#include "x2_display.h"
#include "x2_dxgi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DXGI_ERROR_NOT_FOUND 0x887A0002u
#define DXGI_ERROR_MORE_DATA 0x887A0003u
#define DXGI_ERROR_UNSUPPORTED 0x887A0004u

#define IID_IDXGIObject X2_IID(0xaec22fb8, 0x76f3, 0x4639, 0x9b, 0xe0, 0x28, 0xeb, 0x43, 0xa6, 0x7a, 0x2e)
#define IID_IDXGIFactory X2_IID(0x7b7166ec, 0x21c7, 0x44ae, 0xb2, 0x1a, 0xc9, 0xae, 0x32, 0x1a, 0xe3, 0x69)
#define IID_IDXGIFactory1 X2_IID(0x770aae78, 0xf26f, 0x4dba, 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87)
#define IID_IDXGIAdapter X2_IID(0x2411e7e1, 0x12ac, 0x4ccf, 0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0)
#define IID_IDXGIAdapter1 X2_IID(0x29038f61, 0x3839, 0x4626, 0x91, 0xfd, 0x08, 0x68, 0x79, 0x01, 0x1a, 0x05)
#define IID_IDXGIOutput X2_IID(0xae02eedb, 0xc735, 0x4690, 0x8d, 0x52, 0x5a, 0x8d, 0xc2, 0x02, 0x13, 0xaa)

/* ---- State ---- */
typedef struct {
    x2_com_obj *adapter;      /* the factory holds the only adapter */
    uint64_t hwnd;
} factory_state;

typedef struct {
    x2_com_obj *output;
} adapter_state;

static void destroy_factory(x2_com_obj *o)
{
    factory_state *s = x2_com_state(o);
    if (s->adapter) x2_com_release(s->adapter);
    free(s);
}

static void destroy_adapter(x2_com_obj *o)
{
    adapter_state *s = x2_com_state(o);
    if (s->output) x2_com_release(s->output);
    free(s);
}

static const x2_com_iface IF_ADAPTER, IF_OUTPUT;

/* ---- IDXGIOutput ---- */

/* Accepted display formats: R10G10B10A2, R8G8B8A8(_SRGB), B8G8R8A8(_SRGB), B8G8R8X8(_SRGB) */
static int display_format(uint32_t f) { return f == 24 || f == 28 || f == 29 || f == 87 || f == 88 || f == 91 || f == 93; }

static void write_mode(uint64_t p, uint32_t w, uint32_t h, uint32_t format)
{
    wr32(p, w);
    wr32(p + 4, h);
    wr32(p + 8, x2_gfx_display()->refresh_hz);
    wr32(p + 12, 1);
    wr32(p + 16, format);
    wr32(p + 20, 0);          /* DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED */
    wr32(p + 24, 0);          /* DXGI_MODE_SCALING_UNSPECIFIED */
}

/* GetDesc(DXGI_OUTPUT_DESC*): DeviceName[32]@0, DesktopCoordinates@64, AttachedToDesktop@80, Rotation@84, Monitor@88 */
static void out_GetDesc(CPU *c)
{
    uint64_t d = c->rdx;
    if (!d) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    memset((void *)(uintptr_t)d, 0, 96);
    static const char name[] = "\\\\.\\DISPLAY1";
    for (size_t i = 0; i < sizeof name - 1; i++) wr16(d + 2 * i, (uint16_t)name[i]);
    const x2_display_mode *m = x2_gfx_display();
    wr32(d + 72, m->width);
    wr32(d + 76, m->height);
    wr32(d + 80, 1);
    wr32(d + 84, 1);          /* DXGI_MODE_ROTATION_IDENTITY */
    wr64(d + 88, X2_HMONITOR_PRIMARY);
    x2_hle_return(c, X2_S_OK);
}

/* GetDisplayModeList(format, flags, UINT *num, DXGI_MODE_DESC *desc) */
static void out_GetDisplayModeList(CPU *c)
{
    uint32_t format = (uint32_t)c->rdx;
    uint64_t pnum = c->r9, desc = x2_arg(c, 4);
    if (!pnum) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    uint32_t modes[32][2], n = display_format(format) ? x2_gfx_mode_list(modes, 32) : 0;
    if (!desc) { wr32(pnum, n); x2_hle_return(c, X2_S_OK); return; }
    uint32_t cap = rd32(pnum), k = n < cap ? n : cap;
    for (uint32_t i = 0; i < k; i++) write_mode(desc + 28ull * i, modes[i][0], modes[i][1], format);
    wr32(pnum, k);
    x2_hle_return(c, k < n ? DXGI_ERROR_MORE_DATA : X2_S_OK);
}

/* FindClosestMatchingMode(const DXGI_MODE_DESC *match, DXGI_MODE_DESC *closest, IUnknown *device) */
static void out_FindClosestMatchingMode(CPU *c)
{
    uint64_t match = c->rdx, closest = c->r8;
    if (!match || !closest) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    uint32_t w = rd32(match), h = rd32(match + 4), format = rd32(match + 16);
    if (!format) format = 28;                    /* no format given: R8G8B8A8_UNORM */
    if (!display_format(format)) { x2_hle_return(c, DXGI_ERROR_NOT_FOUND); return; }
    const x2_display_mode *d = x2_gfx_display();
    if (!w || !h) { w = d->width; h = d->height; }
    uint32_t modes[32][2], n = x2_gfx_mode_list(modes, 32), best = 0;
    uint64_t best_score = ~0ull;
    for (uint32_t i = 0; i < n; i++) {
        int64_t dw = (int64_t)modes[i][0] - w, dh = (int64_t)modes[i][1] - h;
        uint64_t score = (uint64_t)(dw < 0 ? -dw : dw) + (uint64_t)(dh < 0 ? -dh : dh);
        if (score < best_score) { best_score = score; best = i; }
    }
    write_mode(closest, modes[best][0], modes[best][1], format);
    x2_hle_return(c, X2_S_OK);
}

static void out_WaitForVBlank(CPU *c)
{
    x2_gfx_wait_vblank();
    x2_hle_return(c, X2_S_OK);
}

static const x2_iid OUTPUT_IIDS[] = { IID_IDXGIObject, IID_IDXGIOutput };
static const char *const OUTPUT_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "GetDesc", "GetDisplayModeList", "FindClosestMatchingMode", "WaitForVBlank",
    "TakeOwnership", "ReleaseOwnership", "GetGammaControlCapabilities", "SetGammaControl", "GetGammaControl",
    "SetDisplaySurface", "GetDisplaySurfaceData", "GetFrameStatistics",
};
static const x2_hle_fn OUTPUT_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, x2_com_SetPrivateData,
    x2_com_SetPrivateDataInterface, x2_com_GetPrivateData, x2_com_GetParent,
    out_GetDesc, out_GetDisplayModeList, out_FindClosestMatchingMode, out_WaitForVBlank,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};
static const x2_com_iface IF_OUTPUT = { "IDXGIOutput", OUTPUT_IIDS, 2, 19, OUTPUT_METHODS, OUTPUT_NAMES };

/* ---- IDXGIAdapter1 ---- */
uint32_t x2_dxgi_adapter_output(x2_com_obj *o, uint64_t pp)
{
    adapter_state *s = x2_com_state(o);
    if (!s->output) {
        s->output = x2_com_new(&IF_OUTPUT, NULL, NULL, NULL);
        x2_com_set_parent(s->output, o);
    }
    x2_com_addref(s->output);
    wr64(pp, x2_com_guest(s->output));
    return X2_S_OK;
}

static void ad_EnumOutputs(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    if (!c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if ((uint32_t)c->rdx != 0) { wr64(c->r8, 0); x2_hle_return(c, DXGI_ERROR_NOT_FOUND); return; }
    x2_hle_return(c, x2_dxgi_adapter_output(o, c->r8));
}

/* DXGI_ADAPTER_DESC(1): Description[128]@0, VendorId@256, DeviceId@260, SubSysId@264, Revision@268,
 * DedicatedVideoMemory@272, DedicatedSystemMemory@280, SharedSystemMemory@288, AdapterLuid@296, Flags@304 */
static void adapter_desc(uint64_t d, int with_flags)
{
    memset((void *)(uintptr_t)d, 0, with_flags ? 312 : 304);
    static const char name[] = "X2 Metal GPU";
    for (size_t i = 0; i < sizeof name - 1; i++) wr16(d + 2 * i, (uint16_t)name[i]);
    wr32(d + 256, 0x106B);                      /* Apple */
    wr32(d + 260, 0x0001);
    wr64(d + 272, 4ull << 30);                  /* 4 GB dedicated video memory */
    wr64(d + 288, 8ull << 30);                  /* 8 GB shared memory */
    wr32(d + 296, 0x1234);                      /* AdapterLuid.LowPart */
}

static void ad_GetDesc(CPU *c)
{
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    adapter_desc(c->rdx, 0);
    x2_hle_return(c, X2_S_OK);
}

static void ad_GetDesc1(CPU *c)
{
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    adapter_desc(c->rdx, 1);
    x2_hle_return(c, X2_S_OK);
}

/* Per DXGI, CheckInterfaceSupport may only be used to ask about D3D10 interfaces; anything else is unsupported */
static void ad_CheckInterfaceSupport(CPU *c) { x2_hle_return(c, DXGI_ERROR_UNSUPPORTED); }

static const x2_iid ADAPTER_IIDS[] = { IID_IDXGIObject, IID_IDXGIAdapter, IID_IDXGIAdapter1 };
static const char *const ADAPTER_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "EnumOutputs", "GetDesc", "CheckInterfaceSupport", "GetDesc1",
};
static const x2_hle_fn ADAPTER_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, x2_com_SetPrivateData,
    x2_com_SetPrivateDataInterface, x2_com_GetPrivateData, x2_com_GetParent,
    ad_EnumOutputs, ad_GetDesc, ad_CheckInterfaceSupport, ad_GetDesc1,
};
static const x2_com_iface IF_ADAPTER = { "IDXGIAdapter1", ADAPTER_IIDS, 3, 11, ADAPTER_METHODS, ADAPTER_NAMES };

/* ---- IDXGIFactory1 ---- */
static x2_com_obj *factory_adapter(x2_com_obj *f)
{
    factory_state *s = x2_com_state(f);
    if (!s->adapter) {
        adapter_state *as = calloc(1, sizeof *as);
        if (!as) abort();
        s->adapter = x2_com_new(&IF_ADAPTER, NULL, as, destroy_adapter);
        x2_com_set_parent(s->adapter, f);
    }
    x2_com_addref(s->adapter);
    return s->adapter;
}

static void fa_EnumAdapters(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    if (!c->r8) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    if ((uint32_t)c->rdx != 0) { wr64(c->r8, 0); x2_hle_return(c, DXGI_ERROR_NOT_FOUND); return; }
    wr64(c->r8, x2_com_guest(factory_adapter(o)));
    x2_hle_return(c, X2_S_OK);
}

/* CreateSwapChain(IUnknown *device, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **) */
static void fa_CreateSwapChain(CPU *c)
{
    x2_com_obj *o = x2_com_self(c);
    x2_hle_return(c, x2_d3d11_create_swapchain(o, c->rdx, c->r8, c->r9));
}

static void fa_MakeWindowAssociation(CPU *c)
{
    factory_state *s = x2_com_state(x2_com_self(c));
    s->hwnd = c->rdx;
    x2_hle_return(c, X2_S_OK);
}

static void fa_GetWindowAssociation(CPU *c)
{
    factory_state *s = x2_com_state(x2_com_self(c));
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    wr64(c->rdx, s->hwnd);
    x2_hle_return(c, X2_S_OK);
}

static void fa_CreateSoftwareAdapter(CPU *c) { x2_hle_return(c, DXGI_ERROR_UNSUPPORTED); }
static void fa_IsCurrent(CPU *c) { (void)x2_com_self(c); x2_hle_return(c, 1); }

static const x2_iid FACTORY_IIDS[] = { IID_IDXGIObject, IID_IDXGIFactory, IID_IDXGIFactory1 };
static const char *const FACTORY_NAMES[] = {
    "QueryInterface", "AddRef", "Release", "SetPrivateData", "SetPrivateDataInterface", "GetPrivateData",
    "GetParent", "EnumAdapters", "MakeWindowAssociation", "GetWindowAssociation", "CreateSwapChain",
    "CreateSoftwareAdapter", "EnumAdapters1", "IsCurrent",
};
static const x2_hle_fn FACTORY_METHODS[] = {
    x2_com_QueryInterface, x2_com_AddRef, x2_com_Release, x2_com_SetPrivateData,
    x2_com_SetPrivateDataInterface, x2_com_GetPrivateData, x2_com_GetParent,
    fa_EnumAdapters, fa_MakeWindowAssociation, fa_GetWindowAssociation, fa_CreateSwapChain,
    fa_CreateSoftwareAdapter, fa_EnumAdapters, fa_IsCurrent,
};
static const x2_com_iface IF_FACTORY = { "IDXGIFactory1", FACTORY_IIDS, 3, 14, FACTORY_METHODS, FACTORY_NAMES };

/* CreateDXGIFactory{,1}(REFIID riid, void **ppFactory) */
static void h_CreateDXGIFactory(CPU *c)
{
    fprintf(stderr, "x2 dxgi: CreateDXGIFactory\n");
    if (!c->rdx) { x2_hle_return(c, X2_E_INVALIDARG); return; }
    factory_state *s = calloc(1, sizeof *s);
    if (!s) { x2_hle_return(c, X2_E_OUTOFMEMORY); return; }
    x2_com_obj *f = x2_com_new(&IF_FACTORY, NULL, s, destroy_factory);
    uint32_t hr = x2_com_query(f, c->rcx, c->rdx);
    x2_com_release(f);                           /* on success query holds one reference */
    x2_hle_return(c, hr);
}

x2_com_obj *x2_dxgi_default_adapter(void)
{
    factory_state *s = calloc(1, sizeof *s);
    if (!s) abort();
    x2_com_obj *f = x2_com_new(&IF_FACTORY, NULL, s, destroy_factory);
    x2_com_obj *a = factory_adapter(f);
    x2_com_release(f);                           /* the adapter holds the factory through GetParent */
    return a;
}

const x2_hle_entry x2_gfx_hle_dxgi[] = {
    { "dxgi.dll", "CreateDXGIFactory", h_CreateDXGIFactory },
    { "dxgi.dll", "CreateDXGIFactory1", h_CreateDXGIFactory },
    { 0, 0, 0 },
};

