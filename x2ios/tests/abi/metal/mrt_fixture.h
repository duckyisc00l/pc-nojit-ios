/* Multiple render targets with a hole: slots {A, NULL, C}. Independent blend:
 * A is written as is, C adds ONE*src + ONE*dst onto green, so (0,0,1,1) over
 * (0,1,0,1) gives (0,1,1,1). The output for the empty slot 1 is discarded. */
static void check_mrt(ID3D11Device *dev,ID3D11DeviceContext *ctx)
{
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11Texture2D *a=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *cc=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET,0);
    ID3D11Texture2D *read=texture(dev,4,4,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_USAGE_STAGING,0,D3D11_CPU_ACCESS_READ);
    ID3D11RenderTargetView *rtv[3]={NULL,NULL,NULL};
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)a,NULL,&rtv[0])));
    REQUIRE(SUCCEEDED(ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)cc,NULL,&rtv[2])));
    float black[4]={0,0,0,1}, green[4]={0,1,0,1};
    ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv[0],black); ID3D11DeviceContext_ClearRenderTargetView(ctx,rtv[2],green);
    ID3D11VertexShader *vs=NULL; ID3D11PixelShader *ps=NULL;
    REQUIRE(SUCCEEDED(ID3D11Device_CreateVertexShader(dev,fixture_fullscreen_vs,sizeof fixture_fullscreen_vs,NULL,&vs)));
    REQUIRE(SUCCEEDED(ID3D11Device_CreatePixelShader(dev,fixture_mrt_ps,sizeof fixture_mrt_ps,NULL,&ps)));
    static D3D11_BLEND_DESC b;   /* static: zeroed without a memset call */
    b.IndependentBlendEnable=TRUE;
    for (unsigned i=0;i<8;i++) b.RenderTarget[i].RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
    b.RenderTarget[2].BlendEnable=TRUE;
    b.RenderTarget[2].SrcBlend=b.RenderTarget[2].DestBlend=D3D11_BLEND_ONE; b.RenderTarget[2].BlendOp=D3D11_BLEND_OP_ADD;
    b.RenderTarget[2].SrcBlendAlpha=b.RenderTarget[2].DestBlendAlpha=D3D11_BLEND_ONE; b.RenderTarget[2].BlendOpAlpha=D3D11_BLEND_OP_ADD;
    ID3D11BlendState *blend=NULL; REQUIRE(SUCCEEDED(ID3D11Device_CreateBlendState(dev,&b,&blend)));
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0); ID3D11DeviceContext_PSSetShader(ctx,ps,NULL,0);
    ID3D11DeviceContext_OMSetBlendState(ctx,blend,NULL,0xffffffffu);
    ID3D11DeviceContext_OMSetRenderTargets(ctx,3,rtv,NULL);
    D3D11_VIEWPORT viewport={0,0,4,4,0,1}; ID3D11DeviceContext_RSSetViewports(ctx,1,&viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_Draw(ctx,3,0);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)a);
    check_pixels(ctx,read,4,4,0xff0000ffu);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)read,(ID3D11Resource *)cc);
    check_pixels(ctx,read,4,4,0xffffff00u);
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11BlendState_Release(blend); ID3D11VertexShader_Release(vs); ID3D11PixelShader_Release(ps);
    ID3D11RenderTargetView_Release(rtv[0]); ID3D11RenderTargetView_Release(rtv[2]);
    ID3D11Texture2D_Release(a); ID3D11Texture2D_Release(cc); ID3D11Texture2D_Release(read);
}
