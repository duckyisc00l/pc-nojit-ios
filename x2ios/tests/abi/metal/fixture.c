#define CINTERFACE
#define COBJMACROS
#include <d3d11.h>
#include <dxgi.h>
#include "fixture_shaders.h"
int _fltused;
static void require(int value, unsigned line)
{
    if (!value) {
        char text[12] = "E00000000\n"; static const char hex[] = "0123456789abcdef";
        for (int i=0;i<8;i++) text[i+1]=hex[(line>>(28-i*4))&15];
        DWORD n; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),text,10,&n,NULL); ExitProcess(1);
    }
}
#define REQUIRE(v) require(!!(v),__LINE__)
static void require_pixel(DWORD actual,DWORD expected,UINT x,UINT y,unsigned line)
{
    if (actual==expected) return;
    DWORD values[4]={x,y,actual,expected},n; char text[38]="P"; static const char hex[]="0123456789abcdef";
    UINT at=1;
    for (UINT i=0;i<4;i++) { for (UINT j=0;j<8;j++) text[at++]=hex[(values[i]>>(28-j*4))&15]; text[at++]=' '; }
    text[at++]='\n'; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),text,at,&n,NULL);
    require(0,line);
}
static LRESULT CALLBACK window_proc(HWND w,UINT m,WPARAM a,LPARAM b) { return DefWindowProcA(w,m,a,b); }
static ID3D11Texture2D *texture(ID3D11Device *dev, UINT width, UINT height, UINT format, UINT usage, UINT bind, UINT cpu)
{
    D3D11_TEXTURE2D_DESC d = {0}; d.Width=width; d.Height=height; d.MipLevels=1; d.ArraySize=1;
    d.Format=format; d.SampleDesc.Count=1; d.Usage=usage; d.BindFlags=bind; d.CPUAccessFlags=cpu;
    ID3D11Texture2D *t=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&d,NULL,&t))); return t;
}
#include "bc_fixture.h"
#include "depth_fixture.h"
#include "color_fixture.h"
#include "instance_fixture.h"
#include "state_fixture.h"
#include "comparison_fixture.h"
#include "query_fixture.h"
#include "packed_fixture.h"
/* Reports the caller's line and the first mismatching texel. */
static void check_pixels_at(ID3D11DeviceContext *ctx, ID3D11Texture2D *t, UINT width, UINT height, DWORD value, unsigned line)
{
    D3D11_MAPPED_SUBRESOURCE m={0};
    require(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)t,0,D3D11_MAP_READ,0,&m)),line);
    for (UINT y=0;y<height;y++) for (UINT x=0;x<width;x++)
        require_pixel(*(DWORD *)((BYTE *)m.pData+y*m.RowPitch+x*4),value,x,y,line);
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)t,0);
}
#define check_pixels(ctx,t,w,h,v) check_pixels_at(ctx,t,w,h,v,__LINE__)
static void check_triangle(ID3D11DeviceContext *ctx, ID3D11Texture2D *read, DWORD color)
{
    D3D11_MAPPED_SUBRESOURCE m={0};
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)read,0,D3D11_MAP_READ,0,&m)));
    /* Test all 4096 pixel centers, away from the triangle's edges. This also
     * distinguishes D3D's viewport origin and front-face winding. BGRA8. */
    for (UINT y=0;y<64;y++) for (UINT x=0;x<64;x++) {
        int dx=(int)(2*x+1)-64;
        DWORD expected=(2*dx>-(int)(2*y+1) && 2*dx<(int)(2*y+1))?color:0xff0000ffu;
        DWORD actual=*(DWORD *)((BYTE *)m.pData+y*m.RowPitch+x*4);
        require_pixel(actual,expected,x,y,__LINE__);
    }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)read,0);
}
static void check_textured_triangle(ID3D11DeviceContext *ctx, ID3D11Texture2D *read, int mask_red)
{
    D3D11_MAPPED_SUBRESOURCE m={0};
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)read,0,D3D11_MAP_READ,0,&m)));
    for (UINT y=0;y<64;y++) for (UINT x=0;x<64;x++) {
        int dx=(int)(2*x+1)-64; DWORD expected=0xff0000ffu;
        if (2*dx>-(int)(2*y+1) && 2*dx<(int)(2*y+1)) {
            expected=y<32?(x<32?0xffff0000u:0xff00ff00u):(x<32?0xff0000ffu:0xffffffffu);
            if (mask_red) expected&=0xff00ffffu;
        }
        DWORD actual=*(DWORD *)((BYTE *)m.pData+y*m.RowPitch+x*4);
        require_pixel(actual,expected,x,y,__LINE__);
    }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)read,0);
}
#include "present_fixture.h"
#include "null_fixture.h"
#include "varying_fixture.h"
#include "mips_fixture.h"
#include "dual_fixture.h"
#include "bias_fixture.h"
#include "mrt_fixture.h"
int fixture_entry(void)
{
    ID3D11Device *dev=NULL; ID3D11DeviceContext *ctx=NULL;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(NULL,D3D_DRIVER_TYPE_WARP,NULL,0,NULL,0,D3D11_SDK_VERSION,&dev,NULL,&ctx)));
    ID3D11Texture2D *gpu=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)gpu,NULL,&rtv)));
    float green[4]={0,1,0,1}; ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,green);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)gpu);
    check_pixels(ctx,read,4,4,0xff00ff00u);
    /* Padded CPU upload into a GPU-only texture, followed by a partial GPU copy. */
    DWORD padded[32]; for (UINT i=0;i<32;i++) padded[i]=(i%8<4)?0xffff00ffu:0x12345678u;
    ID3D11DeviceContext_UpdateSubresource(ctx,(ID3D11Resource *)gpu,0,NULL,padded,32,0);
    D3D11_BOX box={0,0,0,4,4,1};
    ID3D11DeviceContext_CopySubresourceRegion(ctx,(ID3D11Resource *)read,0,0,0,0,(ID3D11Resource *)gpu,0,&box);
    check_pixels(ctx,read,4,4,0xffff00ffu);
    /* A region with nonzero source and destination origins must preserve the
     * surrounding texels, rather than accidentally copying the whole image. */
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,green);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)gpu);
    ID3D11DeviceContext_UpdateSubresource(ctx,(ID3D11Resource *)gpu,0,NULL,padded,32,0);
    box.left=1; box.top=1; box.right=3; box.bottom=3;
    ID3D11DeviceContext_CopySubresourceRegion(ctx,(ID3D11Resource *)read,0,1,1,0,(ID3D11Resource *)gpu,0,&box);
    D3D11_MAPPED_SUBRESOURCE mapped={0};
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)read,0,D3D11_MAP_READ,0,&mapped)));
    for (UINT y=0;y<4;y++) for (UINT x=0;x<4;x++)
        REQUIRE(*(DWORD *)((BYTE *)mapped.pData+y*mapped.RowPitch+x*4)==((x>=1&&x<3&&y>=1&&y<3)?0xffff00ffu:0xff00ff00u));
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)read,0);
    ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(gpu); ID3D11Texture2D_Release(read);

    D3D11_BUFFER_DESC bd={0}; bd.ByteWidth=32; bd.Usage=D3D11_USAGE_STAGING;
    bd.CPUAccessFlags=D3D11_CPU_ACCESS_READ|D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *buffer=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateBuffer(dev,&bd,NULL,&buffer)));
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)buffer,0,D3D11_MAP_WRITE,0,&mapped)));
    for (UINT i=0;i<8;i++) ((DWORD *)mapped.pData)[i]=0x10203040u+i;
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)buffer,0);
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)buffer,0,D3D11_MAP_READ_WRITE,0,&mapped)));
    for (UINT i=0;i<8;i++) { REQUIRE(((DWORD *)mapped.pData)[i]==0x10203040u+i); ((DWORD *)mapped.pData)[i]+=1; }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)buffer,0);
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)buffer,0,D3D11_MAP_READ,0,&mapped)));
    for (UINT i=0;i<8;i++) REQUIRE(((DWORD *)mapped.pData)[i]==0x10203041u+i);
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)buffer,0); ID3D11Buffer_Release(buffer);

    WNDCLASSEXA wc={0}; wc.cbSize=sizeof wc; wc.lpfnWndProc=window_proc; wc.lpszClassName="X2GPUFixture";
    wc.hInstance=GetModuleHandleW(NULL); REQUIRE(RegisterClassExA(&wc));
    HWND window=CreateWindowExA(0,wc.lpszClassName,"",WS_OVERLAPPEDWINDOW,0,0,64,64,NULL,NULL,wc.hInstance,NULL);
    REQUIRE(window!=NULL);
    IDXGIFactory1 *factory=NULL; REQUIRE(SUCCEEDED(CreateDXGIFactory1(&IID_IDXGIFactory1,(void **)&factory)));
    DXGI_SWAP_CHAIN_DESC sd={0}; sd.BufferDesc.Width=64; sd.BufferDesc.Height=64;
    sd.BufferDesc.Format=DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count=1;
    sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount=1; sd.OutputWindow=window; sd.Windowed=TRUE;
    IDXGISwapChain *swap=NULL; REQUIRE(SUCCEEDED(IDXGIFactory1_CreateSwapChain(factory,(IUnknown *)dev,&sd,&swap)));
    ID3D11Texture2D *back=NULL; REQUIRE(SUCCEEDED(IDXGISwapChain_GetBuffer(swap,0,&IID_ID3D11Texture2D,(void **)&back)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)back,NULL,&rtv)));
    float blue[4]={0,0,1,1}; ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue);
    read=texture(dev,64,64,DXGI_FORMAT_B8G8R8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back);
    check_pixels(ctx,read,64,64,0xff0000ffu);
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_vs,sizeof fixture_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_ps,sizeof fixture_ps,NULL,&ps)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0);
    ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,64,64,0,1};
    ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    /* Context bindings must retain these shaders. */
    ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back);
    check_triangle(ctx,read,0xffff0000u);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue);
    ID3D11DeviceContext_Draw(ctx,3,7); /* SV_VertexID is relative to this draw. */
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back);
    check_triangle(ctx,read,0xffff0000u);
    /* Bind deliberately sparse D3D slots and an interleaved vertex buffer with
     * a leading header. Both stages use their own constant buffer namespace. */
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_bound_vs,sizeof fixture_bound_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_bound_ps,sizeof fixture_bound_ps,NULL,&ps)));
    D3D11_INPUT_ELEMENT_DESC elements[2]={
        {"POSITION",0,DXGI_FORMAT_R32G32_FLOAT,5,0,D3D11_INPUT_PER_VERTEX_DATA,0},
        {"texCOORD",1,DXGI_FORMAT_R32G32_FLOAT,5,D3D11_APPEND_ALIGNED_ELEMENT,D3D11_INPUT_PER_VERTEX_DATA,0},
    };
    ID3D11InputLayout *layout=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateInputLayout(dev,elements,2,fixture_bound_vs,sizeof fixture_bound_vs,&layout)));
    ID3D11InputLayout_Release(layout);
    REQUIRE(SUCCEEDED(ID3D11Device_CreateInputLayout(dev,elements,2,fixture_signature_5_0,sizeof fixture_signature_5_0,&layout)));
    ID3D11InputLayout_Release(layout);
    REQUIRE(SUCCEEDED(ID3D11Device_CreateInputLayout(dev,elements,2,fixture_signature_5_1,sizeof fixture_signature_5_1,&layout)));
    float vertices[16]={99,99,99,99,-2,-2,0,1,0,2,.5f,0,2,-2,1,1};
    bd.ByteWidth=sizeof vertices; bd.Usage=D3D11_USAGE_IMMUTABLE; bd.BindFlags=D3D11_BIND_VERTEX_BUFFER; bd.CPUAccessFlags=0;
    D3D11_SUBRESOURCE_DATA initial={vertices,0,0};
    ID3D11Buffer *vertex_buffer=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateBuffer(dev,&bd,&initial,&vertex_buffer)));
    float vertex_constants[4]={.5f,.5f,0,0}, pixel_constants[4]={1,1,1,1};
    bd.ByteWidth=16; bd.Usage=D3D11_USAGE_DEFAULT; bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer *vcb=NULL,*pcb=NULL; initial.pSysMem=vertex_constants;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateBuffer(dev,&bd,&initial,&vcb))); initial.pSysMem=pixel_constants;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateBuffer(dev,&bd,&initial,&pcb)));
    DWORD texels[4]={0xff0000ffu,0xff00ff00u,0xffff0000u,0xffffffffu};
    D3D11_TEXTURE2D_DESC td={0}; td.Width=td.Height=2; td.ArraySize=td.MipLevels=1; td.SampleDesc.Count=1;
    td.Format=DXGI_FORMAT_R8G8B8A8_UNORM; td.Usage=D3D11_USAGE_IMMUTABLE; td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    initial.pSysMem=texels; initial.SysMemPitch=8; initial.SysMemSlicePitch=16;
    ID3D11Texture2D *image=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&td,&initial,&image)));
    ID3D11ShaderResourceView *srv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)image,NULL,&srv)));
    D3D11_SAMPLER_DESC sampler_desc={0}; sampler_desc.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler_desc.AddressU=sampler_desc.AddressV=sampler_desc.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.ComparisonFunc=D3D11_COMPARISON_ALWAYS; sampler_desc.MaxAnisotropy=1;
    ID3D11SamplerState *sampler=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateSamplerState(dev,&sampler_desc,&sampler)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_IASetInputLayout(ctx,layout); UINT stride=16,offset=16;
    ID3D11DeviceContext_IASetVertexBuffers(ctx,5,1,&vertex_buffer,&stride,&offset);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx,3,1,&vcb); ID3D11DeviceContext_PSSetConstantBuffers(ctx,7,1,&pcb);
    ID3D11DeviceContext_PSSetShaderResources(ctx,5,1,&srv); ID3D11DeviceContext_PSSetSamplers(ctx,2,1,&sampler);
    ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps); ID3D11InputLayout_Release(layout);
    ID3D11Buffer_Release(vertex_buffer); ID3D11Buffer_Release(vcb);
    ID3D11ShaderResourceView_Release(srv); ID3D11Texture2D_Release(image); ID3D11SamplerState_Release(sampler);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue); ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back); check_textured_triangle(ctx,read,0);
    pixel_constants[0]=0; ID3D11DeviceContext_UpdateSubresource(ctx,(ID3D11Resource *)pcb,0,NULL,pixel_constants,0,0);
    ID3D11Buffer_Release(pcb);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue); ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back); check_textured_triangle(ctx,read,1);
    /* Cube faces and 3D depth planes use distinct data, then a stored MSAA
     * render target is read at sample 1 through a Texture2DMS SRV. */
    DWORD faces[6][4]; D3D11_SUBRESOURCE_DATA face_data[6];
    for (UINT face=0;face<6;face++) {
        for (UINT i=0;i<4;i++) faces[face][i]=face?0xff00ff00u:0xff0000ffu;
        face_data[face].pSysMem=faces[face]; face_data[face].SysMemPitch=8; face_data[face].SysMemSlicePitch=16;
    }
    td.ArraySize=6; td.MiscFlags=D3D11_RESOURCE_MISC_TEXTURECUBE;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&td,face_data,&image)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)image,NULL,&srv)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_cube_ps,sizeof fixture_cube_ps,NULL,&ps)));
    ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0); ID3D11DeviceContext_PSSetShaderResources(ctx,9,1,&srv);
    ID3D11PixelShader_Release(ps); ID3D11ShaderResourceView_Release(srv); ID3D11Texture2D_Release(image);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue); ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back); check_triangle(ctx,read,0xffff0000u);
    DWORD volume_texels[8]; for (UINT i=0;i<8;i++) volume_texels[i]=i<4?0xff0000ffu:0xffff00ffu;
    D3D11_TEXTURE3D_DESC vd={0}; vd.Width=vd.Height=vd.Depth=2; vd.MipLevels=1; vd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    vd.Usage=D3D11_USAGE_IMMUTABLE; vd.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    initial.pSysMem=volume_texels; initial.SysMemPitch=8; initial.SysMemSlicePitch=16;
    ID3D11Texture3D *volume=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture3D(dev,&vd,&initial,&volume)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)volume,NULL,&srv)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_volume_ps,sizeof fixture_volume_ps,NULL,&ps)));
    ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0); ID3D11DeviceContext_PSSetShaderResources(ctx,11,1,&srv);
    ID3D11PixelShader_Release(ps); ID3D11ShaderResourceView_Release(srv); ID3D11Texture3D_Release(volume);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue); ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back); check_triangle(ctx,read,0xffff00ffu);
    td.ArraySize=1; td.MiscFlags=0; td.Usage=D3D11_USAGE_DEFAULT; td.SampleDesc.Count=2;
    td.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&td,NULL,&image)));
    ID3D11RenderTargetView *ms_target=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)image,NULL,&ms_target)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)image,NULL,&srv)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_ms_ps,sizeof fixture_ms_ps,NULL,&ps)));
    ID3D11DeviceContext_ClearRenderTargetView(ctx,ms_target,green);
    ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0); ID3D11DeviceContext_PSSetShaderResources(ctx,13,1,&srv);
    ID3D11PixelShader_Release(ps); ID3D11ShaderResourceView_Release(srv); ID3D11Texture2D_Release(image);
    ID3D11RenderTargetView_Release(ms_target);
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,blue); ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)back); check_triangle(ctx,read,0xff00ff00u);
    REQUIRE(SUCCEEDED(IDXGISwapChain_Present(swap,0,0)));
    check_bc(dev,ctx);
    check_depth(dev,ctx);
    check_color_views(dev,ctx);
    check_instances(dev,ctx);
    check_states(dev,ctx);
    check_comparison(dev,ctx);
    check_queries(dev,ctx);
    check_packed_vertices(dev,ctx);
    check_null_views(dev,ctx);
    check_null_state(dev,ctx);
    check_zero_init(dev,ctx);
    check_varyings(dev,ctx);
    check_generate_mips(dev,ctx);
    check_dual_source(dev,ctx);
    check_depth_bias(dev,ctx);
    check_mrt(dev,ctx);
    ID3D11DeviceContext_ClearState(ctx); ID3D11DeviceContext_Flush(ctx);
    ID3D11Texture2D_Release(read); ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(back);
    check_present_formats(dev,ctx,swap);
    IDXGISwapChain_Release(swap); IDXGIFactory1_Release(factory);
    ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev); DestroyWindow(window);
    DWORD n; static const char pass[]="PASS GPU resources, offline shaders, vertex layout, CBVs, 2D/cube/3D/MS SRVs, BC1-7 views/transfers, D24 quantization, depth/stencil, linear/sRGB RTVs, indexed/instanced draws, blend/raster states, comparison sampling, GPU queries, packed vertex formats, null SRV/CBV/sampler bindings, zero-initialized textures, packed varyings, GenerateMips, dual-source blending, depth bias, multiple render targets, RGBA/sRGB presentation and triangle pixels\n";
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),pass,sizeof pass-1,&n,NULL);
    return 0;
}
