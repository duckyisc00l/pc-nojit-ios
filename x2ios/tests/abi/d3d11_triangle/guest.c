/* Offscreen D3D11 triangle: 64x64 BGRA8 render target, clear blue, draw a
 * fullscreen red triangle, copy to a staging texture and hash the pixels.
 * WARP on Windows is the oracle; the same exe is lifted for the iPad. */
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include "shader_dxbc.h"

static unsigned long long fnv1a(const unsigned char *p, size_t n)
{
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Check partial writes after the producer has been submitted. An unrelated
 * command recorded later must not affect the values read by Map. */
static int check_staging(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *staging,
                         ID3D11Texture2D *source, ID3D11RenderTargetView *rtv)
{
    D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
    ID3D11Query *query = NULL;
    HRESULT hr = ID3D11Device_CreateQuery(dev, &desc, &query);
    if (FAILED(hr)) { printf("Estaging_query=%08x\n", (unsigned)hr); return 0; }

    const float green[4] = {0,1,0,1}, blue[4] = {0,0,1,1};
    const D3D11_BOX box = {0,0,0,2,2,1};
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, green);
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)staging, 0, 4, 7, 0,
                                             (ID3D11Resource *)source, 0, &box);
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)query);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, blue);

    for (unsigned pass = 0; pass < 2; ++pass) {
        D3D11_MAPPED_SUBRESOURCE m = {0};
        hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m);
        if (FAILED(hr) || !m.pData) { printf("Estaging_map=%08x\n", (unsigned)hr); return 0; }
        const unsigned *row7 = (const unsigned *)((const unsigned char *)m.pData + 7 * m.RowPitch);
        const unsigned *row8 = (const unsigned *)((const unsigned char *)m.pData + 8 * m.RowPitch);
        int ok = row7[3] == 0xffff0000u && row7[4] == 0xff00ff00u &&
                 row8[5] == 0xff00ff00u && row8[6] == 0xffff0000u;
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
        if (!ok) { puts("Estaging_pixels"); return 0; }
    }
    ID3D11Query_Release(query);
    return 1;
}

int main(void)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL level = 0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, &level, &ctx);
    if (FAILED(hr) || !dev || !ctx) { printf("Ecreate=%08x\n", (unsigned)hr); return 1; }

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *tex = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &td, NULL, &tex);
    if (FAILED(hr)) { printf("Etexture=%08x\n", (unsigned)hr); return 1; }

    D3D11_RENDER_TARGET_VIEW_DESC rvd = {0};
    rvd.Format = td.Format; rvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView *rtv = NULL;
    hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)tex, &rvd, &rtv);
    if (FAILED(hr)) { printf("Ertv=%08x\n", (unsigned)hr); return 1; }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = NULL;
    hr = ID3D11Device_CreateTexture2D(dev, &sd, NULL, &staging);
    if (FAILED(hr)) { printf("Estaging=%08x\n", (unsigned)hr); return 1; }

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    hr = ID3D11Device_CreateVertexShader(dev, vs_dxbc, vs_dxbc_len, NULL, &vs);
    if (FAILED(hr)) { printf("Evs=%08x\n", (unsigned)hr); return 1; }
    hr = ID3D11Device_CreatePixelShader(dev, ps_dxbc, ps_dxbc_len, NULL, &ps);
    if (FAILED(hr)) { printf("Eps=%08x\n", (unsigned)hr); return 1; }

    D3D11_RASTERIZER_DESC rd = {0};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs = NULL;
    hr = ID3D11Device_CreateRasterizerState(dev, &rd, &rs);
    if (FAILED(hr)) { printf("Eraster=%08x\n", (unsigned)hr); return 1; }

    float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, blue);
    D3D11_VIEWPORT vp = {0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_RSSetState(ctx, rs);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(ctx, 3, 0);

    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)tex);
    D3D11_MAPPED_SUBRESOURCE m = {0};
    hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(hr) || !m.pData) { printf("Emap=%08x\n", (unsigned)hr); return 1; }

    unsigned long long h = 1469598103934665603ull;
    for (unsigned y = 0; y < 64; y++)
        h = (h ^ fnv1a((const unsigned char *)m.pData + y * m.RowPitch, 64 * 4)) * 1099511628211ull;
    unsigned p00 = *(const unsigned *)m.pData;
    unsigned pc = *(const unsigned *)((const unsigned char *)m.pData + 32 * m.RowPitch + 32 * 4);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);

    if (!check_staging(dev, ctx, staging, tex, rtv)) return 1;
    printf("d3d11=ok\n");
    printf("hash=%016llx\n", h);
    printf("p00=%08x\n", p00);
    printf("pc=%08x\n", pc);
    printf("staging=ok\n");
    return 0;
}
