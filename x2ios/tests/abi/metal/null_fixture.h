/* D3D11 reads every component of a null SRV as zero, alpha included. */
static void check_null_views(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)target,NULL,&rtv)));
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_fullscreen_vs,sizeof fixture_fullscreen_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_null_ps,sizeof fixture_null_ps,NULL,&ps)));
    D3D11_SAMPLER_DESC sampler_desc={0}; sampler_desc.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler_desc.AddressU=sampler_desc.AddressV=sampler_desc.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.ComparisonFunc=D3D11_COMPARISON_NEVER; sampler_desc.MaxAnisotropy=1; sampler_desc.MaxLOD=D3D11_FLOAT32_MAX;
    ID3D11SamplerState *sampler=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateSamplerState(dev,&sampler_desc,&sampler)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_PSSetSamplers(ctx,2,1,&sampler); ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    float clear[4]={1,1,1,1}; ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv,clear);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels(ctx,read,4,4,0x00008000u);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11SamplerState_Release(sampler); ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(read);
}
/* A null constant buffer reads as zero; a null sampler uses the default
 * sampler state (linear filtering, clamp addressing). */
static void check_null_state(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)target,NULL,&rtv)));
    static const DWORD ramp_pixels[2]={0xff000000u,0xffffffffu};
    D3D11_TEXTURE2D_DESC rd={0}; rd.Width=2; rd.Height=1; rd.MipLevels=1; rd.ArraySize=1; rd.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count=1; rd.Usage=D3D11_USAGE_DEFAULT; rd.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init={ramp_pixels,8,8}; ID3D11Texture2D *ramp=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateTexture2D(dev,&rd,&init,&ramp)));
    ID3D11ShaderResourceView *srv=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)ramp,NULL,&srv)));
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_fullscreen_vs,sizeof fixture_fullscreen_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_null_state_ps,sizeof fixture_null_state_ps,NULL,&ps)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_PSSetShaderResources(ctx,24,1,&srv); ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    D3D11_MAPPED_SUBRESOURCE m={0};
    REQUIRE(SUCCEEDED(ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)read,0,D3D11_MAP_READ,0,&m)));
    for (UINT y=0;y<4;y++) for (UINT x=0;x<4;x++) {
        DWORD actual=*(DWORD *)((BYTE *)m.pData+y*m.RowPitch+x*4);
        /* u=0.375 lies a quarter of the way between the two texel centers. */
        if ((actual&0xffffff00u)!=0x00008000u || (actual&0xff)<60 || (actual&0xff)>68) require_pixel(actual,0x00008040u,x,y,__LINE__);
    }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)read,0);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11ShaderResourceView_Release(srv); ID3D11Texture2D_Release(ramp);
    ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11RenderTargetView_Release(rtv); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(read);
}

/* Textures created without initial data read as zero, renderable or not. */
static void check_zero_init(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11Texture2D *target=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *sampled=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_SHADER_RESOURCE,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)target);
    check_pixels(ctx,read,4,4,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)sampled);
    check_pixels(ctx,read,4,4,0);
    ID3D11Texture2D_Release(read); ID3D11Texture2D_Release(target); ID3D11Texture2D_Release(sampled);
}
